/* main.c - pocket-tank on the FiiO SNOWSKY DISC (X2000, Linux, /dev/fb0).
 *
 * The tank, renderer, UI pages, progression, saves and touch routing are the
 * upstream common/ code (v0.4.5) plus the upstream touch_port_ft3168.c; this
 * file is the board's main loop, after the upstream firmware/main/main.c and
 * sim/main.c: boot sequence, keys (POWER = screen on/off, VOL+/- = volume),
 * sound, battery, the render chain, reset / erase-everything, clean shutdown.
 *
 * The DISC build is TANK_ROUND (466 x 466, round glass), picture sent turned
 * 180 degrees onto the 360 x 360 panel by display_port.c. */
#define _GNU_SOURCE
#include "log.h"
#include "app.h"
#include "display_port.h"
#include "touch_port.h"
#include "touch_evdev.h"
#include "audio_port.h"
#include "battery_port.h"
#include "tank.h"
#include "tank_events.h"
#include "tank_link.h"
#include "render.h"
#include "progression.h"
#include "setup.h"
#include "advanced.h"
#include "notice.h"
#include "gift.h"
#include "swap.h"
#include "collection.h"
#include "shelf.h"
#include "boot_show.h"
#include "battery.h"
#include "audio.h"
#include "sounds.h"
#include "backgrounds.h"
#include "update.h"
#include "advisor.h"
#include "advisor_core.h"
#include "rtc_judge.h"
#include "version.h"
#include "link_dev.h"

extern i2c_master_bus_handle_t board_i2c_bus(void);
#include "disc_hw.h"
#include "esp_timer.h"
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const char *TAG = "main";

/* extras not in the platform headers */
void pt_audio_shutdown(void);
void display_port_shutdown(void);
bool pt_screen_is_off(void);
uint32_t pt_entropy(void);
unsigned long advisor_llm_decisions(void);
int64_t advisor_llm_avg_us(void);
int64_t advisor_llm_max_us(void);
double  advisor_llm_avg_conf(void);

#define GRASS_LOOP_ON       1
#define GRASS_LOOP_MOMENTS  88
#define GRASS_LOOP_BUDGET   (2816u * 1024u)
#define FRAME_MIN_MS        40            /* 25 fps ceiling, as upstream */
#define OFF_FRAME_MIN_MS    200           /* screen off: 5 fps tick (the tank keeps real time, the glass is dark) */
#define SCREEN_OFF_ASK_US   (15LL * 1000000)   /* screen off: at most one new LLM ask this often (the model is the real CPU cost) */
#define LOW_BATTERY_FRAC    0.10f         /* upstream firmware main.c */

/* ---- state ---- */
static tank_t tank;
static uint16_t *fb[2];
static int s_cur;
static bool llm_ok;
static bool s_quit, s_restart;
static int s_key_fd = -1;

/* ---- advisor dispatch: the LLM while the glass is on, rate-limited while it is off ---- */
/* The 4-bit model is ~1.9 s of CPU per decision and the one real load on this board. With the
   screen off nobody is watching: keep the simulation running (real time at 5 fps, see main()) but
   let at most one new ask through per SCREEN_OFF_ASK_US. An ask dropped here is not lost forever -
   the tank marks its signature and asks again on the next state change, or at its 45 s ceiling. */
static goal_t advise_tick(const tank_t *t, int fish_idx, bool request) {
    static int64_t s_last_ask_us;
    if (request && pt_screen_is_off()) {
        const int64_t now = esp_timer_get_time();
        if (s_last_ask_us && now - s_last_ask_us < SCREEN_OFF_ASK_US) request = false;
        else s_last_ask_us = now;
    }
    return llm_ok ? advisor_llm(t, fish_idx, request) : advisor_rules(t, fish_idx, request);
}

/* loading / boot show */
static bool s_loaded, s_load_swap, s_loading_last = true;
static int64_t s_load_t0;
static bool s_show_tried;
static int64_t s_show_t0;
static int s_show_frames;
static int64_t s_show_whole_us;

/* brightness policy */
static int s_bright = 100, s_bright_saved = 100;
static uint8_t s_bright_sent = 0;
static bool s_bright_sent_init;

/* battery */
static bool s_bat_ok;
static float s_bat_frac;
static bool s_bat_chg;
static int s_bat_state, s_bat_mv;
static bool s_bat_low;
static int64_t s_bat_popup_us;
static bat_t s_bh;
static int64_t s_bat_frame_us;

/* erase everything in progress (after the ERASING page went out) */
static int s_erase_ans;

/* ---- allocators given to the renderer ---- */
static void *gl_alloc(size_t n) { return malloc(n); }
static void gl_free(void *p) { free(p); }
static void *bake_alloc(size_t n) { return malloc(n); }
static void *card_bake_alloc(size_t n) { return malloc(n); }
static void *show_alloc(size_t n) { return malloc(n); }

/* ---- tank events -> sound ---- */
static int stage_pitch(int fish) {
    if (fish < 0 || fish >= tank.n_fish) return AUDIO_PITCH_ONE;
    static const int p[4] = { 320, 282, 256, 230 };
    return p[tank.fish[fish].stage & 3];
}
static void snd(int cue, int pitch_q8) { audio_port_play(cue, pitch_q8); }

static void on_tank_event(int ev, int fish, void *ud) {
    (void)ud;
    switch (ev) {
    case TEV_TAP:         snd(SND_TAP, AUDIO_PITCH_ONE); break;
    case TEV_FEED:        snd(SND_FEED, AUDIO_PITCH_ONE); break;
    case TEV_PLOP:        snd(SND_PLOP, AUDIO_PITCH_ONE); break;
    case TEV_LIGHT_ON:    snd(SND_LIGHT_ON, AUDIO_PITCH_ONE); break;
    case TEV_LIGHT_OFF:   snd(SND_LIGHT_OFF, AUDIO_PITCH_ONE); break;
    case TEV_WIPE:        snd(SND_WIPE, AUDIO_PITCH_ONE); break;
    case TEV_SNIP:        snd(SND_SNIP, AUDIO_PITCH_ONE); break;
    case TEV_EAT:         snd(SND_EAT, stage_pitch(fish)); break;
    case TEV_SPOOK:       snd(SND_SPOOK, AUDIO_PITCH_ONE); break;
    case TEV_INVESTIGATE: snd(SND_INVESTIGATE, stage_pitch(fish)); break;
    case TEV_BUBBLES:     snd(SND_BUBBLES, AUDIO_PITCH_ONE); break;
    case TEV_WELCOME:     snd(SND_WELCOME, AUDIO_PITCH_ONE); break;
    case TEV_WHEEL_TICK:  snd(SND_WHEEL_TICK, AUDIO_PITCH_ONE); break;
    case TEV_CONFIRM:     snd(SND_CONFIRM, AUDIO_PITCH_ONE); break;
    case TEV_CRAB_FIND:   snd(SND_CRAB_FIND, AUDIO_PITCH_ONE); break;
    case TEV_CRAB_COIN:   snd(SND_CRAB_COIN, AUDIO_PITCH_ONE); break;
    default: break;
    }
}

