/* battery_port.c - DISC battery meter via libdisc_hw (cw221X sysfs under
 * the hood): voltage -> percent on a 1S Li-ion curve, charge state from the
 * current's sign against the voltage. All raw values are logged (DEBUG) so
 * the thresholds can be tuned on a real unit. */
#define _GNU_SOURCE
#include "battery_port.h"
#include "disc_hw.h"
#include "esp_timer.h"
#include "log.h"
#include <stdlib.h>
#include <string.h>

static const char *TAG = "battery";
static float s_frac;
static int   s_state = BAT_ON_BATTERY;
static int   s_mv;
static int64_t s_last_us;
static bool  s_ok;
static int   s_cell_mah;
static int   s_cur_ua, s_raw, s_temp_dc;
/* state debounce: the charger's end-of-charge current pulses between 0 and a few mA, so a
   single 1 s sample can flip CHARGING <-> FULL <-> ON BATTERY. A different state has to hold
   for this long before it is committed (and reaches battery_tick's cable-edge detection). */
#define BAT_STATE_DEBOUNCE_US  (3 * 1000000LL)
static int   s_cand = -1;        /* state waiting to be committed, -1 = none */
static int64_t s_cand_us;
static bool  s_seeded;           /* a state has been committed at least once (survives read glitches) */

/* 1S Li-ion open-circuit voltage -> state of charge, piecewise linear (mV) */
static const struct { int mv, pct; } CURVE[] = {
    { 3200, 0 }, { 3350, 3 }, { 3450, 8 }, { 3550, 15 }, { 3650, 28 }, { 3750, 42 },
    { 3850, 56 }, { 3950, 70 }, { 4050, 82 }, { 4150, 92 }, { 4250, 99 }, { 4350, 100 },
};
static int pct_from_uv(int uv) {
    int mv = uv / 1000;
    if (mv <= CURVE[0].mv) return 0;
    int n = (int)(sizeof CURVE / sizeof CURVE[0]);
    if (mv >= CURVE[n - 1].mv) return 100;
    for (int i = 1; i < n; i++) {
        if (mv <= CURVE[i].mv) {
            int d = CURVE[i].mv - CURVE[i - 1].mv;
            return CURVE[i - 1].pct + (CURVE[i].pct - CURVE[i - 1].pct) * (mv - CURVE[i - 1].mv) / d;
        }
    }
    return 100;
}

