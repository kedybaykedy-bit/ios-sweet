#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <unistd.h>

#define SP_CORE_PA              0x0c440000ull
#define SP_CFG_PA               0x0c40a000ull
#define SP_CHNL_PA              0x0c600000ull
#define FLASH_PPID              0x05d3u
#define SOCK_PATH               "/var/tmp/sweet-torch.sock"
#define BL_STATE_PATH           "/var/local/sweet-brightness"

#define SWEET_DSI0_PA           0x0ae94000ull
#define DSI_REG_CTRL            0x004
#define DSI_REG_DMA_CTRL        0x03c
#define DSI_REG_DMA_LENGTH      0x04c
#define DSI_REG_DMA_TRIGGER     0x090
#define DSI_REG_INT_CTRL        0x110
#define DSI_REG_TPG_CTRL        0x15c
#define DSI_REG_TPG_DMA_DATA    0x17c
#define DSI_REG_TPG_FIFO_RESET  0x1ec

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

static int pmem_r32(int fd, uint64_t pa, uint32_t *out) {
    return pread(fd, out, 4, (off_t)pa) == 4 ? 0 : -1;
}

static int pmem_w32(int fd, uint64_t pa, uint32_t val) {
    return pwrite(fd, &val, 4, (off_t)pa) == 4 ? 0 : -1;
}

static int find_flash_apid(int fd, uint32_t *out_apid) {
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
    return (v & 7u) == 0 ? 0 : -1;
}

static int spmi_write(int fd, uint32_t apid, uint8_t reg, uint8_t val) {
    uint64_t base = SP_CHNL_PA + 0x10000ull * apid;
    if (pmem_w32(fd, base + 0x10, (uint32_t)val) != 0)
        return -1;
    uint32_t cmd = ((uint32_t)reg << 4);
    if (pmem_w32(fd, base + 0x00, cmd) != 0)
        return -1;
    for (int i = 0; i < 1000; i++) {
        uint32_t st = 0;
        if (pmem_r32(fd, base + 0x08, &st) != 0)
            return -1;
        if (st & 1u)
            return (st & 0x0eu) ? -1 : 0;
        usleep(10);
    }
    return -1;
}

static int torch_set(int fd, uint32_t apid, double level) {
    static int is_on = 0;
    if (level <= 0.005) {
        int rc = 0;
        rc |= spmi_write(fd, apid, 0x4c, 0x00);
        rc |= spmi_write(fd, apid, 0x46, 0x00);
        rc |= spmi_write(fd, apid, 0x43, 0x00);
        rc |= spmi_write(fd, apid, 0x44, 0x00);
        is_on = 0;
        return rc;
    }
    if (level > 1.0) level = 1.0;
    uint8_t code = (uint8_t)(2.0 + level * 21.0 + 0.5);
    if (code > 23) code = 23;
    int rc = 0;
    if (!is_on) {
        rc |= spmi_write(fd, apid, 0x47, 0x00);
        rc |= spmi_write(fd, apid, 0x49, 0x00);
        rc |= spmi_write(fd, apid, 0x4a, 0x00);
        rc |= spmi_write(fd, apid, 0x40, 0x13);
        rc |= spmi_write(fd, apid, 0x41, 0x13);
    }
    rc |= spmi_write(fd, apid, 0x43, code);
    rc |= spmi_write(fd, apid, 0x44, code);
    if (!is_on) {
        rc |= spmi_write(fd, apid, 0x46, 0x80);
        usleep(500);
        rc |= spmi_write(fd, apid, 0x4c, 0x03);
        is_on = 1;
    }
    return rc;
}

static void save_bl(double v) {
    FILE *f = fopen(BL_STATE_PATH, "w");
    if (!f) return;
    fprintf(f, "%.3f\n", v);
    fclose(f);
    chmod(BL_STATE_PATH, 0644);
}

