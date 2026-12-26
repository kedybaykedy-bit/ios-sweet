/*
 * sweet_rear_cap.c — SM7150 (Redmi Note 10 Pro) Rear Main Camera (Samsung S5KHM2 108MP) Capture on iOS 26.6.2
 *
 * Pipeline:
 *   S5KHM2 (CCI0 M0 0x10, MCLK2 19.2MHz, 1920x1080 6x6 bin RAW10 3-trio C-PHY)
 *   -> CSIPHY0 (0x0ace0000, 3-phase C-PHY v1.2)
 *   -> CSID_LITE0 (0x0acc8000, PHY_SEL=0, C-PHY, RPP PLAIN8 960x540)
 *   -> VFE_LITE0 RDI0 WM0 (0x0acc4000) -> SMMU IOVA 0x40000000 -> PMEM_ALLOC DRAM
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "s5khm2_regs.h"

#define GCC_PA          0x00100000ull
#define QUP_SE9_PA      0x00a8c000ull
#define TLMM_SOUTH_PA   0x03d00000ull
#define CCI0_PA         0x0ac4a000ull
#define VFE_LITE0_PA    0x0acc4000ull
#define CSID_LITE0_PA   0x0acc8000ull
#define CSIPHY0_PA      0x0ace0000ull
#define CAMCC_PA        0x0ad00000ull

#define SP_CHNL_PA      0x0c600000ull
#define SP_OBS_PA       0x0e600000ull

#define APID_W_VDDA_GPIO3 241u
#define APID_VIO_GPIO4    242u
#define APID_VANA_GPIO11  248u

#define FRAME_W         1000u /* 4000 * 2/8 via CSID RPP -> 100% full 4:3 wide FOV! */
#define FRAME_H         1500u /* 6000 (3000 img + 3000 PDAF) * 2/8 = 1500 rows -> 750 pure img rows! */
#define FRAME_STRIDE    1008u /* 16-byte aligned */
#define FRAME_BYTES     (FRAME_STRIDE * FRAME_H) /* 1,512,000 bytes (< 2 MiB!) */
#define CAM_DMA_IOVA    0x40000000ull
#define CAM_DMA_SIZE    0x200000ull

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

static int r32(int fd, uint64_t pa, uint32_t *out) { return pread(fd, out, 4, (off_t)pa) == 4 ? 0 : -1; }
static int w32(int fd, uint64_t pa, uint32_t v)    { return pwrite(fd, &v, 4, (off_t)pa) == 4 ? 0 : -1; }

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
        if (st & 1u) {
            if (st & 0x0eu) return -1;
            uint32_t rd = 0; r32(fd, base + 0x18, &rd); *out = (uint8_t)(rd & 0xffu); return 0;
        }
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
    if (cmd_db_lookup(fd, "ldoc3", &a) == 0) {
        uint32_t o[3] = {0, 8, 4}, v[3] = {1200, 7, 1};
        rpmh_direct_send(fd, a, o, v, 3);
    }
    if (cmd_db_lookup(fd, "smpc8", &a) == 0) {
        uint32_t o[2] = {0, 4}, v[2] = {1352, 1};
        rpmh_direct_send(fd, a, o, v, 2);
    }
    if (cmd_db_lookup(fd, "bobc1", &a) == 0) {
        uint32_t o[2] = {0, 4}, v[2] = {3304, 1};
        rpmh_direct_send(fd, a, o, v, 2);
    }
    if (cmd_db_lookup(fd, "ldoa6", &a) == 0) {
        uint32_t o[3] = {0, 8, 4}, v[3] = {1104, 7, 1};
        rpmh_direct_send(fd, a, o, v, 3);
    }
}

