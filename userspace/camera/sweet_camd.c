/*
 * sweet_camd.c — Dual-Camera Live Streaming Daemon for Redmi Note 10 Pro (sweet) on iOS 26.6.2
 *
 * Serves live RGBA32 portrait frames over Unix socket /var/tmp/sweet-cam.sock (0666):
 *   Client sends 1-byte command:
 *     'F' = Stream Front Camera (Sony IMX471, 436x582 RGBA32, 100% full wide 4:3 FOV, mirrored)
 *     'R' = Stream Rear Main Camera (Samsung S5KHM2, 375x500 RGBA32, 100% full wide 4:3 FOV)
 *     'Q' = Stop streaming & power off camera
 *   Daemon sends frames:
 *     struct frame_hdr { uint32_t magic; uint16_t w; uint16_t h; uint32_t bytes; }
 *     followed by w*h*4 RGBA32 bytes (native iOS CoreGraphics format!).
 *
 * Zero CPU when idle (blocks in accept()). Cleanly powers off sensor/clocks/DMA on disconnect.
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <notify.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "s5khm2_regs.h"

#define SOCK_PATH       "/var/tmp/sweet-cam.sock"
#define FRAME_MAGIC     0x5343414du /* "SCAM" */

#define GCC_PA          0x00100000ull
#define QUP_SE9_PA      0x00a8c000ull
#define TLMM_SOUTH_PA   0x03d00000ull
#define CCI0_PA         0x0ac4a000ull
#define VFE_LITE0_PA    0x0acc4000ull
#define CSID_LITE0_PA   0x0acc8000ull
#define CSIPHY0_PA      0x0ace0000ull
#define CSIPHY1_PA      0x0ace2000ull
#define CAMCC_PA        0x0ad00000ull
#define SP_CHNL_PA      0x0c600000ull
#define SP_OBS_PA       0x0e600000ull

#define APID_W_VDDA_GPIO3 241u
#define APID_VIO_GPIO4    242u
#define APID_VANA_GPIO11  248u

#define CAM_DMA_IOVA    0x40000000ull
#define CAM_DMA_SIZE    0x200000ull

/* Front IMX471: 1164x874 (stride 1168) -> 436x582 upright portrait RGBA32 */
#define F_STRIDE        1168u
#define F_H             874u
#define F_BYTES         (F_STRIDE * F_H)
#define F_OUT_W         436u
#define F_OUT_H         582u

/* Rear S5KHM2: 1000x1500 (stride 1008, even rows=750 pure img) -> 375x500 upright portrait RGBA32 */
#define R_STRIDE        1008u
#define R_H             1500u
#define R_BYTES         (R_STRIDE * R_H)
#define R_OUT_W         375u
#define R_OUT_H         500u

struct pmem_alloc { uint64_t size, align, pa; };
struct pmem_smmu {
    uint32_t op, nsid;
    uint16_t sid[8];
    uint32_t mask;
    int32_t  cb;
    uint64_t iova, alias, pa, len;
    uint32_t fsr, fsynr0;
    uint64_t far;
    int32_t  slot[8];
};
#define PMEM_ALLOC _IOWR('P', 1, struct pmem_alloc)
#define PMEM_FREE  _IOW('P', 2, uint64_t)
#define PMEM_SMMU  _IOWR('P', 7, struct pmem_smmu)

#define RH_TCS_PA       0x18220d00ull
#define RH_DICT_PA      0x0c3f000cull
#define RH_TCS_STRIDE   0x2a0u
#define RH_CMD_STRIDE   0x14u
#define RH_IRQ_EN       0x00u
#define RH_IRQ_STATUS   0x04u
#define RH_IRQ_CLEAR    0x08u
#define RH_WAIT         0x10u
#define RH_CONTROL      0x14u
#define RH_STATUS       0x18u
#define RH_ENABLE       0x1cu
#define RH_MSGID        0x30u
#define RH_ADDR         0x34u
#define RH_DATA         0x38u
#define RH_AMC_EN       (1u << 16)
#define RH_TRIGGER      (1u << 24)
#define RH_WRITE_ACK    (8u | (1u << 8) | (1u << 16))

struct frame_hdr {
    uint32_t magic;
    uint16_t w;
    uint16_t h;
    uint32_t bytes;
};

static uint64_t g_dma_pa = 0;
static volatile sig_atomic_t g_quit = 0;
static void on_sig(int s) {
    (void)s;
    g_quit = 1;
    if (g_dma_pa) {
        int pfd = open("/dev/pmem", O_RDWR);
        if (pfd >= 0) { ioctl(pfd, PMEM_FREE, &g_dma_pa); close(pfd); }
        g_dma_pa = 0;
    }
    unlink(SOCK_PATH);
    notify_post("com.sweet.frontcam.off");
    _exit(0);
}

static int r32(int fd, uint64_t pa, uint32_t *o) { return pread(fd, o, 4, (off_t)pa) == 4 ? 0 : -1; }
static int w32(int fd, uint64_t pa, uint32_t v)  { return pwrite(fd, &v, 4, (off_t)pa) == 4 ? 0 : -1; }

static int write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w <= 0) return -1;
        p += w; n -= (size_t)w;
    }
    return 0;
}

static int geni_i2c_msg(int fd, uint8_t addr, const uint8_t *tx, unsigned nt, uint8_t *rx, unsigned nr, int stretch) {
    uint32_t st = 0;
    for (int i = 0; i < 2000; i++) { r32(fd, QUP_SE9_PA + 0x040, &st); if (!(st & 1u)) break; usleep(10); }
    if (st & 1u) return -1;
    w32(fd, QUP_SE9_PA + 0x618, 0xffffffffu);
    w32(fd, QUP_SE9_PA + 0x80c, nt ? 1u : 0u);
    w32(fd, QUP_SE9_PA + (nr ? 0x270 : 0x26c), nr ? nr : nt);
    w32(fd, QUP_SE9_PA + 0x600, ((nr ? 2u : 1u) << 27) | ((uint32_t)addr << 9) | (stretch ? 4u : 0u));
    unsigned sent = 0, got = 0;
    for (int i = 0; i < 5000; i++) {
        uint32_t irq = 0; r32(fd, QUP_SE9_PA + 0x610, &irq);
        if (irq & (0x3eu | (1u << 9) | (1u << 10) | (1u << 12) | (1u << 13) | (3u << 24) | (3u << 28))) {
            w32(fd, QUP_SE9_PA + 0x618, irq); return -2;
        }
        if (nt && !sent && (irq & (1u << 30))) {
            uint32_t word = 0;
            for (unsigned j = 0; j < nt; j++) word |= (uint32_t)tx[j] << (8u * j);
            w32(fd, QUP_SE9_PA + 0x700, word); sent = nt; w32(fd, QUP_SE9_PA + 0x80c, 0u);
        }
        uint32_t cnt = 0; r32(fd, QUP_SE9_PA + 0x804, &cnt); cnt &= 0x1ffffffu;
        while (cnt--) {
            uint32_t word = 0; r32(fd, QUP_SE9_PA + 0x780, &word);
            for (unsigned j = 0; j < 4 && got < nr; j++) rx[got++] = (uint8_t)(word >> (8u * j));
        }
        if (irq & 1u) { w32(fd, QUP_SE9_PA + 0x618, irq); return (got == nr && sent == nt) ? 0 : -3; }
        w32(fd, QUP_SE9_PA + 0x618, irq & ((1u << 26) | (1u << 27) | (1u << 30)));
        usleep(10);
    }
    return -4;
}
static int wl2866d_read(int fd, uint8_t reg, uint8_t *val) {
    if (geni_i2c_msg(fd, 0x28, &reg, 1, NULL, 0, 1) != 0) return -1;
    return geni_i2c_msg(fd, 0x28, NULL, 0, val, 1, 0);
}
static int wl2866d_write(int fd, uint8_t reg, uint8_t val) {
    uint8_t tx[2] = { reg, val }; return geni_i2c_msg(fd, 0x28, tx, 2, NULL, 0, 0);
}

