// The game's files by path: from the disk or from what is mounted (gamefs.h)
#include "gamefs.h"

#include "platform.h"  // (Windows: pread)

#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#endif

#ifndef O_BINARY
#define O_BINARY 0
#endif

typedef struct {
    GfPack pack;
    char *root, *abs_root;
    int *order;    // the files sorted by path
    char top[8][16];
    int ntop, refs;  // refs: the mount itself and its open files (under lock)
} Mount;

struct GfFile {
    int fd;    // -1: in m
    Mount *m;
    int i;
    uint64_t size;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static Mount *mount;

static void drop(Mount *m) {  // (lock held)
    if (--m->refs) return;
    if (m->pack.free) m->pack.free(m->pack.self);
    free(m->root), free(m->abs_root), free(m->order), free(m);
}
static Mount *hold(void) {
    pthread_mutex_lock(&lock);
    Mount *m = mount;
    if (m) m->refs++;
    pthread_mutex_unlock(&lock);
    return m;
}
static void let_go(Mount *m) {
    if (!m) return;
    pthread_mutex_lock(&lock);
    drop(m);
    pthread_mutex_unlock(&lock);
}

static bool sep(char c) { return c == '/' || c == '\\'; }

// path without the root in front, if that is what it starts with; NULL: it isn't
static const char *under(const char *root, const char *path) {
    for (; *root; root++, path++) {
        if (sep(*root) ? !sep(*path) : *root != *path) return NULL;
    }
    return sep(*path) ? path + 1 : NULL;
}

// The path inside the mount ("romfs/Pack/x"), with / between its parts and no . or .. in it; false: the disk's
static bool inside(const Mount *m, const char *path, char *out, size_t cap) {
    if (!m || !path) return false;
    const char *p = under(m->root, path);
    if (!p) p = under(m->abs_root, path);
    if (!p) return false;
    size_t n = 0;
    while (*p) {
        size_t k = strcspn(p, "/\\");
        if (k == 2 && p[0] == '.' && p[1] == '.') {
            if (!n) return false;
            while (n && out[--n] != '/') {}
        } else if (k && !(k == 1 && p[0] == '.')) {
            if (n + k + 2 > cap) return false;
            if (n) out[n++] = '/';
            memcpy(out + n, p, k), n += k;
        }
        p += k;
        while (sep(*p)) p++;
    }
    out[n] = 0;
    size_t top = strcspn(out, "/");
    for (int i = 0; i < m->ntop; i++)
        if (strlen(m->top[i]) == top && !memcmp(m->top[i], out, top)) return true;
    return false;
}

static const char *name_at(const Mount *m, int k) { return m->pack.path(m->pack.self, m->order[k]); }

// The place in the order of the first file whose path isn't before rel
static int lower(const Mount *m, const char *rel) {
    int lo = 0, hi = m->pack.files;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (strcmp(name_at(m, mid), rel) < 0) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}
static int find(const Mount *m, const char *rel) {
    int k = lower(m, rel);
    return k < m->pack.files && !strcmp(name_at(m, k), rel) ? m->order[k] : -1;
}
static bool folder(const Mount *m, const char *rel, char *with, size_t cap, int *first) {
    if ((size_t)snprintf(with, cap, "%s/", rel) >= cap) return false;
    *first = lower(m, with);
    return *first < m->pack.files && !strncmp(name_at(m, *first), with, strlen(with));
}

GfFile *gf_open(const char *path) {
    char rel[1200];
    GfFile f = {.fd = -1};
    Mount *m = hold();
    if (inside(m, path, rel, sizeof rel)) {
        if ((f.i = find(m, rel)) < 0) { let_go(m); return NULL; }
        f.m = m, f.size = m->pack.size(m->pack.self, f.i);
    } else {
        let_go(m);
        struct stat st;
        if (!path || (f.fd = open(path, O_RDONLY | O_BINARY)) < 0) return NULL;
        if (fstat(f.fd, &st) || !S_ISREG(st.st_mode)) { close(f.fd); return NULL; }
        f.size = (uint64_t)st.st_size;
    }
    GfFile *out = malloc(sizeof *out);
    if (out) *out = f;
    else if (f.m) let_go(f.m);
    else close(f.fd);
    return out;
}

uint64_t gf_size(const GfFile *f) { return f->size; }

int64_t gf_pread(GfFile *f, void *dst, uint64_t n, uint64_t off) {
    if (off >= f->size) return 0;
    if (n > f->size - off) n = f->size - off;
    if (f->m) return !n || f->m->pack.read(f->m->pack.self, f->i, dst, n, off) ? (int64_t)n : -1;
    uint64_t done = 0;
    while (done < n) {
        size_t k = n - done < (1u << 30) ? (size_t)(n - done) : 1u << 30;
        ssize_t r = pread(f->fd, (char *)dst + done, k, (off_t)(off + done));
        if (r < 0) return -1;
        if (!r) break;
        done += (uint64_t)r;
    }
    return (int64_t)done;
}

void gf_close(GfFile *f) {
    if (!f) return;
    if (f->m) let_go(f->m);
    else close(f->fd);
    free(f);
}

uint8_t *gf_load(const char *path, size_t max, size_t *n) {
    GfFile *f = gf_open(path);
    if (!f) return NULL;
    uint64_t size = f->size;
    uint8_t *d = size <= max ? malloc((size_t)size + 1) : NULL;
    if (d && gf_pread(f, d, size, 0) != (int64_t)size) free(d), d = NULL;
    if (d) d[size] = 0, *n = (size_t)size;
    gf_close(f);
    return d;
}

bool gf_mounted(const char *path) {
    char rel[1200];
    Mount *m = hold();
    bool in = inside(m, path, rel, sizeof rel);
    let_go(m);
    return in;
}

uint64_t gf_stamp(const char *path) {
    char rel[1200];
    Mount *m = hold();
    uint64_t stamp = inside(m, path, rel, sizeof rel) ? m->pack.stamp : 0;
    let_go(m);
    return stamp;
}

bool gf_is_file(const char *path, uint64_t *size) {
    char rel[1200];
    Mount *m = hold();
    bool in = inside(m, path, rel, sizeof rel), ok;
    if (in) {
        int i = find(m, rel);
        ok = i >= 0;
        if (ok && size) *size = m->pack.size(m->pack.self, i);
    }
    let_go(m);
    if (in) return ok;
    struct stat st;
    if (stat(path, &st) || !S_ISREG(st.st_mode)) return false;
    if (size) *size = (uint64_t)st.st_size;
    return true;
}

bool gf_is_dir(const char *path) {
    char rel[1200], with[1201];
    int first;
    Mount *m = hold();
    bool in = inside(m, path, rel, sizeof rel), ok = in && folder(m, rel, with, sizeof with, &first);
    let_go(m);
    if (in) return ok;
    struct stat st;
    return !stat(path, &st) && S_ISDIR(st.st_mode);
}

bool gf_list(const char *dir, GfEach each, void *ctx) {
    char rel[1200], with[1201], last[256] = "";
    int k;
    Mount *m = hold();
    if (inside(m, dir, rel, sizeof rel)) {
        bool ok = folder(m, rel, with, sizeof with, &k);
        size_t n = strlen(with);
        for (; ok && k < m->pack.files; k++) {
            const char *p = name_at(m, k);
            if (strncmp(p, with, n)) break;
            p += n;
            size_t len = strcspn(p, "/");
            bool is_dir = p[len] == '/';
            if (len >= sizeof last || (is_dir && strlen(last) == len && !memcmp(last, p, len))) continue;
            char name[256];
            memcpy(name, p, len), name[len] = 0;
            // (a folder's files are together in the order: last is the folder told last)
            if (is_dir) memcpy(last, name, len + 1);
            if (!each(ctx, name, is_dir, is_dir ? 0 : m->pack.size(m->pack.self, m->order[k]))) break;
        }
        let_go(m);
        return ok;
    }
    let_go(m);
    DIR *d = opendir(dir);
    if (!d) return false;
    for (struct dirent *e; (e = readdir(d));) {
        char p[4096];
        struct stat st;
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if ((size_t)snprintf(p, sizeof p, "%s/%s", dir, e->d_name) >= sizeof p || stat(p, &st)) continue;
        if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode)) continue;
        if (!each(ctx, e->d_name, S_ISDIR(st.st_mode), S_ISDIR(st.st_mode) ? 0 : (uint64_t)st.st_size)) break;
    }
    closedir(d);
    return true;
}