static int enable_cbcr(int fd, uint64_t pa, const char *name) {
    uint32_t v = 0; if (r32(fd, pa, &v) != 0) return -1;
    w32(fd, pa, v | 1u);
    for (int i = 0; i < 2000; i++) {
        r32(fd, pa, &v); if ((v & 0x80000000u) == 0) return 0; usleep(10);
    }
    fprintf(stderr, "  [WARN] cbcr %s stuck (0x%08x)\n", name, v);
    return -1;
}
static void disable_cbcr(int fd, uint64_t pa) { uint32_t v = 0; if (r32(fd, pa, &v) == 0) w32(fd, pa, v & ~1u); }
static int set_rcg(int fd, uint64_t cmd_pa, uint32_t src_sel, uint32_t hid_div, const char *name) {
    w32(fd, cmd_pa + 4, ((src_sel & 7u) << 8) | (hid_div & 0x1fu));
    uint32_t cmd = 0; r32(fd, cmd_pa, &cmd); w32(fd, cmd_pa, cmd | 1u);
    for (int i = 0; i < 2000; i++) { r32(fd, cmd_pa, &cmd); if ((cmd & 1u) == 0) return 0; usleep(10); }
    fprintf(stderr, "  [WARN] rcg %s timeout\n", name);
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

/* ---- CCI0 Master 0 (S5KHM2 @ 0x10) ---- */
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

static int cci_m0_read16(int fd, uint8_t sid7, uint16_t reg, uint16_t *out) {
    const uint64_t qbase = CCI0_PA + 0x300;
    w32(fd, CCI0_PA + 0xc08, 0xffffffffu); w32(fd, CCI0_PA + 0xc14, 0xffffffffu); w32(fd, CCI0_PA + 0xc00, 1u);
    w32(fd, qbase + 0x10, 1u | ((uint32_t)sid7 << 4) | (1u << 16));
    w32(fd, qbase + 0x10, 6u);
    w32(fd, qbase + 0x10, 11u | (2u << 4) | (((uint32_t)(reg >> 8) & 0xffu) << 8) | (((uint32_t)(reg & 0xffu)) << 16));
    w32(fd, qbase + 0x10, 10u | (3u << 4));
    w32(fd, qbase + 0x10, 7u);
    uint32_t wcnt = 0; r32(fd, qbase + 0x04, &wcnt); w32(fd, qbase + 0x00, wcnt);
    w32(fd, CCI0_PA + 0x008, 1u << 0);
    for (int i = 0; i < 2000; i++) {
        uint32_t st = 0; r32(fd, CCI0_PA + 0xc0c, &st);
        if (st & 0x00000001u) {
            uint32_t data = 0; r32(fd, CCI0_PA + 0x118, &data);
            *out = (uint16_t)((((data >> 8) & 0xffu) << 8) | ((data >> 16) & 0xffu));
            w32(fd, CCI0_PA + 0xc08, st); w32(fd, CCI0_PA + 0xc00, 1u);
            return 0;
        }
        if (st & 0x1e000ee0u) { w32(fd, CCI0_PA + 0xc08, st); w32(fd, CCI0_PA + 0xc00, 1u); return -1; }
        usleep(20);
    }
    return -2;
}

static int cci_m0_write_reg(int fd, uint8_t sid7, uint16_t reg, uint16_t val, uint8_t dsz) {
    const uint64_t qbase = CCI0_PA + 0x300;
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
    w32(fd, qbase + 0x10, 8u | (1u << 8)); /* REPORT_CMD */
    uint32_t wcnt = 0; r32(fd, qbase + 0x04, &wcnt); w32(fd, qbase + 0x00, wcnt);
    w32(fd, CCI0_PA + 0x008, 1u << 0);
    for (int i = 0; i < 40000; i++) {
        uint32_t st = 0; r32(fd, CCI0_PA + 0xc0c, &st);
        if (st & 0x00000010u) { /* M0_Q0_REPORT (bit 4) */
            w32(fd, CCI0_PA + 0xc08, st); w32(fd, CCI0_PA + 0xc00, 1u);
            return 0;
        }
        if (st & 0x1e000ee0u) {
            fprintf(stderr, "  [CCI_M0_WR_ERR] reg=0x%04x val=0x%04x st=0x%08x\n", reg, val, st);
            w32(fd, CCI0_PA + 0xc08, st); w32(fd, CCI0_PA + 0xc00, 1u);
            return -1;
        }
        if (i > 1000) usleep(10);
    }
    fprintf(stderr, "  [CCI_M0_WR_TO] reg=0x%04x\n", reg);
    return -2;
}

static int write_table(int fd, const struct s5k_reg *tbl, size_t n, const char *name) {
    for (size_t i = 0; i < n; i++) {
        if (cci_m0_write_reg(fd, 0x10, tbl[i].addr, tbl[i].val, tbl[i].dsz) != 0) {
            fprintf(stderr, "  [ERR] %s failed at idx %zu (reg=0x%04x)\n", name, i, tbl[i].addr);
            return -1;
        }
        if (tbl[i].delay_ms) usleep((useconds_t)tbl[i].delay_ms * 1000u);
    }
    printf("  Wrote %s (%zu regs OK)\n", name, n);
    return 0;
}

/* ---- CSIPHY0 (0x0ace0000, exact Xiaomi sweet 3-phase C-PHY v1.2) ---- */
static void csiphy0_cphy_init(int fd, uint32_t settle) {
    w32(fd, CSIPHY0_PA + 0x800, 0x01);
    usleep(6000);
    w32(fd, CSIPHY0_PA + 0x800, 0x00);

    /* Common CTRL5: 3-trio C-PHY lane enable = 0x2a (or 0x3f -> bits 1,3,5 = 0x2a; let's use 0x2a) */
    w32(fd, CSIPHY0_PA + 0x814, 0x2a);
    w32(fd, CSIPHY0_PA + 0x818, 0x01);
    w32(fd, CSIPHY0_PA + 0x81c, 0x52);
    w32(fd, CSIPHY0_PA + 0x800, 0x03);
    usleep(1000);
    w32(fd, CSIPHY0_PA + 0x800, 0x0e); /* 3-phase C-PHY mode */

    /* Exact CONFIG_MACH_XIAOMI_SWEET csiphy_3ph_v1_2_reg for trios 0, 1, 2 */
    static const uint16_t lbase[3] = { 0x0100, 0x0300, 0x0500 };
    static const uint16_t abase[3] = { 0x0900, 0x0a00, 0x0b00 };
    static const uint8_t  b0val[3] = { 0x01, 0x03, 0x05 };
    for (int t = 0; t < 3; t++) {
        uint64_t l = CSIPHY0_PA + lbase[t];
        uint64_t a = CSIPHY0_PA + abase[t];
        w32(fd, l + 0x5c, 0x40);
        w32(fd, a + 0x90, 0x00);
        w32(fd, a + 0x94, 0x00);
        w32(fd, a + 0x98, 0x00);
        w32(fd, a + 0x90, 0x08);
        w32(fd, a + 0x94, 0x08);
        w32(fd, a + 0x98, 0x1a);
        w32(fd, a + 0x8c, 0xaf);
        w32(fd, l + 0x68, 0xa0);
        w32(fd, l + 0x6c, 0x25);
        w32(fd, l + 0x04, 0x06);
        w32(fd, l + 0x0c, settle & 0xffu);
        w32(fd, l + 0x08, (settle >> 8) & 0xffu);
        w32(fd, l + 0x14, 0x20);
        w32(fd, l + 0x50, 0x00);
        w32(fd, l + 0x88, 0x00);
        w32(fd, l + 0x8c, 0x7f);
        w32(fd, l + 0x90, 0x7f);
        w32(fd, l + 0x18, 0x3e);
        w32(fd, l + 0x1c, 0x41);
        w32(fd, l + 0x20, 0x41);
        w32(fd, l + 0x24, 0x7f);
        w32(fd, l + 0x28, 0x00);
        w32(fd, l + 0x2c, 0x00);
        w32(fd, l + 0x44, 0x30);
        w32(fd, l + 0x60, 0x02);
        w32(fd, l + 0xcc, 0x41);
        w32(fd, l + 0x64, 0x33);
        w32(fd, l + 0xdc, 0x50);
        w32(fd, a + 0xb0, b0val[t]);
        w32(fd, CSIPHY0_PA + 0x800, 0x0e);
    }
    for (int i = 11; i < 22; i++) w32(fd, CSIPHY0_PA + 0x800 + 4u * (uint32_t)i, 0u);
    printf("  CSIPHY0 configured (3-trio C-PHY v1.2 sweet, settle=0x%x)\n", settle);
}

static int csid_lite_cphy_init(int fd) {
    w32(fd, CSID_LITE0_PA + 0x78, 1u);
    w32(fd, CSID_LITE0_PA + 0x80, 1u);
    w32(fd, CSID_LITE0_PA + 0x74, 1u);
    w32(fd, CSID_LITE0_PA + 0x80, 1u);
    w32(fd, CSID_LITE0_PA + 0x10, 0x1eu);
    int ok = 0;
    for (int i = 0; i < 2000; i++) {
        uint32_t st = 0; r32(fd, CSID_LITE0_PA + 0x70, &st);
        if (st & 1u) { w32(fd, CSID_LITE0_PA + 0x78, st); w32(fd, CSID_LITE0_PA + 0x80, 1u); ok = 1; break; }
        usleep(50);
    }
    if (!ok) return -1;

    /* RDI0: DECODE_FORMAT=0x2 (RAW10) -> PLAIN8 + RPP 4-of-10 (4000x3000 -> 1600x1200, 100% 4:3 FOV) */
    uint32_t rdi_cfg0 = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4)
                      | (0x2u << 12) | (0x2bu << 16);
    w32(fd, CSID_LITE0_PA + 0x200, rdi_cfg0);
    w32(fd, CSID_LITE0_PA + 0x204, 2u);
    w32(fd, CSID_LITE0_PA + 0x210, 1u);
    w32(fd, CSID_LITE0_PA + 0x20c, 0u);
    w32(fd, CSID_LITE0_PA + 0x218, 1u);
    w32(fd, CSID_LITE0_PA + 0x214, 0u);
    w32(fd, CSID_LITE0_PA + 0x228, 7u);     /* PIX_DROP_PERIOD (8-1) */
    w32(fd, CSID_LITE0_PA + 0x224, 0x0fcu); /* PIX_DROP_PATTERN: 0=KEEP -> keep 0,1 (2 of 8 = 1000px!) */
    w32(fd, CSID_LITE0_PA + 0x230, 7u);     /* LINE_DROP_PERIOD (8-1) */
    w32(fd, CSID_LITE0_PA + 0x22c, 0x0fcu); /* LINE_DROP_PATTERN: 0=KEEP -> keep 0,1 (2 of 8 = 750px!) */
    w32(fd, CSID_LITE0_PA + 0x208, 0u);
    w32(fd, CSID_LITE0_PA + 0x200, rdi_cfg0 | (1u << 31));

    /* CSI2 RX: 3 trios (NUM_LANES=2), lane_assign=0x3210, phy_num_sel=0 (CSIPHY0), PHY_TYPE_SEL=1 (C-PHY!) */
    uint32_t rx_cfg0 = 2u | (0x3210u << 4) | (0u << 20) | (1u << 24);
    w32(fd, CSID_LITE0_PA + 0x100, rx_cfg0);
    w32(fd, CSID_LITE0_PA + 0x104, (1u << 0) | (1u << 6));
    w32(fd, CSID_LITE0_PA + 0x28, 0xffffffffu);
    w32(fd, CSID_LITE0_PA + 0x38, 0xffffffffu);
    w32(fd, CSID_LITE0_PA + 0x80, 1u);
    w32(fd, CSID_LITE0_PA + 0x24, 0xffffffffu);
    w32(fd, CSID_LITE0_PA + 0x34, 0xffffffffu);
    w32(fd, CSID_LITE0_PA + 0x208, 1u);
    printf("  CSID_LITE0 ready (CSIPHY0 3-trio C-PHY RAW10 -> 960x540 PLAIN8)\n");
    return 0;
}