static int spmi_read(int fd, uint32_t apid, uint8_t reg, uint8_t *out) {
    uint64_t base = SP_OBS_PA + 0x80ull * apid;
    if (w32(fd, base + 0x00, (1u << 27) | ((uint32_t)reg << 4)) != 0) return -1;
    for (int i = 0; i < 1000; i++) {
        uint32_t st = 0; r32(fd, base + 0x08, &st);
        if (st & 1u) { if (st & 0x0eu) return -1; uint32_t rd = 0; r32(fd, base + 0x18, &rd); *out = (uint8_t)rd; return 0; }
        usleep(10);
    }
    return -1;
}
static int spmi_write(int fd, uint32_t apid, uint8_t reg, uint8_t val) {
    uint64_t base = SP_CHNL_PA + 0x10000ull * apid;
    if (w32(fd, base + 0x10, (uint32_t)val) != 0) return -1;
    if (w32(fd, base + 0x00, ((uint32_t)reg << 4)) != 0) return -1;
    for (int i = 0; i < 1000; i++) {
        uint32_t st = 0; r32(fd, base + 0x08, &st);
        if (st & 1u) return (st & 0x0eu) ? -1 : 0;
        usleep(10);
    }
    return -1;
}
static void pmic_gpio_set(int fd, uint32_t apid, int high) {
    uint8_t mode = 0, out = 0;
    spmi_read(fd, apid, 0x40, &mode); spmi_read(fd, apid, 0x44, &out);
    spmi_write(fd, apid, 0x40, (mode & ~3u) | 1u);
    spmi_write(fd, apid, 0x44, (out & 0x70u) | (high ? 0x80u : 0x00u));
    spmi_write(fd, apid, 0x46, 0x80u);
}

static int cmd_db_lookup(int fd, const char *name, uint32_t *addr_out) {
    uint32_t db_pa = 0, db_sz = 0;
    if (r32(fd, RH_DICT_PA, &db_pa) != 0 || r32(fd, RH_DICT_PA + 4, &db_sz) != 0) return -1;
    if (!db_pa || db_sz < 144 || db_sz > 0x100000u) return -1;
    uint8_t *db = malloc(db_sz);
    if (!db) return -1;
    ssize_t got = 0;
    while (got < (ssize_t)db_sz) {
        ssize_t n = pread(fd, db + got, db_sz - (size_t)got, (off_t)(db_pa + (uint64_t)got));
        if (n <= 0) break;
        got += n;
    }
    int rc = -1;
    if (got == (ssize_t)db_sz && *(uint32_t *)(db + 4) == 0x0c0330dbu) {
        for (unsigned i = 0; i < 8 && rc != 0; i++) {
            uint32_t h = 8u + i * 16u;
            uint16_t slave = *(uint16_t *)(db + h), eoff = *(uint16_t *)(db + h + 2), cnt = *(uint16_t *)(db + h + 6);
            if (!slave || !cnt) continue;
            uint32_t base = 144u + eoff;
            for (unsigned j = 0; j < cnt; j++) {
                uint32_t e = base + j * 24u;
                if (e + 24u > db_sz) break;
                char id[9]; memcpy(id, db + e, 8); id[8] = '\0';
                if (strcmp(id, name) == 0) { *addr_out = *(uint32_t *)(db + e + 16); rc = 0; break; }
            }
        }
    }
    free(db);
    return rc;
}

static int rpmh_direct_send(int fd, uint32_t addr, const uint32_t *offs, const uint32_t *vals, unsigned n) {
    int chosen = -1;
    for (unsigned t = 0; t < 2; t++) {
        uint32_t st = 0, irq = 0;
        r32(fd, RH_TCS_PA + t * RH_TCS_STRIDE + RH_STATUS, &st);
        r32(fd, RH_TCS_PA + RH_IRQ_STATUS, &irq);
        if ((st & 1u) && !(irq & (1u << t))) { chosen = (int)t; break; }
    }
    if (chosen < 0) return -1;
    uint32_t b = (uint32_t)chosen * RH_TCS_STRIDE, bit = 1u << chosen, enable = (1u << n) - 1u;
    uint32_t irq_en = 0; r32(fd, RH_TCS_PA + RH_IRQ_EN, &irq_en);
    w32(fd, RH_TCS_PA + RH_IRQ_EN, irq_en | bit);
    for (unsigned c = 0; c < n; c++) {
        uint32_t cmd = b + c * RH_CMD_STRIDE;
        w32(fd, RH_TCS_PA + cmd + RH_MSGID, RH_WRITE_ACK);
        w32(fd, RH_TCS_PA + cmd + RH_ADDR, addr + offs[c]);
        w32(fd, RH_TCS_PA + cmd + RH_DATA, vals[c]);
    }
    w32(fd, RH_TCS_PA + b + RH_WAIT, enable);
    w32(fd, RH_TCS_PA + b + RH_ENABLE, enable);
    w32(fd, RH_TCS_PA + b + RH_CONTROL, 0u);
    w32(fd, RH_TCS_PA + b + RH_CONTROL, RH_AMC_EN);
    w32(fd, RH_TCS_PA + b + RH_CONTROL, RH_AMC_EN | RH_TRIGGER);
    int ok = 0;
    for (int i = 0; i < 2000; i++) {
        uint32_t irq = 0; r32(fd, RH_TCS_PA + RH_IRQ_STATUS, &irq);
        if (irq & bit) { ok = 1; break; }
        usleep(50);
    }
    w32(fd, RH_TCS_PA + RH_IRQ_CLEAR, bit);
    w32(fd, RH_TCS_PA + b + RH_CONTROL, 0u);
    w32(fd, RH_TCS_PA + b + RH_ENABLE, 0u);
    w32(fd, RH_TCS_PA + b + RH_WAIT, 0u);
    w32(fd, RH_TCS_PA + RH_IRQ_EN, irq_en);
    return ok ? 0 : -2;
}

static void vote_rpmh(int fd) {
    uint32_t a = 0;
    if (cmd_db_lookup(fd, "MM0", &a) == 0) {
        uint32_t o = 0, v = (1u << 30) | (1u << 29) | (256u << 14) | 256u;
        rpmh_direct_send(fd, a, &o, &v, 1);
    }
    if (cmd_db_lookup(fd, "ldoc3", &a) == 0) { uint32_t o[3]={0,8,4}, v[3]={1200,7,1}; rpmh_direct_send(fd,a,o,v,3); }
    if (cmd_db_lookup(fd, "smpc8", &a) == 0) { uint32_t o[2]={0,4}, v[2]={1352,1}; rpmh_direct_send(fd,a,o,v,2); }
    if (cmd_db_lookup(fd, "bobc1", &a) == 0) { uint32_t o[2]={0,4}, v[2]={3304,1}; rpmh_direct_send(fd,a,o,v,2); }
    if (cmd_db_lookup(fd, "ldoa6", &a) == 0) { uint32_t o[3]={0,8,4}, v[3]={1104,7,1}; rpmh_direct_send(fd,a,o,v,3); }
}

