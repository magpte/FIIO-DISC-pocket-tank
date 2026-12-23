/* esp_port.c - the DISC stand-ins for the ESP-IDF / board symbols the shared
 * common/ code and the real touch port (firmware/main/touch_port_ft3168.c)
 * link against: time, GPIO/I2C (a fake CST9217 fed from the evdev touch
 * panel), board identity, and no-ops for link / IMU / esp_lcd touch. */
#define _GNU_SOURCE
#include "host_esp.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "i2c_guard.h"
#include "link_dev.h"
#include "imu_port.h"
#include "rtc_judge.h"
#include "progression.h"
#include "version.h"
#include "display_port.h"
#include "touch_evdev.h"
#include "log.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const char *TAG = "plat";
static int64_t s_t0_us;

static int64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* ---- time ---- */
int64_t esp_timer_get_time(void) {
    if (!s_t0_us) s_t0_us = mono_us();
    return mono_us() - s_t0_us;
}

int16_t rtcj_net_year = 0;
int64_t clock_port_now_unix(void) {
    const int64_t now = (int64_t)time(NULL);
    return rtcj_unix_sane(now) ? now : 0;
}

const char *version_port_string(void) {
    const char *e = getenv("PT_BUILD_ID");
    return e && e[0] ? e : PT_VERSION;
}

void vTaskDelay(int ticks) { if (ticks > 0) usleep((useconds_t)ticks * 1000u); }

/* ---- GPIO: the DISC has none of the Waveshare board's control lines ---- */
esp_err_t gpio_config(const gpio_config_t *c) { (void)c; return ESP_OK; }
esp_err_t gpio_sleep_sel_dis(gpio_num_t pin) { (void)pin; return ESP_OK; }
esp_err_t gpio_set_level(gpio_num_t pin, uint32_t level) { (void)pin; (void)level; return ESP_OK; }

/* ---- I2C: one fake bus, the round board's CST9217 at 0x5A ---- */
struct host_i2c_bus { int dummy; };
struct host_i2c_dev { uint16_t addr; };
static struct host_i2c_bus s_bus;
i2c_master_bus_handle_t board_i2c_bus(void) { return &s_bus; }

esp_err_t i2c_master_probe(i2c_master_bus_handle_t bus, uint16_t addr, int timeout_ms) {
    (void)bus; (void)timeout_ms;
    return addr == 0x5A ? ESP_OK : ESP_FAIL;      /* only the touch chip answers */
}

esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t bus, const i2c_device_config_t *cfg, i2c_master_dev_handle_t *dev) {
    (void)bus;
    if (!cfg || !dev) return ESP_FAIL;
    struct host_i2c_dev *d = calloc(1, sizeof *d);
    if (!d) return ESP_FAIL;
    d->addr = cfg->device_address;
    *dev = d;
    return ESP_OK;
}

esp_err_t i2c_master_transmit(i2c_master_dev_handle_t dev, const uint8_t *w, size_t wn, int timeout_ms) {
    (void)w; (void)wn; (void)timeout_ms;
    return (dev && dev->addr == 0x5A) ? ESP_OK : ESP_FAIL;
}

/* The fake CST9217 report. The DISC's evdev panel is 360 px and the shared
 * touch port expects a 466 px round-panel report (mirror both axes, its
 * CST_MIRROR_ROUND = 3, applied inside cst9217_read), so the report is built
 * already mirrored: after 465 - raw the port reads px = round(evdev * 466/360),
 * in the display's own (unturned) frame. display_port_panel_to_tank() then
 * maps that to the tank point. */
esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t dev, const uint8_t *w, size_t wn, uint8_t *r, size_t rn, int timeout_ms) {
    (void)timeout_ms;
    if (!dev || dev->addr != 0x5A || !r || rn < 10) return ESP_FAIL;
    if (!w || wn != 2 || w[0] != 0xD0 || w[1] != 0x00) return ESP_FAIL;
    memset(r, 0, rn);
    int ex = 0, ey = 0;
    bool down = pt_touch_evdev_state(&ex, &ey);
    r[6] = 0xAB;                                   /* a real report */
    if (down) {
        int px = (int)(ex * 466.0f / 360.0f + 0.5f), py = (int)(ey * 466.0f / 360.0f + 0.5f);
        if (px < 0) px = 0;
        if (px > 465) px = 465;
        if (py < 0) py = 0;
        if (py > 465) py = 465;
        int rawx = 465 - px, rawy = 465 - py;       /* cst9217_read mirrors: 465 - raw = px */
        r[0] = 0x06;                               /* finger 1 down */
        r[5] = 1;
        r[1] = (uint8_t)(rawx >> 4);
        r[2] = (uint8_t)(rawy >> 4);
        r[3] = (uint8_t)(((rawx & 0x0F) << 4) | (rawy & 0x0F));
    } else {
        r[0] = 0x00;                               /* a report with no finger: a lift at once */
        r[5] = 0;
    }
    return ESP_OK;
}