static void refresh(void) {
    int64_t now = esp_timer_get_time();
    if (s_last_us && now - s_last_us < 1000000) return;
    s_last_us = now;
    int uv = 0;
    int rv = disc_hw_battery_voltage_uv(&uv);
    if (rv != 0 || uv <= 0) {
        static int64_t last_warn;
        if (now - last_warn > 30000000) { last_warn = now; LOGW(TAG, "voltage read failed: %d%s", rv, rv < 0 ? strerror(-rv) : ""); }
        s_ok = false;
        return;
    }
    int cur = 0;
    int rc = disc_hw_battery_current_raw(&cur);
    if (rc != 0) cur = 0;
    int temp = 0;
    disc_hw_battery_temperature_decic(&temp);
    /* the driver's raw current is microamps (log shows 1353600 for ~1.35 A): divide once. The old
       "small number (< 5000) is taken as mA" heuristic misread the full-charge pulses (raw 0/800/
       3200/-800 uA) as hundreds of mA and kept flipping the state through the +/-20 mA test. */
    int ma = cur / 1000;
    float f = pct_from_uv(uv) / 100.0f;
    int raw_st;
    if (ma > 20) raw_st = BAT_CHARGING;
    else if (ma < -20) raw_st = BAT_ON_BATTERY;
    else if (uv >= 4150000) raw_st = BAT_FULL;
    else raw_st = BAT_ON_BATTERY;
    /* debounce: commit a new state only after it has held for BAT_STATE_DEBOUNCE_US */
    bool first = !s_seeded;
    int st = s_state;
    if (first) {
        st = raw_st; s_cand = -1; s_seeded = true;
    } else if (raw_st == s_state) {
        s_cand = -1;
    } else if (raw_st != s_cand) {
        s_cand = raw_st; s_cand_us = now;
    } else if (now - s_cand_us >= BAT_STATE_DEBOUNCE_US) {
        st = raw_st; s_cand = -1;
    }
    bool changed = first || st != s_state;
    s_ok = true;
    s_frac = f; s_state = st; s_mv = uv / 1000; s_cur_ua = cur; s_raw = cur; s_temp_dc = temp;
    /* INFO only when the committed charge state changes (or the first good read); the 1 s sample is DEBUG */
    if (changed) {
        LOGI(TAG, "v=%d mV cur_raw=%d (%d mA) temp=%d.%d C -> %d%% state=%d%s", s_mv, cur, ma, temp / 10, abs(temp % 10), (int)(f * 100 + 0.5f), st,
             st == BAT_CHARGING ? " CHARGING" : st == BAT_FULL ? " FULL" : st == BAT_PLUGGED ? " PLUGGED" : " ON BATTERY");
    } else if (s_cand >= 0) {
        LOGD(TAG, "v=%d mV cur_raw=%d (%d mA) temp=%d.%d C -> %d%% state=%d (holding state %d, candidate %d for %lld ms)", s_mv, cur, ma,
             temp / 10, abs(temp % 10), (int)(f * 100 + 0.5f), raw_st, s_state, s_cand, (long long)((now - s_cand_us) / 1000));
    } else {
        LOGD(TAG, "v=%d mV cur_raw=%d (%d mA) temp=%d.%d C -> %d%% state=%d", s_mv, cur, ma, temp / 10, abs(temp % 10), (int)(f * 100 + 0.5f), st);
    }
}

bool battery_port_init(i2c_master_bus_handle_t bus) {
    (void)bus;
    s_last_us = 0;
    s_cand = -1;
    s_seeded = false;
    refresh();
    LOGI(TAG, "init: %s", s_ok ? "gauge answering" : "no reading (meter hidden)");
    return s_ok;
}

bool battery_port_read(float *frac, bool *charging) {
    refresh();
    if (!s_ok) return false;
    if (frac) *frac = s_frac;
    if (charging) *charging = s_state == BAT_CHARGING;
    return true;
}

int battery_port_state(void) { return s_state; }

bool battery_port_poweroff(void) { return false; }

void battery_port_key_init(void) {}
int  battery_port_key_poll(void) { return 0; }
void battery_port_key_clear(void) {}
void battery_port_key_trace(int seconds) { (void)seconds; }

void battery_port_dump(void) {
    s_last_us = 0;
    refresh();
    LOGI(TAG, "dump: v=%d mV raw current=%d temp=%d.%d C state=%d ok=%d cell=%d mAh", s_mv, s_raw, s_temp_dc / 10, abs(s_temp_dc % 10), s_state, s_ok, s_cell_mah);
}

int battery_port_vbat_mv(void) { refresh(); return s_ok ? s_mv : 0; }

int  battery_port_charge_ma(void) { return 0; }
bool battery_port_set_charge_ma(int ma) { LOGD(TAG, "set_charge_ma(%d): not supported", ma); return false; }
void battery_port_charge_report(void) { LOGI(TAG, "charger: cell %d mAh (no charger control on DISC)", s_cell_mah); }
bool battery_port_set_charger(bool on) { (void)on; return false; }

bool battery_port_set_cell(int mah) {
    s_cell_mah = mah;
    LOGI(TAG, "cell size set to %d mAh (logged only; DISC charger is the system's)", mah);
    return true;
}

bool battery_port_set_rail(const char *name, bool on) { (void)name; (void)on; return false; }
void battery_port_trim_rails(void) {}
void battery_port_pin_rail(const char *name) { (void)name; }
