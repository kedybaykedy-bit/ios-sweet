/*
 * sweet_cam_cap.c — SM7150 (Redmi Note 10 Pro) Stage 2 Camera Capture on iOS 26.6.2
 *
 * Captures a real 1928x1088 MIPI RAW10 Bayer frame from the Sony IMX471 16MP
 * front camera (or CSID-Lite0 built-in TPG with --tpg) via:
 *   IMX471 (CCI0 M1, MCLK0 19.2MHz) -> CSIPHY1 (0xace2000) ->
 *   CSID_LITE0 (0xacc8000) -> VFE_LITE0 RDI0 (0xacc4000, WM0) ->
 *   apps_smmu identity bank (PMEM_SMMU) -> physically contiguous DRAM (PMEM_ALLOC)
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define GCC_PA          0x00100000ull
#define QUP_SE9_PA      0x00a8c000ull
#define TLMM_SOUTH_PA   0x03d00000ull
#define CPAS_TOP_PA     0x0ac40000ull
#define CCI0_PA         0x0ac4a000ull
#define VFE_LITE0_PA    0x0acc4000ull
#define CSID_LITE0_PA   0x0acc8000ull
#define CSIPHY1_PA      0x0ace2000ull
#define CAMCC_PA        0x0ad00000ull

#define SP_CHNL_PA      0x0c600000ull
#define SP_OBS_PA       0x0e600000ull

#define APID_VIO_GPIO4   242u
#define APID_VANA_GPIO11 248u

#define FRAME_W          1164u /* 2328 / 2 via CSID RPP DROP_H -> 100% full wide FOV! */
#define FRAME_H          874u  /* 1748 / 2 via CSID RPP DROP_V -> 100% full wide FOV! */
#define FRAME_STRIDE     1168u /* PLAIN8 Bayer: 1 byte/px, 16-byte aligned = 1168 */
#define FRAME_BYTES      (FRAME_STRIDE * FRAME_H) /* 1,020,832 bytes (~1 MiB!) */
#define TPG_W            1280u
#define TPG_H            720u
#define TPG_STRIDE       1600u /* 1280 * 10 / 8 */
#define TPG_BYTES        (TPG_STRIDE * TPG_H)
#define CAM_DMA_IOVA     0x40000000ull
#define CAM_DMA_SIZE     0x200000ull /* 2 MiB max for PMEM_SMMU op=2 */

/* /dev/pmem ioctls (from XNU 0138 + 0206) */
struct pmem_alloc {
    uint64_t size;
    uint64_t align;
    uint64_t pa;
};
struct pmem_smmu {
    uint32_t op;            /* 1 identity, 2 translate, 3 status */
    uint32_t nsid;          /* 1..8 */
    uint16_t sid[8];
    uint32_t mask;          /* op 1: SMR mask */
    int32_t  cb;            /* out */
    uint64_t iova, alias, pa, len;
    uint32_t fsr, fsynr0;
    uint64_t far;
    int32_t  slot[8];
};
struct pmem_rpmh {
    char res[16];
    uint32_t n;
    uint32_t offset[4];
    uint32_t value[4];
};
#define PMEM_ALLOC      _IOWR('P', 1, struct pmem_alloc)
#define PMEM_FREE       _IOW('P', 2, uint64_t)
#define PMEM_RPMH       _IOW('P', 5, struct pmem_rpmh)
#define PMEM_SMMU       _IOWR('P', 7, struct pmem_smmu)

static int r32(int fd, uint64_t pa, uint32_t *out) {
    return pread(fd, out, 4, (off_t)pa) == 4 ? 0 : -1;
}
static int w32(int fd, uint64_t pa, uint32_t v) {
    return pwrite(fd, &v, 4, (off_t)pa) == 4 ? 0 : -1;
}