/* ---- i2c_guard: no bus of our own to guard ---- */
void i2c_guard_lock(void) {}
void i2c_guard_unlock(void) {}
void i2c_guard_boot_clear(int sda, int scl) { (void)sda; (void)scl; }
bool i2c_guard_boot_stuck(void) { return false; }
bool i2c_guard_boot_freed(void) { return false; }
uint8_t i2c_guard_prev_inflight(void) { return 0; }
uint16_t i2c_guard_prev_fails(void) { return 0; }
bool i2c_guard_recover(const char *why) { (void)why; return false; }
uint32_t i2c_guard_fails(void) { return 0; }
uint32_t i2c_guard_recovers(void) { return 0; }
bool i2c_guard_recovering(void) { return false; }

/* ---- esp_lcd touch (never used: the round path speaks I2C directly) ---- */
struct host_io { int dummy; };
struct host_tp { int dummy; };
esp_err_t esp_lcd_new_panel_io_i2c(i2c_master_bus_handle_t bus, const esp_lcd_panel_io_i2c_config_t *cfg, esp_lcd_panel_io_handle_t *io) {
    (void)bus; (void)cfg; if (io) *io = NULL; return ESP_FAIL;
}
esp_err_t esp_lcd_touch_new_i2c_cst816s(esp_lcd_panel_io_handle_t io, const esp_lcd_touch_config_t *cfg, esp_lcd_touch_handle_t *tp) {
    (void)io; (void)cfg; if (tp) *tp = NULL; return ESP_FAIL;
}
esp_err_t esp_lcd_touch_new_i2c_ft5x06(esp_lcd_panel_io_handle_t io, const esp_lcd_touch_config_t *cfg, esp_lcd_touch_handle_t *tp) {
    (void)io; (void)cfg; if (tp) *tp = NULL; return ESP_FAIL;
}
esp_err_t esp_lcd_touch_read_data(esp_lcd_touch_handle_t tp) { (void)tp; return ESP_FAIL; }
bool esp_lcd_touch_get_coordinates(esp_lcd_touch_handle_t tp, uint16_t *x, uint16_t *y, uint16_t *strength, uint8_t *n, uint8_t max) {
    (void)tp; (void)x; (void)y; (void)strength; (void)max; if (n) *n = 0; return false;
}

/* ---- Tank Link: no radio on the DISC ---- */
void link_dev_cmd(tank_t *t, int argc, char **argv) { (void)t; (void)argc; (void)argv; }
void link_dev_poll(tank_t *t) { (void)t; }
void link_dev_status(void) {}
bool link_dev_on(void) { return false; }
void link_dev_sleep(void) { LOGD(TAG, "link_dev_sleep (no link)"); }
bool link_dev_page_up(void) { return false; }
bool link_dev_updating(void) { return false; }
bool link_dev_busy(void) { return false; }
void link_dev_page_open(tank_t *t) { (void)t; }
void link_dev_page_close(void) {}
void link_dev_touch_cancel(void) {}
int  link_dev_touch(float x, float y, bool down, float dt) { (void)x; (void)y; (void)down; (void)dt; return 0; }
void link_dev_draw(uint16_t *fb, int stride, double clock) { (void)fb; (void)stride; (void)clock; }
void link_dev_sd_send(tank_t *t, int edge, int amount) { (void)t; (void)edge; (void)amount; }
void link_dev_disconnect(void) {}
bool link_dev_drift_hit(float x, float y) { (void)x; (void)y; return false; }

/* ---- IMU: none; the glass never turns by itself ---- */
bool imu_port_init(i2c_master_bus_handle_t bus) { (void)bus; return false; }
void imu_port_poll(int64_t now_us) { (void)now_us; }
bool imu_port_inverted(void) { return false; }
void imu_port_seed_inverted(bool inv) { (void)inv; }
void imu_port_sides(bool on) { (void)on; }
int  imu_port_quarter(void) { return 0; }
void imu_port_seed_quarter(int q) { (void)q; }
void imu_port_side_sign_flip(void) {}
bool imu_port_moving(void) { return false; }
bool imu_port_handled(void) { return false; }
bool imu_port_carried(void) { return false; }
int  imu_port_motion(void) { return 0; }
void imu_port_last(int16_t out[3], int *motion) { if (out) { out[0] = out[1] = out[2] = 0; } if (motion) *motion = 0; }
void imu_port_sleep(void) {}
void imu_port_wake(void) {}
void imu_port_power_down(void) {}

/* ---- entropy for fish and tank IDs ---- */
uint32_t pt_entropy(void) {
    static uint32_t s_state = 0;
    if (!s_state) {
        int64_t t = (int64_t)time(NULL) ^ (mono_us() << 7) ^ ((int64_t)getpid() << 20);
        s_state = (uint32_t)t ^ 0x9E3779B9u;
        if (!s_state) s_state = 0xC0FFEEu;
    }
    s_state ^= s_state << 13; s_state ^= s_state >> 17; s_state ^= s_state << 5;
    return s_state;
}
