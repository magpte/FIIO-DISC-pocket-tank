/* log.c - on-device debug log (see log.h). */
#define _GNU_SOURCE
#include "log.h"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static FILE *s_f;
static char  s_path[512];
static int   s_level = PT_LOG_INFO;
static size_t s_max = 4u * 1024u * 1024u;
static size_t s_size;
static int64_t s_t0_us;

static int64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

int pt_log_parse_level(const char *s) {
    if (!s || !s[0]) return -1;
    if (!strcasecmp(s, "error") || !strcmp(s, "1")) return PT_LOG_ERROR;
    if (!strcasecmp(s, "warn") || !strcasecmp(s, "warning") || !strcmp(s, "2")) return PT_LOG_WARN;
    if (!strcasecmp(s, "info") || !strcmp(s, "3")) return PT_LOG_INFO;
    if (!strcasecmp(s, "debug") || !strcmp(s, "4")) return PT_LOG_DEBUG;
    if (!strcasecmp(s, "none") || !strcasecmp(s, "off") || !strcmp(s, "0")) return PT_LOG_NONE;
    return -1;
}

void pt_log_set_level(int level) { s_level = level; }
int  pt_log_level(void) { return s_level; }
const char *pt_log_path(void) { return s_path[0] ? s_path : NULL; }

void pt_log_init(const char *log_dir, int level, size_t max_bytes) {
    pthread_mutex_lock(&s_mx);
    s_t0_us = mono_us();
    s_level = level;
    if (max_bytes) s_max = max_bytes;
    if (s_f) { fclose(s_f); s_f = NULL; }
    s_path[0] = 0;
    if (!log_dir || !log_dir[0]) { pthread_mutex_unlock(&s_mx); return; }
    mkdir(log_dir, 0755);
    snprintf(s_path, sizeof s_path, "%s/pocket_tank.log", log_dir);
    const char *env = getenv("PT_LOG_FILE");
    if (env && env[0]) { snprintf(s_path, sizeof s_path, "%s", env); }
    s_f = fopen(s_path, "a");
    if (!s_f) { fprintf(stderr, "log: cannot open %s: %s\n", s_path, strerror(errno)); s_path[0] = 0; }
    else {
        fseek(s_f, 0, SEEK_END);
        s_size = (size_t)ftell(s_f);
    }
    pthread_mutex_unlock(&s_mx);
}

void pt_log_close(void) {
    pthread_mutex_lock(&s_mx);
    if (s_f) { fflush(s_f); fsync(fileno(s_f)); fclose(s_f); s_f = NULL; }
    pthread_mutex_unlock(&s_mx);
}

static void rotate_locked(void) {
    if (!s_f) return;
    fflush(s_f); fclose(s_f); s_f = NULL;
    char old[540];
    snprintf(old, sizeof old, "%s.1", s_path);
    rename(s_path, old);                 /* one generation kept: the .1 is overwritten */
    s_f = fopen(s_path, "a");
    s_size = 0;
}

static void write_line(int level, const char *tag, const char *msg) {
    pthread_mutex_lock(&s_mx);
    if (!s_f || level > s_level || level == PT_LOG_NONE) { pthread_mutex_unlock(&s_mx); return; }
    if (s_max && s_size > s_max) rotate_locked();
    if (!s_f) { pthread_mutex_unlock(&s_mx); return; }
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct tm tm;
    localtime_r(&tv.tv_sec, &tm);
    int64_t ms = (mono_us() - s_t0_us) / 1000;
    static const char LV[] = "?EWID";  /* index by level: 0 ?, 1 E, 2 W, 3 I, 4 D */
    char ch = (level >= 1 && level <= 4) ? LV[level] : '?';
    int n = fprintf(s_f, "%04d-%02d-%02d %02d:%02d:%02d.%03d [%c] [+%8lld.%03lld] %s: %s\n",
                    tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, (int)(tv.tv_usec / 1000),
                    ch, (long long)(ms / 1000), (long long)(ms % 1000), tag ? tag : "-", msg);
    if (n > 0) s_size += (size_t)n;
    fflush(s_f);
    if (getenv("PT_LOG_STDERR")) fprintf(stderr, "%s: %s\n", tag ? tag : "-", msg);
    pthread_mutex_unlock(&s_mx);
}

void pt_log_vwrite(int level, const char *tag, const char *fmt, va_list ap) {
    if (level > s_level || level == PT_LOG_NONE) return;
    char buf[900];
    vsnprintf(buf, sizeof buf, fmt, ap);
    write_line(level, tag, buf);
}

void pt_log_write(int level, const char *tag, const char *fmt, ...) {
    if (level > s_level || level == PT_LOG_NONE) return;
    char buf[900];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    write_line(level, tag, buf);
}

/* ESP-IDF ESP_LOGx -> host_log(tag, fmt, ...) (src/esp_shim). Its lines are the
 * upstream common/ code's; they go in at INFO (or DEBUG when they came from
 * the touch chip's chatty per-poll reads, which upstream marks by text). */
void host_log(const char *tag, const char *fmt, ...) {
    char buf[900];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    int lv = PT_LOG_INFO;
    if (fmt && (strstr(fmt, "CST92") || strstr(fmt, "touch"))) lv = PT_LOG_DEBUG;
    write_line(lv, tag, buf);
}
