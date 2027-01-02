#include "fbdev.h"
#include "fbdev_msa.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#ifndef FBDEV_PATH
#define FBDEV_PATH "/dev/fb0"
#endif

#define DISC_FB_W 360
#define DISC_FB_H 360
#define DISC_FB_PIXELS (DISC_FB_W * DISC_FB_H)
#define DISC_FB_STRIDE (DISC_FB_W * 4)
#define DISC_FB_BYTES (DISC_FB_PIXELS * 4)

static struct fb_var_screeninfo vinfo;
static struct fb_fix_screeninfo finfo;
static char *fbp = NULL;
static long screensize = 0;
static long db_visible_size = 0;
static int fbfd = -1;
static int double_buf_enabled = 0;
static int db_render_idx = 1;
static int db_disp_idx = 0;
static int db_sync_failed = 0;
static uint8_t display_enable_flag = 1;

/* Cached RAM shadow buffer + dirty-row tracking to eliminate uncached fb0->fb0 reads. */
static uint32_t fb_shadow[DISC_FB_PIXELS] __attribute__((aligned(64)));
static int cur_dirty_y1 = DISC_FB_H;
static int cur_dirty_y2 = -1;
static int prev_dirty_y1 = 0;
static int prev_dirty_y2 = DISC_FB_H - 1;
static int page_full_dirty[2] = {1, 1};