typedef struct { const char *path; int i; } Named;
static int by_path(const void *a, const void *b) { return strcmp(((const Named *)a)->path, ((const Named *)b)->path); }

bool gf_mount(const char *root, const char *abs_root, const GfPack *pack) {
    Mount *m = NULL;
    bool ok = true;
    if (pack) {
        Named *v = malloc(((size_t)pack->files + 1) * sizeof *v);
        m = calloc(1, sizeof *m);
        ok = m && v;
        if (m) {
            m->pack = *pack, m->refs = 1;
            m->root = strdup(root), m->abs_root = strdup(abs_root);
            m->order = malloc(((size_t)pack->files + 1) * sizeof *m->order);
            ok = ok && m->root && m->abs_root && m->order;
        } else if (pack->free) pack->free(pack->self);
        for (int i = 0; ok && i < pack->files; i++) v[i] = (Named){pack->path(pack->self, i), i};
        if (ok) qsort(v, (size_t)pack->files, sizeof *v, by_path);
        for (int k = 0; ok && k < pack->files; k++) {
            const char *p = v[k].path;
            size_t n = strcspn(p, "/");
            m->order[k] = v[k].i;
            if (m->ntop && strlen(m->top[m->ntop - 1]) == n && !memcmp(m->top[m->ntop - 1], p, n)) continue;
            if (!p[n] || n >= sizeof m->top[0] || m->ntop == 8) { ok = false; break; }
            memcpy(m->top[m->ntop++], p, n);
        }
        free(v);
    }
    pthread_mutex_lock(&lock);
    if (!ok) { if (m) drop(m); m = NULL; }
    Mount *was = mount;
    mount = m;
    if (was) drop(was);
    pthread_mutex_unlock(&lock);
    return ok;
}

