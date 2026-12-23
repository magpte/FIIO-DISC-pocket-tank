/* display_port.c - DISC display port: pushes the renderer's TANK_W x TANK_H
 * (466 x 466, RGB565) frame to the 360 x 360 32-bpp framebuffer (/dev/fb0):
 * scaled 360/466 and turned 180 degrees (the DISC's panel is mounted upside
 * down against the picture's upright frame, as the wooden_fish reference
 * does with LV_DISP_ROT_180). Double-buffered with FBIOPAN_DISPLAY and
 * FBIO_WAITFORVSYNC when the driver offers two pages; single-page otherwise.
 * Brightness / screen on-off go through libdisc_hw (disc_hw.h). */
#define _GNU_SOURCE
#include "display_port.h"
#include "disc_hw.h"
#include "log.h"
#include "version.h"
#include "tank.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static const char *TAG = "display";

#define PANEL_PX 360
#define TAPS     3                          /* a 1.294x box spans at most 3 source pixels on a side */

static int s_fd = -1;
static uint8_t *s_mem;
static size_t s_map_len;
static struct fb_var_screeninfo s_vi, s_orig;
static struct fb_fix_screeninfo s_fi;
static size_t s_page_bytes;                 /* line_length * yres */
static bool s_db;                           /* double buffering on */
static bool s_vsync_ok;
static int s_disp_page;                     /* page on the glass now */
/* DOWNSAMPLE (466 -> 360): a separable box filter in exact area coverage. Every panel pixel covers
 * TANK_W / PANEL_PX (= 1.294) source pixels in each axis, so it blends 2 or 3 source pixels with
 * fixed weights that sum to 256. The nearest-neighbour map this replaces dropped ~23% of the rows
 * and columns outright (1 px strokes vanished): the horizontal pass runs over every source row into
 * s_hbuf (466 x 360 RGB565, 335 KB), then the vertical pass blends 2-3 rows per panel row straight
 * into the XRGB8888 framebuffer. Both passes fold in the 180-degree turn. */
static uint16_t s_xt[PANEL_PX][TAPS];       /* dest column -> source columns (turned 180), 2 or 3 of them */
static uint8_t  s_xw[PANEL_PX][TAPS];       /* their weights, /256 */
static uint16_t s_yt[PANEL_PX][TAPS];       /* dest row -> source rows (turned 180) */
static uint8_t  s_yw[PANEL_PX][TAPS];
static uint16_t s_hbuf[TANK_H * PANEL_PX];  /* horizontally filtered source rows */
static bool s_first_flush = true;
static int s_flush_count;
static int64_t s_flush_us_total;
static uint8_t s_bright = 0xFF;
static bool s_screen_off;
static int s_red_off = 16, s_green_off = 8, s_blue_off = 0, s_alpha_off = 24, s_alpha_val = 0xFF;

uint8_t display_port_brightness(void) { return s_bright; }

static bool wait_vsync(void) {
    if (!s_vsync_ok) return false;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint64_t after = (uint64_t)now.tv_sec * 1000000000ULL + (uint64_t)now.tv_nsec;
    for (int i = 0; i < 64; i++) {
        uint64_t ts = 0;
        int ret;
        do { ret = ioctl(s_fd, FBIO_WAITFORVSYNC, &ts); } while (ret < 0 && errno == EINTR);
        if (ret < 0) return false;
        if (ts <= after) continue;           /* a queued event from before this pan */
        return true;
    }
    return false;
}

/* One axis of the box filter: panel index d covers the source interval [(d*SRC), (d+1)*SRC) / PANEL_PX.
 * Collects the 2-3 source pixels it overlaps with area weights (/256, summing to exactly 256), with
 * the 180-degree turn folded in (source index SRC-1-j). Unused slots repeat the last tap at weight 0. */
static void build_taps(uint16_t (*tap)[3], uint8_t (*wt)[3], int src_len) {
    for (int d = 0; d < PANEL_PX; d++) {
        const int lo = d * src_len, hi = (d + 1) * src_len;
        int j = lo / PANEL_PX, k = 0, wsum = 0, wmax = 0, imax = 0;
        for (; k < TAPS && j < src_len; j++) {
            int a = j * PANEL_PX, b = a + PANEL_PX;
            int c0 = a > lo ? a : lo, c1 = b < hi ? b : hi;
            if (c1 <= c0) continue;
            int w = ((c1 - c0) * 256 + src_len / 2) / src_len;
            if (w < 1) w = 1;
            tap[d][k] = (uint16_t)(src_len - 1 - j);
            wt[d][k] = (uint8_t)w;
            wsum += w;
            if (w > wmax) { wmax = w; imax = k; }
            k++;
        }
        if (k == 0) {                        /* cannot happen with a 1.294x ratio; keep a safe entry anyway */
            tap[d][0] = (uint16_t)(src_len - 1 - lo / PANEL_PX); wt[d][0] = 255; k = 1; wsum = 255; imax = 0;
        }
        int diff = 256 - wsum;               /* rounding: put the 1-2 unit residue on the heaviest tap */
        if (diff) {
            int w = (int)wt[d][imax] + diff;
            if (w < 0) w = 0;
            if (w > 255) w = 255;
            wt[d][imax] = (uint8_t)w;
        }
        for (int q = k; q < TAPS; q++) { tap[d][q] = tap[d][k - 1]; wt[d][q] = 0; }
    }
}