/* ---- QUP1 SE3 GENI I2C (WL2866D @ 0x28) ---- */
static int geni_i2c_msg(int fd, uint8_t addr, const uint8_t *tx, unsigned nt,
                        uint8_t *rx, unsigned nr, int stretch) {
    uint32_t st = 0;
    for (int i = 0; i < 2000; i++) {
        r32(fd, QUP_SE9_PA + 0x040, &st);
        if (!(st & 1u)) break;
        usleep(10);
    }
    if (st & 1u) return -1;
    w32(fd, QUP_SE9_PA + 0x618, 0xffffffffu);
    w32(fd, QUP_SE9_PA + 0x80c, nt ? 1u : 0u);
    w32(fd, QUP_SE9_PA + (nr ? 0x270 : 0x26c), nr ? nr : nt);
    w32(fd, QUP_SE9_PA + 0x600, ((nr ? 2u : 1u) << 27) | ((uint32_t)addr << 9) | (stretch ? 4u : 0u));
    unsigned sent = 0, got = 0;
    for (int i = 0; i < 5000; i++) {
        uint32_t irq = 0;
        r32(fd, QUP_SE9_PA + 0x610, &irq);
        if (irq & (0x3eu | (1u << 9) | (1u << 10) | (1u << 12) | (1u << 13) | (3u << 24) | (3u << 28))) {
            w32(fd, QUP_SE9_PA + 0x618, irq);
            return -2;
        }
        if (nt && !sent && (irq & (1u << 30))) {
            uint32_t word = 0;
            for (unsigned j = 0; j < nt; j++) word |= (uint32_t)tx[j] << (8u * j);
            w32(fd, QUP_SE9_PA + 0x700, word);
            sent = nt;
            w32(fd, QUP_SE9_PA + 0x80c, 0u);
        }
        uint32_t cnt = 0;
        r32(fd, QUP_SE9_PA + 0x804, &cnt);
        cnt &= 0x1ffffffu;
        while (cnt--) {
            uint32_t word = 0;
            r32(fd, QUP_SE9_PA + 0x780, &word);
            for (unsigned j = 0; j < 4 && got < nr; j++) rx[got++] = (uint8_t)(word >> (8u * j));
        }
        if (irq & 1u) {
            w32(fd, QUP_SE9_PA + 0x618, irq);
            return (got == nr && sent == nt) ? 0 : -3;
        }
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
    uint8_t tx[2] = { reg, val };
    return geni_i2c_msg(fd, 0x28, tx, 2, NULL, 0, 0);
}

/* ---- SPMI (PM6150L EE0 GPIOs only) ---- */
static int spmi_read(int fd, uint32_t apid, uint8_t reg, uint8_t *out) {
    uint64_t base = SP_OBS_PA + 0x80ull * apid;
    if (w32(fd, base + 0x00, (1u << 27) | ((uint32_t)reg << 4)) != 0) return -1;
    for (int i = 0; i < 1000; i++) {
        uint32_t st = 0;
        r32(fd, base + 0x08, &st);
        if (st & 1u) {
            if (st & 0x0eu) return -1;
            uint32_t rd = 0;
            r32(fd, base + 0x18, &rd);
            *out = (uint8_t)(rd & 0xffu);
            return 0;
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
        uint32_t st = 0;
        r32(fd, base + 0x08, &st);
        if (st & 1u) return (st & 0x0eu) ? -1 : 0;
        usleep(10);
    }
    return -1;
}
static void pmic_gpio_set(int fd, uint32_t apid, int high) {
    uint8_t mode = 0, out = 0;
    spmi_read(fd, apid, 0x40, &mode);
    spmi_read(fd, apid, 0x44, &out);
    spmi_write(fd, apid, 0x40, (mode & ~3u) | 1u);
    spmi_write(fd, apid, 0x44, (out & 0x70u) | (high ? 0x80u : 0x00u));
    spmi_write(fd, apid, 0x46, 0x80u);
}

/* ---- Clocks, GDSC, Fabia PLL0, TLMM ---- */
static int enable_cbcr(int fd, uint64_t pa, const char *name) {
    uint32_t v = 0;
    if (r32(fd, pa, &v) != 0) return -1;
    w32(fd, pa, v | 1u);
    for (int i = 0; i < 2000; i++) {
        r32(fd, pa, &v);
        if ((v & 0x80000000u) == 0) return 0;
        usleep(10);
    }
    fprintf(stderr, "  [WARN] cbcr %s (0x%llx) stuck off (val=0x%08x)\n", name, pa, v);
    return -1;
}
static void disable_cbcr(int fd, uint64_t pa) {
    uint32_t v = 0;
    if (r32(fd, pa, &v) == 0) w32(fd, pa, v & ~1u);
}
static int set_rcg(int fd, uint64_t cmd_pa, uint32_t src_sel, uint32_t hid_div, const char *name) {
    uint32_t cfg = ((src_sel & 7u) << 8) | (hid_div & 0x1fu);
    w32(fd, cmd_pa + 4, cfg);
    uint32_t cmd = 0;
    r32(fd, cmd_pa, &cmd);
    w32(fd, cmd_pa, cmd | 1u);
    for (int i = 0; i < 2000; i++) {
        r32(fd, cmd_pa, &cmd);
        if ((cmd & 1u) == 0) return 0;
        usleep(10);
    }
    fprintf(stderr, "  [WARN] rcg %s (0x%llx) update timeout (cmd=0x%08x)\n", name, cmd_pa, cmd);
    return -1;
}
static int enable_gdsc(int fd, uint64_t pa) {
    uint32_t v = 0;
    if (r32(fd, pa, &v) != 0) return -1;
    w32(fd, pa, v & ~1u);
    for (int i = 0; i < 2000; i++) {
        r32(fd, pa, &v);
        if (v & 0x80000000u) return 0;
        usleep(20);
    }
    return -1;
}
static int enable_cam_cc_pll0(int fd) {
    uint32_t mode = 0, opmode = 0, user = 0;
    r32(fd, CAMCC_PA + 0x00, &mode);
    r32(fd, CAMCC_PA + 0x2c, &opmode);
    if ((opmode & 1u) && (mode & 1u) && (mode & (1u << 31))) {
        printf("  CAM_CC_PLL0 already locked (mode=0x%08x)\n", mode);
        return 0;
    }
    /* Configure Fabia PLL0 @ 1200 MHz (L=0x3E, FRAC=0x8000, even=/2=600M, odd=/3=400M) */
    w32(fd, CAMCC_PA + 0x04, 0x3Eu);       /* L_VAL */
    w32(fd, CAMCC_PA + 0x38, 0x8000u);     /* FRAC */
    w32(fd, CAMCC_PA + 0x1c, 0x40000000u); /* TEST_CTL */
    r32(fd, CAMCC_PA + 0x0c, &user);
    user = (user & ~(0xffu << 8)) | (0x31u << 8); /* post_div: even=2, odd=3 */
    w32(fd, CAMCC_PA + 0x0c, user);
    /* PLL_UPDATE_BYPASS (bit 23) + PLL_RESET_N (bit 2) */
    r32(fd, CAMCC_PA + 0x00, &mode);
    mode &= ~1u; /* OUTCTRL = 0 */
    mode |= (1u << 23) | (1u << 2);
    w32(fd, CAMCC_PA + 0x00, mode);
    w32(fd, CAMCC_PA + 0x2c, 0u); /* STANDBY */
    usleep(50);
    w32(fd, CAMCC_PA + 0x2c, 1u); /* RUN */
    for (int i = 0; i < 2000; i++) {
        r32(fd, CAMCC_PA + 0x00, &mode);
        if (mode & (1u << 31)) break; /* LOCK_DET */
        usleep(10);
    }
    if (!(mode & (1u << 31))) {
        fprintf(stderr, "  [ERR] CAM_CC_PLL0 failed to lock (mode=0x%08x)\n", mode);
        return -1;
    }
    r32(fd, CAMCC_PA + 0x0c, &user);
    w32(fd, CAMCC_PA + 0x0c, user | 0x7u); /* PLL_OUT_MASK (main/even/odd) */
    w32(fd, CAMCC_PA + 0x00, mode | 1u);   /* OUTCTRL = 1 */
    printf("  CAM_CC_PLL0 LOCKED @ 1200 MHz (mode=0x%08x user=0x%08x)\n", mode | 1u, user | 0x7u);
    return 0;
}

static void tlmm_cfg(int fd, uint32_t gpio, uint32_t func, uint32_t pull, uint32_t drv, int oe) {
    uint64_t pa = TLMM_SOUTH_PA + 0x1000ull * gpio;
    uint32_t v = (pull & 3u) | ((func & 0xfu) << 2) | ((drv & 7u) << 6) | (oe ? (1u << 9) : 0u);
    w32(fd, pa, v);
}
static void tlmm_out(int fd, uint32_t gpio, int high) {
    w32(fd, TLMM_SOUTH_PA + 0x1000ull * gpio + 4, high ? 2u : 0u);
}

/* ---- Titan CCI0 Master 1 (IMX471 @ 7-bit 0x10) ---- */
static int cci_reset(int fd) {
    w32(fd, CCI0_PA + 0xc04, 0x7fff7ff7u);
    w32(fd, CCI0_PA + 0xc08, 0xffffffffu);
    w32(fd, CCI0_PA + 0xc00, 1u);
    w32(fd, CCI0_PA + 0x004, 0x0f73f3f7u);
    for (int i = 0; i < 2000; i++) {
        uint32_t st = 0;
        r32(fd, CCI0_PA + 0xc0c, &st);
        if (st & 0x1000000u) {
            w32(fd, CCI0_PA + 0xc08, st);
            w32(fd, CCI0_PA + 0xc00, 1u);
            return 0;
        }
        usleep(50);
    }
    return -1;
}

static int cci_m1_read16(int fd, uint8_t sid7, uint16_t reg, uint16_t *out) {
    const uint64_t qbase = CCI0_PA + 0x500;
    w32(fd, CCI0_PA + 0xc08, 0xffffffffu);
    w32(fd, CCI0_PA + 0xc14, 0xffffffffu);
    w32(fd, CCI0_PA + 0xc00, 1u);

    w32(fd, qbase + 0x10, 1u | ((uint32_t)sid7 << 4) | (1u << 16));
    w32(fd, qbase + 0x10, 6u);
    w32(fd, qbase + 0x10, 11u | (2u << 4) | (((uint32_t)(reg >> 8) & 0xffu) << 8) | (((uint32_t)(reg & 0xffu)) << 16));
    w32(fd, qbase + 0x10, 10u | (3u << 4));
    w32(fd, qbase + 0x10, 7u);

    uint32_t wcnt = 0;
    r32(fd, qbase + 0x04, &wcnt);
    w32(fd, qbase + 0x00, wcnt);
    w32(fd, CCI0_PA + 0x008, 1u << 2);

    for (int i = 0; i < 2000; i++) {
        uint32_t st = 0;
        r32(fd, CCI0_PA + 0xc0c, &st);
        if (st & 0x60ee6000u) {
            w32(fd, CCI0_PA + 0xc08, st);
            w32(fd, CCI0_PA + 0xc00, 1u);
            return -1;
        }
        if (st & 0x1000u) {
            uint32_t data = 0;
            r32(fd, CCI0_PA + 0x218, &data);
            *out = (uint16_t)((((data >> 8) & 0xffu) << 8) | ((data >> 16) & 0xffu));
            w32(fd, CCI0_PA + 0xc08, st);
            w32(fd, CCI0_PA + 0xc00, 1u);
            return 0;
        }
        usleep(50);
    }
    return -2;
}

static int cci_m1_write8(int fd, uint8_t sid7, uint16_t reg, uint8_t val) {
    const uint64_t qbase = CCI0_PA + 0x500;
    w32(fd, CCI0_PA + 0xc08, 0xffffffffu);
    w32(fd, CCI0_PA + 0xc14, 0xffffffffu);
    w32(fd, CCI0_PA + 0xc00, 1u);

    w32(fd, qbase + 0x10, 1u | ((uint32_t)sid7 << 4)); /* SET_PARAM */
    /* WRITE (cmd=9, len=3 << 4): reg_hi, reg_lo, val */
    uint32_t w0 = 9u | (3u << 4) | (((uint32_t)(reg >> 8) & 0xffu) << 8)
                | (((uint32_t)(reg & 0xffu)) << 16) | ((uint32_t)val << 24);
    w32(fd, qbase + 0x10, w0);
    w32(fd, qbase + 0x10, 8u | (1u << 8)); /* REPORT_CMD (irq_en=1) */

    uint32_t wcnt = 0;
    r32(fd, qbase + 0x04, &wcnt);
    w32(fd, qbase + 0x00, wcnt);
    w32(fd, CCI0_PA + 0x008, 1u << 2);

    for (int i = 0; i < 2000; i++) {
        uint32_t st = 0;
        r32(fd, CCI0_PA + 0xc0c, &st);
        if (st & 0x60ee6000u) {
            fprintf(stderr, "  [CCI_WR_ERR] reg=0x%04x st=0x%08x\n", reg, st);
            w32(fd, CCI0_PA + 0xc08, st);
            w32(fd, CCI0_PA + 0xc00, 1u);
            return -1;
        }
        if (st & 0x00010000u) { /* M1_Q0_REPORT (bit 16) */
            w32(fd, CCI0_PA + 0xc08, st);
            w32(fd, CCI0_PA + 0xc00, 1u);
            return 0;
        }
        usleep(20);
    }
    uint32_t st_to = 0;
    r32(fd, CCI0_PA + 0xc0c, &st_to);
    fprintf(stderr, "  [CCI_WR_TO] reg=0x%04x st=0x%08x\n", reg, st_to);
    return -2;
}

static int cci_m1_write16(int fd, uint8_t sid7, uint16_t reg, uint16_t val) {
    const uint64_t qbase = CCI0_PA + 0x500;
    w32(fd, CCI0_PA + 0xc08, 0xffffffffu);
    w32(fd, CCI0_PA + 0xc14, 0xffffffffu);
    w32(fd, CCI0_PA + 0xc00, 1u);

    w32(fd, qbase + 0x10, 1u | ((uint32_t)sid7 << 4));
    /* WRITE (cmd=9, len=4 << 4): reg_hi, reg_lo, val_hi, val_lo */
    uint32_t w0 = 9u | (4u << 4) | (((uint32_t)(reg >> 8) & 0xffu) << 8)
                | (((uint32_t)(reg & 0xffu)) << 16) | (((uint32_t)(val >> 8) & 0xffu) << 24);
    uint32_t w1 = (uint32_t)(val & 0xffu);
    w32(fd, qbase + 0x10, w0);
    w32(fd, qbase + 0x10, w1);
    w32(fd, qbase + 0x10, 8u | (1u << 8));

    uint32_t wcnt = 0;
    r32(fd, qbase + 0x04, &wcnt);
    w32(fd, qbase + 0x00, wcnt);
    w32(fd, CCI0_PA + 0x008, 1u << 2);

    for (int i = 0; i < 2000; i++) {
        uint32_t st = 0;
        r32(fd, CCI0_PA + 0xc0c, &st);
        if (st & 0x60ee6000u) {
            fprintf(stderr, "  [CCI_WR16_ERR] reg=0x%04x st=0x%08x\n", reg, st);
            w32(fd, CCI0_PA + 0xc08, st);
            w32(fd, CCI0_PA + 0xc00, 1u);
            return -1;
        }
        if (st & 0x00010000u) {
            w32(fd, CCI0_PA + 0xc08, st);
            w32(fd, CCI0_PA + 0xc00, 1u);
            return 0;
        }
        usleep(20);
    }
    return -2;
}

/* ---- Sony IMX471 19.2 MHz MCLK, 4-lane D-PHY, 1928x1088 RAW10 ---- */
struct reg8 { uint16_t reg; uint8_t val; };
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
    {0x0136, 0x1333}, /* EXCK_FREQ = 19.2 MHz */
    {0x0112, 0x0a0a}, /* CSI_DATA_FORMAT = RAW10 */
    {0x0344, 0},      /* X_ADD_STA (full 4656 sensor width) */
    {0x0346, 0},      /* Y_ADD_STA (full 3496 sensor height) */
    {0x0348, 4655},   /* X_ADD_END */
    {0x034a, 3495},   /* Y_ADD_END */
    {0x0408, 0},      /* DIG_CROP_X_OFFSET (0% crop!) */
    {0x040a, 0},      /* DIG_CROP_Y_OFFSET (0% crop!) */
    {0x040c, 2328},   /* DIG_CROP_WIDTH (full 2x2 binned sensor!) */
    {0x040e, 1748},   /* DIG_CROP_HEIGHT (full 2x2 binned sensor!) */
    {0x034c, 2328},   /* X_OUTPUT_SIZE (100% full wide 4:3 FOV!) */
    {0x034e, 1748},   /* Y_OUTPUT_SIZE */
    {0x0300, 6},      /* VTPXCK_DIV */
    {0x0302, 2},      /* VTSYCK_DIV */
    {0x0304, 2},      /* PREPLLCK_VT_DIV */
    {0x0306, 121},    /* PLL_VT_MPY */
    {0x0308, 10},     /* OPPXCK_DIV = 10 (RAW10) */
    {0x030a, 1},      /* OPSYCK_DIV */
    {0x030c, 2},      /* OP_PREPLLCK_DIV */
    {0x030e, 83},     /* OP_MPY (link_freq ~200MHz) */
    {0x0340, 2600},   /* FLL (~33ms with LLP=3200) */
    {0x0342, 3200},   /* LLP (wide enough for 2328 full-width readout) */
    {0x0202, 2550},   /* EXPOSURE */
    {0x0204, 896},    /* ANALOG_GAIN (8x, lower noise) */
    {0x020e, 256},    /* DIG_GAIN (1x) */
};

static const struct reg8 imx471_mode_8[] = {
    {0x0114, 0x03}, /* 4-lane D-PHY */
    {0x0381, 0x01}, {0x0383, 0x01}, {0x0385, 0x01}, {0x0387, 0x01},
    {0x0900, 0x01}, /* BINNING_ENABLE */
    {0x0901, 0x22}, /* native 2x2 binning (2328x1748 100% full wide FOV) */
    {0x0902, 0x08}, /* BINNING_WEIGHTING */
    {0x0310, 0x01}, /* PLL_DUAL */
    {0x3f4c, 0x81}, {0x3f4d, 0x81}, {0x3f78, 0x01}, {0x3f79, 0x31},
    {0x3ffe, 0x00}, {0x3fff, 0x8a}, {0x5f0a, 0xb6},
    {0x3ff9, 0x01}, /* DPGA_USE_GLOBAL_GAIN */
    {0x0601, 0x00}, /* TEST_PATTERN LSB = disabled */
};

static int imx471_configure(int fd, int test_pattern) {
    uint16_t id = 0;
    if (cci_m1_read16(fd, 0x10, 0x0016, &id) != 0 || id != 0x0471) {
        fprintf(stderr, "  [ERR] IMX471 ID mismatch: 0x%04x\n", id);
        return -1;
    }
    printf("  IMX471 detected: 0x%04x, programming 1928x1088 RAW10 (4-lane)...\n", id);
    cci_m1_write8(fd, 0x10, 0x0100, 0x00); /* standby */
    for (size_t i = 0; i < sizeof(imx471_global_8)/sizeof(imx471_global_8[0]); i++) {
        if (cci_m1_write8(fd, 0x10, imx471_global_8[i].reg, imx471_global_8[i].val) != 0) {
            fprintf(stderr, "  [ERR] write8 0x%04x failed\n", imx471_global_8[i].reg);
            return -1;
        }
    }
    for (size_t i = 0; i < sizeof(imx471_mode_16)/sizeof(imx471_mode_16[0]); i++) {
        if (cci_m1_write16(fd, 0x10, imx471_mode_16[i].reg, imx471_mode_16[i].val) != 0) {
            fprintf(stderr, "  [ERR] write16 0x%04x failed\n", imx471_mode_16[i].reg);
            return -1;
        }
    }
    for (size_t i = 0; i < sizeof(imx471_mode_8)/sizeof(imx471_mode_8[0]); i++) {
        uint8_t v = (imx471_mode_8[i].reg == 0x0601 && test_pattern) ? 2 : imx471_mode_8[i].val;
        if (cci_m1_write8(fd, 0x10, imx471_mode_8[i].reg, v) != 0) {
            fprintf(stderr, "  [ERR] write8 0x%04x failed\n", imx471_mode_8[i].reg);
            return -1;
        }
    }
    uint16_t rb_x = 0, rb_y = 0, rb_fll = 0, rb_exck = 0;
    cci_m1_read16(fd, 0x10, 0x034c, &rb_x);
    cci_m1_read16(fd, 0x10, 0x034e, &rb_y);
    cci_m1_read16(fd, 0x10, 0x0340, &rb_fll);
    cci_m1_read16(fd, 0x10, 0x0136, &rb_exck);
    printf("  IMX471 registers written OK (out=%ux%u fll=%u exck=0x%04x)\n", rb_x, rb_y, rb_fll, rb_exck);
    return 0;
}

/* ---- CSIPHY1 (0x0ace2000, CAMSS_6150 / lane_regs_qcm2290) ---- */
static void csiphy1_init(int fd, uint32_t settle) {
    /* Reset CSIPHY1 (needs 5-8 ms!) */
    w32(fd, CSIPHY1_PA + 0x800, 0x01);
    usleep(6000);
    w32(fd, CSIPHY1_PA + 0x800, 0x00);

    /* Common CTRL5: CLK_ENABLE(bit7) | data lanes 0,1,2,3 (bits 0,2,4,6 -> 0x55) = 0xd5 */
    w32(fd, CSIPHY1_PA + 0x814, 0xd5);
    /* Common CTRL6: COMMON_PWRDN_B */
    w32(fd, CSIPHY1_PA + 0x818, 0x01);
    /* Common CTRL7 = 0x02, CTRL0 = 0x00 */
    w32(fd, CSIPHY1_PA + 0x81c, 0x02);
    w32(fd, CSIPHY1_PA + 0x800, 0x00);

    /* lane_regs_sdm845 (CSIPHY v1.2 4-lane D-PHY: lanes 0, 2, 4, 6 + clk 7) */
    static const uint16_t data_bases[4] = { 0x0000, 0x0200, 0x0400, 0x0600 };
    for (int i = 0; i < 4; i++) {
        uint64_t b = CSIPHY1_PA + data_bases[i];
        w32(fd, b + 0x04, 0x0c);
        w32(fd, b + 0x2c, 0x01);
        w32(fd, b + 0x34, 0x0f);
        w32(fd, b + 0x1c, 0x0a);
        w32(fd, b + 0x14, 0x60);
        w32(fd, b + 0x3c, 0xb8);
        w32(fd, b + 0x00, 0x91);
        w32(fd, b + 0x08, settle);
        w32(fd, b + 0x10, 0x52);
        w32(fd, b + 0x38, 0xfe);
        w32(fd, b + 0x60, 0x00);
        w32(fd, b + 0x64, 0x7f);
    }
    /* Clock lane (0x0700) */
    uint64_t cb = CSIPHY1_PA + 0x0700;
    w32(fd, cb + 0x04, 0x0c);
    w32(fd, cb + 0x2c, 0x01);
    w32(fd, cb + 0x34, 0x0f);
    w32(fd, cb + 0x1c, 0x0a);
    w32(fd, cb + 0x14, 0x60);
    w32(fd, cb + 0x28, 0x04);
    w32(fd, cb + 0x3c, 0xb8);
    w32(fd, cb + 0x00, 0x80);
    w32(fd, cb + 0x08, settle);
    w32(fd, cb + 0x0c, 0xa5);
    w32(fd, cb + 0x10, 0x52);
    w32(fd, cb + 0x38, 0x1f);
    w32(fd, cb + 0x60, 0x00);
    w32(fd, cb + 0x64, 0x7f);

    /* Mask CSIPHY IRQs */
    for (int i = 11; i < 22; i++)
        w32(fd, CSIPHY1_PA + 0x800 + 4u * (uint32_t)i, 0u);
}

static void csiphy1_dump_status(int fd) {
    printf("  CSIPHY1 STATUS[0..10]:");
    for (int i = 0; i < 11; i++) {
        uint32_t v = 0;
        r32(fd, CSIPHY1_PA + 0x8b0 + 4u * (uint32_t)i, &v);
        printf(" %02x", v & 0xffu);
    }
    printf("\n");
}

/* ---- CSID_LITE0 (0x0acc8000, csid_ops_gen2, is_lite=true) ---- */
static int csid_lite_init(int fd, int use_tpg) {
    uint32_t ver = 0;
    r32(fd, CSID_LITE0_PA + 0x00, &ver);
    printf("  CSID_LITE0 HW_VERSION = 0x%08x\n", ver);

    /* Reset CSID_LITE0 */
    w32(fd, CSID_LITE0_PA + 0x78, 1u); /* TOP_IRQ_CLEAR */
    w32(fd, CSID_LITE0_PA + 0x80, 1u); /* IRQ_CMD_CLEAR */
    w32(fd, CSID_LITE0_PA + 0x74, 1u); /* TOP_IRQ_MASK */
    w32(fd, CSID_LITE0_PA + 0x80, 1u);
    w32(fd, CSID_LITE0_PA + 0x10, 0x1eu); /* RST_STROBES */

    int ok = 0;
    for (int i = 0; i < 2000; i++) {
        uint32_t st = 0;
        r32(fd, CSID_LITE0_PA + 0x70, &st);
        if (st & 1u) {
            w32(fd, CSID_LITE0_PA + 0x78, st);
            w32(fd, CSID_LITE0_PA + 0x80, 1u);
            ok = 1;
            break;
        }
        usleep(50);
    }
    if (!ok) {
        fprintf(stderr, "  [ERR] CSID_LITE0 reset timeout\n");
        return -1;
    }

    /* Optional built-in TPG (RAW10 1280x720, color bars, fits in 2MB) */
    if (use_tpg) {
        w32(fd, CSID_LITE0_PA + 0x604, (0u << 0) | (1u << 10) | (0u << 16)); /* VC0, ONE_SHOT, inf frames */
        w32(fd, CSID_LITE0_PA + 0x608, 0x740u | (0x3ffu << 12));             /* H/V blanking */
        w32(fd, CSID_LITE0_PA + 0x60c, 0x12345678u);
        w32(fd, CSID_LITE0_PA + 0x610, (TPG_H & 0x1fffu) | ((TPG_W & 0x1fffu) << 16));
        w32(fd, CSID_LITE0_PA + 0x614, 0x2bu);                               /* DT = 0x2B (RAW10) */
        w32(fd, CSID_LITE0_PA + 0x618, (4u << 0) | (0xbeu << 4) | (2u << 16)); /* COLOR_BARS, RAW10 */
        w32(fd, CSID_LITE0_PA + 0x640, 0u);
        w32(fd, CSID_LITE0_PA + 0x644, 0u);
        w32(fd, CSID_LITE0_PA + 0x600, 1u | (1u << 1) | (1u << 2) | (3u << 4) | (0x64u << 8) | (0xau << 20));
    }

    /* Configure RDI0 (lite offset = 0x200): DECODE_FORMAT=0x2 (RAW10) + RPP DROP_H/V (2-of-4)
     * Converts full-FOV 2328x1748 -> 1164x874 (1.27MB) in hardware while preserving RGGB! */
    uint32_t rdi_cfg0 = (1u << 0) | (1u << 1) | (1u << 2)
                      | (use_tpg ? 0u : ((1u << 3) | (1u << 4))) /* DROP_H_EN | DROP_V_EN */
                      | ((use_tpg ? 0xfu : 0x2u) << 12) | (0x2bu << 16) | (0u << 22) | (0u << 27);
    w32(fd, CSID_LITE0_PA + 0x200, rdi_cfg0);
    w32(fd, CSID_LITE0_PA + 0x204, 2u); /* TIMESTAMP_STB_POST_IRQ */
    w32(fd, CSID_LITE0_PA + 0x210, 1u); /* FRM_DROP_PERIOD */
    w32(fd, CSID_LITE0_PA + 0x20c, 0u); /* FRM_DROP_PATTERN */
    w32(fd, CSID_LITE0_PA + 0x218, 1u); /* IRQ_SUBSAMPLE_PERIOD */
    w32(fd, CSID_LITE0_PA + 0x214, 0u);
    w32(fd, CSID_LITE0_PA + 0x228, use_tpg ? 1u : 3u);   /* PIX_DROP_PERIOD (4-1) */
    w32(fd, CSID_LITE0_PA + 0x224, use_tpg ? 0u : 0x3u); /* PIX_DROP_PATTERN (keep 2 of 4) */
    w32(fd, CSID_LITE0_PA + 0x230, use_tpg ? 1u : 3u);   /* LINE_DROP_PERIOD (4-1) */
    w32(fd, CSID_LITE0_PA + 0x22c, use_tpg ? 0u : 0x3u); /* LINE_DROP_PATTERN (keep 2 of 4) */
    w32(fd, CSID_LITE0_PA + 0x208, 0u); /* RDI_CTRL */
    w32(fd, CSID_LITE0_PA + 0x200, rdi_cfg0 | (1u << 31)); /* ENABLE */

    /* Configure CSI2 RX: 4 lanes (3), lane_assign=0x3210, phy_num_sel=1 (CSIPHY1), D-PHY (0) */
    uint32_t rx_cfg0 = 3u | (0x3210u << 4) | (1u << 20);
    w32(fd, CSID_LITE0_PA + 0x100, rx_cfg0);
    w32(fd, CSID_LITE0_PA + 0x104, (1u << 0) | (1u << 6)); /* ECC_EN | MISR_EN */

    /* Clear & unmask RDI0 + RX IRQs */
    w32(fd, CSID_LITE0_PA + 0x28, 0xffffffffu);
    w32(fd, CSID_LITE0_PA + 0x38, 0xffffffffu);
    w32(fd, CSID_LITE0_PA + 0x80, 1u);
    w32(fd, CSID_LITE0_PA + 0x24, 0xffffffffu);
    w32(fd, CSID_LITE0_PA + 0x34, 0xffffffffu);

    /* Resume RDI0 at frame boundary */
    w32(fd, CSID_LITE0_PA + 0x208, 1u);
    printf("  CSID_LITE0 ready (%s)\n", use_tpg ? "TPG color bars" : "CSIPHY1 4-lane RAW10");
    return 0;
}

/* ---- VFE_LITE0 (0x0acc4000, vfe_ops_170, WM0 = RDI0) ---- */
static int vfe_lite_init(int fd, uint32_t dma_iova, uint32_t frame_bytes) {
    uint32_t ver = 0;
    r32(fd, VFE_LITE0_PA + 0x00, &ver);
    printf("  VFE_LITE0 HW_VERSION = 0x%08x\n", ver);

    /* Global reset */
    w32(fd, VFE_LITE0_PA + 0x05c, 1u << 31); /* IRQ_MASK_0 = RESET_ACK */
    w32(fd, VFE_LITE0_PA + 0x018, 0x3fffu);  /* GLOBAL_RESET_CMD */
    int ok = 0;
    for (int i = 0; i < 2000; i++) {
        uint32_t st = 0;
        r32(fd, VFE_LITE0_PA + 0x06c, &st);
        if (st & (1u << 31)) {
            w32(fd, VFE_LITE0_PA + 0x064, st);
            w32(fd, VFE_LITE0_PA + 0x058, 1u);
            ok = 1;
            break;
        }
        usleep(50);
    }
    if (!ok) {
        fprintf(stderr, "  [ERR] VFE_LITE0 reset timeout\n");
        return -1;
    }

    /* Enable all IRQs (polled) */
    w32(fd, VFE_LITE0_PA + 0x064, 0xffffffffu);
    w32(fd, VFE_LITE0_PA + 0x068, 0xffffffffu);
    w32(fd, VFE_LITE0_PA + 0x058, 1u);
    w32(fd, VFE_LITE0_PA + 0x2050, 0xffffffffu);
    w32(fd, VFE_LITE0_PA + 0x2054, 0xffffffffu);
    w32(fd, VFE_LITE0_PA + 0x2058, 0xffffffffu);
    w32(fd, VFE_LITE0_PA + 0x2068, 1u);
    w32(fd, VFE_LITE0_PA + 0x05c, 0xffffffffu);
    w32(fd, VFE_LITE0_PA + 0x060, 0xffffffffu);
    w32(fd, VFE_LITE0_PA + 0x2044, 0xffffffffu);
    w32(fd, VFE_LITE0_PA + 0x2048, 0xffffffffu);
    w32(fd, VFE_LITE0_PA + 0x204c, 0xffffffffu);

    /* WM0 (RDI0) setup — exact vfe_wm_start + vfe_wm_update from camss-vfe-17x.c */
    w32(fd, VFE_LITE0_PA + 0x226c, (1u << 1) | (1u << 7)); /* DEBUG_STATUS_CFG */
    w32(fd, VFE_LITE0_PA + 0x2080, 0u);                    /* ADDR_SYNC_FRAME_HEADER */
    w32(fd, VFE_LITE0_PA + 0x200c, 0xfffffu);              /* CGC_OVERRIDE_ALL */
    w32(fd, VFE_LITE0_PA + 0x211c, 0u);                    /* TEST_BUS_CTRL */
    w32(fd, VFE_LITE0_PA + 0x2084, (1u << 24) - 1u);       /* ADDR_SYNC_NO_SYNC */
    w32(fd, VFE_LITE0_PA + 0x225c, 0xfu);                  /* WM0 BURST_LIMIT */
    w32(fd, VFE_LITE0_PA + 0x221c, 0xff01u);               /* WM0 BUFFER_WIDTH_CFG */
    w32(fd, VFE_LITE0_PA + 0x2220, 0u);                    /* WM0 BUFFER_HEIGHT_CFG */
    w32(fd, VFE_LITE0_PA + 0x2224, 0u);                    /* WM0 PACKER_CFG (MIPI RAW) */
    w32(fd, VFE_LITE0_PA + 0x2228, 0xff01u);               /* WM0 STRIDE */
    w32(fd, VFE_LITE0_PA + 0x2208, (1u << 0) | (1u << 1)); /* WM0 CFG: EN | MODE_MIPI_RAW */

    /* Queue buffer + REG_UPDATE for RDI0 (bit 1) */
    w32(fd, VFE_LITE0_PA + 0x2214, dma_iova);              /* WM0 IMAGE_ADDR */
    w32(fd, VFE_LITE0_PA + 0x2258, frame_bytes);           /* WM0 FRAME_INC */
    w32(fd, VFE_LITE0_PA + 0x04ac, 1u << 1);               /* VFE_REG_UPDATE_CMD RDI0 */
    printf("  VFE_LITE0 WM0 armed -> DMA IOVA 0x%08x (%u bytes)\n", dma_iova, frame_bytes);
    return 0;
}

static int setup_ife_smmu_translate(int fd, uint64_t iova, uint64_t pa, uint64_t len) {
    /* Map IFE_LITE0 SIDs via kernel PMEM_SMMU op=2 (32-bit IOVA -> >4GB PMEM_ALLOC PA) */
    struct pmem_smmu s;
    memset(&s, 0, sizeof(s));
    s.op = 2; /* translate */
    s.iova = iova;
    s.pa = pa;
    s.len = len;
    s.alias = 0;
    s.nsid = 8;
    s.sid[0] = 0x940; s.sid[1] = 0x8c0; s.sid[2] = 0xd40; s.sid[3] = 0xcc0;
    s.sid[4] = 0x960; s.sid[5] = 0x8e0; s.sid[6] = 0x820; s.sid[7] = 0xc20;
    if (ioctl(fd, PMEM_SMMU, &s) != 0) {
        fprintf(stderr, "  [ERR] PMEM_SMMU translate failed: %s\n", strerror(errno));
        return -1;
    }
    printf("  SMMU translate IOVA 0x%08llx+%#llx -> PA 0x%llx (CB%d, SMR0=%d)\n",
           iova, len, pa, s.cb, s.slot[0]);
    return 0;
}

/* ---- Direct RPMh APPS_RSC fallback (used if kernel PMEM_RPMH refuses MM0/ldoc3) ---- */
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
#define RH_CMD_STATUS   0x3cu
#define RH_AMC_EN       (1u << 16)
#define RH_TRIGGER      (1u << 24)
#define RH_WRITE_ACK    (8u | (1u << 8) | (1u << 16))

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
            uint16_t slave = *(uint16_t *)(db + h);
            uint16_t entries_off = *(uint16_t *)(db + h + 2);
            uint16_t cnt = *(uint16_t *)(db + h + 6);
            if (!slave || !cnt) continue;
            uint32_t base = 144u + entries_off;
            for (unsigned j = 0; j < cnt; j++) {
                uint32_t e = base + j * 24u;
                if (e + 24u > db_sz) break;
                char id[9];
                memcpy(id, db + e, 8);
                id[8] = '\0';
                if (strcmp(id, name) == 0) {
                    *addr_out = *(uint32_t *)(db + e + 16);
                    rc = 0;
                    break;
                }
            }
        }
    }
    free(db);
    return rc;
}

