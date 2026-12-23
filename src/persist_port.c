/* persist_port.c - the DISC's storage ports for pocket-tank's shared code:
 *   - the tank save + its blobs  -> <app>/saves/tank.sav, tank.sav.<key>
 *   - the shelf's flash area      -> <app>/saves/storage.bin (erased = 0xFF, like the SPI flash)
 *   - the shelf's NVS 'frame' ns  -> <app>/saves/frame/<key>
 *   - the NVS rescue copy         -> <app>/saves/storage.rescue
 * Writes are atomic (tmp in the same directory + fsync + rename). */
#define _GNU_SOURCE
#include "progression.h"
#include "shelf.h"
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

static const char *TAG = "save";
#define SHELF_SIZE (0x2E0000u - 0x10000u)     /* the boards' storage, less its first 64 KB */

static void save_path(char *out, size_t cap) { snprintf(out, cap, "%s/tank.sav", app_saves_dir()); }
static void blob_path(const char *key, char *out, size_t cap) {
    if (!key || !key[0]) { out[0] = 0; return; }
    if (strchr(key, '/') || strstr(key, "..")) { out[0] = 0; return; }      /* keys are plain names */
    snprintf(out, cap, "%s/tank.sav.%s", app_saves_dir(), key);
}

/* ---- the tank save ---- */
bool persist_port_load(void *buf, size_t max, size_t *got) {
    char p[600]; save_path(p, sizeof p);
    size_t total = 0;
    int n = app_read_file(p, buf, max, &total);
    if (n <= 0) { LOGD(TAG, "load: no save at %s (%d)", p, n); return false; }
    if (got) *got = total;                  /* a longer newer save: its head, and the whole length */
    LOGD(TAG, "load: %d of %u bytes (file %u)", n, (unsigned)max, (unsigned)total);
    return true;
}

bool persist_port_save(const void *buf, size_t len) {
    app_mkdir_p(app_saves_dir());
    char p[600]; save_path(p, sizeof p);
    bool ok = app_write_file_atomic(p, buf, len);
    if (ok) LOGD(TAG, "save: %u bytes written", (unsigned)len);
    else LOGE(TAG, "save: %u bytes FAILED (%s)", (unsigned)len, p);
    return ok;
}

bool persist_port_erase(void) {
    static const char *const OWN[3] = { "visitors", "kin", "gifts" };
    char p[600]; save_path(p, sizeof p);
    if (unlink(p) != 0 && errno != ENOENT) { LOGE(TAG, "erase %s: %s", p, strerror(errno)); return false; }
    for (int k = 0; k < 3; k++) {
        char b[620]; blob_path(OWN[k], b, sizeof b);
        if (b[0]) unlink(b);
    }
    LOGI(TAG, "tank save erased (with its visitor/kin/gift blobs)");
    return true;
}

bool persist_port_blob_load(const char *key, void *buf, size_t max, size_t *got) {
    char p[620]; blob_path(key, p, sizeof p);
    if (!p[0]) return false;
    size_t total = 0;
    int n = app_read_file(p, buf, max, &total);
    if (n <= 0 || total > max) return false;      /* longer than max: refused whole, as NVS does */
    if (got) *got = (size_t)n;
    LOGD(TAG, "blob load: %s %d bytes", key, n);
    return true;
}

bool persist_port_blob_save(const char *key, const void *buf, size_t len) {
    char p[620]; blob_path(key, p, sizeof p);
    if (!p[0]) return false;
    app_mkdir_p(app_saves_dir());
    bool ok = app_write_file_atomic(p, buf, len);
    if (ok) LOGD(TAG, "blob save: %s %u bytes", key, (unsigned)len);
    else LOGE(TAG, "blob save: %s %u bytes FAILED", key, (unsigned)len);
    return ok;
}

bool persist_port_blob_forget(const char *key) {
    char p[620]; blob_path(key, p, sizeof p);
    if (!p[0]) return true;
    bool ok = unlink(p) == 0 || errno == ENOENT;
    LOGD(TAG, "blob forget: %s -> %s", key, ok ? "ok" : strerror(errno));
    return ok;
}

bool persist_port_forget(void) {
    char p[600]; save_path(p, sizeof p);
    bool ok = unlink(p) == 0 || errno == ENOENT;
    LOGD(TAG, "forget tank save -> %s", ok ? "ok" : strerror(errno));
    return ok;
}

bool persist_port_rescue_erase(void) {
    char p[620]; snprintf(p, sizeof p, "%s/storage.rescue", app_saves_dir());
    bool ok = unlink(p) == 0 || errno == ENOENT;
    if (!ok) LOGE(TAG, "rescue erase %s: %s", p, strerror(errno));
    return ok;
}

/* ---- the shelf's storage: a file of 0xFF, a sibling of the boards' flash area ---- */
static pthread_mutex_t s_st_mx = PTHREAD_MUTEX_INITIALIZER;
static int s_st_fd = -1;
static char s_st_path[620];