static int enable_cbcr(int fd, uint64_t pa) {
    uint32_t v = 0; if (r32(fd, pa, &v) != 0) return -1;
    w32(fd, pa, v | 1u);
    for (int i = 0; i < 2000; i++) { r32(fd, pa, &v); if ((v & 0x80000000u) == 0) return 0; usleep(10); }
    return -1;
}
static void disable_cbcr(int fd, uint64_t pa) { uint32_t v = 0; if (r32(fd, pa, &v) == 0) w32(fd, pa, v & ~1u); }
static int set_rcg(int fd, uint64_t cmd_pa, uint32_t src_sel, uint32_t hid_div) {
    w32(fd, cmd_pa + 4, ((src_sel & 7u) << 8) | (hid_div & 0x1fu));
    uint32_t cmd = 0; r32(fd, cmd_pa, &cmd); w32(fd, cmd_pa, cmd | 1u);
    for (int i = 0; i < 2000; i++) { r32(fd, cmd_pa, &cmd); if ((cmd & 1u) == 0) return 0; usleep(10); }
    return -1;
}
static int enable_gdsc(int fd, uint64_t pa) {
    uint32_t v = 0; if (r32(fd, pa, &v) != 0) return -1;
    w32(fd, pa, v & ~1u);
    for (int i = 0; i < 2000; i++) { r32(fd, pa, &v); if (v & 0x80000000u) return 0; usleep(20); }
    return -1;
}
static int enable_cam_cc_pll0(int fd) {
    uint32_t mode = 0, opmode = 0, user = 0;
    r32(fd, CAMCC_PA + 0x00, &mode); r32(fd, CAMCC_PA + 0x2c, &opmode);
    if ((opmode & 1u) && (mode & 1u) && (mode & (1u << 31))) return 0;
    w32(fd, CAMCC_PA + 0x04, 0x3Eu);
    w32(fd, CAMCC_PA + 0x38, 0x8000u);
    w32(fd, CAMCC_PA + 0x1c, 0x40000000u);
    r32(fd, CAMCC_PA + 0x0c, &user);
    w32(fd, CAMCC_PA + 0x0c, (user & ~(0xffu << 8)) | (0x31u << 8));
    r32(fd, CAMCC_PA + 0x00, &mode);
    mode = (mode & ~1u) | (1u << 23) | (1u << 2);
    w32(fd, CAMCC_PA + 0x00, mode);
    w32(fd, CAMCC_PA + 0x2c, 0u); usleep(50); w32(fd, CAMCC_PA + 0x2c, 1u);
    for (int i = 0; i < 2000; i++) { r32(fd, CAMCC_PA + 0x00, &mode); if (mode & (1u << 31)) break; usleep(10); }
    if (!(mode & (1u << 31))) return -1;
    r32(fd, CAMCC_PA + 0x0c, &user); w32(fd, CAMCC_PA + 0x0c, user | 0x7u);
    w32(fd, CAMCC_PA + 0x00, mode | 1u);
    return 0;
}
static void tlmm_cfg(int fd, uint32_t gpio, uint32_t func, uint32_t pull, uint32_t drv, int oe) {
    w32(fd, TLMM_SOUTH_PA + 0x1000ull * gpio, (pull & 3u) | ((func & 0xfu) << 2) | ((drv & 7u) << 6) | (oe ? (1u << 9) : 0u));
}
static void tlmm_out(int fd, uint32_t gpio, int high) {
    w32(fd, TLMM_SOUTH_PA + 0x1000ull * gpio + 4, high ? 2u : 0u);
}

/* ---- CCI0 Master 0 (Rear S5KHM2) & Master 1 (Front IMX471) ---- */
static int cci_reset(int fd) {
    w32(fd, CCI0_PA + 0xc04, 0x7fff7ff7u);
    w32(fd, CCI0_PA + 0xc08, 0xffffffffu);
    w32(fd, CCI0_PA + 0xc00, 1u);
    w32(fd, CCI0_PA + 0x004, 0x0f73f3f7u);
    for (int i = 0; i < 2000; i++) {
        uint32_t st = 0; r32(fd, CCI0_PA + 0xc0c, &st);
        if (st & 0x1000000u) { w32(fd, CCI0_PA + 0xc08, st); w32(fd, CCI0_PA + 0xc00, 1u); return 0; }
        usleep(50);
    }
    return -1;
}

static int cci_read16(int fd, int master, uint8_t sid7, uint16_t reg, uint16_t *out) {
    const uint64_t qbase = CCI0_PA + (master ? 0x500 : 0x300);
    const uint32_t start_bit = master ? (1u << 2) : (1u << 0);
    const uint32_t done_bit  = master ? 0x1000u : 0x0001u;
    const uint32_t err_mask  = master ? 0x60ee6000u : 0x1e000ee0u;
    const uint64_t rdata_pa  = CCI0_PA + (master ? 0x218 : 0x118);

    w32(fd, CCI0_PA + 0xc08, 0xffffffffu); w32(fd, CCI0_PA + 0xc14, 0xffffffffu); w32(fd, CCI0_PA + 0xc00, 1u);
    w32(fd, qbase + 0x10, 1u | ((uint32_t)sid7 << 4) | (1u << 16));
    w32(fd, qbase + 0x10, 6u);
    w32(fd, qbase + 0x10, 11u | (2u << 4) | (((uint32_t)(reg >> 8) & 0xffu) << 8) | (((uint32_t)(reg & 0xffu)) << 16));
    w32(fd, qbase + 0x10, 10u | (3u << 4));
    w32(fd, qbase + 0x10, 7u);
    uint32_t wcnt = 0; r32(fd, qbase + 0x04, &wcnt); w32(fd, qbase + 0x00, wcnt);
    w32(fd, CCI0_PA + 0x008, start_bit);
    for (int i = 0; i < 4000; i++) {
        uint32_t st = 0; r32(fd, CCI0_PA + 0xc0c, &st);
        if (st & done_bit) {
            uint32_t data = 0; r32(fd, rdata_pa, &data);
            *out = (uint16_t)((((data >> 8) & 0xffu) << 8) | ((data >> 16) & 0xffu));
            w32(fd, CCI0_PA + 0xc08, st); w32(fd, CCI0_PA + 0xc00, 1u);
            return 0;
        }
        if (st & err_mask) { w32(fd, CCI0_PA + 0xc08, st); w32(fd, CCI0_PA + 0xc00, 1u); return -1; }
        if (i > 500) usleep(10);
    }
    return -2;
}

static int cci_write_reg(int fd, int master, uint8_t sid7, uint16_t reg, uint16_t val, uint8_t dsz) {
    const uint64_t qbase = CCI0_PA + (master ? 0x500 : 0x300);
    const uint32_t start_bit = master ? (1u << 2) : (1u << 0);
    const uint32_t rep_bit   = master ? 0x00010000u : 0x00000010u;
    const uint32_t err_mask  = master ? 0x60ee6000u : 0x1e000ee0u;

    w32(fd, CCI0_PA + 0xc08, 0xffffffffu); w32(fd, CCI0_PA + 0xc14, 0xffffffffu); w32(fd, CCI0_PA + 0xc00, 1u);
    w32(fd, qbase + 0x10, 1u | ((uint32_t)sid7 << 4));
    if (dsz == 1) {
        uint32_t w0 = 9u | (3u << 4) | (((uint32_t)(reg >> 8) & 0xffu) << 8)
                    | (((uint32_t)(reg & 0xffu)) << 16) | (((uint32_t)(val & 0xffu)) << 24);
        w32(fd, qbase + 0x10, w0);
    } else {
        uint32_t w0 = 9u | (4u << 4) | (((uint32_t)(reg >> 8) & 0xffu) << 8)
                    | (((uint32_t)(reg & 0xffu)) << 16) | (((uint32_t)(val >> 8) & 0xffu) << 24);
        w32(fd, qbase + 0x10, w0);
        w32(fd, qbase + 0x10, (uint32_t)(val & 0xffu));
    }
    w32(fd, qbase + 0x10, 8u | (1u << 8));
    uint32_t wcnt = 0; r32(fd, qbase + 0x04, &wcnt); w32(fd, qbase + 0x00, wcnt);
    w32(fd, CCI0_PA + 0x008, start_bit);
    for (int i = 0; i < 40000; i++) {
        uint32_t st = 0; r32(fd, CCI0_PA + 0xc0c, &st);
        if (st & rep_bit) { w32(fd, CCI0_PA + 0xc08, st); w32(fd, CCI0_PA + 0xc00, 1u); return 0; }
        if (st & err_mask) { w32(fd, CCI0_PA + 0xc08, st); w32(fd, CCI0_PA + 0xc00, 1u); return -1; }
        if (i > 1000) usleep(10);
    }
    return -2;
}