// ---- writing one
void gf_part(char *out, size_t size, const char *to, int n) {
    const char *s = strrchr(to, '/');
    snprintf(out, size, "%.*s.sw-part%d", s ? (int)(s - to + 1) : 0, to, n);  // (short: no longer than the path it stands for)
}

bool gf_put(const char *part, const char *to, bool *held) {
    if (held) *held = false;
#ifdef _WIN32
    if (MoveFileExA(part, to, MOVEFILE_REPLACE_EXISTING)) return true;
    DWORD e = GetLastError(), a = GetFileAttributesA(to);
    // (access denied is also what a write-protected file says, and a folder with that name)
    if (held) *held = a != INVALID_FILE_ATTRIBUTES && !(a & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_DIRECTORY)) &&
                      (e == ERROR_SHARING_VIOLATION || e == ERROR_ACCESS_DENIED);
    remove(part);
    return false;
#else
    bool ok = !rename(part, to);
    remove(part);  // (two names of one file: rename leaves both)
    return ok;
#endif
}

#ifdef _WIN32
typedef struct { const char *dir; char *path; size_t size; bool found; } Held;
static bool file_held(const char *p) {
    HANDLE f = CreateFileA(p, DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_SHARING_VIOLATION;
    CloseHandle(f);
    return false;
}
static bool held_each(void *ctx, const char *name, bool is_dir, uint64_t size) {
    (void)size;
    Held *h = ctx;
    char p[2048];
    if ((size_t)snprintf(p, sizeof p, "%s/%s", h->dir, name) >= sizeof p) return true;
    DWORD a = GetFileAttributesA(p);
    if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_REPARSE_POINT)) return true;  // (a link: nothing is deleted through it)
    if (is_dir) h->found = gf_held(p, h->path, h->size);
    else if (file_held(p)) snprintf(h->path, h->size, "%s", p), h->found = true;
    return !h->found;
}
bool gf_held(const char *dir, char *path, size_t size) {
    Held h = {dir, path, size, false};
    DWORD a = gf_mounted(dir) ? INVALID_FILE_ATTRIBUTES : GetFileAttributesA(dir);
    if (a == INVALID_FILE_ATTRIBUTES) return false;
    if (a & FILE_ATTRIBUTE_DIRECTORY) gf_list(dir, held_each, &h);
    else if (file_held(dir)) snprintf(path, size, "%s", dir), h.found = true;
    return h.found;
}
#else
bool gf_held(const char *dir, char *path, size_t size) { (void)dir, (void)path, (void)size; return false; }
#endif
