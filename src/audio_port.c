/* audio_port.c - DISC sound output for pocket-tank's mixer (common/audio.c).
 *
 * The mixer renders 16 kHz mono s16; the DISC's DAC path (libdisc_hw audio
 * session + tinyalsa hw:0,3) wants 48 kHz stereo S32_LE. A player thread
 * renders 20 ms blocks (320 source samples), upsamples x3 (linear), writes
 * 960 stereo frames (20 ms at 48 kHz) per pcm_writei. Volume is the mixer's
 * own 0..100 % (audio_set_volume), saved in settings.kv ("volume").
 *
 * Shutdown order follows the SDK: stop & close the PCM first, then release
 * the DAC session (disc_hw_audio_close). */
#define _GNU_SOURCE
#include "audio_port.h"
#include "audio.h"
#include "sounds.h"
#include "app.h"
#include "log.h"
#include "esp_timer.h"
#include "disc_hw.h"
#include <tinyalsa/asoundlib.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *TAG = "audio";
#define RATE 48000
#define FRAMES 960                 /* 20 ms at 48 kHz */
#define SRC_N  (FRAMES / 3)        /* 320 samples at 16 kHz */
#define CHANNELS 2

static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static disc_hw_audio *s_audio;
static struct pcm *s_pcm;
static pthread_t s_th;
static volatile bool s_run;
static bool s_thread;
static uint8_t *s_bank;
static int s_vol = 100, s_saved_vol = 100;
static bool s_ready;
static long s_cues, s_written;
static uint64_t s_first_cue_us;
static int s_att = 72;

static int16_t s_prev;            /* last source sample (upsampler state) */

static const char *state_locked(void) {
    if (!s_pcm) return "down";
    return s_vol == 0 ? "muted" : "up";
}

const char *audio_port_state(void) { return state_locked(); }
bool audio_port_up(void) { return s_pcm != NULL; }
int  audio_port_volume(void) { return s_vol; }
void audio_port_prewarm(void) {}
void audio_port_tune(int codec_ms, int amp_ms, int idle_s) { (void)codec_ms; (void)amp_ms; (void)idle_s; }
void audio_port_deep_sleep_pins(void) {}

static bool write_all(const int32_t *frames, unsigned count) {
    while (count) {
        int w = pcm_writei(s_pcm, frames, count);
        if (w < 0) {
            static int64_t last_err_log_us;
            int64_t now = esp_timer_get_time();
            if (now - last_err_log_us > 2000000) {
                last_err_log_us = now;
                LOGE(TAG, "pcm_writei: %s (%d)", pcm_get_error(s_pcm), w);
            }
            return false;
        }
        if (w == 0) return true;           /* tinyalsa 1.1.1: the whole block was taken */
        if ((unsigned)w > count) return false;
        frames += (size_t)w * CHANNELS;
        count -= (unsigned)w;
    }
    return true;
}

static void *player(void *arg) {
    (void)arg;
    int16_t src[SRC_N];
    int32_t out[FRAMES * CHANNELS];
    LOGI(TAG, "player thread up: 16k mono -> 48k stereo S32_LE, %d frames a block", FRAMES);
    while (s_run) {
        pthread_mutex_lock(&s_mx);
        int live = s_ready ? audio_render(src, SRC_N) : 0;
        pthread_mutex_unlock(&s_mx);
        if (!s_ready) { memset(src, 0, sizeof src); }
        int32_t prev = s_prev;
        for (int i = 0; i < SRC_N; i++) {
            int32_t cur = src[i];
            int32_t d = cur - prev;
            int32_t a = prev + d / 3;
            int32_t b = prev + (d * 2) / 3;
            int32_t *o = &out[i * 3 * CHANNELS];
            int32_t v0 = prev << 16, v1 = a << 16, v2 = b << 16;
            o[0] = v0; o[1] = v0;
            o[2] = v1; o[3] = v1;
            o[4] = v2; o[5] = v2;
            prev = cur;
        }
        s_prev = (int16_t)prev;
        if (!write_all(out, FRAMES)) { usleep(20000); continue; }
        s_written++;
        (void)live;
    }
    LOGI(TAG, "player thread exit");
    return NULL;
}