/* ---- IMX471 (Front) tables ---- */
struct reg8  { uint16_t reg; uint8_t  val; };
struct reg16 { uint16_t reg; uint16_t val; };
static const struct reg8 imx471_global_8[] = {
    {0x3c7e, 0x08}, {0x3c7f, 0x05}, {0x3e35, 0x00}, {0x3e36, 0x00},
    {0x3e37, 0x00}, {0x3f7f, 0x01}, {0x4431, 0x04}, {0x531c, 0x01},
    {0x531d, 0x02}, {0x531e, 0x04}, {0x5928, 0x00}, {0x5929, 0x2f},
    {0x592a, 0x00}, {0x592b, 0x85}, {0x592c, 0x00}, {0x592d, 0x32},
    {0x592e, 0x00}, {0x592f, 0x88}, {0x5930, 0x00}, {0x5931, 0x3d},
    {0x5932, 0x00}, {0x5933, 0x93}, {0x5938, 0x00}, {0x5939, 0x24},
    {0x593a, 0x00}, {0x593b, 0x7a}, {0x593c, 0x00}, {0x593d, 0x24},
    {0x593e, 0x00}, {0x593f, 0x7a}, {0x5940, 0x00}, {0x5941, 0x2f},
    {0x5942, 0x00}, {0x5943, 0x85}, {0x5f0e, 0x6e}, {0x5f11, 0xc6},
    {0x5f17, 0x5e}, {0x7990, 0x01}, {0x7993, 0x5d}, {0x7994, 0x5d},
    {0x7995, 0xa1}, {0x799a, 0x01}, {0x799d, 0x00}, {0x8169, 0x01},
    {0x8359, 0x01}, {0x9302, 0x1e}, {0x9306, 0x1f}, {0x930a, 0x26},
    {0x930e, 0x23}, {0x9312, 0x23}, {0x9316, 0x2c}, {0x9317, 0x19},
    {0xb046, 0x01}, {0xb048, 0x01},
};
static const struct reg16 imx471_mode_16[] = {
    {0x0136, 0x1333}, {0x0112, 0x0a0a},
    {0x0344, 0}, {0x0346, 0}, {0x0348, 4655}, {0x034a, 3495},
    {0x0408, 0}, {0x040a, 0}, {0x040c, 2328}, {0x040e, 1748},
    {0x034c, 2328}, {0x034e, 1748},
    {0x0300, 6}, {0x0302, 2}, {0x0304, 2}, {0x0306, 121},
    {0x0308, 10}, {0x030a, 1}, {0x030c, 2}, {0x030e, 83},
    {0x0340, 4600}, {0x0342, 3200},
    {0x0202, 4500}, {0x0204, 832}, {0x020e, 0x0400},
};
static const struct reg8 imx471_mode_8[] = {
    {0x0114, 0x03}, {0x0381, 0x01}, {0x0383, 0x01}, {0x0385, 0x01}, {0x0387, 0x01},
    {0x0900, 0x01}, {0x0901, 0x22}, {0x0902, 0x08}, {0x0310, 0x01},
    {0x3f4c, 0x81}, {0x3f4d, 0x81}, {0x3f78, 0x01}, {0x3f79, 0x31},
    {0x3ffe, 0x00}, {0x3fff, 0x8a}, {0x5f0a, 0xb6}, {0x3ff9, 0x01}, {0x0601, 0x00},
};

/* ---- CSIPHY1 (Front D-PHY) & CSIPHY0 (Rear C-PHY) ---- */
static void csiphy1_dphy_init(int fd, uint32_t settle) {
    w32(fd, CSIPHY1_PA + 0x800, 0x01); usleep(6000); w32(fd, CSIPHY1_PA + 0x800, 0x00);
    w32(fd, CSIPHY1_PA + 0x814, 0xd5);
    w32(fd, CSIPHY1_PA + 0x818, 0x01);
    w32(fd, CSIPHY1_PA + 0x81c, 0x02);
    w32(fd, CSIPHY1_PA + 0x800, 0x00);
    static const uint16_t db[4] = { 0x0000, 0x0200, 0x0400, 0x0600 };
    for (int i = 0; i < 4; i++) {
        uint64_t b = CSIPHY1_PA + db[i];
        w32(fd, b+0x04, 0x0c); w32(fd, b+0x2c, 0x01); w32(fd, b+0x34, 0x0f);
        w32(fd, b+0x1c, 0x0a); w32(fd, b+0x14, 0x60); w32(fd, b+0x3c, 0xb8);
        w32(fd, b+0x00, 0x91); w32(fd, b+0x08, settle); w32(fd, b+0x10, 0x52);
        w32(fd, b+0x38, 0xfe); w32(fd, b+0x60, 0x00); w32(fd, b+0x64, 0x7f);
    }
    uint64_t cb = CSIPHY1_PA + 0x0700;
    w32(fd, cb+0x04, 0x0c); w32(fd, cb+0x2c, 0x01); w32(fd, cb+0x34, 0x0f);
    w32(fd, cb+0x1c, 0x0a); w32(fd, cb+0x14, 0x60); w32(fd, cb+0x28, 0x04);
    w32(fd, cb+0x3c, 0xb8); w32(fd, cb+0x00, 0x80); w32(fd, cb+0x08, settle);
    w32(fd, cb+0x0c, 0xa5); w32(fd, cb+0x10, 0x52); w32(fd, cb+0x38, 0x1f);
    w32(fd, cb+0x60, 0x00); w32(fd, cb+0x64, 0x7f);
    for (int i = 11; i < 22; i++) w32(fd, CSIPHY1_PA + 0x800 + 4u * (uint32_t)i, 0u);
}

static void csiphy0_cphy_init(int fd, uint32_t settle) {
    w32(fd, CSIPHY0_PA + 0x800, 0x01); usleep(6000); w32(fd, CSIPHY0_PA + 0x800, 0x00);
    w32(fd, CSIPHY0_PA + 0x814, 0x2a);
    w32(fd, CSIPHY0_PA + 0x818, 0x01);
    w32(fd, CSIPHY0_PA + 0x81c, 0x52);
    w32(fd, CSIPHY0_PA + 0x800, 0x03); usleep(1000); w32(fd, CSIPHY0_PA + 0x800, 0x0e);
    static const uint16_t lbase[3] = { 0x0100, 0x0300, 0x0500 };
    static const uint16_t abase[3] = { 0x0900, 0x0a00, 0x0b00 };
    static const uint8_t  b0val[3] = { 0x01, 0x03, 0x05 };
    for (int t = 0; t < 3; t++) {
        uint64_t l = CSIPHY0_PA + lbase[t], a = CSIPHY0_PA + abase[t];
        w32(fd, l+0x5c, 0x40);
        w32(fd, a+0x90, 0x00); w32(fd, a+0x94, 0x00); w32(fd, a+0x98, 0x00);
        w32(fd, a+0x90, 0x08); w32(fd, a+0x94, 0x08); w32(fd, a+0x98, 0x1a); w32(fd, a+0x8c, 0xaf);
        w32(fd, l+0x68, 0xa0); w32(fd, l+0x6c, 0x25); w32(fd, l+0x04, 0x06);
        w32(fd, l+0x0c, settle & 0xffu); w32(fd, l+0x08, (settle >> 8) & 0xffu);
        w32(fd, l+0x14, 0x20); w32(fd, l+0x50, 0x00); w32(fd, l+0x88, 0x00);
        w32(fd, l+0x8c, 0x7f); w32(fd, l+0x90, 0x7f); w32(fd, l+0x18, 0x3e);
        w32(fd, l+0x1c, 0x41); w32(fd, l+0x20, 0x41); w32(fd, l+0x24, 0x7f);
        w32(fd, l+0x28, 0x00); w32(fd, l+0x2c, 0x00); w32(fd, l+0x44, 0x30);
        w32(fd, l+0x60, 0x02); w32(fd, l+0xcc, 0x41); w32(fd, l+0x64, 0x33);
        w32(fd, l+0xdc, 0x50); w32(fd, a+0xb0, b0val[t]);
        w32(fd, CSIPHY0_PA + 0x800, 0x0e);
    }
    for (int i = 11; i < 22; i++) w32(fd, CSIPHY0_PA + 0x800 + 4u * (uint32_t)i, 0u);
}

