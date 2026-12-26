/*
 * sweet_swr_mic.c — Bring up WCD9375 power rails (direct RPMh) + MICBIAS1 + ADC1 + SoundWire TX DP1->DP2
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define LPI_TLMM_PA                     0x62b40000ull
#define TX_MACRO_PA                     0x62ec0000ull
#define SWR2_PA                         0x62ed0000ull
#define SWRM_COMP_CFG_ADDR              0x0004u
#define SWRM_CMD_FIFO_WR_CMD            0x0300u
#define SWRM_CMD_FIFO_RD_CMD            0x0304u
#define SWRM_CMD_FIFO_CMD               0x0308u
#define SWRM_CMD_FIFO_STATUS            0x030cu
#define SWRM_CMD_FIFO_CFG_ADDR          0x0314u
#define SWRM_CMD_FIFO_RD_FIFO_ADDR      0x0318u
#define SWRM_ENUMERATOR_CFG_ADDR        0x0500u
#define SWRM_MCP_FRAME_CTRL_BANK(b)     (0x101cu + 0x40u * (b))
#define SWRM_MCP_BUS_CTRL               0x1044u
#define SWRM_MCP_STATUS                 0x104cu
#define SWRM_MCP_SLV_STATUS             0x1090u
#define SWRM_DPn_PORT_CTRL_BANK(p, b)   (0x1124u + 0x100u * ((p) - 1u) + 0x40u * (b))
#define SWRM_DPn_BLOCK_CTRL1(p)         (0x112cu + 0x100u * ((p) - 1u))
#define SWRM_DPn_PORT_HCTRL_BANK(p, b)  (0x1134u + 0x100u * ((p) - 1u) + 0x40u * (b))

#define RH_TCS_PA       0x18220d00ull
#define RH_DICT_PA      0x0c3f000cull
#define RH_TCS_STRIDE   0x2a0u
#define RH_CMD_STRIDE   0x14u
#define RH_WRITE_ACK    (8u | (1u << 8) | (1u << 16))

static int r32(int fd, uint64_t pa, uint32_t *out) { return pread(fd, out, 4, (off_t)pa) == 4 ? 0 : -1; }
static int w32(int fd, uint64_t pa, uint32_t v) { return pwrite(fd, &v, 4, (off_t)pa) == 4 ? 0 : -1; }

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

static int rpmh_direct_vrm(int fd, const char *name, uint32_t mv) {
    uint32_t addr = 0;
    if (cmd_db_lookup(fd, name, &addr) != 0) return -1;
    int chosen = -1;
    for (unsigned t = 0; t < 2; t++) {
        uint32_t st = 0, irq = 0;
        r32(fd, RH_TCS_PA + t * RH_TCS_STRIDE + 0x18, &st);
        r32(fd, RH_TCS_PA + 0x04, &irq);
        if ((st & 1u) && !(irq & (1u << t))) { chosen = (int)t; break; }
    }
    if (chosen < 0) return -2;
    uint32_t b = (uint32_t)chosen * RH_TCS_STRIDE, bit = 1u << chosen, irq_en = 0;
    r32(fd, RH_TCS_PA + 0x00, &irq_en);
    w32(fd, RH_TCS_PA + 0x00, irq_en | bit);
    uint32_t offs[3] = { 0, 8, 4 }, vals[3] = { mv, 7, 1 };
    for (unsigned c = 0; c < 3; c++) {
        uint32_t cmd = b + c * RH_CMD_STRIDE;
        w32(fd, RH_TCS_PA + cmd + 0x30, RH_WRITE_ACK);
        w32(fd, RH_TCS_PA + cmd + 0x34, addr + offs[c]);
        w32(fd, RH_TCS_PA + cmd + 0x38, vals[c]);
    }
    w32(fd, RH_TCS_PA + b + 0x10, 7u);
    w32(fd, RH_TCS_PA + b + 0x1c, 7u);
    w32(fd, RH_TCS_PA + b + 0x14, 0u);
    w32(fd, RH_TCS_PA + b + 0x14, 1u << 16);
    w32(fd, RH_TCS_PA + b + 0x14, (1u << 16) | (1u << 24));
    int ok = 0;
    for (int i = 0; i < 2000; i++) {
        uint32_t irq = 0; r32(fd, RH_TCS_PA + 0x04, &irq);
        if (irq & bit) { ok = 1; break; }
        usleep(50);
    }
    w32(fd, RH_TCS_PA + 0x08, bit);
    w32(fd, RH_TCS_PA + b + 0x14, 0u);
    w32(fd, RH_TCS_PA + b + 0x1c, 0u);
    w32(fd, RH_TCS_PA + b + 0x10, 0u);
    w32(fd, RH_TCS_PA + 0x00, irq_en);
    printf("  RPMh %s (%u mV, addr=0x%x) -> %s\n", name, mv, addr, ok ? "OK" : "TIMEOUT");
    return ok ? 0 : -3;
}

static uint8_t g_rcmd_id = 0, g_wcmd_id = 0;
static uint32_t swr_pack(uint8_t *id_ptr, uint8_t data, uint8_t dev, uint16_t reg) {
    uint8_t id = (dev == 0x0fu) ? 0x0fu : ((*id_ptr < 14) ? (uint8_t)(*id_ptr + 1) : 0);
    if (dev != 0x0fu) *id_ptr = id;
    return (uint32_t)reg | ((uint32_t)id << 16) | ((uint32_t)dev << 20) | ((uint32_t)data << 24);
}
static int swr_read8(int fd, uint8_t dev, uint16_t reg, uint8_t *out) {
    uint32_t val = swr_pack(&g_rcmd_id, 1, dev, reg);
    w32(fd, SWR2_PA + SWRM_CMD_FIFO_RD_CMD, val);
    usleep(400);
    for (int i = 0; i < 40; i++) {
        uint32_t st = 0; r32(fd, SWR2_PA + SWRM_CMD_FIFO_STATUS, &st);
        if (((st >> 16) & 0x1fu) > 0) {
            uint32_t d = 0; r32(fd, SWR2_PA + SWRM_CMD_FIFO_RD_FIFO_ADDR, &d);
            if (((d >> 8) & 0xfu) == g_rcmd_id) { *out = (uint8_t)(d & 0xffu); return 0; }
        }
        usleep(250);
    }
    return -1;
}
static void swr_wait_wr(int fd) {
    for (int i = 0; i < 40; i++) {
        uint32_t st = 0; r32(fd, SWR2_PA + SWRM_CMD_FIFO_STATUS, &st);
        if (((st >> 8) & 0x1fu) == 0) return;
        usleep(250);
    }
}
static void swr_write8(int fd, uint8_t dev, uint16_t reg, uint8_t data) {
    swr_wait_wr(fd);
    uint32_t val = swr_pack(&g_wcmd_id, data, dev, reg);
    w32(fd, SWR2_PA + SWRM_CMD_FIFO_WR_CMD, val);
    usleep(500);
    swr_wait_wr(fd);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int fd = open("/dev/pmem", O_RDWR);
    if (fd < 0) { perror("/dev/pmem"); return 1; }

    printf("=== 1. Enable WCD9375 RPMh Rails + Cold-Boot SWR2/LPI if needed ===\n");
    rpmh_direct_vrm(fd, "ldoa10", 1800);
    rpmh_direct_vrm(fd, "ldoa15", 1800);
    rpmh_direct_vrm(fd, "bobc1", 3304);
    usleep(10000);

    /* Ensure TX_MACRO MCLK + FS_CNT + SWR_CLK + DEC0 (48kHz, +12dB, HPF unmuted) are ON */
    w32(fd, TX_MACRO_PA + 0x0090u, 0x01u); /* 9.6MHz MCLK */
    w32(fd, TX_MACRO_PA + 0x0000u, 0x01u); /* MCLK_ENABLE */
    w32(fd, TX_MACRO_PA + 0x0004u, 0x01u); /* FS_CNT_ENABLE */
    w32(fd, TX_MACRO_PA + 0x0008u, 0x01u); /* SWR_CLK_EN */
    w32(fd, TX_MACRO_PA + 0x0100u, 0x01u); /* ADC_MUX0 = SWR_ADC0 */
    w32(fd, TX_MACRO_PA + 0x0104u, 0x01u); /* DEC0_MUX = SWR_MIC */
    w32(fd, TX_MACRO_PA + 0x040cu, 0x0cu); /* TX0_VOL = +12dB */
    w32(fd, TX_MACRO_PA + 0x0418u, 0x01u); /* TX0_HPF_ZERO_GATE = 1 (unmuted) */
    w32(fd, TX_MACRO_PA + 0x0400u, 0x24u); /* TX0_PATH_CTL = CLK_EN | 48kHz */
    usleep(5000);

    /* Ensure SWR2 master + LPI TLMM SWR pins + WCD9375 reset HIGH if cold boot */
    uint32_t comp_cfg = 0, slv_st = 0;
    r32(fd, SWR2_PA + SWRM_COMP_CFG_ADDR, &comp_cfg);
    r32(fd, SWR2_PA + SWRM_MCP_SLV_STATUS, &slv_st);
    if (!(comp_cfg & 1u) || !(slv_st & 0x0cu)) {
        w32(fd, LPI_TLMM_PA + 18u * 0x1000u, 0x0au);  /* gpio18 func2 swr_tx_clk */
        w32(fd, LPI_TLMM_PA + 19u * 0x1000u, 0x0eu);  /* gpio19 func3 swr_tx_data1 */
        w32(fd, LPI_TLMM_PA + 20u * 0x1000u, 0x0au);  /* gpio20 func2 swr_tx_data2 */
        w32(fd, LPI_TLMM_PA + 24u * 0x1000u, 0x2c0u); /* gpio24 output 8mA */
        w32(fd, LPI_TLMM_PA + 24u * 0x1000u + 4u, 0u);
        usleep(10000);
        w32(fd, LPI_TLMM_PA + 24u * 0x1000u + 4u, 2u); /* release WCD9375 reset HIGH */
        usleep(15000);
        w32(fd, SWR2_PA + SWRM_MCP_FRAME_CTRL_BANK(0), 0x0fu);
        w32(fd, SWR2_PA + SWRM_ENUMERATOR_CFG_ADDR, 1u);
        w32(fd, SWR2_PA + SWRM_MCP_BUS_CTRL, 2u);
        w32(fd, SWR2_PA + SWRM_CMD_FIFO_CFG_ADDR, 7u);
        w32(fd, SWR2_PA + SWRM_COMP_CFG_ADDR, 3u);
        usleep(50000);
        r32(fd, SWR2_PA + SWRM_MCP_SLV_STATUS, &slv_st);
        printf("  Cold-boot SWR2 init done: slv_st=0x%08x\n", slv_st);
    }
    w32(fd, SWR2_PA + 0x0308u, 1u); /* Flush FIFO */
    usleep(2000);

    uint8_t dev = 1;
    printf("=== 2. Wake Up WCD9375 (wcd937x_io_init: SLEEP_CTL + ANA_BIAS) ===\n");
    uint8_t slp0 = 0;
    swr_read8(fd, dev, 0x3103, &slp0);
    swr_write8(fd, dev, 0x3103, (uint8_t)((slp0 & ~0x0eu) | 0x0eu));
    swr_write8(fd, dev, 0x3103, (uint8_t)((slp0 & ~0x0eu) | 0x8eu));
    usleep(2000);
    swr_write8(fd, dev, 0x3103, (uint8_t)((slp0 & ~0x0eu) | 0xceu));
    usleep(2000);
    swr_write8(fd, dev, 0x312a, 0x00); /* LDORXTX_CONFIG: clear bit 4 */
    swr_write8(fd, dev, 0x3029, 0x80); /* BIAS_VBG_FINE_ADJ */
    swr_write8(fd, dev, 0x3001, 0xc0); /* ANA_BIAS: EN | PRECHRG */
    usleep(12000);
    swr_write8(fd, dev, 0x3001, 0x80); /* ANA_BIAS: EN (release PRECHRG) */
    swr_write8(fd, dev, 0x306b, 0xfa); /* MICB1_TEST_CTL_1 */
    swr_write8(fd, dev, 0x306e, 0xfa); /* MICB2_TEST_CTL_1 */
    swr_write8(fd, dev, 0x3071, 0xfa); /* MICB3_TEST_CTL_1 */
    swr_write8(fd, dev, 0x306c, 0x01); /* MICB1_TEST_CTL_2: BIT(0)=1! */
    swr_write8(fd, dev, 0x306f, 0x01); /* MICB2_TEST_CTL_2: BIT(0)=1! */
    swr_write8(fd, dev, 0x3072, 0x01); /* MICB3_TEST_CTL_2: BIT(0)=1! */
    uint8_t slp1 = 0, bias1 = 0;
    swr_read8(fd, dev, 0x3103, &slp1);
    swr_read8(fd, dev, 0x3001, &bias1);
    printf("  WCD9375 wake readback: SLEEP_CTL=0x%02x (was 0x%02x) ANA_BIAS=0x%02x\n", slp1, slp0, bias1);

    printf("=== 2b. Enable WCD9375 Clocks + MICBIAS1 + ADC1 (with CH2/CH3 HPF pulse) ===\n");
    /* Enable ALL WCD9375 clocks + MICBIAS1/2/3 + ADC1/2/3 */
    swr_write8(fd, dev, 0x3409, 0xff); /* DIG_CLK_CTL: all digital TX+RX clocks */
    swr_write8(fd, dev, 0x3408, 0x1f); /* ANA_CLK_CTL: all analog TX+RX clocks */
    swr_write8(fd, dev, 0x3457, 0x02); /* REQ_CTL */
    swr_write8(fd, dev, 0x3453, 0x68); /* TX0_CTL */
    swr_write8(fd, dev, 0x3454, 0x68); /* TX1_CTL */
    swr_write8(fd, dev, 0x3455, 0x68); /* TX2_CTL */
    swr_write8(fd, dev, 0x345a, 0x07); /* AMIC_CTL: AMIC1/2/3 */
    swr_write8(fd, dev, 0x3022, 0x60); /* ANA_MICB1: EN | 2.75V */
    swr_write8(fd, dev, 0x3023, 0x60); /* ANA_MICB2: EN | 2.75V */
    swr_write8(fd, dev, 0x3024, 0x60); /* ANA_MICB3: EN | 2.75V */
    swr_write8(fd, dev, 0x300f, 0x40); /* ANA_TX_CH2: BIT(6) HPF pulse high */
    swr_write8(fd, dev, 0x3011, 0x40); /* ANA_TX_CH3_HPF: BIT(6) */
    swr_write8(fd, dev, 0x300e, 0xb4); /* ANA_TX_CH1: EN | BIT(5) default | +20dB */
    usleep(2000);
    swr_write8(fd, dev, 0x300f, 0x94); /* ANA_TX_CH2: EN | +20dB, release BIT(6) */
    swr_write8(fd, dev, 0x3010, 0xb4); /* ANA_TX_CH3: EN | BIT(5) default | +20dB */
    usleep(5000);

    uint8_t dclk = 0, aclk = 0, mb1 = 0, ch1 = 0;
    swr_read8(fd, dev, 0x3409, &dclk);
    swr_read8(fd, dev, 0x3408, &aclk);
    swr_read8(fd, dev, 0x3022, &mb1);
    swr_read8(fd, dev, 0x300e, &ch1);
    printf("  WCD9375 readback: DIG_CLK=0x%02x ANA_CLK=0x%02x MICB1=0x%02x TX_CH1=0x%02x\n", dclk, aclk, mb1, ch1);

    printf("=== 3. Configure ONLY next_bank on DP1(slave) -> DP2(master) + Bank Switch ===\n");
    w32(fd, SWR2_PA + 0x0314u, 0x80000007u); /* CONTINUE_EXEC_ON_CMD_IGNORE | 7 retries */
    w32(fd, SWR2_PA + 0x0308u, 1u);          /* Flush any halted FIFO */
    usleep(2000);
    uint32_t mcp_st = 0;
    r32(fd, SWR2_PA + SWRM_MCP_STATUS, &mcp_st);
    uint32_t curr_bank = mcp_st & 1u;
    uint32_t next_bank = curr_bank ^ 1u;
    printf("  curr_bank=%u -> next_bank=%u (mcp_st=0x%08x)\n", curr_bank, next_bank, mcp_st);

    /* Prepare Slave DP1 (ADC1, ch0) and DP2 (ADC2/3, ch0..1) */
    swr_write8(fd, dev, 0x0102, 0x00); swr_write8(fd, dev, 0x0103, 0x00); swr_write8(fd, dev, 0x0105, 0x01);
    swr_write8(fd, dev, 0x0202, 0x00); swr_write8(fd, dev, 0x0203, 0x00); swr_write8(fd, dev, 0x0205, 0x03);
    usleep(5000);
    uint8_t prep_st = 0xff, prep_ctl = 0xff;
    swr_read8(fd, dev, 0x0104, &prep_st);
    swr_read8(fd, dev, 0x0105, &prep_ctl);
    printf("  Slave DP1 PREPARECTRL=0x%02x PREPARESTATUS=0x%02x (0=ready)\n", prep_ctl, prep_st);

    /* Configure Slave DP1 (off1=1, SI=1, lane0) & DP2 (off1=2, SI=1, lane1) on next_bank */
    uint16_t sb1 = (uint16_t)(0x0120u + next_bank * 0x10u);
    swr_write8(fd, dev, (uint16_t)(sb1 + 0), 0x01); /* DP1_CHANNELEN: ch0 (ADC1) */
    swr_write8(fd, dev, (uint16_t)(sb1 + 2), 0x01); /* SI=1 */
    swr_write8(fd, dev, (uint16_t)(sb1 + 4), 0x01); /* off1=1 */
    swr_write8(fd, dev, (uint16_t)(sb1 + 5), 0x00); /* off2=0 */
    uint16_t sb2 = (uint16_t)(0x0220u + next_bank * 0x10u);
    swr_write8(fd, dev, (uint16_t)(sb2 + 0), 0x03); /* DP2_CHANNELEN: ch0+ch1 (ADC2+ADC3) */
    swr_write8(fd, dev, (uint16_t)(sb2 + 2), 0x01); /* SI=1 */
    swr_write8(fd, dev, (uint16_t)(sb2 + 4), 0x02); /* off1=2 */
    swr_write8(fd, dev, (uint16_t)(sb2 + 5), 0x00); /* off2=0 */

    /* Master DP2 (ADC1, off1=1, SI=1, lane0) and DP3 (ADC2+ADC3, off1=2, SI=1, lane0) on next_bank */
    w32(fd, SWR2_PA + SWRM_MCP_FRAME_CTRL_BANK(next_bank), (1u << 3) | 7u);
    w32(fd, SWR2_PA + SWRM_DPn_BLOCK_CTRL1(2), 0x00);
    w32(fd, SWR2_PA + SWRM_DPn_PORT_HCTRL_BANK(2, next_bank), 0xf0); /* hstop=15, hstart=0 */
    w32(fd, SWR2_PA + SWRM_DPn_PORT_CTRL_BANK(2, next_bank), (1u << 24) | (1u << 8) | 1u);
    w32(fd, SWR2_PA + SWRM_DPn_BLOCK_CTRL1(3), 0x00);
    w32(fd, SWR2_PA + SWRM_DPn_PORT_HCTRL_BANK(3, next_bank), 0xf0);
    w32(fd, SWR2_PA + SWRM_DPn_PORT_CTRL_BANK(3, next_bank), (3u << 24) | (2u << 8) | 1u);

    /* Broadcast SCP_FRAMECTRL_B{next_bank} to trigger synchronized bank switch! */
    uint16_t sw_reg = next_bank ? 0x0070u : 0x0060u;
    swr_write8(fd, 0x0f, sw_reg, 0x0fu);
    usleep(20000);
    r32(fd, SWR2_PA + SWRM_MCP_STATUS, &mcp_st);
    printf("  After bank switch (reg=0x%04x): mcp_st=0x%08x (bank=%u)\n", sw_reg, mcp_st, mcp_st & 1u);

    close(fd);
    return 0;
}