static int backlight_set(int fd, double norm) {
    int dark = 1;
    size_t sz = sizeof(dark);
    if (sysctlbyname("kern.sweet_display_dark", &dark, &sz, NULL, 0) != 0 || dark != 0)
        return -1;

    if (norm < 0.0) norm = 0.0;
    if (norm > 1.0) norm = 1.0;
    uint32_t level = (uint32_t)(24.0 + pow(norm, 1.8) * (2047.0 - 24.0) + 0.5);
    if (level < 24) level = 24;
    if (level > 2047) level = 2047;

    uint32_t ctrl = 0, dma_ctrl = 0, intc = 0;
    if (pmem_r32(fd, SWEET_DSI0_PA + DSI_REG_CTRL, &ctrl) != 0 || (ctrl & 3u) != 3u)
        return -1;
    pmem_r32(fd, SWEET_DSI0_PA + DSI_REG_DMA_CTRL, &dma_ctrl);

    uint32_t words[2] = {
        3u | (0x39u << 16) | (0xc0u << 24),
        0x51u | ((level >> 8) << 8) | ((level & 0xffu) << 16) | (0xffu << 24),
    };
    pmem_w32(fd, SWEET_DSI0_PA + DSI_REG_CTRL, ctrl | (1u << 2));
    pmem_r32(fd, SWEET_DSI0_PA + DSI_REG_INT_CTRL, &intc);
    pmem_w32(fd, SWEET_DSI0_PA + DSI_REG_INT_CTRL, intc | 1u);
    pmem_w32(fd, SWEET_DSI0_PA + DSI_REG_TPG_CTRL, (1u << 1) | (1u << 2) | (3u << 16));
    pmem_w32(fd, SWEET_DSI0_PA + DSI_REG_TPG_DMA_DATA, words[0]);
    pmem_w32(fd, SWEET_DSI0_PA + DSI_REG_TPG_DMA_DATA, words[1]);
    pmem_w32(fd, SWEET_DSI0_PA + DSI_REG_DMA_CTRL,
             (dma_ctrl & ~((1u << 31) | (1u << 30))) | (1u << 26) | (1u << 28));
    pmem_w32(fd, SWEET_DSI0_PA + DSI_REG_DMA_LENGTH, sizeof(words));
    pmem_w32(fd, SWEET_DSI0_PA + DSI_REG_DMA_TRIGGER, 1u);

    int done = 0;
    for (int us = 0; us < 50000; us += 50) {
        pmem_r32(fd, SWEET_DSI0_PA + DSI_REG_INT_CTRL, &intc);
        if (intc & 1u) { done = 1; break; }
        usleep(50);
    }
    if (done) {
        pmem_r32(fd, SWEET_DSI0_PA + DSI_REG_INT_CTRL, &intc);
        pmem_w32(fd, SWEET_DSI0_PA + DSI_REG_INT_CTRL, intc | 1u);
    }
    pmem_w32(fd, SWEET_DSI0_PA + DSI_REG_TPG_CTRL, 0);
    pmem_w32(fd, SWEET_DSI0_PA + DSI_REG_TPG_FIFO_RESET, 1);
    usleep(10);
    pmem_w32(fd, SWEET_DSI0_PA + DSI_REG_TPG_FIFO_RESET, 0);
    pmem_w32(fd, SWEET_DSI0_PA + DSI_REG_DMA_CTRL, dma_ctrl);
    if (!(ctrl & (1u << 2))) {
        pmem_r32(fd, SWEET_DSI0_PA + DSI_REG_CTRL, &ctrl);
        pmem_w32(fd, SWEET_DSI0_PA + DSI_REG_CTRL, ctrl & ~(1u << 2));
    }
    return done ? 0 : -1;
}

int main(void) {
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);

    int pmem = open("/dev/pmem", O_RDWR);
    if (pmem < 0) {
        perror("sweet-torchd: /dev/pmem");
        return 1;
    }
    uint32_t apid = 0;
    if (find_flash_apid(pmem, &apid) != 0 || check_owner_ee0(pmem, apid) != 0) {
        fprintf(stderr, "sweet-torchd: flash_led@d300 not accessible\n");
        close(pmem);
        return 1;
    }

    unlink(SOCK_PATH);
    int s = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (s < 0) {
        perror("sweet-torchd: socket");
        close(pmem);
        return 1;
    }
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strncpy(sa.sun_path, SOCK_PATH, sizeof(sa.sun_path) - 1);
    if (bind(s, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        perror("sweet-torchd: bind");
        close(s);
        close(pmem);
        return 1;
    }
    chmod(SOCK_PATH, 0666);

    torch_set(pmem, apid, 0.0);

    /* Pure event-driven loop: ONLY touches DSI0 when the user actively drags the slider! */
    char buf[64];
    while (!g_stop) {
        ssize_t n = recv(s, buf, sizeof(buf) - 1, 0);
        if (n <= 0) {
            if (errno == EINTR) continue;
            break;
        }
        buf[n] = '\0';
        if (buf[0] == 'b' && buf[1] == ' ') {
            double lvl = strtod(buf + 2, NULL);
            if (lvl < 0.0) lvl = 0.0;
            if (lvl > 1.0) lvl = 1.0;
            save_bl(lvl);
            backlight_set(pmem, lvl);
        } else if (buf[0] == 't' && buf[1] == ' ') {
            double lvl = strtod(buf + 2, NULL);
            torch_set(pmem, apid, lvl);
        } else {
            double lvl = strtod(buf, NULL);
            torch_set(pmem, apid, lvl);
        }
    }

    torch_set(pmem, apid, 0.0);
    close(s);
    unlink(SOCK_PATH);
    close(pmem);
    return 0;
}
