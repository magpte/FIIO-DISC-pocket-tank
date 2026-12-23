/* touch_evdev.c - DISC cst816t evdev reader (see touch_evdev.h). */
#define _GNU_SOURCE
#include "touch_evdev.h"
#include "app.h"
#include "log.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PANEL_PX 360

static int s_fd = -1;
static int s_raw_x, s_raw_y;
static int s_min_x, s_max_x = PANEL_PX - 1, s_min_y, s_max_y = PANEL_PX - 1;
static bool s_down, s_touch_key;
static bool s_swap, s_mirror_x, s_mirror_y;
static int s_last_x = -1, s_last_y = -1;
static bool s_last_down;
static char s_name[64];

static bool open_event(int idx) {
    char path[64];
    snprintf(path, sizeof path, "/dev/input/event%d", idx);
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return false;
    char name[256] = { 0 };
    if (ioctl(fd, EVIOCGNAME(sizeof name - 1), name) < 0) name[0] = 0;
    const char *want = getenv("PT_TOUCH_NAME");
    char wantbuf[64];
    if ((!want || !want[0]) && app_cfg_get("touch_name", wantbuf, sizeof wantbuf)) want = wantbuf;
    bool match = false;
    if (want && want[0]) match = strstr(name, want) != NULL;
    else {
        for (char *p = name; *p; p++) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p + 32);
        match = strstr(name, "cst816") != NULL || strstr(name, "cst8") != NULL;
    }
    if (!match) { close(fd); return false; }
    snprintf(s_name, sizeof s_name, "%s", name);
    struct input_absinfo ax, ay;
    if (ioctl(fd, EVIOCGABS(ABS_X), &ax) == 0 && ax.maximum > ax.minimum) { s_min_x = ax.minimum; s_max_x = ax.maximum; }
    if (ioctl(fd, EVIOCGABS(ABS_Y), &ay) == 0 && ay.maximum > ay.minimum) { s_min_y = ay.minimum; s_max_y = ay.maximum; }
    struct input_absinfo mx, my;
    if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &mx) == 0 && mx.maximum > mx.minimum) { s_min_x = mx.minimum; s_max_x = mx.maximum; }
    if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &my) == 0 && my.maximum > my.minimum) { s_min_y = my.minimum; s_max_y = my.maximum; }
    s_fd = fd;
    LOGI("touch", "evdev %s (%s) x %d..%d y %d..%d", path, s_name, s_min_x, s_max_x, s_min_y, s_max_y);
    return true;
}

static bool cfg_or_env_bool(const char *env, const char *key) {
    const char *e = getenv(env);
    if (e && e[0]) return atoi(e) != 0;
    char v[32];
    if (app_cfg_get(key, v, sizeof v)) return atoi(v) != 0;
    return false;
}

bool pt_touch_evdev_init(void) {
    s_swap = cfg_or_env_bool("PT_TOUCH_SWAP", "touch_swap");
    s_mirror_x = cfg_or_env_bool("PT_TOUCH_MIRROR_X", "touch_mirror_x");
    s_mirror_y = cfg_or_env_bool("PT_TOUCH_MIRROR_Y", "touch_mirror_y");
    const char *dev = getenv("PT_TOUCH_DEV");
    char devbuf[128];
    if ((!dev || !dev[0]) && app_cfg_get("touch_dev", devbuf, sizeof devbuf)) dev = devbuf;
    if (dev && dev[0]) {
        int fd = open(dev, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            char name[256] = { 0 };
            ioctl(fd, EVIOCGNAME(sizeof name - 1), name);
            snprintf(s_name, sizeof s_name, "%s", name);
            struct input_absinfo ax, ay;
            if (ioctl(fd, EVIOCGABS(ABS_X), &ax) == 0 && ax.maximum > ax.minimum) { s_min_x = ax.minimum; s_max_x = ax.maximum; }
            if (ioctl(fd, EVIOCGABS(ABS_Y), &ay) == 0 && ay.maximum > ay.minimum) { s_min_y = ay.minimum; s_max_y = ay.maximum; }
            s_fd = fd;
            LOGI("touch", "evdev %s (%s) x %d..%d y %d..%d (PT_TOUCH_DEV)", dev, s_name, s_min_x, s_max_x, s_min_y, s_max_y);
            return true;
        }
        LOGW("touch", "evdev %s not openable: %s", dev, strerror(errno));
    }
    for (int i = 0; i < 32; i++) if (open_event(i)) return true;
    LOGW("touch", "no cst816t evdev device found under /dev/input");
    return false;
}

void pt_touch_evdev_poll(void) {
    if (s_fd < 0) return;
    struct input_event ev[32];
    for (;;) {
        ssize_t n = read(s_fd, ev, sizeof ev);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;   /* EAGAIN: nothing pending */
        }
        if (n == 0) break;
        int cnt = (int)(n / (ssize_t)sizeof ev[0]);
        for (int i = 0; i < cnt; i++) {
            if (ev[i].type == EV_ABS) {
                switch (ev[i].code) {
                case ABS_X: case ABS_MT_POSITION_X: s_raw_x = ev[i].value; break;
                case ABS_Y: case ABS_MT_POSITION_Y: s_raw_y = ev[i].value; break;
                case ABS_MT_TRACKING_ID: s_touch_key = ev[i].value >= 0; break;
                default: break;
                }
            } else if (ev[i].type == EV_KEY && ev[i].code == BTN_TOUCH) {
                s_touch_key = ev[i].value != 0;
            } else if (ev[i].type == EV_SYN && ev[i].code == SYN_REPORT) {
                s_down = s_touch_key;
            }
        }
    }
    int x, y;
    bool down = pt_touch_evdev_state(&x, &y);
    if (down != s_last_down || (down && (x != s_last_x || y != s_last_y))) {
        if (down != s_last_down) LOGD("touch", "evdev %s at %d,%d", down ? "down" : "up", x, y);
        s_last_down = down; s_last_x = x; s_last_y = y;
    }
}

static int scale_axis(int v, int lo, int hi) {
    if (hi <= lo) return 0;
    int r = (int)(((long long)(v - lo) * (PANEL_PX - 1) + (hi - lo) / 2) / (hi - lo));
    if (r < 0) r = 0;
    if (r > PANEL_PX - 1) r = PANEL_PX - 1;
    return r;
}

bool pt_touch_evdev_state(int *x, int *y) {
    int px = scale_axis(s_raw_x, s_min_x, s_max_x);
    int py = scale_axis(s_raw_y, s_min_y, s_max_y);
    if (s_swap) { int t = px; px = py; py = t; }
    if (s_mirror_x) px = PANEL_PX - 1 - px;
    if (s_mirror_y) py = PANEL_PX - 1 - py;
    if (x) *x = px;
    if (y) *y = py;
    return s_down;
}

void pt_touch_evdev_close(void) {
    if (s_fd >= 0) close(s_fd);
    s_fd = -1;
}
