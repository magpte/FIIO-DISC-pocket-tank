#ifndef DISC_HW_H
#define DISC_HW_H

#ifdef __cplusplus
extern "C" {
#endif

#define DISC_HW_PCM_CARD 0
#define DISC_HW_PCM_DEVICE 3

typedef struct disc_hw_audio disc_hw_audio;

typedef enum {
    DISC_HW_DAC_FILTER_LOW_LATENCY_FAST = 0,
    DISC_HW_DAC_FILTER_LOW_LATENCY_SLOW = 1,
    DISC_HW_DAC_FILTER_SLOW = 2,
    DISC_HW_DAC_FILTER_FAST = 3,
    DISC_HW_DAC_FILTER_SUPER_SLOW = 4,
    DISC_HW_DAC_FILTER_SUPER_FAST = 5,
} disc_hw_dac_filter;

typedef enum {
    DISC_HW_KEY_UNKNOWN = 0,
    DISC_HW_KEY_POWER = 1,
    DISC_HW_KEY_PLAY = 2,
    DISC_HW_KEY_VOLUME_DOWN = 3,
    DISC_HW_KEY_VOLUME_UP = 4,
} disc_hw_key;

int disc_hw_audio_open(disc_hw_audio **audio, unsigned int rate_hz);
void disc_hw_audio_close(disc_hw_audio *audio);
int disc_hw_audio_set_rate(disc_hw_audio *audio, unsigned int rate_hz);
int disc_hw_audio_set_attenuation(disc_hw_audio *audio, unsigned int left, unsigned int right);
int disc_hw_audio_set_filter(disc_hw_audio *audio, disc_hw_dac_filter filter);
int disc_hw_audio_set_dre(disc_hw_audio *audio, int enabled);
int disc_hw_audio_set_mute(disc_hw_audio *audio, int muted);
int disc_hw_audio_set_power(disc_hw_audio *audio, int powered);

int disc_hw_backlight_get(unsigned int *percent);
int disc_hw_backlight_set(unsigned int percent);
int disc_hw_screen_set(unsigned int brightness_percent);
int disc_hw_touch_set_awake(int awake);

int disc_hw_battery_current_raw(int *current);
int disc_hw_battery_voltage_uv(int *microvolts);
int disc_hw_battery_temperature_decic(int *decicelsius);

int disc_hw_keys_open(void);
int disc_hw_keys_read(int fd, unsigned int *code, int *value);
disc_hw_key disc_hw_key_from_code(unsigned int code);

#ifdef __cplusplus
}
#endif

#endif