static void cap_breach(const tank_t *t, int held, const char *file, int line, const char *path) {
    LOGW(TAG, "CAP: a tank holds %d fish (cap %d) at %s:%d (%s) - n_fish %d", held, POP_CAP, file, line, path ? path : "-", t ? t->n_fish : -1);
}
static void swim_breach(const tank_t *t, int swim, int visitors, const char *path) {
    LOGW(TAG, "SWIM LIMIT: %d swimming, %d visitors at %s (n_fish %d)", swim, visitors, path ? path : "-", t ? t->n_fish : -1);
}

/* ---- brightness policy (after firmware/main/brightness.c) ---- */
static void brightness_init(void) {
    int v = kv_get_u8("bright", 100);
    if (v < 5) v = 5;
    if (v > 100) v = 100;
    s_bright = s_bright_saved = v;
    LOGI(TAG, "brightness: level %d%% (saved)", v);
}
static int brightness_level(void) { return s_bright; }
static bool brightness_set_level(int pct) {
    if (pct < 5) pct = 5;
    if (pct > 100) pct = 100;
    pct = ((pct + 2) / 5) * 5;
    if (pct > 100) pct = 100;
    s_bright = s_bright_saved = pct;
    kv_put_u8("bright", pct);
    LOGI(TAG, "brightness: level %d%% (saved)", pct);
    return true;
}
static void brightness_preview(int pct) {
    if (pct < 5) pct = 5;
    if (pct > 100) pct = 100;
    s_bright = pct;
}
static void brightness_save(void) { kv_put_u8("bright", s_bright_saved); }
static void brightness_apply(bool night) {
    int pct = night ? (s_bright * 6) / 10 : s_bright;
    if (pct < 1) pct = 1;
    uint8_t lvl = (uint8_t)((pct * 255 + 50) / 100);
    if (lvl < 1) lvl = 1;
    if (!s_bright_sent_init || lvl != s_bright_sent) {
        s_bright_sent_init = true;
        s_bright_sent = lvl;
        display_port_set_brightness(lvl);
        LOGD(TAG, "brightness_apply: night %d level %d%% -> hw %u", night ? 1 : 0, pct, lvl);
    }
}

/* ---- battery history persistence ("bat"/"hist") ---- */
static void bat_hist_load(void) {
    bat_hist_t h;
    size_t got = 0;
    bool ok = kv_get_blob("bathist", &h, sizeof h, &got) && got == sizeof h && h.magic == BAT_HIST_MAGIC;
    battery_init(&s_bh, ok ? &h : NULL);
    LOGI(TAG, "battery history: %s", ok ? "loaded" : "fresh");
}
static void bat_hist_save(void) { kv_put_blob("bathist", &s_bh.h, sizeof s_bh.h); }

/* ---- advanced settings ("adv": cell, touch map) ---- */
static void adv_load(void) {
    uint16_t mah = 0;
    size_t got = 0;
    if (!kv_get_blob("adv_cell", &mah, sizeof mah, &got) || got != sizeof mah) mah = ADV_CELL_STOCK;
    touch_cal_t c = TOUCH_CAL_NONE;
    uint8_t blob[sizeof(touch_cal_t)];
    if (!kv_get_blob("adv_tfit", blob, sizeof blob, &got) || !touch_cal_load(blob, got, &c)) c = TOUCH_CAL_NONE;
    adv_init_cal(mah, &c);
    const touch_fit_t *k = adv_touch_fit();
    const touch_cal_t *kc = adv_touch_cal();
    LOGI(TAG, "advanced: battery %d mAh%s, touch %s (x %.3f %+.1f, y %.3f %+.1f; %d sitting%s, quarters %d %d)", adv_cell(),
         adv_cell() == ADV_CELL_STOCK ? " (stock)" : "", touch_fit_is_none(k) ? "the board's own map" : "THE KEEPER'S MAP",
         k->ax, k->bx, k->ay, k->by, kc->n, kc->n == 1 ? "" : "s", kc->q[0], kc->q[1]);
    if (adv_cell() != ADV_CELL_STOCK) battery_port_set_cell(adv_cell());
}
static void adv_save(int act) {
    if (act == ADV_ACT_CELL) {
        uint16_t mah = (uint16_t)adv_cell();
        if (!kv_put_blob("adv_cell", &mah, sizeof mah)) LOGE(TAG, "advanced: cell size NOT saved");
    } else {
        const touch_cal_t *c = adv_touch_cal();
        bool ok = c->n == 0 ? kv_del("adv_tfit") : kv_put_blob("adv_tfit", c, sizeof *c);
        if (!ok) LOGE(TAG, "advanced: touch map NOT saved");
    }
}

