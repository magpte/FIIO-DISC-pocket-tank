/* app.c - app directory helpers + the small settings store (see app.h). */
#define _GNU_SOURCE
#include "app.h"
#include "log.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char s_dir[512];
static char s_buf[600];

const char *app_dir(void) {
    if (s_dir[0]) return s_dir;
    ssize_t n = readlink("/proc/self/exe", s_dir, sizeof s_dir - 1);
    if (n <= 0) { snprintf(s_dir, sizeof s_dir, "."); return s_dir; }
    s_dir[n] = 0;
    char *slash = strrchr(s_dir, '/');
    if (slash && slash != s_dir) *slash = 0; else snprintf(s_dir, sizeof s_dir, ".");
    return s_dir;
}

const char *app_path(const char *rel) {
    snprintf(s_buf, sizeof s_buf, "%s/%s", app_dir(), rel);
    return s_buf;
}

static char s_saves[600], s_logs[600];
const char *app_saves_dir(void) { if (!s_saves[0]) snprintf(s_saves, sizeof s_saves, "%s/saves", app_dir()); return s_saves; }
const char *app_logs_dir(void)  { if (!s_logs[0])  snprintf(s_logs, sizeof s_logs, "%s/logs", app_dir()); return s_logs; }

bool app_mkdir_p(const char *path) {
    char tmp[600];
    if (!path || !path[0]) return false;
    snprintf(tmp, sizeof tmp, "%s", path);
    size_t n = strlen(tmp);
    if (n > 1 && tmp[n - 1] == '/') tmp[n - 1] = 0;
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return false;
        *p = '/';
    }
    return mkdir(tmp, 0755) == 0 || errno == EEXIST;
}

bool app_write_file_atomic(const char *path, const void *data, size_t n) {
    char tmp[620];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) { LOGE("store", "open %s: %s", tmp, strerror(errno)); return false; }
    const uint8_t *p = (const uint8_t *)data;
    size_t done = 0;
    while (done < n) {
        ssize_t w = write(fd, p + done, n - done);
        if (w < 0) { if (errno == EINTR) continue; LOGE("store", "write %s: %s", tmp, strerror(errno)); close(fd); unlink(tmp); return false; }
        done += (size_t)w;
    }
    if (fsync(fd) != 0) { /* not fatal on all filesystems; log once */ }
    if (close(fd) != 0) { LOGE("store", "close %s: %s", tmp, strerror(errno)); unlink(tmp); return false; }
    if (rename(tmp, path) != 0) { LOGE("store", "rename %s: %s", path, strerror(errno)); unlink(tmp); return false; }
    return true;
}

int app_read_file(const char *path, void *buf, size_t max, size_t *total_out) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    off_t total = 0;
    if (fstat(fd, &st) == 0) total = st.st_size;
    size_t done = 0;
    while (done < max) {
        ssize_t r = read(fd, (uint8_t *)buf + done, max - done);
        if (r < 0) { if (errno == EINTR) continue; break; }
        if (r == 0) break;
        done += (size_t)r;
    }
    close(fd);
    if (total_out) *total_out = (total > (off_t)done) ? (size_t)total : done;
    return (int)done;
}

/* ---- settings.kv ---- */
#define KV_MAX 48
#define KV_KEY 24
#define KV_VAL 80
typedef struct { char key[KV_KEY]; uint8_t val[KV_VAL]; uint8_t n; } kv_entry_t;
static kv_entry_t s_kv[KV_MAX];
static int s_kv_n;
static bool s_kv_loaded;
static pthread_mutex_t s_kv_mx = PTHREAD_MUTEX_INITIALIZER;

static void kv_path(char *out, size_t cap) { snprintf(out, cap, "%s/settings.kv", app_saves_dir()); }

static void kv_flush_locked(void) {
    char line[KV_VAL * 2 + KV_KEY + 8];
    int cap = 4096, len = 0;
    char *out = malloc((size_t)cap);
    if (!out) return;
    for (int i = 0; i < s_kv_n; i++) {
        int w = snprintf(line, sizeof line, "%s=", s_kv[i].key);
        for (int k = 0; k < s_kv[i].n; k++) w += snprintf(line + w, sizeof line - (size_t)w, "%02x", s_kv[i].val[k]);
        if (len + w + 2 > cap) { cap = (len + w + 2) * 2; out = realloc(out, (size_t)cap); if (!out) return; }
        memcpy(out + len, line, (size_t)w); len += w; out[len++] = '\n';
    }
    char p[600]; kv_path(p, sizeof p);
    app_mkdir_p(app_saves_dir());
    if (!app_write_file_atomic(p, out, (size_t)len)) LOGE("store", "settings.kv write failed");
    free(out);
}