bool display_port_init(void) {
    s_fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (s_fd < 0) { LOGE(TAG, "open /dev/fb0: %s", strerror(errno)); return false; }
    if (ioctl(s_fd, FBIOGET_VSCREENINFO, &s_orig) < 0) { LOGE(TAG, "FBIOGET_VSCREENINFO: %s", strerror(errno)); close(s_fd); s_fd = -1; return false; }
    if (ioctl(s_fd, FBIOGET_FSCREENINFO, &s_fi) < 0) { LOGE(TAG, "FBIOGET_FSCREENINFO: %s", strerror(errno)); close(s_fd); s_fd = -1; return false; }
    s_vi = s_orig;
    s_page_bytes = (size_t)s_fi.line_length * s_vi.yres;
    LOGI(TAG, "fb0 %ux%u virtual %ux%u bpp %u line %u smem %u (page %u B) rgbf %u/%u/%u",
         s_vi.xres, s_vi.yres, s_vi.xres_virtual, s_vi.yres_virtual, s_vi.bits_per_pixel, s_fi.line_length,
         (unsigned)s_fi.smem_len, (unsigned)s_page_bytes, s_vi.red.length, s_vi.green.length, s_vi.blue.length);
    if (s_vi.xres != PANEL_PX || s_vi.yres != PANEL_PX || s_vi.bits_per_pixel != 32 || s_fi.line_length < PANEL_PX * 4u * 0u + PANEL_PX * 4u) {
        LOGE(TAG, "unexpected framebuffer geometry: need 360x360 32-bpp (got %ux%u %u)", s_vi.xres, s_vi.yres, s_vi.bits_per_pixel);
        close(s_fd); s_fd = -1; return false;
    }
    if (s_vi.red.offset < 32 && s_vi.blue.offset < 32 && s_vi.green.offset < 32) {
        s_red_off = (int)s_vi.red.offset; s_green_off = (int)s_vi.green.offset; s_blue_off = (int)s_vi.blue.offset;
    }
    if (s_vi.transp.length && s_vi.transp.offset < 32) {
        s_alpha_off = (int)s_vi.transp.offset;
        s_alpha_val = (1 << s_vi.transp.length) - 1;
    } else { s_alpha_off = 24; s_alpha_val = 0xFF; }
    size_t want = (s_fi.smem_len >= 2 * s_page_bytes) ? 2 * s_page_bytes : s_page_bytes;
    s_map_len = s_fi.smem_len;
    s_mem = mmap(NULL, s_map_len, PROT_READ | PROT_WRITE, MAP_SHARED, s_fd, 0);
    if (s_mem == MAP_FAILED) { LOGE(TAG, "mmap fb: %s", strerror(errno)); s_mem = NULL; close(s_fd); s_fd = -1; return false; }
    (void)want;
    s_db = s_vi.yres_virtual >= 2 * s_vi.yres && s_fi.smem_len >= 2 * s_page_bytes;
    /* black both pages, page 0 showing */
    memset(s_mem, 0, s_db ? 2 * s_page_bytes : s_page_bytes);
    s_vi.yoffset = 0; s_vi.xoffset = 0;
    if (ioctl(s_fd, FBIOPAN_DISPLAY, &s_vi) == 0 && s_db) {
        s_vsync_ok = wait_vsync();
        if (!s_vsync_ok) { LOGW(TAG, "FBIO_WAITFORVSYNC unavailable/failed (%s): double buffering off, drawing to page 0", strerror(errno)); s_db = false; }
    } else s_db = false;
    s_disp_page = 0;
    build_taps(s_xt, s_xw, TANK_W);
    build_taps(s_yt, s_yw, TANK_H);
    LOGI(TAG, "display_port_init ok: %s, %s", s_db ? "double buffered (FBIOPAN + vsync)" : "single page",
         "466x466 RGB565 -> 360x360 XRGB8888, box-filtered downscale, turned 180");
    return true;
}