/* ---- battery frame (once a second) ---- */
static void battery_frame(int64_t now, bool force) {
    static int64_t above_since;
    if (!force && s_bat_frame_us && now - s_bat_frame_us < 1000000) return;
    float dt = s_bat_frame_us ? (now - s_bat_frame_us) / 1e6f : 0;
    if (dt > 2) dt = 2;
    s_bat_frame_us = now;
    s_bat_ok = battery_port_read(&s_bat_frac, &s_bat_chg);
    s_bat_state = s_bat_ok ? battery_port_state() : BAT_ON_BATTERY;
    s_bat_chg = s_bat_state == BAT_CHARGING;
    if (!s_bat_ok) return;
    s_bat_mv = battery_port_vbat_mv();
    int pct = (int)(s_bat_frac * 100 + 0.5f), edge;
    edge = battery_tick(&s_bh, clock_port_now_unix(), dt, pct, s_bat_state);
    if (edge > 0) {
        s_bat_popup_us = now + BAT_POPUP_S * 1000000LL;
        audio_port_play(SND_LOW_BATTERY, AUDIO_PITCH_ONE);
        LOGI(TAG, "battery: cable in at %d%% (state %d) - the pill shows %d s", pct, s_bat_state, BAT_POPUP_S);
    } else if (edge < 0) LOGI(TAG, "battery: unplugged at %d%%", pct);
    if (battery_take_save(&s_bh)) bat_hist_save();
    if (!s_bat_low) {
        if (!BAT_ON_POWER(s_bat_state) && s_bat_frac <= LOW_BATTERY_FRAC) {
            s_bat_low = true; above_since = 0; notice_low_battery();
            LOGW(TAG, "battery low: %d%% - notice + pill", pct);
        }
    } else if (BAT_ON_POWER(s_bat_state)) { s_bat_low = false; LOGI(TAG, "battery: on the cable, the low pill down"); }
    else if (s_bat_frac > LOW_BATTERY_FRAC) {
        if (!above_since) above_since = now;
        else if (now - above_since > 30LL * 1000000) { s_bat_low = false; LOGI(TAG, "battery back above %.0f%%: pill down", LOW_BATTERY_FRAC * 100.0f); }
    } else above_since = 0;
}

/* ---- keys: POWER toggles the screen, VOL+/- the volume (PLAY logged) ---- */
static void keys_poll(void) {
    if (s_key_fd < 0) return;
    for (int i = 0; i < 16; i++) {
        unsigned code = 0; int value = 0;
        int r = disc_hw_keys_read(s_key_fd, &code, &value);
        if (r != 1) { if (r != -EAGAIN && r != -EINTR) LOGW(TAG, "key read: %d", r); break; }
        disc_hw_key k = disc_hw_key_from_code(code);
        LOGD(TAG, "key code 0x%x -> %d value %d", code, (int)k, value);
        if (value != 1) continue;
        if (k == DISC_HW_KEY_POWER) {
            if (pt_screen_is_off()) { display_port_wake(); brightness_apply(tank.night); LOGI(TAG, "key: POWER - screen on"); }
            else { display_port_sleep(); LOGI(TAG, "key: POWER - screen off"); }
        } else if (k == DISC_HW_KEY_VOLUME_UP || k == DISC_HW_KEY_VOLUME_DOWN) {
            int nv = audio_port_volume() + (k == DISC_HW_KEY_VOLUME_UP ? 5 : -5);
            if (nv < 0) nv = 0;
            if (nv > 100) nv = 100;
            if (nv != audio_port_volume()) audio_port_set_volume(nv);
            if (nv > 0) audio_port_play(SND_WHEEL_TICK, AUDIO_PITCH_ONE);
            LOGI(TAG, "key: volume %s -> %d%%", k == DISC_HW_KEY_VOLUME_UP ? "up" : "down", nv);
        } else if (k == DISC_HW_KEY_PLAY) LOGI(TAG, "key: PLAY (no action)");
        else LOGI(TAG, "key: unknown code 0x%x", code);
    }
}

/* ---- reset / erase ---- */
static void reset_tank(void) {
    LOGW(TAG, "RESET: wiping the tank (%d fish) for a fresh one", tank.n_fish);
    link_dev_sleep();
    progression_reset(&tank, (uint32_t)esp_timer_get_time() ^ 0xC0FFEEu);
    notice_sync(&tank);
    brightness_save();
    setup_begin(&tank);
    LOGI(TAG, "fresh tank: %s + %s, both fry", tank.n_fish > 0 ? tank.fish[0].name : "-", tank.n_fish > 1 ? tank.fish[1].name : "-");
}

static void erase_everything(bool forget_wifi) {
    LOGW(TAG, "ERASE EVERYTHING: %d shelved tanks, %ld sand dollars, the tank on the glass (%d fish)%s", shelf_count(), (long)tank.sd_balance,
         tank.n_fish, forget_wifi ? ", and the network" : " - network kept");
    if (!progression_erase_all(&tank, (uint32_t)esp_timer_get_time() ^ 0xE4A5Eu, forget_wifi, link_dev_sleep)) {
        LOGE(TAG, "ERASE EVERYTHING: the board refused its first write - NOTHING was erased");
        touch_port_confirm_open_page(RESET_PG_REFUSED);
        s_erase_ans = 0;
        return;
    }
    bat_hist_save();
    audio_port_sleep();
    LOGW(TAG, "ERASE EVERYTHING: done - restarting as a new board");
    s_erase_ans = 0;
    s_restart = true;
}