bool audio_port_init(i2c_master_bus_handle_t bus) {
    (void)bus;
    /* sound bank next to the executable */
    const char *bank_path = app_path("sounds.bin");
    s_bank = malloc(SND_BANK_BYTES);
    size_t got = 0;
    if (s_bank) {
        int r = app_read_file(bank_path, s_bank, SND_BANK_BYTES, &got);
        if (r != (int)SND_BANK_BYTES) {
            LOGE(TAG, "sound bank %s: read %d bytes, want %u - silent", bank_path, r, (unsigned)SND_BANK_BYTES);
            free(s_bank); s_bank = NULL;
        }
    }
    if (s_bank) {
        audio_init(s_bank, SND_BANK_BYTES);
        s_ready = true;
        LOGI(TAG, "sound bank %u bytes loaded (%d cues)", (unsigned)SND_BANK_BYTES, (int)SND_COUNT);
    }
    int v = kv_get_u8("volume", 100);
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    s_vol = s_saved_vol = v;
    audio_set_volume(s_vol);
    const char *ea = getenv("PT_ATTEN");
    char abuf[32];
    if ((!ea || !ea[0]) && app_cfg_get("atten", abuf, sizeof abuf)) ea = abuf;
    if (ea && ea[0]) { s_att = atoi(ea); if (s_att < 0) s_att = 0; if (s_att > 255) s_att = 255; }

    int r = disc_hw_audio_open(&s_audio, RATE);
    if (r != 0) {
        LOGE(TAG, "disc_hw_audio_open(%d) failed: %d%s - running silent", RATE, r, r < 0 ? strerror(-r) : "");
        s_audio = NULL;
        return s_ready;      /* mixer usable (volume/page), no output device */
    }
    LOGI(TAG, "DAC session open at %d Hz (attenuation %d/255)", RATE, s_att);
    int a = disc_hw_audio_set_attenuation(s_audio, (unsigned)s_att, (unsigned)s_att);
    if (a != 0) LOGW(TAG, "set_attenuation(%d): %d", s_att, a);
    int m = disc_hw_audio_set_mute(s_audio, 0);
    if (m != 0) LOGW(TAG, "set_mute(0): %d", m);

    struct pcm_config cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.channels = CHANNELS;
    cfg.rate = RATE;
    cfg.period_size = RATE / 50;
    cfg.period_count = 4;
    cfg.format = PCM_FORMAT_S32_LE;
    cfg.start_threshold = 1;
    s_pcm = pcm_open(DISC_HW_PCM_CARD, DISC_HW_PCM_DEVICE, PCM_OUT, &cfg);
    if (!s_pcm || !pcm_is_ready(s_pcm)) {
        LOGE(TAG, "pcm_open(hw:%d,%d) failed: %s", DISC_HW_PCM_CARD, DISC_HW_PCM_DEVICE, s_pcm ? pcm_get_error(s_pcm) : "out of memory");
        if (s_pcm) { pcm_close(s_pcm); s_pcm = NULL; }
        disc_hw_audio_close(s_audio); s_audio = NULL;
        return s_ready;
    }
    LOGI(TAG, "PCM hw:%d,%d open: %u Hz, %u ch, S32_LE, period %u x %u", DISC_HW_PCM_CARD, DISC_HW_PCM_DEVICE,
         cfg.rate, cfg.channels, cfg.period_size, cfg.period_count);
    s_run = true;
    if (pthread_create(&s_th, NULL, player, NULL) == 0) s_thread = true;
    else { LOGE(TAG, "pthread_create(player) failed"); s_run = false; }
    return s_ready;
}

void audio_port_play(int cue, int pitch_q8) {
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
    int started = 0;
    if (s_ready) {
        pthread_mutex_lock(&s_mx);
        started = audio_play(cue, pitch_q8, now_ms) ? 1 : 0;
        pthread_mutex_unlock(&s_mx);
    }
    s_cues++;
    if (!s_first_cue_us) s_first_cue_us = (uint64_t)esp_timer_get_time();
    LOGD(TAG, "cue %s(%d) pitch %d -> %s%s", audio_cue_name(cue), cue, pitch_q8, started ? "playing" : "dropped/cooldown", s_pcm ? "" : " (no PCM)");
}

void audio_port_stop(int cue) {
    pthread_mutex_lock(&s_mx);
    if (s_ready) audio_stop(cue);
    pthread_mutex_unlock(&s_mx);
    LOGD(TAG, "stop cue %s(%d)", audio_cue_name(cue), cue);
}

void audio_port_set_volume(int pct) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    s_vol = s_saved_vol = pct;
    pthread_mutex_lock(&s_mx);
    if (s_ready) audio_set_volume(pct);
    pthread_mutex_unlock(&s_mx);
    kv_put_u8("volume", pct);
    LOGI(TAG, "volume %d%% (saved)", pct);
}

void audio_port_preview_volume(int pct) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    s_vol = pct;
    pthread_mutex_lock(&s_mx);
    if (s_ready) audio_set_volume(pct);
    pthread_mutex_unlock(&s_mx);
    LOGD(TAG, "volume preview %d%%", pct);
}

void audio_port_restore_volume(void) {
    s_vol = s_saved_vol;
    pthread_mutex_lock(&s_mx);
    if (s_ready) audio_set_volume(s_vol);
    pthread_mutex_unlock(&s_mx);
    LOGD(TAG, "volume restored %d%%", s_vol);
}

void audio_port_sleep(void) {
    pthread_mutex_lock(&s_mx);
    if (s_ready) audio_stop_all();
    pthread_mutex_unlock(&s_mx);
    LOGI(TAG, "audio sleep: voices stopped (%ld cues, %ld blocks written)", s_cues, s_written);
}

/* extra (not in audio_port.h): close on app exit, PCM first, then the DAC session */
void pt_audio_shutdown(void) {
    if (s_thread) { s_run = false; pthread_join(s_th, NULL); s_thread = false; }
    if (s_pcm) { pcm_close(s_pcm); s_pcm = NULL; LOGI(TAG, "PCM closed"); }
    if (s_audio) { disc_hw_audio_close(s_audio); s_audio = NULL; LOGI(TAG, "DAC session closed"); }
    LOGI(TAG, "audio shutdown done (%ld cues, %ld blocks)", s_cues, s_written);
}