void display_port_flush(const uint16_t *fb) {
    if (!fb || !s_mem || s_fd < 0) return;
    if (s_screen_off) return;                 /* the panel is off: keep the buffer for the wake */
    int64_t t0 = 0;
    if (s_first_flush) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); t0 = (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000; }
    int render_page = s_db ? (s_disp_page ^ 1) : 0;
    uint8_t *dst_page = s_mem + (size_t)render_page * s_page_bytes;
    /* pass 1: horizontal box filter, every source row -> 360 RGB565 columns */
    for (int sy = 0; sy < TANK_H; sy++) {
        const uint16_t *src = fb + (size_t)sy * TANK_W;
        uint16_t *row = s_hbuf + (size_t)sy * PANEL_PX;
        for (int x = 0; x < PANEL_PX; x++) {
            const uint16_t c0 = src[s_xt[x][0]], c1 = src[s_xt[x][1]], c2 = src[s_xt[x][2]];
            const uint32_t w0 = s_xw[x][0], w1 = s_xw[x][1], w2 = s_xw[x][2];
            uint32_t r = ((((c0 >> 11) & 31u) * w0 + ((c1 >> 11) & 31u) * w1 + ((c2 >> 11) & 31u) * w2 + 128u) >> 8);
            uint32_t g = ((((c0 >> 5) & 63u) * w0 + ((c1 >> 5) & 63u) * w1 + ((c2 >> 5) & 63u) * w2 + 128u) >> 8);
            uint32_t b = (((c0 & 31u) * w0 + (c1 & 31u) * w1 + (c2 & 31u) * w2 + 128u) >> 8);
            row[x] = (uint16_t)((r << 11) | (g << 5) | b);
        }
    }
    /* pass 2: vertical box filter straight into XRGB8888 (2-3 rows per panel row) */
    for (int y = 0; y < PANEL_PX; y++) {
        const uint16_t *r0 = s_hbuf + (size_t)s_yt[y][0] * PANEL_PX;
        const uint16_t *r1 = s_hbuf + (size_t)s_yt[y][1] * PANEL_PX;
        const uint16_t *r2 = s_hbuf + (size_t)s_yt[y][2] * PANEL_PX;
        const uint32_t w0 = s_yw[y][0], w1 = s_yw[y][1], w2 = s_yw[y][2];
        uint32_t *dst = (uint32_t *)(dst_page + (size_t)y * s_fi.line_length);
        for (int x = 0; x < PANEL_PX; x++) {
            const uint16_t c0 = r0[x], c1 = r1[x], c2 = r2[x];
            uint32_t r = ((((c0 >> 11) & 31u) * w0 + ((c1 >> 11) & 31u) * w1 + ((c2 >> 11) & 31u) * w2 + 128u) >> 8);
            uint32_t g = ((((c0 >> 5) & 63u) * w0 + ((c1 >> 5) & 63u) * w1 + ((c2 >> 5) & 63u) * w2 + 128u) >> 8);
            uint32_t b = (((c0 & 31u) * w0 + (c1 & 31u) * w1 + (c2 & 31u) * w2 + 128u) >> 8);
            r = (r << 3) | (r >> 2);
            g = (g << 2) | (g >> 4);
            b = (b << 3) | (b >> 2);
            dst[x] = (r << s_red_off) | (g << s_green_off) | (b << s_blue_off) | ((uint32_t)s_alpha_val << s_alpha_off);
        }
    }
    if (s_db) {
        s_vi.yoffset = (uint32_t)(render_page * PANEL_PX);
        s_vi.xoffset = 0;
        if (ioctl(s_fd, FBIOPAN_DISPLAY, &s_vi) < 0) LOGW(TAG, "FBIOPAN_DISPLAY: %s", strerror(errno));
        if (!wait_vsync()) LOGW(TAG, "vsync wait failed: %s", strerror(errno));
        s_disp_page = render_page;
    }
    if (s_first_flush) {
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        int64_t t1 = (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
        LOGI(TAG, "first frame on the glass in %.1f ms (%s)", (t1 - t0) / 1000.0, s_db ? "page flip" : "in place");
        s_first_flush = false;
    }
    s_flush_count++;
}

/* DISC is not the Waveshare board: no async flush, always the plain one. */
void display_port_flush_prof(int64_t *wait_us, int64_t *send_us) { if (wait_us) *wait_us = 0; if (send_us) *send_us = 0; }
bool display_port_flush_async(const uint16_t *fb, void (*done)(const uint16_t *fb, void *arg), void *arg) { (void)fb; (void)done; (void)arg; return false; }
void display_port_flush_wait(const uint16_t *fb) { (void)fb; }
void display_port_flush_async_prof(int64_t *task_us, int *frames, int64_t *copy_us) { if (task_us) *task_us = 0; if (frames) *frames = 0; if (copy_us) *copy_us = 0; }

