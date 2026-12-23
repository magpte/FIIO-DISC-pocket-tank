/* app.h - app directory + tiny persistent settings store (settings.kv). */
#ifndef PT_APP_H
#define PT_APP_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* the directory the executable lives in (/proc/self/exe), and paths under it */
const char *app_dir(void);
const char *app_path(const char *rel);            /* static buffer, valid until next call */
const char *app_saves_dir(void);                  /* <app>/saves */
const char *app_logs_dir(void);                   /* <app>/logs  */
bool app_mkdir_p(const char *path);
bool app_write_file_atomic(const char *path, const void *data, size_t n);  /* tmp (same dir) + fsync + rename */
int  app_read_file(const char *path, void *buf, size_t max, size_t *total_out);  /* bytes read, -1 if absent */

/* settings.kv: small key=hex lines in <saves>/settings.kv */
void kv_load(void);
int  kv_get_u8(const char *key, int dflt);
bool kv_put_u8(const char *key, int v);
bool kv_get_blob(const char *key, void *buf, size_t max, size_t *got);
bool kv_put_blob(const char *key, const void *data, size_t n);
bool kv_del(const char *key);

/* <app>/debug.cfg: plain "key = value" lines on the TF card next to the
 * executable (log_level, log_max, log_file, atten, touch_dev, touch_name,
 * touch_swap, touch_mirror_x, touch_mirror_y). Edit it on a PC to change
 * the device's log level or touch mapping without rebuilding. */
bool app_cfg_get(const char *key, char *val, size_t valsz);
#endif