static int csid_vfe_init(int fd, int is_rear, uint32_t frame_bytes) {
    /* VFE_LITE0 reset */
    w32(fd, VFE_LITE0_PA + 0x05c, 1u << 31);
    w32(fd, VFE_LITE0_PA + 0x018, 0x3fffu);
    int ok = 0;
    for (int i = 0; i < 2000; i++) {
        uint32_t st = 0; r32(fd, VFE_LITE0_PA + 0x06c, &st);
        if (st & (1u << 31)) { w32(fd, VFE_LITE0_PA + 0x064, st); w32(fd, VFE_LITE0_PA + 0x058, 1u); ok = 1; break; }
        usleep(50);
    }
    if (!ok) return -1;
    w32(fd, VFE_LITE0_PA + 0x064, 0xffffffffu); w32(fd, VFE_LITE0_PA + 0x068, 0xffffffffu); w32(fd, VFE_LITE0_PA + 0x058, 1u);
    w32(fd, VFE_LITE0_PA + 0x2050, 0xffffffffu); w32(fd, VFE_LITE0_PA + 0x2054, 0xffffffffu); w32(fd, VFE_LITE0_PA + 0x2058, 0xffffffffu);
    w32(fd, VFE_LITE0_PA + 0x2068, 1u);
    w32(fd, VFE_LITE0_PA + 0x05c, 0xffffffffu); w32(fd, VFE_LITE0_PA + 0x060, 0xffffffffu);
    w32(fd, VFE_LITE0_PA + 0x2044, 0xffffffffu); w32(fd, VFE_LITE0_PA + 0x2048, 0xffffffffu); w32(fd, VFE_LITE0_PA + 0x204c, 0xffffffffu);
    w32(fd, VFE_LITE0_PA + 0x226c, (1u << 1) | (1u << 7));
    w32(fd, VFE_LITE0_PA + 0x2080, 0u);
    w32(fd, VFE_LITE0_PA + 0x200c, 0xfffffu);
    w32(fd, VFE_LITE0_PA + 0x211c, 0u);
    w32(fd, VFE_LITE0_PA + 0x2084, (1u << 24) - 1u);
    w32(fd, VFE_LITE0_PA + 0x225c, 0xfu);
    w32(fd, VFE_LITE0_PA + 0x221c, 0xff01u);
    w32(fd, VFE_LITE0_PA + 0x2220, 0u);
    w32(fd, VFE_LITE0_PA + 0x2224, 0u);
    w32(fd, VFE_LITE0_PA + 0x2228, 0xff01u);
    w32(fd, VFE_LITE0_PA + 0x2208, (1u << 0) | (1u << 1));
    w32(fd, VFE_LITE0_PA + 0x2214, (uint32_t)CAM_DMA_IOVA);
    w32(fd, VFE_LITE0_PA + 0x2258, frame_bytes);
    w32(fd, VFE_LITE0_PA + 0x04ac, 1u << 1);

    /* CSID_LITE0 reset */
    w32(fd, CSID_LITE0_PA + 0x78, 1u); w32(fd, CSID_LITE0_PA + 0x80, 1u);
    w32(fd, CSID_LITE0_PA + 0x74, 1u); w32(fd, CSID_LITE0_PA + 0x80, 1u);
    w32(fd, CSID_LITE0_PA + 0x10, 0x1eu);
    ok = 0;
    for (int i = 0; i < 2000; i++) {
        uint32_t st = 0; r32(fd, CSID_LITE0_PA + 0x70, &st);
        if (st & 1u) { w32(fd, CSID_LITE0_PA + 0x78, st); w32(fd, CSID_LITE0_PA + 0x80, 1u); ok = 1; break; }
        usleep(50);
    }
    if (!ok) return -1;

    uint32_t rdi_cfg0 = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4)
                      | (0x2u << 12) | (0x2bu << 16);
    w32(fd, CSID_LITE0_PA + 0x200, rdi_cfg0);
    w32(fd, CSID_LITE0_PA + 0x204, 2u);
    w32(fd, CSID_LITE0_PA + 0x210, 1u);
    w32(fd, CSID_LITE0_PA + 0x20c, 0u);
    w32(fd, CSID_LITE0_PA + 0x218, 1u);
    w32(fd, CSID_LITE0_PA + 0x214, 0u);
    if (is_rear) {
        w32(fd, CSID_LITE0_PA + 0x228, 7u);
        w32(fd, CSID_LITE0_PA + 0x224, 0x0fcu);
        w32(fd, CSID_LITE0_PA + 0x230, 7u);
        w32(fd, CSID_LITE0_PA + 0x22c, 0x0fcu);
    } else {
        w32(fd, CSID_LITE0_PA + 0x228, 3u);
        w32(fd, CSID_LITE0_PA + 0x224, 0x3u);
        w32(fd, CSID_LITE0_PA + 0x230, 3u);
        w32(fd, CSID_LITE0_PA + 0x22c, 0x3u);
    }
    w32(fd, CSID_LITE0_PA + 0x208, 0u);
    w32(fd, CSID_LITE0_PA + 0x200, rdi_cfg0 | (1u << 31));

    uint32_t rx_cfg0 = is_rear
        ? (2u | (0x3210u << 4) | (0u << 20) | (1u << 24))
        : (3u | (0x3210u << 4) | (1u << 20));
    w32(fd, CSID_LITE0_PA + 0x100, rx_cfg0);
    w32(fd, CSID_LITE0_PA + 0x104, (1u << 0) | (1u << 6));
    w32(fd, CSID_LITE0_PA + 0x28, 0xffffffffu); w32(fd, CSID_LITE0_PA + 0x38, 0xffffffffu);
    w32(fd, CSID_LITE0_PA + 0x80, 1u);
    w32(fd, CSID_LITE0_PA + 0x24, 0xffffffffu); w32(fd, CSID_LITE0_PA + 0x34, 0xffffffffu);
    w32(fd, CSID_LITE0_PA + 0x208, 1u);
    return 0;
}

static uint8_t gamma_lut[256];
static void init_gamma_lut(void) {
    for (int i = 0; i < 256; i++) {
        double v = pow((double)i / 255.0, 1.0 / 2.2) * 255.0;
        if (v < 0) v = 0; if (v > 255) v = 255;
        gamma_lut[i] = (uint8_t)(v + 0.5);
    }
}

static inline uint8_t clamp8(int v) { return v < 0 ? 0 : (v > 255 ? 255 : (uint8_t)v); }

/* Crisp Chroma-Only Denoise:
 * - Keeps Y (luma / sharpness) 100% untouched!
 * - Zero TNR (zero ghosting!)
 * - Single gentle 3x3 box filter on Cb & Cr only to remove rainbow chroma speckles while keeping vivid colors.
 */
static void chroma_denoise_rgba(uint8_t *rgba, int w, int h, int reset_tnr) {
    (void)reset_tnr;
    size_t n = (size_t)w * (size_t)h;
    static int16_t *cb = NULL, *cr = NULL, *tmp = NULL;
    static size_t cap = 0;
    if (n > cap) {
        free(cb); free(cr); free(tmp);
        cb  = malloc(n * sizeof(int16_t));
        cr  = malloc(n * sizeof(int16_t));
        tmp = malloc(n * sizeof(int16_t));
        cap = (cb && cr && tmp) ? n : 0;
    }
    if (!cap) return;

    for (size_t i = 0; i < n; i++) {
        int r = rgba[i*4 + 0], g = rgba[i*4 + 1], b = rgba[i*4 + 2];
        cb[i] = (int16_t)((-43 * r - 85 * g + 128 * b) >> 8);
        cr[i] = (int16_t)((128 * r - 107 * g - 21 * b) >> 8);
    }

    int16_t *planes[2] = { cb, cr };
    for (int p = 0; p < 2; p++) {
        int16_t *src = planes[p];
        for (int pass = 0; pass < 2; pass++) {
            for (int y = 0; y < h; y++) {
                int16_t *s = src + (size_t)y * (size_t)w;
                int16_t *d = tmp + (size_t)y * (size_t)w;
                for (int x = 0; x < w; x++) {
                    int xm = x > 0 ? x - 1 : 0;
                    int xp = x + 1 < w ? x + 1 : w - 1;
                    d[x] = (int16_t)((s[xm] + s[x] * 2 + s[xp]) >> 2);
                }
            }
            for (int y = 0; y < h; y++) {
                int ym = y > 0 ? y - 1 : 0;
                int yp = y + 1 < h ? y + 1 : h - 1;
                int16_t *r0 = tmp + (size_t)ym * (size_t)w;
                int16_t *r1 = tmp + (size_t)y  * (size_t)w;
                int16_t *r2 = tmp + (size_t)yp * (size_t)w;
                int16_t *d  = src + (size_t)y  * (size_t)w;
                for (int x = 0; x < w; x++)
                    d[x] = (int16_t)((r0[x] + r1[x] * 2 + r2[x]) >> 2);
            }
        }
    }

    for (size_t i = 0; i < n; i++) {
        int r = rgba[i*4 + 0], g = rgba[i*4 + 1], b = rgba[i*4 + 2];
        int Y = (77 * r + 150 * g + 29 * b) >> 8;
        int u = cb[i], v = cr[i];
        rgba[i*4 + 0] = clamp8(Y + ((359 * v) >> 8));
        rgba[i*4 + 1] = clamp8(Y - ((88 * u + 183 * v) >> 8));
        rgba[i*4 + 2] = clamp8(Y + ((454 * u) >> 8));
    }
}