static int storage_fd(void) {
    if (s_st_fd >= 0) return s_st_fd;
    snprintf(s_st_path, sizeof s_st_path, "%s/storage.bin", app_saves_dir());
    app_mkdir_p(app_saves_dir());
    int fd = open(s_st_path, O_RDWR | O_CLOEXEC);
    if (fd >= 0) {
        struct stat st;
        if (fstat(fd, &st) == 0 && st.st_size >= (off_t)SHELF_SIZE) { s_st_fd = fd; return fd; }
        close(fd);
    }
    /* new board: the area erased (0xFF) */
    fd = open(s_st_path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) { LOGE(TAG, "storage %s: %s", s_st_path, strerror(errno)); return -1; }
    static uint8_t ff[4096];
    memset(ff, 0xFF, sizeof ff);
    for (size_t o = 0; o < SHELF_SIZE; o += sizeof ff) {
        if (write(fd, ff, sizeof ff) != (ssize_t)sizeof ff) { LOGE(TAG, "storage init write: %s", strerror(errno)); close(fd); unlink(s_st_path); return -1; }
    }
    fsync(fd);
    LOGI(TAG, "storage.bin created (%u bytes, erased 0xFF)", (unsigned)SHELF_SIZE);
    s_st_fd = fd;
    return fd;
}

size_t shelf_port_size(void) { return SHELF_SIZE; }

bool shelf_port_read(uint32_t off, void *buf, size_t n) {
    pthread_mutex_lock(&s_st_mx);
    int fd = storage_fd();
    bool ok = false;
    if (fd >= 0 && off <= SHELF_SIZE && n <= SHELF_SIZE - off) {
        size_t done = 0;
        while (done < n) {
            ssize_t r = pread(fd, (uint8_t *)buf + done, n - done, (off_t)(off + done));
            if (r <= 0) { if (r < 0 && errno == EINTR) continue; break; }
            done += (size_t)r;
        }
        ok = done == n;
    }
    pthread_mutex_unlock(&s_st_mx);
    if (!ok) LOGW(TAG, "shelf read off %u len %u failed", off, (unsigned)n);
    return ok;
}

bool shelf_port_write(uint32_t off, const void *buf, size_t n) {
    pthread_mutex_lock(&s_st_mx);
    int fd = storage_fd();
    bool ok = false;
    if (fd >= 0 && off <= SHELF_SIZE && n <= SHELF_SIZE - off) {
        size_t done = 0;
        while (done < n) {
            ssize_t w = pwrite(fd, (const uint8_t *)buf + done, n - done, (off_t)(off + done));
            if (w <= 0) { if (w < 0 && errno == EINTR) continue; break; }
            done += (size_t)w;
        }
        ok = done == n;
        if (ok) fsync(fd);
    }
    pthread_mutex_unlock(&s_st_mx);
    if (!ok) LOGW(TAG, "shelf write off %u len %u failed", off, (unsigned)n);
    return ok;
}

bool shelf_port_erase(uint32_t off, size_t n) {
    if ((off % 4096) || (n % 4096) || off > SHELF_SIZE || n > SHELF_SIZE - off) {
        LOGW(TAG, "shelf erase off %u len %u: not 4 KB aligned or out of range", off, (unsigned)n);
        return false;
    }
    pthread_mutex_lock(&s_st_mx);
    int fd = storage_fd();
    bool ok = false;
    if (fd >= 0) {
        static uint8_t ff[4096];
        memset(ff, 0xFF, sizeof ff);
        ok = true;
        for (size_t o = 0; ok && o < n; o += sizeof ff) ok = pwrite(fd, ff, sizeof ff, (off_t)(off + o)) == (ssize_t)sizeof ff;
        if (ok) fsync(fd);
    }
    pthread_mutex_unlock(&s_st_mx);
    if (ok) LOGD(TAG, "shelf erase off %u len %u", off, (unsigned)n);
    else LOGW(TAG, "shelf erase off %u len %u FAILED", off, (unsigned)n);
    return ok;
}

/* ---- the shelf's 'frame' namespace: files under saves/frame/ ---- */
static bool frame_dir(char *out, size_t cap) {
    snprintf(out, cap, "%s/frame", app_saves_dir());
    return app_mkdir_p(out);
}
static bool frame_path(const char *key, char *out, size_t cap) {
    if (!key || !key[0] || strchr(key, '/') || strstr(key, "..")) return false;
    char d[600];
    if (!frame_dir(d, sizeof d)) return false;
    snprintf(out, cap, "%s/%s", d, key);
    return true;
}

bool shelf_port_frame_get(const char *key, void *buf, size_t max, size_t *got) {
    char p[620];
    if (!frame_path(key, p, sizeof p)) return false;
    size_t total = 0;
    int n = app_read_file(p, buf, max, &total);
    if (n <= 0 || total > max) return false;      /* longer than the buffer: refused, never a prefix */
    if (got) *got = (size_t)n;
    LOGD(TAG, "frame get %s: %d bytes", key, n);
    return true;
}

bool shelf_port_frame_set(const char *key, const void *buf, size_t n) {
    char p[620];
    if (!frame_path(key, p, sizeof p)) return false;
    bool ok = app_write_file_atomic(p, buf, n);
    if (ok) LOGD(TAG, "frame set %s: %u bytes", key, (unsigned)n);
    else LOGE(TAG, "frame set %s FAILED", key);
    return ok;
}

bool shelf_port_frame_del(const char *key) {
    char p[620];
    if (!frame_path(key, p, sizeof p)) return false;
    bool ok = unlink(p) == 0 || errno == ENOENT;
    LOGD(TAG, "frame del %s -> %s", key, ok ? "ok" : strerror(errno));
    return ok;
}