/* ---- the render chain (one frame) ---- */
static void render_frame(int64_t now, float dt, uint32_t *frames, int64_t *render_us, int64_t *flush_us) {
    uint16_t *f = fb[s_cur];
    if (!f) return;
    /* DISC port: screen off (POWER) - the glass is dark, so the drawing work (the scene render,
       the blits, the RGB565->XRGB8888 flush) is skipped; frame_step still ticks the tank at the
       reduced off cadence (OFF_FRAME_MIN_MS) and the first frame after POWER-on repaints at once.
       The loading/boot show and the ERASING page keep running: they are state machines. */
    if (pt_screen_is_off() && s_loaded && !s_loading_last && !s_erase_ans && !boot_show_on() && !render_grass_loop_warming())
        return;
    render_frame_begin();
    render_gift_allow(!setup_active() && !touch_port_confirm_up() && !adv_up());

    bool page = touch_port_milestones() || touch_port_settings() || touch_port_updates() || touch_port_shop() || touch_port_collection()
                || touch_port_shelf() || adv_up() || setup_is_about() || setup_lab_black() || setup_evo_black();

    /* LOADING: the grass loop's first bake / the boot show behind render_loading, 15 s at most */
    bool loading = false;
    if (!s_loaded && setup_active()) { s_loaded = true; LOGI(TAG, "loading: setup is up - no boot show"); }
    if (!page && !s_loaded && !setup_active() && !touch_port_confirm_up()) {
        if (render_grass_loop_warming() || boot_show_on() || (!s_show_tried && !tank.night)) {
            if (!s_load_t0) { s_load_t0 = now; LOGI(TAG, "loading: %s (%s)", s_load_swap ? "FILLING THE TANK" : "WAKING THE TANK",
                                                    render_grass_loop_is_on() ? "the grass loop's first bake" : "the boot show, the loop off"); }
            loading = now - s_load_t0 < 15000000LL;
            if (!loading) { s_loaded = true; LOGW(TAG, "loading: 15 s and the loop is not whole - the tank as it is"); }
        } else if (s_load_t0) { s_loaded = true; LOGI(TAG, "loading: the tank is ready after %lld ms", (long long)((now - s_load_t0) / 1000)); }
    }
    s_loading_last = loading;
    touch_port_set_quiet(loading);
    if (!loading && boot_show_on()) boot_show_end();

    int64_t t0 = esp_timer_get_time();
    uint16_t *dst = f;
    if (page) {
        if (adv_up()) { adv_render(dst, TANK_W); }
        else if (setup_lab_black()) render_lab_page(&tank, dst, TANK_W, tank.clock);
        else if (setup_evo_black()) render_evo_held(&tank, dst, TANK_W, tank.clock);
        else if (setup_is_about()) render_keeper_about(&tank, dst, TANK_W, tank.clock);
        else if (touch_port_milestones()) render_milestones(&tank, dst, TANK_W);
        else if (touch_port_settings()) {
            static int64_t gfx_t0; static bool gfx_quit;
            if (!render_gfx_busy()) { gfx_t0 = 0; gfx_quit = false; }
            else {
                if (!gfx_t0) gfx_t0 = now;
                render_gfx_settle(&tank, dst, TANK_W);
                if (!render_gfx_busy()) { LOGI(TAG, "gfx page: ONE MOMENT %d ms", (int)((esp_timer_get_time() - gfx_t0) / 1000)); gfx_t0 = 0; }
                else if (!render_gfx_waiting() && !gfx_quit) { gfx_quit = true; LOGI(TAG, "gfx page: ONE MOMENT gave up at %d ms", (int)((esp_timer_get_time() - gfx_t0) / 1000)); }
            }
            render_settings(&tank, dst, TANK_W, brightness_level(), audio_port_volume());
        }
        else if (touch_port_updates()) render_updates_page(dst, TANK_W);
        else if (touch_port_shop()) render_shop(&tank, dst, TANK_W);
        else if (touch_port_collection()) render_collection(&tank, dst, TANK_W);
        else if (touch_port_shelf()) render_tank(&tank, dst, TANK_W);   /* MY TANKS not ported in v1 (no UI opens it) */
    } else if (loading) {
        int baked = render_grass_loop_bake_more(&tank, 2);
        if (baked == 0 && (!boot_show_on() || render_grass_loop_warming())) render_tank(&tank, dst, TANK_W);
        if (!s_show_tried && boot_show_ready()) {
            s_show_tried = true;
            const bool ok = boot_show_begin(&tank, s_load_swap, show_alloc, gl_free);
            if (ok) { s_show_t0 = esp_timer_get_time(); LOGI(TAG, "loading: the boot show (%s) built in %lld ms", s_load_swap ? "the water rises" : "the light comes up", (long long)((s_show_t0 - now) / 1000)); }
            else LOGW(TAG, "loading: no memory for the boot show - the bubbles instead");
        }
    } else {
        render_tank(&tank, dst, TANK_W);
        render_sd_toast(&tank, dst, TANK_W);
    }

    int sel = page ? -1 : touch_port_selected();   /* a page (MILESTONES, SETTINGS, ...) owns the glass: the tap's fish card must not sit over it */
    if (sel >= 0) render_stats_card(&tank, sel, dst, TANK_W);
    {
        bool pages = touch_port_milestones() || touch_port_settings() || touch_port_updates() || touch_port_shop() || touch_port_collection() || touch_port_shelf()
                     || setup_active() || touch_port_confirm_up() || adv_up();
        bool bpage = touch_port_battery() && s_bat_ok && !pages;
        bool pill = s_bat_ok && !pages && !bpage && (sel >= 0 || s_bat_low || now < s_bat_popup_us);
        if (bpage) {
            bat_info_t bi;
            battery_info(&s_bh, clock_port_now_unix(), (int)(s_bat_frac * 100 + 0.5f), s_bat_mv, s_bat_state, &bi);
            render_battery_info(dst, TANK_W, &bi, tank.clock);
        } else if (pill) render_battery(dst, TANK_W, s_bat_frac, s_bat_state, tank.clock);
        if (!pages && !bpage) { render_tool_chip(&tank, sel, dst, TANK_W); render_breed_card(&tank, dst, TANK_W); }
        if (!pages && !bpage) link_dev_draw(dst, TANK_W, tank.clock);
        touch_port_set_pill(pill);
    }
    if (!touch_port_milestones() && !touch_port_settings() && !touch_port_updates() && !touch_port_shop() && !touch_port_collection() && !touch_port_shelf()
        && !adv_up() && !setup_is_about() && !setup_evo_black()) {
        const notice_t *nt = notice_current();
        if (nt) render_notice(&tank, dst, TANK_W, nt->kind, nt->fish, nt->bit, 1.0f - nt->age / NOTICE_UP_S);
    }
    if (!touch_port_milestones() && !touch_port_settings() && !touch_port_updates() && !touch_port_shop() && !touch_port_collection()
        && !touch_port_battery() && !touch_port_shelf() && !adv_up() && !setup_active())
        render_give_modal(&tank, dst, TANK_W);
    render_gift(&tank, dst, TANK_W);
    { int gc = render_gift_take_cue(); if (gc >= 0) audio_port_play(gc, AUDIO_PITCH_ONE); }
    if (touch_port_lock_hint() && !touch_port_shelf()) render_touch_lock_hint(dst, TANK_W);
    if (setup_active() && !setup_is_about() && !setup_lab_black() && !setup_evo_black()) render_setup(&tank, dst, TANK_W, tank.clock);
    if (touch_port_confirm_up()) render_reset_prompt(dst, TANK_W, touch_port_confirm_frac());
    if (loading) {
        if (boot_show_on()) {
            int ln = render_grass_loop_n();
            s_show_frames++;
            if (!s_show_whole_us && !render_grass_loop_warming()) s_show_whole_us = now - s_show_t0;
            if (!boot_show_frame(&tank, dst, (now - s_show_t0) / 1e6f, !render_grass_loop_warming(), ln ? (float)render_grass_loop_ready() / (float)ln : 0)) {
                boot_show_end(); s_loaded = true;
                LOGI(TAG, "loading: the boot show is over, the tank is the tank after %lld ms (%d frames, %.1f fps; loop whole %lld ms in)",
                     (long long)((now - s_load_t0) / 1000), s_show_frames, s_show_frames * 1e6f / (float)(now - s_show_t0 + 1), (long long)(s_show_whole_us / 1000));
            }
        } else if (s_show_tried && render_grass_loop_warming()) render_loading(dst, TANK_W, shelf_now()->name, tank.clock, s_load_swap ? NULL : "WAKING THE TANK");
        else if (!s_show_tried) memset(dst, 0, (size_t)TANK_W * TANK_H * sizeof(uint16_t));
    }
    int64_t t1 = esp_timer_get_time();

    display_port_flush(dst);
    if (frames) (*frames)++;
    if (render_us) *render_us += t1 - t0;
    if (flush_us) *flush_us += esp_timer_get_time() - t1;
    s_cur ^= 1;

    /* ERASE EVERYTHING: the ERASING page went out; erase once render_reset_erase_ready says so */
    if (s_erase_ans) {
        int ea = render_reset_erase_ready();
        if (ea) {
            usleep(120000);                     /* let the last frame reach the glass */
            erase_everything(ea == RESET_ANS_ERASE_WIFI);
        }
    }
}