/* Front IMX471 (RGGB 1164x874 stride 1168) -> 436x582 RGBA32 portrait (mirrored selfie!) */
static float debayer_front(const uint8_t *raw, uint8_t *rgba, int reset_tnr) {
    /* First pass: quick AWB + luma estimate on subsampled grid */
    double sr = 1, sg = 1, sb = 1;
    int cnt = 0;
    for (int sy = 0; sy < 436; sy += 8) {
        const uint8_t *r0 = raw + (size_t)(sy * 2) * F_STRIDE;
        const uint8_t *r1 = r0 + F_STRIDE;
        for (int sx = 0; sx < 582; sx += 8) {
            int r = (int)r0[sx*2] - 16; if (r < 0) r = 0;
            int g = (((int)r0[sx*2+1] + (int)r1[sx*2]) >> 1) - 16; if (g < 0) g = 0;
            int b = (int)r1[sx*2+1] - 16; if (b < 0) b = 0;
            sr += r; sg += g; sb += b; cnt++;
        }
    }
    float mean_g = (float)(sg / cnt);
    float gain = mean_g > 4.0f ? (90.0f / mean_g) : 7.0f;
    if (gain > 7.0f) gain = 7.0f;
    if (gain < 1.0f) gain = 1.0f;
    float gr = gain * (float)(sg / sr);
    float gg = gain;
    float gb = gain * (float)(sg / sb);

    for (int sy = 0; sy < 436; sy++) {
        const uint8_t *r0 = raw + (size_t)(sy * 2) * F_STRIDE;
        const uint8_t *r1 = r0 + F_STRIDE;
        int dx = sy; /* mirrored for selfie! */
        for (int sx = 0; sx < 582; sx++) {
            int r = (int)r0[sx*2] - 16; if (r < 0) r = 0;
            int g = (((int)r0[sx*2+1] + (int)r1[sx*2]) >> 1) - 16; if (g < 0) g = 0;
            int b = (int)r1[sx*2+1] - 16; if (b < 0) b = 0;
            float rf = r * gr, gf = g * gg, bf = b * gb;
            /* Vivid sRGB CCM */
            int ro = (int)( 1.48f * rf - 0.32f * gf - 0.16f * bf);
            int go = (int)(-0.10f * rf + 1.26f * gf - 0.16f * bf);
            int bo = (int)(-0.10f * rf - 0.25f * gf + 1.35f * bf);
            uint8_t *o = rgba + ((size_t)sx * F_OUT_W + (size_t)dx) * 4u;
            o[0] = gamma_lut[clamp8(ro)];
            o[1] = gamma_lut[clamp8(go)];
            o[2] = gamma_lut[clamp8(bo)];
            o[3] = 255;
        }
    }
    chroma_denoise_rgba(rgba, F_OUT_W, F_OUT_H, reset_tnr);
    return mean_g;
}

/* Rear S5KHM2 (GBRG 1000x750 pure even rows from 1500x1008) -> 375x500 RGBA32 portrait */
static float debayer_rear(const uint8_t *raw, uint8_t *rgba, int reset_tnr) {
    double sr = 1, sg = 1, sb = 1;
    int cnt = 0;
    for (int sy = 0; sy < 375; sy += 6) {
        const uint8_t *r0 = raw + (size_t)(sy * 4) * R_STRIDE;
        const uint8_t *r1 = raw + (size_t)(sy * 4 + 2) * R_STRIDE;
        for (int sx = 0; sx < 500; sx += 6) {
            int g = (((int)r0[sx*2] + (int)r1[sx*2+1]) >> 1) - 16; if (g < 0) g = 0;
            int b = (int)r0[sx*2+1] - 16; if (b < 0) b = 0;
            int r = (int)r1[sx*2] - 16; if (r < 0) r = 0;
            sr += r; sg += g; sb += b; cnt++;
        }
    }
    float mean_g = (float)(sg / cnt);
    float gain = mean_g > 3.0f ? (90.0f / mean_g) : 7.5f;
    if (gain > 7.5f) gain = 7.5f;
    if (gain < 1.0f) gain = 1.0f;
    float gr = gain * (float)(sg / sr);
    float gg = gain;
    float gb = gain * (float)(sg / sb);

    for (int sy = 0; sy < 375; sy++) {
        const uint8_t *r0 = raw + (size_t)(sy * 4) * R_STRIDE;
        const uint8_t *r1 = raw + (size_t)(sy * 4 + 2) * R_STRIDE;
        int dx = 374 - sy; /* 90 deg CW upright portrait */
        for (int sx = 0; sx < 500; sx++) {
            int g = (((int)r0[sx*2] + (int)r1[sx*2+1]) >> 1) - 16; if (g < 0) g = 0;
            int b = (int)r0[sx*2+1] - 16; if (b < 0) b = 0;
            int r = (int)r1[sx*2] - 16; if (r < 0) r = 0;
            float rf = r * gr, gf = g * gg, bf = b * gb;
            int ro = (int)( 1.55f * rf - 0.37f * gf - 0.18f * bf);
            int go = (int)(-0.14f * rf + 1.32f * gf - 0.18f * bf);
            int bo = (int)(-0.10f * rf - 0.32f * gf + 1.42f * bf);
            uint8_t *o = rgba + ((size_t)sx * R_OUT_W + (size_t)dx) * 4u;
            o[0] = gamma_lut[clamp8(ro)];
            o[1] = gamma_lut[clamp8(go)];
            o[2] = gamma_lut[clamp8(bo)];
            o[3] = 255;
        }
    }
    chroma_denoise_rgba(rgba, R_OUT_W, R_OUT_H, reset_tnr);
    return mean_g;
}

