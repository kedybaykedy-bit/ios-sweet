#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define SP_CORE_PA  0x0c440000ull
#define SP_CFG_PA   0x0c40a000ull
#define SP_CHNL_PA  0x0c600000ull
#define SP_OBS_PA   0x0e600000ull

#define FLASH_PPID  0x05d3u /* PM6150L SID 5, peripheral 0xd3 */

static int pmem_r32(int fd, uint64_t pa, uint32_t *out) {
    return pread(fd, out, 4, (off_t)pa) == 4 ? 0 : -1;
}

static int pmem_w32(int fd, uint64_t pa, uint32_t val) {
    return pwrite(fd, &val, 4, (off_t)pa) == 4 ? 0 : -1;
}

static int find_flash_apid(int fd, uint32_t *out_apid) {
    /* First check expected APID 266, then scan 0..511 */
    uint32_t v = 0;
    if (pmem_r32(fd, SP_CORE_PA + 0x900 + 4 * 266, &v) == 0 && ((v >> 8) & 0xfff) == FLASH_PPID) {
        *out_apid = 266;
        return 0;
    }
    for (uint32_t apid = 0; apid < 512; apid++) {
        if (pmem_r32(fd, SP_CORE_PA + 0x900 + 4 * apid, &v) != 0)
            return -1;
        if (((v >> 8) & 0xfff) == FLASH_PPID) {
            *out_apid = apid;
            return 0;
        }
    }
    return -1;
}

static int check_owner_ee0(int fd, uint32_t apid) {
    uint32_t v = 0;
    if (pmem_r32(fd, SP_CFG_PA + 0x700 + 4 * apid, &v) != 0)
        return -1;
    uint32_t owner = v & 7u;
    if (owner != 0) {
        fprintf(stderr, "REFUSING: APID %u owned by EE %u (not 0)\n", apid, owner);
        return -1;
    }
    return 0;
}

static int spmi_read(int fd, uint32_t apid, uint8_t reg, uint8_t *out) {
    uint64_t base = SP_OBS_PA + 0x80ull * apid;
    uint32_t cmd = (1u << 27) | ((uint32_t)reg << 4); /* EXT_READL, BC=0 */
    if (pmem_w32(fd, base + 0x00, cmd) != 0)
        return -1;
    for (int i = 0; i < 1000; i++) {
        uint32_t st = 0;
        if (pmem_r32(fd, base + 0x08, &st) != 0)
            return -1;
        if (st & 1u) {
            if (st & 0x0eu) {
                fprintf(stderr, "spmi_read reg 0x%02x err status=0x%x\n", reg, st);
                return -1;
            }
            uint32_t rd = 0;
            if (pmem_r32(fd, base + 0x18, &rd) != 0)
                return -1;
            *out = (uint8_t)(rd & 0xffu);
            return 0;
        }
        usleep(10);
    }
    fprintf(stderr, "spmi_read reg 0x%02x timeout\n", reg);
    return -1;
}

static int spmi_write(int fd, uint32_t apid, uint8_t reg, uint8_t val) {
    uint64_t base = SP_CHNL_PA + 0x10000ull * apid;
    if (pmem_w32(fd, base + 0x10, (uint32_t)val) != 0) /* WDATA0 */
        return -1;
    uint32_t cmd = ((uint32_t)reg << 4); /* EXT_WRITEL (opcode 0), BC=0 */
    if (pmem_w32(fd, base + 0x00, cmd) != 0)
        return -1;
    for (int i = 0; i < 1000; i++) {
        uint32_t st = 0;
        if (pmem_r32(fd, base + 0x08, &st) != 0)
            return -1;
        if (st & 1u) {
            if (st & 0x0eu) {
                fprintf(stderr, "spmi_write reg 0x%02x=0x%02x err status=0x%x\n", reg, val, st);
                return -1;
            }
            return 0;
        }
        usleep(10);
    }
    fprintf(stderr, "spmi_write reg 0x%02x timeout\n", reg);
    return -1;
}

static void dump_regs(int fd, uint32_t apid) {
    static const uint8_t regs[] = {
        0x04, 0x05, 0x08, 0x09, 0x10,
        0x40, 0x41, 0x43, 0x44, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x4c, 0x4d
    };
    printf("PM6150L flash_led@d300 (APID %u):\n", apid);
    for (size_t i = 0; i < sizeof(regs); i++) {
        uint8_t v = 0;
        if (spmi_read(fd, apid, regs[i], &v) == 0)
            printf("  0x%02x = 0x%02x\n", regs[i], v);
    }
}