/* ---- one frame of the tank task ---- */
static void frame_step(int64_t *last_us, int64_t *frames_since_log, int64_t *render_us, int64_t *flush_us, float *dt_max) {
    int64_t now = esp_timer_get_time();
    float dt = (now - *last_us) / 1e6f;
    *last_us = now;
    if (dt > 0.25f) dt = 0.25f;
    if (dt < 0) dt = 0;
    if (dt > *dt_max) *dt_max = dt;

    pt_touch_evdev_poll();
    keys_poll();
    touch_port_poll(&tank);

    int ans = touch_port_confirm_take();
    if (ans == RESET_ANS_ERASE || ans == RESET_ANS_ERASE_WIFI) {
        touch_port_confirm_open_page(RESET_PG_ERASING);
        render_reset_erasing(ans);
        s_erase_ans = ans;
        LOGW(TAG, "ERASE EVERYTHING: held - ERASING on the glass, the erase after it");
    } else if (ans > 0) reset_tank();
    else if (ans < 0) LOGI(TAG, "reset prompt: tank kept");

    {
        int v = 0, w = touch_port_take_setting(&v);
        if (touch_port_take_shelf_return() && !touch_port_shelf()) LOGI(TAG, "settings: CLOSE wants MY TANKS (not in this build)");
        if (w == SET_TAP_TANKS) LOGI(TAG, "MY TANKS requested (shelf page not in this build)");
        else if (w == SET_TAP_BRIGHT) brightness_set_level(v);
        else if (w == SET_TAP_BRIGHT_LIVE) brightness_preview(v);
        else if (w == SET_TAP_VOLUME) { audio_port_set_volume(v); if (v) audio_port_play(SND_CONFIRM, AUDIO_PITCH_ONE); }
        else if (w == SET_TAP_VOLUME_LIVE) { audio_port_preview_volume(v); if (v) audio_port_play(SND_WHEEL_TICK, AUDIO_PITCH_ONE); }
        else if (w == SET_TAP_LIGHT) LOGI(TAG, "settings: lights out %s", v ? "AUTO" : "MANUAL");
        else if (w == SET_TAP_IDLE) LOGI(TAG, "settings: lights out after %d s still", v);
        else if (w == SET_TAP_FEED) LOGI(TAG, "settings: auto feed %s", v ? "ON" : "OFF");
        else if (w == SET_TAP_GFX) { if (kv_get_u8("gfx", 0) != v) kv_put_u8("gfx", v); LOGI(TAG, "settings: graphics %s (saved)", render_gfx_name()); }
        else if (w == SET_TAP_VIG) { if (kv_get_u8("vigoff", 255) != !v) kv_put_u8("vigoff", !v); LOGI(TAG, "settings: vignette %s (saved)", v ? "ON" : "OFF"); }
        else if (w == SET_TAP_ROTATE) LOGI(TAG, "settings: rotation %s", v ? "LOCKED" : "unlocked");
        else if (w == SET_TAP_CLOSE) LOGI(TAG, "settings: closed");
        else if (w == SET_TAP_EXIT) {
            /* DISC port: the SETTINGS foot's EXIT - write the tank at once, then leave the loop; cleanup() hands the
               glass back to the firmware, which repaints its own screen */
            const bool saved = progression_save(&tank);
            LOGI(TAG, "settings: EXIT pressed - %s, leaving the app", saved ? "tank saved" : "SAVE FAILED");
            audio_port_sleep();
            s_quit = true;
        }
        else if (w) LOGD(TAG, "settings: tap %d value %d", w, v);
    }
    {
        int a = touch_port_take_adv();
        if (a == ADV_ACT_CELL) { adv_save(a); battery_port_set_cell(adv_cell()); audio_port_play(SND_CONFIRM, AUDIO_PITCH_ONE); }
        else if (a == ADV_ACT_FIT) {
            adv_save(a); audio_port_play(SND_CONFIRM, AUDIO_PITCH_ONE);
            const touch_cal_t *k = adv_touch_cal();
            LOGI(TAG, "advanced: touch %s (%d sitting%s)", k->n == 0 ? "back to the board's own map" : "map kept", k->n, k->n == 1 ? "" : "s");
        }
    }
    adv_tick(dt);
    {
        const int u = touch_port_take_update();
        if (u == UPD_TAP_CHECK || u == UPD_TAP_ADD) LOGI(TAG, "updates: tap %d - the DISC port has no network (ignored)", u);
    }
    {
        int r = touch_port_take_shop();
        if (r == SHOP_TAP_LAB) {
            touch_port_show_shop(false); setup_begin_lab(&tank);
            LOGI(TAG, "shop: THE FISH LAB opened (a fry is %d, balance %d)", SD_PRICE_LAB_FRY, (int)tank.sd_balance);
        } else if (r >= SHOP_TAP_BG_USE) {
            int bg = r - SHOP_TAP_BG_USE;
            if (progression_bg_use(&tank, bg)) { audio_port_play(SND_CONFIRM, AUDIO_PITCH_ONE); LOGI(TAG, "shop: background %s in use", bg_name(bg)); }
        } else if (r >= SHOP_TAP_BG_BUY) {
            int bg = r - SHOP_TAP_BG_BUY;
            if (progression_bg_buy(&tank, bg)) { audio_port_play(SND_CONFIRM, AUDIO_PITCH_ONE); LOGI(TAG, "shop: background %s unlocked and in use, %d sand dollars left", bg_name(bg), (int)tank.sd_balance); }
            else LOGI(TAG, "shop: background %s refused (balance %d, price %d)", bg_name(bg), (int)tank.sd_balance, SD_PRICE_BG);
        } else if (r >= SHOP_TAP_PLACE) {
            int item = r - SHOP_TAP_PLACE;
            if (progression_unshelve(&tank, item)) {
                audio_port_play(SND_CONFIRM, AUDIO_PITCH_ONE);
                if (tank_decor_placeable(item)) { touch_port_show_shop(false); setup_begin_place(&tank, item); LOGI(TAG, "shop: %s back from the shelf - placement page up", SD_ITEMS[item].name); }
                else LOGI(TAG, "shop: %s back from the shelf, where it was", SD_ITEMS[item].name);
            }
        } else if (r >= SHOP_TAP_SHELVE) {
            int item = r - SHOP_TAP_SHELVE;
            if (progression_shelve(&tank, item)) { audio_port_play(SND_CONFIRM, AUDIO_PITCH_ONE); LOGI(TAG, "shop: %s on the shelf", SD_ITEMS[item].name); }
        } else if (r >= SHOP_TAP_FRY) {
            int k = r - SHOP_TAP_FRY;
            if (progression_buy_fry(&tank, k)) { touch_port_show_shop(false); LOGI(TAG, "shop: fry %d bought, %d sand dollars left, %d left today", k, (int)tank.sd_balance, progression_fry_left()); }
            else LOGI(TAG, "shop: fry %d refused (balance %d, %d fish)", k, (int)tank.sd_balance, tank.n_fish);
        } else if (r >= SHOP_TAP_SELL) {
            int item = r - SHOP_TAP_SELL;
            const int back = progression_sell_value_of(&tank, item);
            if (progression_sell(&tank, item)) { audio_port_play(SND_CONFIRM, AUDIO_PITCH_ONE); LOGI(TAG, "shop: %s sold back for %d, balance %d", SD_ITEMS[item].name, back, (int)tank.sd_balance); }
        } else if (r >= SHOP_TAP_MOVE) {
            int item = r - SHOP_TAP_MOVE;
            touch_port_show_shop(false); setup_begin_place(&tank, item);
            LOGI(TAG, "shop: MOVE %s - placement page up", SD_ITEMS[item].name);
        } else if (r == SHOP_TAP_BUY + SHOP_ITEM_LAB) {
            if (progression_lab_buy(&tank)) { audio_port_play(SND_CONFIRM, AUDIO_PITCH_ONE); LOGI(TAG, "shop: THE FISH LAB unlocked, %d sand dollars left", (int)tank.sd_balance); }
            else LOGI(TAG, "shop: THE FISH LAB refused (balance %d, price %d)", (int)tank.sd_balance, SD_PRICE_LAB);
        } else if (r == SHOP_TAP_BUY + SHOP_ITEM_BREED) {
            if (progression_breed_buy(&tank)) { audio_port_play(SND_CONFIRM, AUDIO_PITCH_ONE); LOGI(TAG, "shop: SELECTIVE BREEDING unlocked, %d sand dollars left", (int)tank.sd_balance); }
            else LOGI(TAG, "shop: SELECTIVE BREEDING refused (balance %d, price %d)", (int)tank.sd_balance, SD_PRICE_BREED);
        } else if (r >= SHOP_TAP_BUY) {
            int item = r - SHOP_TAP_BUY;
            const int had = progression_stage(&tank, item);
            if (progression_buy(&tank, item)) {
                audio_port_play(SND_CONFIRM, AUDIO_PITCH_ONE);
                if (had) LOGI(TAG, "shop: %s upgraded to stage %d, %d sand dollars left", SD_ITEMS[item].name, progression_stage(&tank, item), (int)tank.sd_balance);
                else LOGI(TAG, "shop: %s unlocked, %d sand dollars left", SD_ITEMS[item].name, (int)tank.sd_balance);
                if (tank_decor_placeable(item) && !had) { touch_port_show_shop(false); setup_begin_place(&tank, item); LOGI(TAG, "shop: placement page up for the %s", SD_ITEMS[item].name); }
            } else LOGI(TAG, "shop: %s refused (balance %d, price %d)", SD_ITEMS[item].name, (int)tank.sd_balance, progression_next_price(&tank, item));
        }
    }

    brightness_apply(tank.night);
    tank.hold_light = (setup_active() && !setup_is_about()) || touch_port_confirm_up();
    tank.ui_cover = tank.hold_light || touch_port_milestones() || touch_port_settings() || touch_port_updates() || touch_port_shop() || touch_port_collection()
                    || touch_port_battery() || touch_port_shelf() || adv_up();

    tank_tick(&tank, dt, advise_tick);
    progression_tick(&tank, dt);
    battery_frame(now, false);
    if (llm_ok && advisor_core_damaged()) notice_model_damaged();
    notice_tick(&tank, dt, tank.ui_cover || setup_holds_notices(&tank) || s_loading_last || render_give_modal_step(&tank) != RENDER_GM_OFF
                || render_gift_up(&tank) || link_dev_page_up());
    { int cue = notice_take_cue(); if (cue >= 0) audio_port_play(cue, AUDIO_PITCH_ONE); }
    {
        static bool loop_on;
        bool loop = setup_active() && !setup_is_birth() && setup_page() == SETUP_PG_BUBBLES;
        if (loop != loop_on) { if (loop) audio_port_play(SND_BUBBLES_LOOP, AUDIO_PITCH_ONE); else audio_port_stop(SND_BUBBLES_LOOP); loop_on = loop; }
    }
    {
        static int prev_sel = -1;
        int s = touch_port_selected();
        if (s >= 0 && prev_sel < 0) audio_port_play(SND_CARD_OPEN, AUDIO_PITCH_ONE);
        if (s < 0 && prev_sel >= 0) audio_port_play(SND_CARD_CLOSE, AUDIO_PITCH_ONE);
        prev_sel = s;
    }
    if (!touch_port_confirm_up()) {
        int nb = setup_poll_birth(&tank);
        if (nb >= 0) { touch_port_dismiss(); audio_port_play(SND_ARRIVAL, AUDIO_PITCH_ONE); LOGI(TAG, "a new fry, %s: birth flow up", tank.fish[nb].name); }
    }

    render_frame(now, dt, NULL, render_us, flush_us);
    touch_port_poll(&tank);       /* extra sample inside the frame, as upstream (keeps quick taps) */
    (*frames_since_log)++;
}