/* ---- screen power / brightness (libdisc_hw) ---- */
void display_port_sleep(void) {
    if (s_screen_off) return;
    int tr = disc_hw_touch_set_awake(0);
    if (tr != 0) { LOGW(TAG, "touch sleep failed (%d): screen left on", tr); return; }
    int r = disc_hw_screen_set(0);
    if (r != 0) { LOGW(TAG, "screen off failed (%d): waking touch back", r); disc_hw_touch_set_awake(1); return; }
    s_screen_off = true;
    LOGI(TAG, "screen off");
}

void display_port_wake(void) {
    unsigned pct = (unsigned)s_bright * 100u / 255u;
    if (pct < 1) pct = 1;
    if (pct > 100) pct = 100;
    if (s_screen_off) {
        int r = disc_hw_screen_set(pct);
        if (r != 0) { LOGW(TAG, "screen on failed (%d)", r); return; }
        s_screen_off = false;
        int tr = disc_hw_touch_set_awake(1);
        if (tr != 0) LOGW(TAG, "touch wake failed (%d)", tr);
        LOGI(TAG, "screen on at %u%%", pct);
    } else {
        disc_hw_screen_set(pct);
    }
}

bool pt_screen_is_off(void) { return s_screen_off; }

void display_port_set_brightness(uint8_t level) {
    if (level == s_bright) return;
    s_bright = level;
    if (s_screen_off) return;
    unsigned pct = (unsigned)level * 100u / 255u;
    if (pct < 1) pct = 1;
    if (pct > 100) pct = 100;
    int r = disc_hw_screen_set(pct);
    LOGD(TAG, "brightness level %u -> %u%% (disc_hw_screen_set %d)", level, pct, r);
}

void display_port_shutdown(void) {
    if (s_mem && s_mem != MAP_FAILED) { munmap(s_mem, s_map_len); s_mem = NULL; }
    if (s_fd >= 0) {
        ioctl(s_fd, FBIOPAN_DISPLAY, &s_orig);   /* restore the page the app found */
        close(s_fd);
        s_fd = -1;
    }
    LOGI(TAG, "display closed (%d frames flushed)", s_flush_count);
}

/* ---- panel identity / quirks (not this board) ---- */
void display_port_set_inverted(bool inverted) { (void)inverted; }
void display_port_set_quarter(int q) { (void)q; }
bool display_port_quarters(void) { return false; }
void display_port_side_tune(int madctl, int gx, int gy) { (void)madctl; (void)gx; (void)gy; }
void display_port_side_info(int *madctl, int *gx, int *gy, bool *on) { if (madctl) *madctl = 0; if (gx) *gx = 0; if (gy) *gy = 0; if (on) *on = false; }
void display_port_probe(bool on) { (void)on; }
bool display_port_panel_power_check(void) { return false; }
uint32_t display_port_panel_heals(void) { return 0; }
int  display_port_boot_reg90(void) { return -1; }
bool display_port_panel_up(void) { return true; }
bool display_port_board_back(void) { return false; }
void display_port_panel_rail_test_off(void) {}
void display_port_deep_sleep_pins(bool tp_awake_high) { (void)tp_awake_high; }
void display_port_deep_sleep_bus(void) {}
void display_port_deep_standby(void) {}
bool board_has_expander(void) { return false; }
uint8_t board_es7210_addr(void) { return 0; }
void board_sd_select(bool on) { (void)on; }
bool board_is_round(void) { return true; }
bool board_is_175(void) { return false; }
bool board_is_watch(void) { return false; }
bool board_is_square(void) { return false; }
bool board_is_v2(void) { return false; }
bool board_port_probed(void) { return true; }
void display_port_set_madctl(uint8_t v) { (void)v; }
uint8_t display_port_madctl(void) { return 0; }
int  board_pwr_sense_pin(void) { return -1; }
void display_port_frame_origin(int *px, int *py) { if (px) *px = 0; if (py) *py = 0; }
void display_port_set_view(int view) { (void)view; }
int  display_port_view(void) { return DISPLAY_VIEW_FULL; }
const char *board_port_hw(void) { return PT_BOARD; }

/* Panel -> upright tank space (the touch port turns it by the picture's q
 * after this and its calibration). The shared touch port expects a 466 px
 * panel report; the fake CST9217 already handed it px = round(evdev * 466/360)
 * in the display's frame, so this only undoes the port's own round-board
 * y calibration (CAL_R_Y_GAIN 1.059, CAL_R_Y_OFF 13; the bias is set to
 * -CAL_LAND by main so the landing shift cancels). */
void display_port_panel_to_tank(int px, int py, float *tx, float *ty) {
    if (tx) *tx = (float)px;
    if (ty) *ty = (float)py * 1.059f - 13.0f + 0.5f;
}