void kv_load(void) {
    pthread_mutex_lock(&s_kv_mx);
    if (s_kv_loaded) { pthread_mutex_unlock(&s_kv_mx); return; }
    s_kv_loaded = true; s_kv_n = 0;
    char p[600]; kv_path(p, sizeof p);
    static char raw[8192];
    int r = app_read_file(p, raw, sizeof raw - 1, NULL);
    if (r <= 0) { pthread_mutex_unlock(&s_kv_mx); return; }
    raw[r] = 0;
    char *save = NULL;
    for (char *line = strtok_r(raw, "\r\n", &save); line && s_kv_n < KV_MAX; line = strtok_r(NULL, "\r\n", &save)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        kv_entry_t *e = &s_kv[s_kv_n];
        snprintf(e->key, sizeof e->key, "%s", line);
        const char *h = eq + 1;
        size_t hl = strlen(h);
        e->n = (uint8_t)(hl / 2 > KV_VAL ? KV_VAL : hl / 2);
        for (int i = 0; i < e->n; i++) {
            unsigned v = 0;
            if (sscanf(h + i * 2, "%2x", &v) != 1) { e->n = (uint8_t)i; break; }
            e->val[i] = (uint8_t)v;
        }
        s_kv_n++;
    }
    pthread_mutex_unlock(&s_kv_mx);
}

static kv_entry_t *kv_find(const char *key) {
    for (int i = 0; i < s_kv_n; i++) if (!strcmp(s_kv[i].key, key)) return &s_kv[i];
    return NULL;
}

int kv_get_u8(const char *key, int dflt) {
    if (!s_kv_loaded) kv_load();
    pthread_mutex_lock(&s_kv_mx);
    kv_entry_t *e = kv_find(key);
    int v = (e && e->n >= 1) ? e->val[0] : dflt;
    pthread_mutex_unlock(&s_kv_mx);
    return v;
}

bool kv_put_u8(const char *key, int v) {
    if (!s_kv_loaded) kv_load();
    pthread_mutex_lock(&s_kv_mx);
    kv_entry_t *e = kv_find(key);
    if (!e) {
        if (s_kv_n >= KV_MAX) { pthread_mutex_unlock(&s_kv_mx); return false; }
        e = &s_kv[s_kv_n++];
        snprintf(e->key, sizeof e->key, "%s", key);
        e->n = 0;
    }
    e->val[0] = (uint8_t)v; e->n = 1;
    kv_flush_locked();
    pthread_mutex_unlock(&s_kv_mx);
    return true;
}

bool kv_get_blob(const char *key, void *buf, size_t max, size_t *got) {
    if (!s_kv_loaded) kv_load();
    pthread_mutex_lock(&s_kv_mx);
    kv_entry_t *e = kv_find(key);
    bool ok = false;
    if (e && e->n <= max) { memcpy(buf, e->val, e->n); if (got) *got = e->n; ok = true; }
    pthread_mutex_unlock(&s_kv_mx);
    return ok;
}

bool kv_put_blob(const char *key, const void *data, size_t n) {
    if (n > KV_VAL) return false;
    if (!s_kv_loaded) kv_load();
    pthread_mutex_lock(&s_kv_mx);
    kv_entry_t *e = kv_find(key);
    if (!e) {
        if (s_kv_n >= KV_MAX) { pthread_mutex_unlock(&s_kv_mx); return false; }
        e = &s_kv[s_kv_n++];
        snprintf(e->key, sizeof e->key, "%s", key);
    }
    memcpy(e->val, data, n); e->n = (uint8_t)n;
    kv_flush_locked();
    pthread_mutex_unlock(&s_kv_mx);
    return true;
}

bool kv_del(const char *key) {
    if (!s_kv_loaded) kv_load();
    pthread_mutex_lock(&s_kv_mx);
    kv_entry_t *e = kv_find(key);
    if (e) {
        int idx = (int)(e - s_kv);
        memmove(&s_kv[idx], &s_kv[idx + 1], (size_t)(s_kv_n - idx - 1) * sizeof s_kv[0]);
        s_kv_n--;
        kv_flush_locked();
    }
    pthread_mutex_unlock(&s_kv_mx);
    return true;
}

bool app_cfg_get(const char *key, char *val, size_t valsz) {
    if (!key || !key[0] || !val || valsz < 2) return false;
    char path[600];
    snprintf(path, sizeof path, "%s/debug.cfg", app_dir());
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[256];
    bool found = false;
    while (!found && fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == ';' || *p == '\r' || *p == '\n' || !*p) continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        char *ke = eq;
        while (ke > p && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
        *ke = 0;
        char *v = eq + 1;
        while (*v == ' ' || *v == '\t') v++;
        char *ve = v + strlen(v);
        while (ve > v && (ve[-1] == '\n' || ve[-1] == '\r' || ve[-1] == ' ' || ve[-1] == '\t')) *--ve = 0;
        if (strcmp(p, key) != 0) continue;
        size_t n = (size_t)(ve - v);
        if (n >= valsz) break;              /* value too long for the caller */
        memcpy(val, v, n);
        val[n] = 0;
        found = true;
    }
    fclose(f);
    return found;
}