/* ---- status line every 10 s ---- */
static long rss_kb(void) {
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f) return -1;
    long size = 0, rss = 0;
    if (fscanf(f, "%ld %ld", &size, &rss) != 2) rss = -1;
    fclose(f);
    long page = sysconf(_SC_PAGESIZE);
    return rss > 0 ? rss * page / 1024 : -1;
}

static void status_log(int64_t now, int64_t since, int64_t frames, int64_t render_us, int64_t flush_us, float dt_max) {
    float fps = frames * 1e6f / (float)(now - since);
    LOGI(TAG, "status: %.1f fps (%lld frames), render %.1f ms flush %.1f ms, dt max %.0f ms | rss %ld KB | llm %lu dec avg %lld ms max %lld ms conf %.2f | bat %s %d mV st %d%s | vol %d%% | bright %d%% | screen %s",
         fps, (long long)frames, frames ? render_us / 1000.0 / (double)frames : 0.0, frames ? flush_us / 1000.0 / (double)frames : 0.0, dt_max * 1000.0f,
         rss_kb(), advisor_llm_decisions(), (long long)(advisor_llm_avg_us() / 1000), (long long)(advisor_llm_max_us() / 1000), advisor_llm_avg_conf(),
         s_bat_ok ? "ok" : "no", s_bat_mv, s_bat_state, s_bat_ok ? "" : "(unreadable)", audio_port_volume(), brightness_level(), pt_screen_is_off() ? "off" : "on");
}

