/* log.h - on-device debug log for the DISC port (pocket-tank).
 *
 * Writes one line per event to <app dir>/logs/pocket_tank.log (append), with
 * wall-clock time, monotonic ms, level and tag. Rotates once to *.1 when the
 * file passes PT_LOG_MAX (default 512 KB). The level comes from --log-level,
 * the PT_LOG_LEVEL env var, or log_level in <app>/debug.cfg; default INFO.
 * PT_LOG_FILE overrides the path, PT_LOG_STDERR=1 mirrors to stderr.
 *
 * host_log() is the ESP-IDF shim (shim ESP_LOGx macros -> host_log): the
 * upstream common/ and touch port log through it, so their lines land here. */
#ifndef PT_LOG_H
#define PT_LOG_H
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>

enum { PT_LOG_NONE = 0, PT_LOG_ERROR = 1, PT_LOG_WARN = 2, PT_LOG_INFO = 3, PT_LOG_DEBUG = 4 };

void   pt_log_init(const char *log_dir, int level, size_t max_bytes);
void   pt_log_close(void);
void   pt_log_set_level(int level);
int    pt_log_level(void);
const char *pt_log_path(void);
int    pt_log_parse_level(const char *s);           /* "error|warn|info|debug|none" or "0..4"; -1 unknown */
void   pt_log_write(int level, const char *tag, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void   pt_log_vwrite(int level, const char *tag, const char *fmt, va_list ap);
void   host_log(const char *tag, const char *fmt, ...);   /* ESP_LOGx shim sink */

#define LOGE(tag, ...) pt_log_write(PT_LOG_ERROR, tag, __VA_ARGS__)
#define LOGW(tag, ...) pt_log_write(PT_LOG_WARN,  tag, __VA_ARGS__)
#define LOGI(tag, ...) pt_log_write(PT_LOG_INFO,  tag, __VA_ARGS__)
#define LOGD(tag, ...) pt_log_write(PT_LOG_DEBUG, tag, __VA_ARGS__)
/* detailed path: kept at DEBUG like LOGD, same as the lines it replaces */
#define LOGDBG(tag, ...) pt_log_write(PT_LOG_DEBUG, tag, __VA_ARGS__)
#endif