static int fbdev_wait_vsync(void)
{
    /* Ingenic V12 returns a u64 CLOCK_MONOTONIC timestamp, not an int.
     * Ignore queued events from before this wait so the newly submitted
     * page is confirmed on a fresh frame boundary before reuse. */
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return -1;
    uint64_t after = (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
    for (int i = 0; i < 64; ++i) {
        uint64_t timestamp = 0;
        int ret;
        do {
            ret = ioctl(fbfd, FBIO_WAITFORVSYNC, &timestamp);
        } while (ret < 0 && errno == EINTR);
        if (ret < 0)
            return -1;
        if (timestamp <= after)
            continue;
        return 0;
    }
    errno = EIO;
    return -1;
}

void fbdev_mark_all_dirty(void)
{
    page_full_dirty[0] = 1;
    page_full_dirty[1] = 1;
}

void fbdev_init(void)
{
    fbfd = open(FBDEV_PATH, O_RDWR | O_CLOEXEC);
    if (fbfd == -1) {
        perror("Error: cannot open framebuffer device");
        return;
    }
    if (ioctl(fbfd, FBIOGET_FSCREENINFO, &finfo) == -1) {
        perror("Error reading fixed information");
        close(fbfd);
        fbfd = -1;
        return;
    }
    if (ioctl(fbfd, FBIOGET_VSCREENINFO, &vinfo) == -1) {
        perror("Error reading variable information");
        close(fbfd);
        fbfd = -1;
        return;
    }
    if (vinfo.xres != DISC_FB_W || vinfo.yres != DISC_FB_H ||
        vinfo.bits_per_pixel != 32 || finfo.line_length != DISC_FB_STRIDE) {
        fprintf(stderr, "fbdev_disc: expected 360x360x32 (stride=1440), got %ux%ux%u (stride=%u)\n",
                vinfo.xres, vinfo.yres, vinfo.bits_per_pixel, finfo.line_length);
        close(fbfd);
        fbfd = -1;
        return;
    }

    db_visible_size = (long)DISC_FB_BYTES;
    double_buf_enabled = 0;
    db_sync_failed = 0;
    memset(fb_shadow, 0, sizeof(fb_shadow));
    cur_dirty_y1 = DISC_FB_H;
    cur_dirty_y2 = -1;
    prev_dirty_y1 = 0;
    prev_dirty_y2 = DISC_FB_H - 1;
    page_full_dirty[0] = 1;
    page_full_dirty[1] = 1;

    if (finfo.smem_len >= (uint32_t)(2 * DISC_FB_BYTES) &&
        vinfo.yres_virtual >= (uint32_t)(2 * DISC_FB_H)) {
        screensize = 2L * DISC_FB_BYTES;
        fbp = (char *)mmap(0, (size_t)screensize, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
        if ((intptr_t)fbp != -1) {
            memset(fbp, 0, (size_t)screensize);
            db_render_idx = 1;
            db_disp_idx = 0;
            vinfo.xoffset = 0;
            vinfo.yoffset = 0;
            if (ioctl(fbfd, FBIOPAN_DISPLAY, &vinfo) == 0 && fbdev_wait_vsync() == 0) {
                double_buf_enabled = 1;
                page_full_dirty[0] = 0;
                page_full_dirty[1] = 0;
                prev_dirty_y1 = DISC_FB_H;
                prev_dirty_y2 = -1;
                printf("fbdev_disc: shadow+dirty-row double buffering ready (msa=%d).\n",
                       fbdev_msa_available());
                return;
            }
            perror("fbdev_disc: initial page flip failed");
            munmap(fbp, (size_t)screensize);
            fbp = NULL;
        } else {
            perror("fbdev_disc: mmap failed");
            fbp = NULL;
        }
    } else {
        fprintf(stderr, "fbdev_disc: double buffering unavailable (smem_len=%u yres_virtual=%u)\n",
                finfo.smem_len, vinfo.yres_virtual);
    }

    close(fbfd);
    fbfd = -1;
}

bool fbdev_is_ready(void)
{
    return fbfd >= 0 && fbp != NULL && fbp != MAP_FAILED &&
           double_buf_enabled && !db_sync_failed;
}

void fbdev_exit(void)
{
    if (fbp != NULL && fbp != MAP_FAILED)
        munmap(fbp, (size_t)screensize);
    if (fbfd >= 0)
        close(fbfd);
    fbp = NULL;
    fbfd = -1;
    double_buf_enabled = 0;
}

void set_fbdev_enable_flag(int enable)
{
    display_enable_flag = (uint8_t)(enable ? 1 : 0);
}

void fbdev_flush(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_p)
{
    if (display_enable_flag == 0 || !fbdev_is_ready()) {
        lv_disp_flush_ready(drv);
        return;
    }

    if (area->x2 < 0 || area->y2 < 0 ||
        area->x1 >= DISC_FB_W || area->y1 >= DISC_FB_H) {
        if (lv_disp_flush_is_last(drv)) {
            cur_dirty_y1 = DISC_FB_H;
            cur_dirty_y2 = -1;
        }
        lv_disp_flush_ready(drv);
        return;
    }

    int32_t act_x1 = (area->x1 < 0) ? 0 : area->x1;
    int32_t act_y1 = (area->y1 < 0) ? 0 : area->y1;
    int32_t act_x2 = (area->x2 >= DISC_FB_W) ? (DISC_FB_W - 1) : area->x2;
    int32_t act_y2 = (area->y2 >= DISC_FB_H) ? (DISC_FB_H - 1) : area->y2;

    int width = (int)(act_x2 - act_x1 + 1);
    int height = (int)(act_y2 - act_y1 + 1);
    int src_stride = (int)(area->x2 - area->x1 + 1);
    const uint32_t *src = (const uint32_t *)color_p +
                          (size_t)(act_y1 - area->y1) * (size_t)src_stride +
                          (size_t)(act_x1 - area->x1);
    uint32_t *dst = fb_shadow + (size_t)act_y1 * DISC_FB_W + (size_t)act_x1;
    size_t row_bytes = (size_t)width * sizeof(uint32_t);

    /* Stage 3: copy LVGL render area into cached RAM shadow (never read /dev/fb0). */
    if (width == DISC_FB_W && src_stride == DISC_FB_W) {
        memcpy(dst, src, row_bytes * (size_t)height);
    } else {
        for (int y = 0; y < height; ++y) {
            memcpy(dst, src, row_bytes);
            dst += DISC_FB_W;
            src += src_stride;
        }
    }

    if (act_y1 < cur_dirty_y1)
        cur_dirty_y1 = (int)act_y1;
    if (act_y2 > cur_dirty_y2)
        cur_dirty_y2 = (int)act_y2;

    if (lv_disp_flush_is_last(drv)) {
        int sync_y1, sync_y2;
        if (page_full_dirty[db_render_idx]) {
            sync_y1 = 0;
            sync_y2 = DISC_FB_H - 1;
            page_full_dirty[db_render_idx] = 0;
        } else {
            sync_y1 = cur_dirty_y1;
            sync_y2 = cur_dirty_y2;
            if (prev_dirty_y1 <= prev_dirty_y2) {
                if (prev_dirty_y1 < sync_y1)
                    sync_y1 = prev_dirty_y1;
                if (prev_dirty_y2 > sync_y2)
                    sync_y2 = prev_dirty_y2;
            }
        }

        if (sync_y1 < 0)
            sync_y1 = 0;
        if (sync_y2 >= DISC_FB_H)
            sync_y2 = DISC_FB_H - 1;

        if (sync_y1 <= sync_y2) {
            uint8_t *fb_back = (uint8_t *)(fbp + (size_t)db_render_idx * (size_t)db_visible_size);
            size_t rows = (size_t)(sync_y2 - sync_y1 + 1);
            if (drv->rotated == LV_DISP_ROT_180 && !drv->sw_rotate) {
                const uint32_t *s32 = fb_shadow + (size_t)sync_y1 * DISC_FB_W;
                uint32_t *d32 = (uint32_t *)fb_back + (size_t)(DISC_FB_H - 1 - sync_y2) * DISC_FB_W;
                size_t npix = rows * DISC_FB_W;
                if (fbdev_msa_available()) {
                    fbdev_msa_rot180_pixels(d32, s32, npix);
                } else {
                    for (size_t i = 0; i < npix; ++i)
                        d32[npix - 1U - i] = s32[i];
                }
            } else {
                const uint8_t *sb = (const uint8_t *)(fb_shadow + (size_t)sync_y1 * DISC_FB_W);
                uint8_t *db = fb_back + (size_t)sync_y1 * DISC_FB_STRIDE;
                size_t nbytes = rows * DISC_FB_STRIDE;
                if (fbdev_msa_available())
                    fbdev_msa_copy_bytes(db, sb, nbytes);
                else
                    memcpy(db, sb, nbytes);
            }
        }

        vinfo.xoffset = 0;
        vinfo.yoffset = (uint32_t)db_render_idx * (uint32_t)DISC_FB_H;
        if (ioctl(fbfd, FBIOPAN_DISPLAY, &vinfo) < 0 || fbdev_wait_vsync() != 0) {
            perror("fbdev_disc: page flip failed; stop flushing until restart");
            db_sync_failed = 1;
        } else {
            db_disp_idx = db_render_idx;
            db_render_idx = 1 - db_render_idx;
            prev_dirty_y1 = cur_dirty_y1;
            prev_dirty_y2 = cur_dirty_y2;
        }
        cur_dirty_y1 = DISC_FB_H;
        cur_dirty_y2 = -1;
    }

    lv_disp_flush_ready(drv);
}

void fbdev_get_sizes(uint32_t *width, uint32_t *height)
{
    if (width)
        *width = vinfo.xres;
    if (height)
        *height = vinfo.yres;
}