static void on_signal(int sig) { (void)sig; s_quit = true; }

/* ---- boot, after firmware app_main ---- */
static void boot(void) {
    kv_load();
    app_mkdir_p(app_saves_dir());

    brightness_init();
    render_set_gfx_level(kv_get_u8("gfx", 0));          /* 0/unknown = HIGH inside render */
    render_set_vignette(kv_get_u8("vigoff", 0) != 1);
    bat_hist_load();

    fb[0] = malloc((size_t)TANK_W * TANK_H * sizeof(uint16_t));
    fb[1] = malloc((size_t)TANK_W * TANK_H * sizeof(uint16_t));
    memset(fb[0], 0, (size_t)TANK_W * TANK_H * 2);
    memset(fb[1], 0, (size_t)TANK_W * TANK_H * 2);
    LOGI(TAG, "framebuffers: %s (%u x %u x 2 = %u B each)", fb[0] && fb[1] ? "ok" : "FAILED", (unsigned)TANK_W, (unsigned)TANK_H, (unsigned)(TANK_W * TANK_H * 2));
    render_clock_us = esp_timer_get_time;

    /* the glass first, then touch (its fake chip is fed from evdev) */
    bool disp_ok = display_port_init();
    pt_touch_evdev_init();
    if (!touch_port_init()) LOGW(TAG, "touch_port_init failed: no touch input");
    touch_port_set_inverted(true);                      /* the picture is sent turned 180 degrees */
    touch_port_set_bias(-10);                           /* cancel the round port's CAL_LAND: evdev coords are already true */
    touch_port_set_log(true);                           /* one log line per press, at its release */
    LOGI(TAG, "touch: inverted, bias %d, mirror %d", touch_port_bias(), touch_port_mirror());

    battery_port_init(board_i2c_bus());
    adv_load();
    s_key_fd = disc_hw_keys_open();
    LOGI(TAG, "keys: %s", s_key_fd >= 0 ? "x2000_key open" : "NOT available");
    {
        unsigned pct = 0;
        if (disc_hw_backlight_get(&pct) == 0) LOGI(TAG, "backlight at launch: %u%%", pct);
        display_port_wake();                            /* make sure the panel is on at the policy's level */
    }

    /* LLM advisor */
    {
        char mp[600], tp[600];
        snprintf(mp, sizeof mp, "%s", app_path("model_q4.bin"));
        char mp2[600]; snprintf(mp2, sizeof mp2, "%s", mp);
        snprintf(tp, sizeof tp, "%s", app_path("tokenizer.bin"));
        llm_ok = advisor_llm_init(mp2, tp);
        LOGI(TAG, "advisor: %s", llm_ok ? "LLM" : "rules (model missing or refused)");
    }

    /* renderer caches (the DISC's RAM is plentiful: plain malloc) */
    uint16_t *scene = malloc((size_t)TANK_W * TANK_H * sizeof(uint16_t));
    if (scene) render_set_scene_cache(scene); else LOGW(TAG, "no scene cache: full redraw per frame");
    render_set_bake_scratch(bake_alloc, gl_free);
    if (scene) {
        render_set_grass_loop(gl_alloc, gl_free, GRASS_LOOP_BUDGET);
        render_grass_loop_lock(GRASS_LOOP_MOMENTS);
        render_grass_loop_on(GRASS_LOOP_ON);
    }
    uint8_t *vig = malloc(render_vignette_cache_bytes());
    if (vig) render_set_vignette_cache(vig);
    void *ds = malloc(render_decor_scratch_size());
    if (ds) render_set_decor_scratch(ds);
    uint32_t *dirty = malloc((size_t)RENDER_DIRTY_WORDS * 4);
    if (dirty) render_set_dirty_mask(dirty); else LOGW(TAG, "no dirty mask: full redraw per frame");
    uint16_t *card = malloc((size_t)RENDER_CARD_W * RENDER_CARD_H * 2);
    if (card) render_set_card_cache(card);
    render_set_modal_alloc(card_bake_alloc, gl_free);
    {
        uint32_t vh = 0;
        int64_t t0 = esp_timer_get_time();
        int n = render_vicons_warm(&vh);
        float ms = (esp_timer_get_time() - t0) / 1e3f;
        if (vh == RENDER_VICONS_HASH) LOGI(TAG, "card icons: %d made in %.1f ms, pixels 0x%08x match", n, ms, (unsigned)vh);
        else LOGW(TAG, "card icons: %d made in %.1f ms, pixels 0x%08x NOT the sim's 0x%08x", n, ms, (unsigned)vh, (unsigned)RENDER_VICONS_HASH);
    }
    void *dep = malloc(render_depth_buf_bytes());
    render_set_depth_buf(dep);
    LOGI(TAG, "caches: scene %s vig %s decor %s dirty %s card %s depth %s", scene ? "ok" : "NO", vig ? "ok" : "NO", ds ? "ok" : "NO",
         dirty ? "ok" : "NO", card ? "ok" : "NO", dep ? "ok" : "NO");

    audio_port_init(board_i2c_bus());
    tank_events_set(on_tank_event, NULL);

    tank_init(&tank, (uint32_t)esp_timer_get_time() ^ 0xC0FFEEu);
    tank_entropy = pt_entropy;
    progression_cap_hook = cap_breach;
    tank_link_swim_hook = swim_breach;
    {
        gift_book_t *gb = calloc(1, sizeof(gift_book_t));
        if (gb) { gb->persist = true; gift_attach(&tank, gb); }
        LOGI(TAG, "gift notes %s (%u B)", gb ? "ok" : "none", (unsigned)sizeof(gift_book_t));
    }
    {
        swap_book_t *sb = calloc(1, sizeof(swap_book_t));
        if (sb) { sb->persist = true; sb->peer_edge = -1; swap_attach(&tank, sb); }
        LOGI(TAG, "swap book %s (%u B)", sb ? "ok" : "none", (unsigned)sizeof(swap_book_t));
    }
    collection_set_more(calloc(1, collection_more_size()));

    shelf_boot(clock_port_now_unix());
    progression_set_jelly(false);
    LOGI(TAG, "shelf: %s on the glass (tank %u, place %d), %d on the shelf, %d places free", shelf_now()->name, (unsigned)shelf_now()->id, shelf_now()->pos,
         shelf_count(), shelf_free_places());
    {
        float h = progression_boot(&tank);
        LOGI(TAG, "cold boot: %s%.1f h lived through since the save | hunger[0] %.1f | clock %lld",
             h < 0 ? "no save or no clock, " : "", h < 0 ? 0.0f : h, tank.n_fish ? tank.fish[0].hunger : 0.0f, (long long)clock_port_now_unix());
    }
    progression_shelf_settle(&tank);
    if (progression_erase_settled_take()) LOGW(TAG, "ERASE EVERYTHING had been finished at this boot: a new board");
    if (progression_swap_carry(&tank)) s_load_swap = true;
    notice_sync(&tank);
    {
        uint32_t r = progression_loaded_release();
        if (r) LOGI(TAG, "the save was written by v%d.%d.%d.%d", (int)(r >> 24), (int)(r >> 16 & 255), (int)(r >> 8 & 255), (int)(r & 255));
        else LOGI(TAG, "the save predates release numbers (or there was none)");
        if (r && r < (uint32_t)PT_RELEASE_NUM) notice_updated();
    }
    if (strcmp(board_port_hw(), PT_BOARD) != 0) LOGW(TAG, "board_port_hw %s != PT_BOARD %s", board_port_hw(), PT_BOARD);
    LOGI(TAG, "population %d (cap %d): %s + %s | version %s (upstream %s, release %u)", tank.n_fish, POP_CAP,
         tank.n_fish > 0 ? tank.fish[0].name : "-", tank.n_fish > 1 ? tank.fish[1].name : "-", version_port_string(), PT_RELEASE, (unsigned)PT_RELEASE_NUM);
    if (progression_setup_pending()) { setup_begin(&tank); LOGI(TAG, "first-run setup: welcome, names, colours"); }
    battery_frame(esp_timer_get_time(), true);
    LOGI(TAG, "boot done (%s)", disp_ok ? "display ok" : "NO DISPLAY");
}