static int cam_start(int pfd, int is_rear, uint64_t *dma_pa_out) {
    if (!g_dma_pa) {
        struct pmem_alloc alloc = { .size = CAM_DMA_SIZE, .align = 0x1000, .pa = 0 };
        if (ioctl(pfd, PMEM_ALLOC, &alloc) != 0) {
            fprintf(stderr, "sweet-camd: PMEM_ALLOC failed: %s\n", strerror(errno));
            return -1;
        }
        g_dma_pa = alloc.pa;
        struct pmem_smmu s; memset(&s, 0, sizeof(s));
        s.op = 2; s.nsid = 8;
        s.sid[0]=0x940; s.sid[1]=0x8c0; s.sid[2]=0xd40; s.sid[3]=0xcc0;
        s.sid[4]=0x960; s.sid[5]=0x8e0; s.sid[6]=0x820; s.sid[7]=0xc20;
        s.iova = CAM_DMA_IOVA; s.pa = g_dma_pa; s.len = CAM_DMA_SIZE;
        if (ioctl(pfd, PMEM_SMMU, &s) != 0) {
            fprintf(stderr, "sweet-camd: PMEM_SMMU failed: %s\n", strerror(errno));
            ioctl(pfd, PMEM_FREE, &g_dma_pa); g_dma_pa = 0; return -1;
        }
    }
    *dma_pa_out = g_dma_pa;

    vote_rpmh(pfd);
    enable_cbcr(pfd, GCC_PA + 0xb008);
    enable_cbcr(pfd, GCC_PA + 0xb02c);
    enable_gdsc(pfd, CAMCC_PA + 0xc1c4);
    enable_gdsc(pfd, GCC_PA + 0x7d040);
    enable_gdsc(pfd, GCC_PA + 0x7d044);
    enable_cbcr(pfd, GCC_PA + 0xb020);
    enable_cbcr(pfd, GCC_PA + 0xb06c);
    enable_cam_cc_pll0(pfd);

    set_rcg(pfd, CAMCC_PA + 0x7058, 0, 1); enable_cbcr(pfd, CAMCC_PA + 0xc124);
    set_rcg(pfd, CAMCC_PA + 0xc12c, 2, 7); enable_cbcr(pfd, CAMCC_PA + 0xc148);
    set_rcg(pfd, CAMCC_PA + 0xc0c4, 0, 1); enable_cbcr(pfd, CAMCC_PA + 0xc0dc);

    set_rcg(pfd, CAMCC_PA + 0xa064, 2, 3);
    enable_cbcr(pfd, CAMCC_PA + 0x6020);
    enable_cbcr(pfd, CAMCC_PA + 0x6044);
    enable_cbcr(pfd, CAMCC_PA + 0xc040);
    set_rcg(pfd, CAMCC_PA + 0xc020, 2, 3); enable_cbcr(pfd, CAMCC_PA + 0xc038);
    set_rcg(pfd, CAMCC_PA + 0xc004, 3, 1); enable_cbcr(pfd, CAMCC_PA + 0xc01c);

    if (is_rear) {
        w32(pfd, CAMCC_PA + 0x5040, 0u);
        set_rcg(pfd, CAMCC_PA + 0x5044, 0, 1); enable_cbcr(pfd, CAMCC_PA + 0x505c);
        set_rcg(pfd, CAMCC_PA + 0x6004, 2, 3); enable_cbcr(pfd, CAMCC_PA + 0x601c);
        tlmm_cfg(pfd, 15, 1, 0, 2, 0);
        tlmm_cfg(pfd, 17, 1, 3, 2, 0);
        tlmm_cfg(pfd, 18, 1, 3, 2, 0);
        tlmm_cfg(pfd, 26, 0, 0, 0, 1); tlmm_out(pfd, 26, 0);
    } else {
        set_rcg(pfd, CAMCC_PA + 0x5004, 0, 1); enable_cbcr(pfd, CAMCC_PA + 0x501c);
        set_rcg(pfd, CAMCC_PA + 0x6028, 2, 3); enable_cbcr(pfd, CAMCC_PA + 0x6040);
        tlmm_cfg(pfd, 13, 1, 0, 0, 0);
        tlmm_cfg(pfd, 19, 1, 3, 0, 0);
        tlmm_cfg(pfd, 20, 1, 3, 0, 0);
        tlmm_cfg(pfd, 23, 0, 0, 0, 1); tlmm_out(pfd, 23, 0);
    }

    tlmm_cfg(pfd, 30, 0, 0, 0, 1); tlmm_out(pfd, 30, 1);
    usleep(5000);
    uint8_t wl_rev = 0;
    if (wl2866d_read(pfd, 0x00, &wl_rev) == 0) {
        wl2866d_write(pfd, 0x03, 0x53); wl2866d_write(pfd, 0x04, 0x53);
        wl2866d_write(pfd, 0x05, 0x80); wl2866d_write(pfd, 0x06, 0x80);
        wl2866d_write(pfd, 0x0e, 0x0f);
    }
    pmic_gpio_set(pfd, APID_VIO_GPIO4, 1); usleep(2000);
    if (is_rear) { pmic_gpio_set(pfd, APID_W_VDDA_GPIO3, 1); usleep(2000); }
    pmic_gpio_set(pfd, APID_VANA_GPIO11, 1); usleep(3000);
    tlmm_out(pfd, is_rear ? 26 : 23, 1);
    usleep(6000);

    if (cci_reset(pfd) != 0) return -1;
    if (is_rear) {
        w32(pfd, CCI0_PA + 0x100, (0xc9u << 16) | 0xaeu);
        w32(pfd, CCI0_PA + 0x104, (0xccu << 16) | 0xe7u);
        w32(pfd, CCI0_PA + 0x108, (0x16u << 16) | 0xa2u);
        w32(pfd, CCI0_PA + 0x10c, 0xe3u);
        w32(pfd, CCI0_PA + 0x110, (0x06u << 4) | 0x03u);
        uint16_t id = 0;
        if (cci_read16(pfd, 0, 0x10, 0x0000, &id) != 0 || id != 0x1ad2) return -1;
        for (size_t i = 0; i < sizeof(s5khm2_init1)/sizeof(s5khm2_init1[0]); i++) {
            cci_write_reg(pfd, 0, 0x10, s5khm2_init1[i].addr, s5khm2_init1[i].val, s5khm2_init1[i].dsz);
            if (s5khm2_init1[i].delay_ms) usleep((useconds_t)s5khm2_init1[i].delay_ms * 1000u);
        }
        for (size_t i = 0; i < sizeof(s5khm2_mode1)/sizeof(s5khm2_mode1[0]); i++) {
            cci_write_reg(pfd, 0, 0x10, s5khm2_mode1[i].addr, s5khm2_mode1[i].val, s5khm2_mode1[i].dsz);
        }
        cci_write_reg(pfd, 0, 0x10, 0x6028, 0x4000, 2);
        cci_write_reg(pfd, 0, 0x10, 0x0d00, 0x0000, 2);
        cci_write_reg(pfd, 0, 0x10, 0x0340, 0x3800, 2);
        cci_write_reg(pfd, 0, 0x10, 0x0202, 0x3600, 2);
        cci_write_reg(pfd, 0, 0x10, 0x0226, 0x3600, 2);
        cci_write_reg(pfd, 0, 0x10, 0x0204, 0x0180, 2);
        cci_write_reg(pfd, 0, 0x10, 0x020e, 0x0400, 2); /* 4x on-sensor 10-bit digital gain before PLAIN8! */
        /* masterSettings */
        cci_write_reg(pfd, 0, 0x10, 0x6028, 0x4000, 2);
        cci_write_reg(pfd, 0, 0x10, 0x0a70, 0x0001, 2);
        cci_write_reg(pfd, 0, 0x10, 0x0a72, 0x0100, 2);
        cci_write_reg(pfd, 0, 0x10, 0x6028, 0x2000, 2);
        cci_write_reg(pfd, 0, 0x10, 0x602a, 0x163a, 2);
        cci_write_reg(pfd, 0, 0x10, 0x6f12, 0x0003, 2);
        cci_write_reg(pfd, 0, 0x10, 0x6028, 0x4000, 2);
        if (csid_vfe_init(pfd, 1, R_BYTES) != 0) return -1;
        csiphy0_cphy_init(pfd, 0x12);
        for (size_t i = 0; i < sizeof(s5khm2_stream_on)/sizeof(s5khm2_stream_on[0]); i++) {
            cci_write_reg(pfd, 0, 0x10, s5khm2_stream_on[i].addr, s5khm2_stream_on[i].val, s5khm2_stream_on[i].dsz);
            if (s5khm2_stream_on[i].delay_ms) usleep((useconds_t)s5khm2_stream_on[i].delay_ms * 1000u);
        }
        usleep(15000);
    } else {
        w32(pfd, CCI0_PA + 0x200, (78u << 16) | 114u);
        w32(pfd, CCI0_PA + 0x204, (28u << 16) | 28u);
        w32(pfd, CCI0_PA + 0x208, (10u << 16) | 77u);
        w32(pfd, CCI0_PA + 0x20c, 118u);
        w32(pfd, CCI0_PA + 0x210, (6u << 4) | 1u);
        uint16_t id = 0;
        if (cci_read16(pfd, 1, 0x10, 0x0016, &id) != 0 || id != 0x0471) return -1;
        cci_write_reg(pfd, 1, 0x10, 0x0100, 0x00, 1);
        int wr_err = 0;
        for (size_t i = 0; i < sizeof(imx471_global_8)/sizeof(imx471_global_8[0]); i++)
            if (cci_write_reg(pfd, 1, 0x10, imx471_global_8[i].reg, imx471_global_8[i].val, 1) != 0) wr_err++;
        for (size_t i = 0; i < sizeof(imx471_mode_16)/sizeof(imx471_mode_16[0]); i++)
            if (cci_write_reg(pfd, 1, 0x10, imx471_mode_16[i].reg, imx471_mode_16[i].val, 2) != 0) wr_err++;
        for (size_t i = 0; i < sizeof(imx471_mode_8)/sizeof(imx471_mode_8[0]); i++)
            if (cci_write_reg(pfd, 1, 0x10, imx471_mode_8[i].reg, imx471_mode_8[i].val, 1) != 0) wr_err++;
        csiphy1_dphy_init(pfd, 0x0a);
        usleep(2000);
        if (cci_write_reg(pfd, 1, 0x10, 0x0100, 0x01, 1) != 0) wr_err++;
        usleep(30000);
        if (csid_vfe_init(pfd, 0, F_BYTES) != 0) return -1;
        uint16_t rx_out = 0, st100 = 0;
        cci_read16(pfd, 1, 0x10, 0x034c, &rx_out);
        cci_read16(pfd, 1, 0x10, 0x0100, &st100);
        fprintf(stderr, "sweet-camd: IMX471 wr_err=%d out_x=%u st100=0x%04x\n", wr_err, rx_out, st100);
        notify_post("com.sweet.frontcam.on");
    }
    return 0;
}