static int rpmh_direct_send(int fd, uint32_t addr, const uint32_t *offs, const uint32_t *vals, unsigned n) {
    /* Use ACTIVE TCS 0 (or 1) if idle */
    int chosen = -1;
    for (unsigned t = 0; t < 2; t++) {
        uint32_t st = 0, irq = 0;
        r32(fd, RH_TCS_PA + t * RH_TCS_STRIDE + RH_STATUS, &st);
        r32(fd, RH_TCS_PA + RH_IRQ_STATUS, &irq);
        if ((st & 1u) && !(irq & (1u << t))) { chosen = (int)t; break; }
    }
    if (chosen < 0) return -1;
    uint32_t b = (uint32_t)chosen * RH_TCS_STRIDE;
    uint32_t bit = 1u << chosen;
    uint32_t enable = (1u << n) - 1u;
    uint32_t irq_en = 0;
    r32(fd, RH_TCS_PA + RH_IRQ_EN, &irq_en);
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
        uint32_t irq = 0;
        r32(fd, RH_TCS_PA + RH_IRQ_STATUS, &irq);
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

static void vote_camera_rpmh(int fd) {
    struct pmem_rpmh r;
    memset(&r, 0, sizeof(r));
    strcpy(r.res, "MM0");
    r.n = 1;
    r.offset[0] = 0;
    r.value[0] = (256u << 14) | 256u;
    if (ioctl(fd, PMEM_RPMH, &r) == 0) {
        printf("  RPMh MM0 BCM voted via kernel (256/256)\n");
    } else {
        uint32_t addr = 0;
        uint32_t off = 0, val = (1u << 30) | (1u << 29) | (256u << 14) | 256u;
        if (cmd_db_lookup(fd, "MM0", &addr) == 0 && rpmh_direct_send(fd, addr, &off, &val, 1) == 0)
            printf("  RPMh MM0 BCM voted directly (addr=0x%x, 256/256)\n", addr);
        else
            fprintf(stderr, "  [WARN] MM0 vote failed (addr=0x%x)\n", addr);
    }

    memset(&r, 0, sizeof(r));
    strcpy(r.res, "ldoc3");
    r.n = 3;
    r.offset[0] = 0; r.value[0] = 1200; /* 1.20V */
    r.offset[1] = 8; r.value[1] = 7;    /* HPM */
    r.offset[2] = 4; r.value[2] = 1;    /* enable */
    if (ioctl(fd, PMEM_RPMH, &r) == 0) {
        printf("  RPMh ldoc3 (MIPI CSI 1.2V) enabled via kernel\n");
    } else {
        uint32_t addr = 0;
        uint32_t offs[3] = { 0, 8, 4 }, vals[3] = { 1200, 7, 1 };
        if (cmd_db_lookup(fd, "ldoc3", &addr) == 0 && rpmh_direct_send(fd, addr, offs, vals, 3) == 0)
            printf("  RPMh ldoc3 (MIPI CSI 1.2V) enabled directly (addr=0x%x)\n", addr);
        else
            fprintf(stderr, "  [WARN] ldoc3 vote failed (addr=0x%x)\n", addr);
    }
    /* Raise WL2866D vin1 (smpc8 -> 1352mV), vin2 (bobc1 -> 3304mV), and ldoa6 (1104mV) */
    uint32_t s8_addr = 0;
    uint32_t s8_offs[2] = { 0, 4 }, s8_vals[2] = { 1352, 1 };
    if (cmd_db_lookup(fd, "smpc8", &s8_addr) == 0 && rpmh_direct_send(fd, s8_addr, s8_offs, s8_vals, 2) == 0)
        printf("  RPMh smpc8 (WL2866D vin1 1.35V) enabled directly (addr=0x%x)\n", s8_addr);
    uint32_t bob_addr = 0;
    uint32_t bob_offs[2] = { 0, 4 }, bob_vals[2] = { 3304, 1 };
    if (cmd_db_lookup(fd, "bobc1", &bob_addr) == 0 && rpmh_direct_send(fd, bob_addr, bob_offs, bob_vals, 2) == 0)
        printf("  RPMh bobc1 (WL2866D vin2 3.30V) enabled directly (addr=0x%x)\n", bob_addr);
    uint32_t l6_addr = 0;
    uint32_t l6_offs[3] = { 0, 8, 4 }, l6_vals[3] = { 1104, 7, 1 };
    if (cmd_db_lookup(fd, "ldoa6", &l6_addr) == 0 && rpmh_direct_send(fd, l6_addr, l6_offs, l6_vals, 3) == 0)
        printf("  RPMh ldoa6 (cam_vdig 1.10V) enabled directly (addr=0x%x)\n", l6_addr);
}

static volatile sig_atomic_t g_stop = 0;
static void on_stop_sig(int sig) { (void)sig; g_stop = 1; }

static int write_all_fd(int fd, const uint8_t *p, size_t n) {
    while (n > 0) {
        if (g_stop) return -1;
        ssize_t w = write(fd, p, n);
        if (w <= 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

/* Ultra-fast PLAIN8 Bayer (1164x874 stride 1168, 100% full wide FOV) -> 436x582 portrait RGB24 (90 deg CW) */
static void debayer_plain8_fullfov_to_436x582_rgb24(const uint8_t *raw, uint8_t *rgb,
                                                    const uint8_t lut_r[256],
                                                    const uint8_t lut_g[256],
                                                    const uint8_t lut_b[256]) {
    const int out_w = 436; /* 872 / 2 */
    for (int sy = 0; sy < 436; sy++) {
        const uint8_t *r0 = raw + (size_t)(sy * 2) * FRAME_STRIDE;
        const uint8_t *r1 = r0 + FRAME_STRIDE;
        int dx = 435 - sy; /* 90 deg CW (upright portrait!) */
        for (int sx = 0; sx < 582; sx++) {
            const uint8_t *p0 = r0 + sx * 2;
            const uint8_t *p1 = r1 + sx * 2;
            uint8_t *o = rgb + ((size_t)sx * (size_t)out_w + (size_t)dx) * 3u;
            o[0] = lut_r[p0[0]];
            o[1] = lut_g[((unsigned)p0[1] + (unsigned)p1[0]) >> 1];
            o[2] = lut_b[p1[1]];
        }
    }
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    int use_tpg = 0;
    int sensor_tp = 0;
    int stream_mode = 0;
    int target_frames = 1;
    int got_frame = 0;
    int stream_fd = -1;
    const char *out_path = "/var/tmp/frame.raw";
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--tpg") == 0) use_tpg = 1;
        else if (strcmp(argv[i], "--sensor-tp") == 0) sensor_tp = 1;
        else if (strcmp(argv[i], "--stream") == 0) stream_mode = 1;
        else if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc) target_frames = atoi(argv[++i]);
        else out_path = argv[i];
    }
    if (target_frames < 1) target_frames = 1;
    if (stream_mode) {
        stream_fd = dup(STDOUT_FILENO);
        dup2(STDERR_FILENO, STDOUT_FILENO); /* redirect status logs to stderr */
        signal(SIGINT, on_stop_sig);
        signal(SIGTERM, on_stop_sig);
        signal(SIGPIPE, on_stop_sig);
    }

    int fd = open("/dev/pmem", O_RDWR);
    if (fd < 0) { perror("/dev/pmem"); return 1; }

    uint32_t frame_bytes = use_tpg ? TPG_BYTES : FRAME_BYTES;
    printf("=== 1. Allocate 2MB Safe Kernel DMA Buffer & Setup SMMU Translate ===\n");
    struct pmem_alloc alloc;
    memset(&alloc, 0, sizeof(alloc));
    alloc.size = CAM_DMA_SIZE;
    alloc.align = 0x1000; /* 4KB aligned is enough for SMMU 4KB page table */
    if (ioctl(fd, PMEM_ALLOC, &alloc) != 0) {
        perror("PMEM_ALLOC");
        close(fd);
        return 1;
    }
    uint64_t dma_pa = alloc.pa;
    uint32_t dma_iova = (uint32_t)CAM_DMA_IOVA;
    /* Zero entire 2MB buffer then write canary at offset 0 */
    uint8_t *zbuf = calloc(1, 65536);
    if (zbuf) {
        for (uint64_t o = 0; o < CAM_DMA_SIZE; o += 65536)
            pwrite(fd, zbuf, 65536, (off_t)(dma_pa + o));
        free(zbuf);
    }
    uint32_t canary = 0xdeadbeefu;
    w32(fd, dma_pa, canary);
    uint32_t chk = 0;
    r32(fd, dma_pa, &chk);
    printf("  DMA alloc PA = 0x%llx, IOVA = 0x%08x (frame=%u bytes, canary=0x%08x)\n",
           dma_pa, dma_iova, frame_bytes, chk);
    if (setup_ife_smmu_translate(fd, CAM_DMA_IOVA, dma_pa, CAM_DMA_SIZE) != 0) {
        ioctl(fd, PMEM_FREE, &dma_pa);
        close(fd);
        return 1;
    }

    printf("=== 2. Vote RPMh MM0/ldoc3 + Enable GCC + Titan GDSC + CAM_CC_PLL0 + CamSS Clocks ===\n");
    vote_camera_rpmh(fd);
    if (enable_cbcr(fd, GCC_PA + 0xb008, "gcc_camera_ahb") != 0) goto cleanup;
    enable_cbcr(fd, GCC_PA + 0xb02c, "gcc_camera_xo");
    if (enable_gdsc(fd, CAMCC_PA + 0xc1c4) != 0) { fprintf(stderr, "titan_top_gdsc fail\n"); goto cleanup; }
    enable_gdsc(fd, GCC_PA + 0x7d040); /* hlos1_vote_mmnoc_mmu_tbu_hf0_gdsc */
    enable_gdsc(fd, GCC_PA + 0x7d044); /* hlos1_vote_mmnoc_mmu_tbu_sf_gdsc */
    if (enable_cbcr(fd, GCC_PA + 0xb020, "gcc_camera_hf_axi") != 0) goto cleanup;
    if (enable_cbcr(fd, GCC_PA + 0xb06c, "gcc_camera_sf_axi") != 0) goto cleanup;

    if (enable_cam_cc_pll0(fd) != 0) goto cleanup;

    /* AHB / CPAS / CAMNOC */
    set_rcg(fd, CAMCC_PA + 0x7058, 0, 1, "slow_ahb");      /* TCXO */
    if (enable_cbcr(fd, CAMCC_PA + 0xc124, "cpas_ahb") != 0) goto cleanup;
    set_rcg(fd, CAMCC_PA + 0xc12c, 2, 7, "camnoc_axi");    /* PLL0_EVEN/4 = 150 MHz */
    if (enable_cbcr(fd, CAMCC_PA + 0xc148, "camnoc_axi") != 0) goto cleanup;

    /* CCI0 + MCLK0 */
    set_rcg(fd, CAMCC_PA + 0xc0c4, 0, 1, "cci_0");
    if (enable_cbcr(fd, CAMCC_PA + 0xc0dc, "cci_0") != 0) goto cleanup;
    set_rcg(fd, CAMCC_PA + 0x5004, 0, 1, "mclk0");
    if (enable_cbcr(fd, CAMCC_PA + 0x501c, "mclk0") != 0) goto cleanup;

    /* CSIPHY1 + CSID_LITE0 + VFE_LITE0 */
    set_rcg(fd, CAMCC_PA + 0xa064, 2, 3, "cphy_rx");       /* PLL0_EVEN/2 = 300 MHz */
    if (enable_cbcr(fd, CAMCC_PA + 0x6020, "csiphy0") != 0) goto cleanup;
    if (enable_cbcr(fd, CAMCC_PA + 0x6044, "csiphy1") != 0) goto cleanup;
    if (enable_cbcr(fd, CAMCC_PA + 0xc040, "ife_lite_cphy_rx") != 0) goto cleanup;
    set_rcg(fd, CAMCC_PA + 0x6028, 2, 3, "csi1phytimer");  /* PLL0_EVEN/2 = 300 MHz */
    if (enable_cbcr(fd, CAMCC_PA + 0x6040, "csi1phytimer") != 0) goto cleanup;
    set_rcg(fd, CAMCC_PA + 0xc020, 2, 3, "ife_lite_csid"); /* PLL0_EVEN/2 = 300 MHz */
    if (enable_cbcr(fd, CAMCC_PA + 0xc038, "ife_lite_csid") != 0) goto cleanup;
    set_rcg(fd, CAMCC_PA + 0xc004, 3, 1, "ife_lite");      /* PLL0_ODD/1 = 400 MHz */
    if (enable_cbcr(fd, CAMCC_PA + 0xc01c, "ife_lite") != 0) goto cleanup;

    if (!use_tpg) {
        printf("=== 3. Power ON IMX471 & Program Streaming Mode ===\n");
        tlmm_cfg(fd, 13, 1, 0, 0, 0);
        tlmm_cfg(fd, 19, 1, 3, 0, 0);
        tlmm_cfg(fd, 20, 1, 3, 0, 0);
        tlmm_cfg(fd, 23, 0, 0, 0, 1);
        tlmm_out(fd, 23, 0);
        tlmm_cfg(fd, 30, 0, 0, 0, 1);
        tlmm_out(fd, 30, 1);
        usleep(5000);
        uint8_t wl_rev = 0;
        if (wl2866d_read(fd, 0x00, &wl_rev) == 0) {
            wl2866d_write(fd, 0x03, 0x53); /* DVDD1 = 1.10V */
            wl2866d_write(fd, 0x04, 0x53); /* DVDD2 = 1.10V */
            wl2866d_write(fd, 0x05, 0x80); /* AVDD1 = 2.80V */
            wl2866d_write(fd, 0x06, 0x80); /* AVDD2 = 2.80V */
            wl2866d_write(fd, 0x0e, 0x0f);
        }
        pmic_gpio_set(fd, APID_VIO_GPIO4, 1);
        usleep(2000);
        pmic_gpio_set(fd, APID_VANA_GPIO11, 1);
        usleep(5000);
        tlmm_out(fd, 23, 1);
        usleep(10000);

        if (cci_reset(fd) != 0) { fprintf(stderr, "cci_reset timeout\n"); goto cleanup; }
        /* Exact 19.2 MHz I2C_MODE_STANDARD timing from Linux i2c-qcom-cci.c */
        w32(fd, CCI0_PA + 0x200, (78u << 16) | 114u);
        w32(fd, CCI0_PA + 0x204, (28u << 16) | 28u);
        w32(fd, CCI0_PA + 0x208, (10u << 16) | 77u);
        w32(fd, CCI0_PA + 0x20c, 118u);
        w32(fd, CCI0_PA + 0x210, (6u << 4) | 1u);

        if (imx471_configure(fd, sensor_tp) != 0) goto cleanup;
    }

    printf("=== 4. Bring Up VFE_LITE0 + CSID_LITE0 + CSIPHY1 ===\n");
    if (!use_tpg) {
        csiphy1_init(fd, 0x0a);
        usleep(2000);
        printf("=== 5. IMX471 STREAM ON! (warming up 250ms for full exposure...) ===\n");
        if (cci_m1_write8(fd, 0x10, 0x0100, 0x01) != 0) {
            fprintf(stderr, "  [ERR] IMX471 stream on failed\n");
            goto cleanup;
        }
        usleep(250000); /* Let 3+ frames pass so 64ms exposure + 10x gain settle */
    }
    if (vfe_lite_init(fd, dma_iova, frame_bytes) != 0) goto cleanup;
    if (csid_lite_init(fd, use_tpg) != 0) goto cleanup;

    if (stream_mode) {
        printf("=== 6. LIVE STREAMING 436x582 100%% FULL-FOV PLAIN8 RGB24 @ ~10 FPS ===\n");
        const size_t rgb_bytes = 436u * 582u * 3u;
        uint8_t *rawbuf = malloc(frame_bytes);
        uint8_t *rgbbuf = malloc(rgb_bytes);
        uint8_t lut_r[256], lut_g[256], lut_b[256];
        /* Build fast gamma + indoor WB LUT (8-bit black level = 16, indoor bright) */
        for (int i = 0; i < 256; i++) {
            double v = (i > 16) ? (double)(i - 16) / 28.0 : 0.0;
            double vr = v * 1.15; if (vr > 1.0) vr = 1.0;
            double vg = v * 1.00; if (vg > 1.0) vg = 1.0;
            double vb = v * 1.35; if (vb > 1.0) vb = 1.0;
            lut_r[i] = (uint8_t)(pow(vr, 1.0 / 2.2) * 255.0 + 0.5);
            lut_g[i] = (uint8_t)(pow(vg, 1.0 / 2.2) * 255.0 + 0.5);
            lut_b[i] = (uint8_t)(pow(vb, 1.0 / 2.2) * 255.0 + 0.5);
        }
        int sent = 0;
        while (!g_stop && rawbuf && rgbbuf) {
            struct timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            int got = 0;
            for (int p = 0; p < 500 && !g_stop; p++) {
                uint32_t bus_st1 = 0;
                r32(fd, VFE_LITE0_PA + 0x2060, &bus_st1);
                if (bus_st1 & 1u) {
                    got = 1;
                    /* Read DMA buffer */
                    ssize_t off = 0;
                    while (off < (ssize_t)frame_bytes && !g_stop) {
                        ssize_t n = pread(fd, rawbuf + off, frame_bytes - (size_t)off, (off_t)(dma_pa + (uint64_t)off));
                        if (n <= 0) break;
                        off += n;
                    }
                    /* Re-arm WM0 immediately */
                    w32(fd, VFE_LITE0_PA + 0x2054, bus_st1);
                    w32(fd, VFE_LITE0_PA + 0x2068, 1u);
                    w32(fd, VFE_LITE0_PA + 0x2214, dma_iova);
                    w32(fd, VFE_LITE0_PA + 0x2258, frame_bytes);
                    w32(fd, VFE_LITE0_PA + 0x04ac, 1u << 1);
                    break;
                }
                usleep(1000);
            }
            if (g_stop) break;
            if (!got) {
                /* Recover if a frame IRQ was missed */
                w32(fd, VFE_LITE0_PA + 0x2054, 0xffffffffu);
                w32(fd, VFE_LITE0_PA + 0x2068, 1u);
                w32(fd, VFE_LITE0_PA + 0x2214, dma_iova);
                w32(fd, VFE_LITE0_PA + 0x2258, frame_bytes);
                w32(fd, VFE_LITE0_PA + 0x04ac, 1u << 1);
                continue;
            }
            debayer_plain8_fullfov_to_436x582_rgb24(rawbuf, rgbbuf, lut_r, lut_g, lut_b);
            if (write_all_fd(stream_fd, rgbbuf, rgb_bytes) != 0) break;
            sent++;
            if (sent % 20 == 0) printf("  [live] %d frames sent\n", sent);
            clock_gettime(CLOCK_MONOTONIC, &t1);
            long elapsed_us = (t1.tv_sec - t0.tv_sec) * 1000000L + (t1.tv_nsec - t0.tv_nsec) / 1000L;
            if (elapsed_us < 100000L && !g_stop) usleep((useconds_t)(100000L - elapsed_us));
        }
        printf("  Stream ended after %d frames.\n", sent);
        free(rawbuf);
        free(rgbbuf);
        if (!use_tpg) cci_m1_write8(fd, 0x10, 0x0100, 0x00);
        w32(fd, VFE_LITE0_PA + 0x2208, 0u);
        got_frame = (sent > 0);
        goto cleanup;
    }

    printf("=== 6. Waiting for %d Frame(s) DMA... ===\n", target_frames);
    struct timespec ts_start, ts_prev, ts_now;
    double min_ms = 1e9, max_ms = 0.0;
    int frames_done = 0;
    clock_gettime(CLOCK_MONOTONIC, &ts_start);
    ts_prev = ts_start;
    for (int poll_i = 0; poll_i < target_frames * 200 + 1500; poll_i++) {
        usleep(1000); /* 1ms poll for accurate FPS timing */
        uint32_t bus_st1 = 0;
        r32(fd, VFE_LITE0_PA + 0x2060, &bus_st1);
        if (bus_st1 & 1u) {
            clock_gettime(CLOCK_MONOTONIC, &ts_now);
            frames_done++;
            if (frames_done == 1) {
                ts_start = ts_now;
                ts_prev = ts_now;
            } else {
                double dt = (ts_now.tv_sec - ts_prev.tv_sec) * 1000.0 +
                            (ts_now.tv_nsec - ts_prev.tv_nsec) / 1e6;
                if (dt < min_ms) min_ms = dt;
                if (dt > max_ms) max_ms = dt;
                ts_prev = ts_now;
            }
            if (frames_done >= target_frames) {
                got_frame = 1;
                break;
            }
            /* Re-arm WM0 for next frame */
            w32(fd, VFE_LITE0_PA + 0x2054, bus_st1);
            w32(fd, VFE_LITE0_PA + 0x2068, 1u);
            w32(fd, VFE_LITE0_PA + 0x2214, dma_iova);
            w32(fd, VFE_LITE0_PA + 0x2258, frame_bytes);
            w32(fd, VFE_LITE0_PA + 0x04ac, 1u << 1);
        }
    }
    if (frames_done > 1) {
        double total_ms = (ts_prev.tv_sec - ts_start.tv_sec) * 1000.0 +
                          (ts_prev.tv_nsec - ts_start.tv_nsec) / 1e6;
        double fps = (frames_done - 1) * 1000.0 / (total_ms > 0.001 ? total_ms : 1.0);
        printf("  FPS BENCHMARK: %d frames in %.1f ms -> %.2f FPS (frame interval min=%.1fms avg=%.1fms max=%.1fms)\n",
               frames_done, total_ms, fps, min_ms, total_ms / (frames_done - 1), max_ms);
    } else {
        printf("  Captured %d frame(s)\n", frames_done);
    }
    /* Query SMMU fault status */
    {
        struct pmem_smmu st;
        memset(&st, 0, sizeof(st));
        st.op = 3;
        st.nsid = 1;
        st.sid[0] = 0x940;
        if (ioctl(fd, PMEM_SMMU, &st) == 0)
            printf("  SMMU status sid=0x%x cb=%d fsr=0x%08x fsynr0=0x%08x far=0x%llx\n",
                   st.sid[0], st.cb, st.fsr, st.fsynr0, st.far);
    }

    if (!use_tpg) cci_m1_write8(fd, 0x10, 0x0100, 0x00); /* stream off */
    w32(fd, VFE_LITE0_PA + 0x2208, 0u); /* WM0 disable */

    /* Scan entire 2MB buffer for any non-zero bytes */
    {
        uint8_t *buf = malloc(frame_bytes);
        if (buf) {
            ssize_t off = 0;
            while (off < (ssize_t)frame_bytes) {
                ssize_t n = pread(fd, buf + off, frame_bytes - (size_t)off, (off_t)(dma_pa + (uint64_t)off));
                if (n <= 0) break;
                off += n;
            }
            size_t nz = 0;
            ssize_t first_nz = -1;
            for (ssize_t i = 4; i < off; i++) {
                if (buf[i] != 0) {
                    if (first_nz < 0) first_nz = i;
                    nz++;
                }
            }
            printf("  Buffer scan (%zd bytes): non-zero(after canary)=%zu, first_nz=%zd, first16=%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x\n",
                   off, nz, first_nz,
                   buf[0],buf[1],buf[2],buf[3],buf[4],buf[5],buf[6],buf[7],
                   buf[8],buf[9],buf[10],buf[11],buf[12],buf[13],buf[14],buf[15]);
            if (got_frame && nz > 0) {
                FILE *fp = fopen(out_path, "wb");
                if (fp) {
                    fwrite(buf, 1, (size_t)off, fp);
                    fclose(fp);
                    printf("  SAVED %zd bytes to %s !!\n", off, out_path);
                }
            }
            free(buf);
        }
    }

cleanup:
    printf("=== 8. Clean Power OFF ===\n");
    if (!use_tpg) {
        tlmm_out(fd, 23, 0);
        usleep(2000);
        wl2866d_write(fd, 0x0e, 0x00);
        tlmm_out(fd, 30, 0);
        pmic_gpio_set(fd, APID_VANA_GPIO11, 0);
        pmic_gpio_set(fd, APID_VIO_GPIO4, 0);
    }
    disable_cbcr(fd, CAMCC_PA + 0xc01c);
    disable_cbcr(fd, CAMCC_PA + 0xc038);
    disable_cbcr(fd, CAMCC_PA + 0xc040);
    disable_cbcr(fd, CAMCC_PA + 0x6040);
    disable_cbcr(fd, CAMCC_PA + 0x6044);
    disable_cbcr(fd, CAMCC_PA + 0x6020);
    disable_cbcr(fd, CAMCC_PA + 0x501c);
    disable_cbcr(fd, CAMCC_PA + 0xc0dc);
    disable_cbcr(fd, CAMCC_PA + 0xc148);
    disable_cbcr(fd, CAMCC_PA + 0xc124);
    uint32_t g = 0;
    if (r32(fd, CAMCC_PA + 0xc1c4, &g) == 0) w32(fd, CAMCC_PA + 0xc1c4, g | 1u);
    disable_cbcr(fd, GCC_PA + 0xb06c);
    disable_cbcr(fd, GCC_PA + 0xb020);
    disable_cbcr(fd, GCC_PA + 0xb008);
    ioctl(fd, PMEM_FREE, &dma_pa);
    close(fd);
    return got_frame ? 0 : 2;
}