static void cleanup(void) {
    pt_audio_shutdown();
    if (pt_screen_is_off()) display_port_wake();
    display_port_shutdown();
    pt_touch_evdev_close();
    if (s_key_fd >= 0) { close(s_key_fd); s_key_fd = -1; }
}

int main(int argc, char **argv) {
    int level = PT_LOG_INFO;
    size_t max_bytes = 4u * 1024u * 1024u;
    char cv[160];
    const char *env = getenv("PT_LOG_LEVEL");
    if (env && env[0]) { int l = pt_log_parse_level(env); if (l >= 0) level = l; }
    else if (app_cfg_get("log_level", cv, sizeof cv)) { int l = pt_log_parse_level(cv); if (l >= 0) level = l; }
    env = getenv("PT_LOG_MAX");
    if (env && env[0]) { long v = atol(env); if (v > 4096) max_bytes = (size_t)v; }
    else if (app_cfg_get("log_max", cv, sizeof cv)) { long v = atol(cv); if (v > 4096) max_bytes = (size_t)v; }
    if (!getenv("PT_LOG_FILE") && app_cfg_get("log_file", cv, sizeof cv) && cv[0]) setenv("PT_LOG_FILE", cv, 1);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--log-level") && i + 1 < argc) { int l = pt_log_parse_level(argv[++i]); if (l >= 0) level = l; }
        else if (!strcmp(argv[i], "--log-max") && i + 1 < argc) { long v = atol(argv[++i]); if (v > 4096) max_bytes = (size_t)v; }
    }
    pt_log_init(app_logs_dir(), level, max_bytes);
    LOGI(TAG, "==================================================================");
    LOGI(TAG, "pocket-tank DISC port %s (upstream %s, board %s) pid %d, log %s", version_port_string(), PT_RELEASE, PT_BOARD, (int)getpid(),
         pt_log_path() ? pt_log_path() : "(no log file)");
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    boot();

    int64_t last = esp_timer_get_time();
    int64_t log_t = last, frames = 0, render_us = 0, flush_us = 0;
    float dt_max = 0;
    for (int64_t frame_i = 0; !s_quit && !s_restart; frame_i++) {
        int64_t t0 = esp_timer_get_time();
        frame_step(&last, &frames, &render_us, &flush_us, &dt_max);
        int64_t t1 = esp_timer_get_time();
        if (t1 - log_t > 10LL * 1000000) {
            status_log(t1, log_t, frames, render_us, flush_us, dt_max);
            log_t = t1; frames = 0; render_us = 0; flush_us = 0; dt_max = 0;
        }
        int64_t spent = t1 - t0;
        int64_t goal = (int64_t)(pt_screen_is_off() ? OFF_FRAME_MIN_MS : FRAME_MIN_MS) * 1000;
        if (spent < goal) usleep((useconds_t)(goal - spent));
        (void)frame_i;
    }
    LOGI(TAG, "shutting down%s", s_restart ? " (restart as a new board)" : "");
    cleanup();
    pt_log_close();
    if (s_restart) {
        char exe[512];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        if (n > 0) {
            exe[n] = 0;
            execl(exe, exe, (char *)NULL);
        }
        /* exec failed: exit so the launcher may start the app again */
    }
    return 0;
}