static int torch_off(int fd, uint32_t apid) {
    int rc = 0;
    rc |= spmi_write(fd, apid, 0x4c, 0x00); /* EN_LED_CTRL = 0 */
    rc |= spmi_write(fd, apid, 0x46, 0x00); /* MOD_CTRL = 0 */
    rc |= spmi_write(fd, apid, 0x43, 0x00); /* LED1 TGR_CURRENT = 0 */
    rc |= spmi_write(fd, apid, 0x44, 0x00); /* LED2 TGR_CURRENT = 0 */
    return rc;
}

static int torch_on(int fd, uint32_t apid, uint8_t code) {
    if (code > 23) code = 23; /* max 300 mA/LED */
    int rc = 0;
    rc |= spmi_write(fd, apid, 0x47, 0x00); /* IRES = 12.5 mA/step */
    rc |= spmi_write(fd, apid, 0x49, 0x00); /* LED1 STROBE_CTRL = SW */
    rc |= spmi_write(fd, apid, 0x4a, 0x00); /* LED2 STROBE_CTRL = SW */
    rc |= spmi_write(fd, apid, 0x43, code); /* LED1 TGR_CURRENT */
    rc |= spmi_write(fd, apid, 0x44, code); /* LED2 TGR_CURRENT */
    rc |= spmi_write(fd, apid, 0x40, 0x13); /* LED1 SAFETY_TMR disabled */
    rc |= spmi_write(fd, apid, 0x41, 0x13); /* LED2 SAFETY_TMR disabled */
    rc |= spmi_write(fd, apid, 0x46, 0x80); /* MOD_CTRL enable */
    usleep(500);
    rc |= spmi_write(fd, apid, 0x4c, 0x03); /* EN_LED_CTRL LED1+LED2 */
    return rc;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s dump | off | test | <0..4|0.0..1.0>\n", argv[0]);
        return 2;
    }
    int fd = open("/dev/pmem", O_RDWR);
    if (fd < 0) {
        perror("/dev/pmem");
        return 1;
    }
    uint32_t apid = 0;
    if (find_flash_apid(fd, &apid) != 0) {
        fprintf(stderr, "flash_led@d300 APID not found\n");
        close(fd);
        return 1;
    }
    if (check_owner_ee0(fd, apid) != 0) {
        close(fd);
        return 1;
    }

    if (strcmp(argv[1], "dump") == 0) {
        dump_regs(fd, apid);
    } else if (strcmp(argv[1], "off") == 0 || strcmp(argv[1], "0") == 0) {
        if (torch_off(fd, apid) != 0) return 1;
        printf("torch off\n");
    } else if (strcmp(argv[1], "test") == 0) {
        printf("torch test: ON (code=5, ~75mA/LED) for 3s...\n");
        if (torch_on(fd, apid, 5) != 0) return 1;
        usleep(200000);
        uint8_t s1 = 0, s2 = 0, en = 0;
        spmi_read(fd, apid, 0x08, &s1);
        spmi_read(fd, apid, 0x09, &s2);
        spmi_read(fd, apid, 0x4c, &en);
        printf("  while ON: STATUS1=0x%02x STATUS2=0x%02x EN=0x%02x\n", s1, s2, en);
        sleep(3);
        torch_off(fd, apid);
        printf("torch test: OFF\n");
    } else {
        double v = strtod(argv[1], NULL);
        if (v <= 0.0) {
            torch_off(fd, apid);
            printf("torch off\n");
        } else {
            /* Accept either 0.01..1.0 (normalized) or 1..4 (iOS steps) */
            double norm = (v > 1.0) ? (v / 4.0) : v;
            if (norm > 1.0) norm = 1.0;
            uint8_t code = (uint8_t)(norm * 23.0 + 0.5);
            if (code < 2) code = 2;
            if (torch_on(fd, apid, code) != 0) return 1;
            printf("torch on (code=%u, ~%.0fmA/LED)\n", code, (code + 1) * 12.5);
        }
    }
    close(fd);
    return 0;
}