static void cam_stop(int pfd, int is_rear, uint64_t dma_pa) {
    cci_write_reg(pfd, is_rear ? 0 : 1, 0x10, 0x0100, 0x00, 1);
    w32(pfd, VFE_LITE0_PA + 0x2208, 0u);
    tlmm_out(pfd, is_rear ? 26 : 23, 0);
    wl2866d_write(pfd, 0x0e, 0x00);
    tlmm_out(pfd, 30, 0);
    if (is_rear) pmic_gpio_set(pfd, APID_W_VDDA_GPIO3, 0);
    pmic_gpio_set(pfd, APID_VANA_GPIO11, 0);
    pmic_gpio_set(pfd, APID_VIO_GPIO4, 0);
    disable_cbcr(pfd, CAMCC_PA + 0x501c);
    disable_cbcr(pfd, CAMCC_PA + 0x505c);
    disable_cbcr(pfd, CAMCC_PA + 0x6020);
    disable_cbcr(pfd, CAMCC_PA + 0x6044);
    disable_cbcr(pfd, CAMCC_PA + 0x601c);
    disable_cbcr(pfd, CAMCC_PA + 0x6040);
    disable_cbcr(pfd, CAMCC_PA + 0xc0dc);
    disable_cbcr(pfd, CAMCC_PA + 0xc124);
    if (!is_rear) notify_post("com.sweet.frontcam.off");
    (void)dma_pa; /* Keep g_dma_pa mapped for instant reuse */
}

static void serve_client(int cfd) {
    int pfd = open("/dev/pmem", O_RDWR);
    if (pfd < 0) return;

    int active = -1; /* -1=none, 0=front, 1=rear */
    uint64_t dma_pa = 0;
    uint8_t *raw = malloc(R_BYTES > F_BYTES ? R_BYTES : F_BYTES);
    uint8_t *rgba = malloc(F_OUT_W * F_OUT_H * 4u);
    uint16_t ae_gain = 0x0180; /* rear 12x, front 896 */
    int frame_idx = 0;

    while (!g_quit) {
        struct pollfd p = { .fd = cfd, .events = POLLIN };
        int timeout_ms = (active < 0) ? 500 : 0;
        int pr = poll(&p, 1, timeout_ms);
        if (pr > 0) {
            char cmd = 0;
            ssize_t n = read(cfd, &cmd, 1);
            if (n <= 0 || cmd == 'Q') break;
            int want = (cmd == 'R') ? 1 : (cmd == 'F' ? 0 : active);
            if (want != active && want >= 0) {
                if (active >= 0) { cam_stop(pfd, active, dma_pa); dma_pa = 0; active = -1; }
                fprintf(stderr, "sweet-camd: starting cam %s\n", want ? "REAR" : "FRONT");
                int rc = cam_start(pfd, want, &dma_pa);
                fprintf(stderr, "sweet-camd: cam_start(%d) -> %d (pa=0x%llx)\n", want, rc, dma_pa);
                if (rc == 0) {
                    active = want;
                    ae_gain = want ? 0x0180 : 896;
                    frame_idx = 0;
                }
            }
        }
        if (active < 0) continue;

        /* Wait for VFE_LITE0 frame done (up to 150ms) */
        uint32_t fbytes = active ? R_BYTES : F_BYTES;
        int got = 0;
        for (int i = 0; i < 150; i++) {
            uint32_t bus0 = 0;
            r32(pfd, VFE_LITE0_PA + 0x2060, &bus0);
            if (bus0 & 1u) {
                ssize_t off = 0;
                while (off < (ssize_t)fbytes) {
                    ssize_t rd = pread(pfd, raw + off, fbytes - (size_t)off, (off_t)(dma_pa + (uint64_t)off));
                    if (rd <= 0) break;
                    off += rd;
                }
                w32(pfd, VFE_LITE0_PA + 0x2054, bus0);
                w32(pfd, VFE_LITE0_PA + 0x2068, 1u);
                w32(pfd, VFE_LITE0_PA + 0x2214, (uint32_t)CAM_DMA_IOVA);
                w32(pfd, VFE_LITE0_PA + 0x2258, fbytes);
                w32(pfd, VFE_LITE0_PA + 0x04ac, 1u << 1);
                got = 1;
                break;
            }
            usleep(1000);
        }
        if (!got) {
            uint32_t rx=0, rdi=0;
            r32(pfd, CSID_LITE0_PA + 0x20, &rx); r32(pfd, CSID_LITE0_PA + 0x30, &rdi);
            fprintf(stderr, "sweet-camd: frame timeout (active=%d rx=0x%08x rdi=0x%08x)\n", active, rx, rdi);
            w32(pfd, VFE_LITE0_PA + 0x2054, 0xffffffffu);
            w32(pfd, VFE_LITE0_PA + 0x2068, 1u);
            w32(pfd, VFE_LITE0_PA + 0x2214, (uint32_t)CAM_DMA_IOVA);
            w32(pfd, VFE_LITE0_PA + 0x2258, fbytes);
            w32(pfd, VFE_LITE0_PA + 0x04ac, 1u << 1);
            continue;
        }

        float mean_g = active ? debayer_rear(raw, rgba, frame_idx == 0) : debayer_front(raw, rgba, frame_idx == 0);
        struct frame_hdr hdr = {
            .magic = FRAME_MAGIC,
            .w = active ? R_OUT_W : F_OUT_W,
            .h = active ? R_OUT_H : F_OUT_H,
            .bytes = (active ? (R_OUT_W * R_OUT_H) : (F_OUT_W * F_OUT_H)) * 4u,
        };
        if (write_all(cfd, &hdr, sizeof(hdr)) != 0 || write_all(cfd, rgba, hdr.bytes) != 0) break;

        if (frame_idx == 1 || frame_idx == 15)
            fprintf(stderr, "sweet-camd: active=%d frame=%d mean_g=%.1f ae_gain=%u\n", active, frame_idx, mean_g, ae_gain);
        /* Simple smooth Auto-Exposure every 10 frames (only write I2C when gain changes) */
        if ((++frame_idx % 10) == 0) {
            uint16_t prev = ae_gain;
            if (active == 1) { /* Rear S5KHM2 gain 0x0020..0x0280 */
                if (mean_g < 28.0f && ae_gain < 0x0280) ae_gain = (uint16_t)(ae_gain + 0x20);
                else if (mean_g > 85.0f && ae_gain > 0x0020) ae_gain = (uint16_t)(ae_gain - 0x20);
                if (ae_gain != prev) cci_write_reg(pfd, 0, 0x10, 0x0204, ae_gain, 2);
            } else { /* Front IMX471 gain 128..896 */
                if (mean_g < 35.0f && ae_gain < 896) ae_gain = (uint16_t)(ae_gain + 24);
                else if (mean_g > 95.0f && ae_gain > 128) ae_gain = (uint16_t)(ae_gain - 24);
                if (ae_gain != prev) cci_write_reg(pfd, 1, 0x10, 0x0204, ae_gain, 2);
            }
        }
        usleep(30000); /* cap ~20 FPS to stay cool & responsive */
    }

    if (active >= 0) cam_stop(pfd, active, dma_pa);
    free(raw);
    free(rgba);
    close(pfd);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    init_gamma_lut();

    unlink(SOCK_PATH);
    int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (sfd < 0) { perror("socket"); return 1; }
    struct sockaddr_un sun; memset(&sun, 0, sizeof(sun));
    sun.sun_family = AF_UNIX;
    strncpy(sun.sun_path, SOCK_PATH, sizeof(sun.sun_path) - 1);
    if (bind(sfd, (struct sockaddr *)&sun, sizeof(sun)) != 0) { perror("bind"); return 1; }
    chmod(SOCK_PATH, 0666);
    if (listen(sfd, 2) != 0) { perror("listen"); return 1; }

    while (!g_quit) {
        int cfd = accept(sfd, NULL, NULL);
        if (cfd < 0) { if (errno == EINTR) continue; break; }
        serve_client(cfd);
        close(cfd);
    }
    if (g_dma_pa) {
        int pfd = open("/dev/pmem", O_RDWR);
        if (pfd >= 0) { ioctl(pfd, PMEM_FREE, &g_dma_pa); close(pfd); }
        g_dma_pa = 0;
    }
    unlink(SOCK_PATH);
    close(sfd);
    return 0;
}