static int vfe_lite_init(int fd, uint32_t dma_iova, uint32_t frame_bytes) {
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
    w32(fd, VFE_LITE0_PA + 0x2214, dma_iova);
    w32(fd, VFE_LITE0_PA + 0x2258, frame_bytes);
    w32(fd, VFE_LITE0_PA + 0x04ac, 1u << 1);
    return 0;
}

static int setup_smmu(int fd, uint64_t pa) {
    struct pmem_smmu s; memset(&s, 0, sizeof(s));
    s.op = 2; s.nsid = 8;
    s.sid[0] = 0x940; s.sid[1] = 0x8c0; s.sid[2] = 0xd40; s.sid[3] = 0xcc0;
    s.sid[4] = 0x960; s.sid[5] = 0x8e0; s.sid[6] = 0x820; s.sid[7] = 0xc20;
    s.iova = CAM_DMA_IOVA; s.pa = pa; s.len = CAM_DMA_SIZE;
    if (ioctl(fd, PMEM_SMMU, &s) != 0) { perror("PMEM_SMMU"); return -1; }
    printf("  SMMU mapped 8 SIDs IOVA 0x%08llx -> PA 0x%llx (CB%d)\n", s.iova, s.pa, s.cb);
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const char *out_path = argc > 1 ? argv[1] : "/var/tmp/rear_hm2.raw";
    int fd = open("/dev/pmem", O_RDWR);
    if (fd < 0) { perror("/dev/pmem"); return 1; }

    int got = 0;
    struct pmem_alloc alloc = { .size = CAM_DMA_SIZE, .align = 0x1000, .pa = 0 };
    if (ioctl(fd, PMEM_ALLOC, &alloc) != 0) { perror("PMEM_ALLOC"); close(fd); return 1; }
    uint64_t dma_pa = alloc.pa;
    w32(fd, dma_pa, 0xdeadbeefu);
    if (setup_smmu(fd, dma_pa) != 0) { ioctl(fd, PMEM_FREE, &dma_pa); close(fd); return 1; }

    printf("=== 1. Vote RPMh + Enable CamSS Clocks (MCLK2 + CSIPHY0 + CSID_LITE0 + VFE_LITE0) ===\n");
    vote_rpmh(fd);
    enable_cbcr(fd, GCC_PA + 0xb008, "gcc_camera_ahb");
    enable_cbcr(fd, GCC_PA + 0xb02c, "gcc_camera_xo");
    enable_gdsc(fd, CAMCC_PA + 0xc1c4);
    enable_gdsc(fd, GCC_PA + 0x7d040);
    enable_gdsc(fd, GCC_PA + 0x7d044);
    enable_cbcr(fd, GCC_PA + 0xb020, "gcc_camera_hf_axi");
    enable_cbcr(fd, GCC_PA + 0xb06c, "gcc_camera_sf_axi");
    enable_cam_cc_pll0(fd);

    set_rcg(fd, CAMCC_PA + 0x7058, 0, 1, "slow_ahb");
    enable_cbcr(fd, CAMCC_PA + 0xc124, "cpas_ahb");
    set_rcg(fd, CAMCC_PA + 0xc12c, 2, 7, "camnoc_axi");
    enable_cbcr(fd, CAMCC_PA + 0xc148, "camnoc_axi");
    set_rcg(fd, CAMCC_PA + 0xc0c4, 0, 1, "cci_0");
    enable_cbcr(fd, CAMCC_PA + 0xc0dc, "cci_0");

    /* MCLK2 */
    w32(fd, CAMCC_PA + 0x5040, 0u);
    set_rcg(fd, CAMCC_PA + 0x5044, 0, 1, "mclk2");
    enable_cbcr(fd, CAMCC_PA + 0x505c, "mclk2");

    /* CSIPHY0 + CSI0PHYTIMER + CSID_LITE0 + VFE_LITE0 */
    set_rcg(fd, CAMCC_PA + 0xa064, 2, 3, "cphy_rx");
    enable_cbcr(fd, CAMCC_PA + 0x6020, "csiphy0");
    set_rcg(fd, CAMCC_PA + 0x6004, 2, 3, "csi0phytimer");
    enable_cbcr(fd, CAMCC_PA + 0x601c, "csi0phytimer");
    enable_cbcr(fd, CAMCC_PA + 0xc040, "ife_lite_cphy_rx");
    set_rcg(fd, CAMCC_PA + 0xc020, 2, 3, "ife_lite_csid");
    enable_cbcr(fd, CAMCC_PA + 0xc038, "ife_lite_csid");
    set_rcg(fd, CAMCC_PA + 0xc004, 3, 1, "ife_lite");
    enable_cbcr(fd, CAMCC_PA + 0xc01c, "ife_lite");

    printf("=== 2. Power ON S5KHM2 & Program 1920x1080 3-trio C-PHY ===\n");
    tlmm_cfg(fd, 15, 1, 0, 2, 0);
    tlmm_cfg(fd, 17, 1, 3, 2, 0);
    tlmm_cfg(fd, 18, 1, 3, 2, 0);
    tlmm_cfg(fd, 26, 0, 0, 0, 1);
    tlmm_out(fd, 26, 0);
    tlmm_cfg(fd, 30, 0, 0, 0, 1);
    tlmm_out(fd, 30, 1);
    usleep(5000);
    uint8_t wl_rev = 0;
    if (wl2866d_read(fd, 0x00, &wl_rev) == 0) {
        wl2866d_write(fd, 0x03, 0x53);
        wl2866d_write(fd, 0x04, 0x53);
        wl2866d_write(fd, 0x05, 0x80);
        wl2866d_write(fd, 0x06, 0x80);
        wl2866d_write(fd, 0x0e, 0x0f);
    }
    pmic_gpio_set(fd, APID_VIO_GPIO4, 1);
    usleep(2000);
    pmic_gpio_set(fd, APID_W_VDDA_GPIO3, 1);
    usleep(2000);
    pmic_gpio_set(fd, APID_VANA_GPIO11, 1);
    usleep(5000);
    tlmm_out(fd, 26, 1);
    usleep(15000);

    if (cci_reset(fd) != 0) { fprintf(stderr, "cci_reset fail\n"); goto cleanup; }
    /* Bit-exact 50 kHz timing on CCI0 M0 (19.2 MHz TCXO, generous thd_dat for SDA0 rise time) */
    w32(fd, CCI0_PA + 0x100, (0xc9u << 16) | 0xaeu);
    w32(fd, CCI0_PA + 0x104, (0xccu << 16) | 0xe7u);
    w32(fd, CCI0_PA + 0x108, (0x16u << 16) | 0xa2u);
    w32(fd, CCI0_PA + 0x10c, 0xe3u);
    w32(fd, CCI0_PA + 0x110, (0x06u << 4) | 0x03u);

    uint16_t id = 0;
    if (cci_m0_read16(fd, 0x10, 0x0000, &id) != 0 || id != 0x1ad2) {
        fprintf(stderr, "  [ERR] S5KHM2 ID mismatch: 0x%04x\n", id);
        goto cleanup;
    }
    printf("  S5KHM2 detected: 0x%04x!\n", id);

    if (write_table(fd, s5khm2_init1, sizeof(s5khm2_init1)/sizeof(s5khm2_init1[0]), "init1") != 0) goto cleanup;
    if (write_table(fd, s5khm2_mode1, sizeof(s5khm2_mode1)/sizeof(s5khm2_mode1[0]), "mode1_4000x3000") != 0) goto cleanup;

    /* Disable interleaved PDAF stream (0x0d00=0) so 100% of rows are full-FOV image! */
    cci_m0_write_reg(fd, 0x10, 0x6028, 0x4000, 2);
    cci_m0_write_reg(fd, 0x10, 0x0d00, 0x0000, 2);
    cci_m0_write_reg(fd, 0x10, 0x0340, 0x2594, 2); /* FLL = 9620 (15 FPS) */
    cci_m0_write_reg(fd, 0x10, 0x0202, 0x2400, 2); /* CIT = 9216 (~60ms exposure) */
    cci_m0_write_reg(fd, 0x10, 0x0226, 0x2400, 2); /* SHORT_CIT = 9216 (match CIT!) */
    cci_m0_write_reg(fd, 0x10, 0x0204, 0x0200, 2); /* 16x analog gain */

    /* Also write masterSettings */
    cci_m0_write_reg(fd, 0x10, 0x6028, 0x4000, 2);
    cci_m0_write_reg(fd, 0x10, 0x0a70, 0x0001, 2);
    cci_m0_write_reg(fd, 0x10, 0x0a72, 0x0100, 2);
    cci_m0_write_reg(fd, 0x10, 0x6028, 0x2000, 2);
    cci_m0_write_reg(fd, 0x10, 0x602a, 0x163a, 2);
    cci_m0_write_reg(fd, 0x10, 0x6f12, 0x0003, 2);
    cci_m0_write_reg(fd, 0x10, 0x6028, 0x4000, 2);

    /* Diagnostic readback of mode4 registers */
    uint16_t r_x=0, r_y=0, r_fll=0, r_llp=0, r_exck=0, r_lane=0;
    cci_m0_read16(fd, 0x10, 0x034c, &r_x);
    cci_m0_read16(fd, 0x10, 0x034e, &r_y);
    cci_m0_read16(fd, 0x10, 0x0340, &r_fll);
    cci_m0_read16(fd, 0x10, 0x0342, &r_llp);
    cci_m0_read16(fd, 0x10, 0x0136, &r_exck);
    cci_m0_read16(fd, 0x10, 0x0114, &r_lane);
    printf("  mode4 readback: out=0x%04x(%u)x0x%04x(%u) fll=0x%04x llp=0x%04x exck=0x%04x lane=0x%04x\n",
           r_x, r_x, r_y, r_y, r_fll, r_llp, r_exck, r_lane);
    /* Exposure/gain already set above for full 4:3 1920x1440 */

    printf("=== 3. Bring Up VFE_LITE0 + CSID_LITE0 + CSIPHY0 (3-trio C-PHY) ===\n");
    if (vfe_lite_init(fd, (uint32_t)CAM_DMA_IOVA, FRAME_BYTES) != 0) goto cleanup;
    if (csid_lite_cphy_init(fd) != 0) goto cleanup;
    csiphy0_cphy_init(fd, 0x12);

    printf("=== 4. S5KHM2 STREAM ON! ===\n");
    write_table(fd, s5khm2_stream_on, sizeof(s5khm2_stream_on)/sizeof(s5khm2_stream_on[0]), "stream_on");
    usleep(50000);
    uint16_t fc1=0, fc2=0, st100=0, out_x=0, out_y=0;
    cci_m0_read16(fd, 0x10, 0x0004, &fc1);
    cci_m0_read16(fd, 0x10, 0x0100, &st100);
    cci_m0_read16(fd, 0x10, 0x034c, &out_x);
    cci_m0_read16(fd, 0x10, 0x034e, &out_y);
    usleep(100000);
    cci_m0_read16(fd, 0x10, 0x0004, &fc2);
    printf("  S5KHM2 check: fc1=0x%04x fc2=0x%04x st100=0x%04x out=%ux%u\n", fc1, fc2, st100, out_x, out_y);

    for (int ms = 0; ms < 1500; ms += 50) {
        usleep(50000);
        uint32_t bus0=0, bus1=0, rx=0, rdi0=0, mem0=0;
        r32(fd, VFE_LITE0_PA + 0x2060, &bus0);
        r32(fd, VFE_LITE0_PA + 0x2064, &bus1);
        r32(fd, CSID_LITE0_PA + 0x20, &rx);
        r32(fd, CSID_LITE0_PA + 0x30, &rdi0);
        r32(fd, dma_pa, &mem0);
        if (ms == 100 || ms == 500 || ((bus0 | bus1) & 1u) || mem0 != 0xdeadbeefu) {
            printf("  t=%4dms: bus0=0x%08x bus1=0x%08x csid_rx=0x%08x rdi0=0x%08x mem0=0x%08x\n",
                   ms, bus0, bus1, rx, rdi0, mem0);
        }
        if ((((bus0 | bus1) & 1u) || ms >= 150) && mem0 != 0xdeadbeefu) {
            got = 1;
            break;
        }
    }

    if (got) {
        w32(fd, VFE_LITE0_PA + 0x2208, 0u); /* stop WM0 before reading DRAM */
        uint8_t *buf = malloc(FRAME_BYTES);
        if (buf) {
            ssize_t off = 0;
            while (off < (ssize_t)FRAME_BYTES) {
                ssize_t n = pread(fd, buf + off, FRAME_BYTES - (size_t)off, (off_t)(dma_pa + (uint64_t)off));
                if (n <= 0) break;
                off += n;
            }
            FILE *fp = fopen(out_path, "wb");
            if (fp && off == (ssize_t)FRAME_BYTES) {
                fwrite(buf, 1, FRAME_BYTES, fp);
                fclose(fp);
                uint64_t sum = 0; uint8_t mn = 255, mx = 0;
                for (size_t i = 0; i < FRAME_BYTES; i++) {
                    sum += buf[i];
                    if (buf[i] < mn) mn = buf[i];
                    if (buf[i] > mx) mx = buf[i];
                }
                printf("  [SUCCESS!!] Saved %s (%u bytes, min=%u max=%u mean=%.1f)\n",
                       out_path, FRAME_BYTES, mn, mx, (double)sum / FRAME_BYTES);
            }
            free(buf);
        }
    } else {
        printf("  [FAIL] No frame received within 1500ms.\n");
        printf("  CSIPHY0 STATUS[0..10]:");
        for (int i = 0; i < 11; i++) { uint32_t v = 0; r32(fd, CSIPHY0_PA + 0x8b0 + 4u * (uint32_t)i, &v); printf(" %02x", v & 0xffu); }
        printf("\n");
    }

cleanup:
    write_table(fd, s5khm2_stream_off, sizeof(s5khm2_stream_off)/sizeof(s5khm2_stream_off[0]), "stream_off");
    tlmm_out(fd, 26, 0);
    wl2866d_write(fd, 0x0e, 0x00);
    tlmm_out(fd, 30, 0);
    pmic_gpio_set(fd, APID_W_VDDA_GPIO3, 0);
    pmic_gpio_set(fd, APID_VANA_GPIO11, 0);
    pmic_gpio_set(fd, APID_VIO_GPIO4, 0);
    disable_cbcr(fd, CAMCC_PA + 0x505c);
    disable_cbcr(fd, CAMCC_PA + 0x6020);
    disable_cbcr(fd, CAMCC_PA + 0x601c);
    disable_cbcr(fd, CAMCC_PA + 0xc0dc);
    disable_cbcr(fd, CAMCC_PA + 0xc124);
    ioctl(fd, PMEM_FREE, &dma_pa);
    close(fd);
    return got ? 0 : 1;
}
