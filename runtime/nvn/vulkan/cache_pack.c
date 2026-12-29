#include "cache_pack.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zlib.h>

#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
typedef HANDLE File;
#define NO_FILE INVALID_HANDLE_VALUE
// (shared for everything, deleting too: emptying the caches must work with the game open)
static File file_open(const char *path) {
    return CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                       OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
}
static void file_close(File f) { CloseHandle(f); }
static uint64_t file_size(File f) { LARGE_INTEGER s; return GetFileSizeEx(f, &s) ? (uint64_t)s.QuadPart : 0; }
static bool file_at(File f, void *data, size_t n, uint64_t at, bool write) {
    OVERLAPPED o = {.Offset = (DWORD)at, .OffsetHigh = (DWORD)(at >> 32)};
    DWORD done = 0;
    return (write ? WriteFile(f, data, (DWORD)n, &done, &o) : ReadFile(f, data, (DWORD)n, &done, &o)) && done == n;
}
// (a byte far past the end: a lock on Windows keeps others from reading what it covers)
static bool file_lock(File f) {
    OVERLAPPED o = {.Offset = 0xFFFFFFF0u, .OffsetHigh = 0x7FFFFFFF};
    return LockFileEx(f, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &o) != 0;
}
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
typedef int File;
#define NO_FILE (-1)
static File file_open(const char *path) { return open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644); }
static void file_close(File f) { close(f); }
static uint64_t file_size(File f) { struct stat st; return fstat(f, &st) ? 0 : (uint64_t)st.st_size; }
static bool file_at(File f, void *data, size_t n, uint64_t at, bool write) {
    for (size_t done = 0; done < n;) {
        ssize_t k = write ? pwrite(f, (char *)data + done, n - done, (off_t)(at + done)) : pread(f, (char *)data + done, n - done, (off_t)(at + done));
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return false;
        done += (size_t)k;
    }
    return true;
}
static bool file_lock(File f) { return flock(f, LOCK_EX | LOCK_NB) == 0; }
#endif

// pack.idx: these, written once their bytes are in pack.bin. sum covers the fields before it, crc the bytes: what a
// power cut left half written is told from both, whatever order the disk took them in.
typedef struct { uint64_t id, at; uint32_t size, crc, zero, sum; } Entry;
#define SIZE_LIMIT (64u << 20)

typedef struct { uint64_t id, at; uint32_t size; uint8_t *d; } Held;

struct CachePack {
    File bin, idx;
    bool writer;
    pthread_mutex_t m;
    uint64_t end, idx_end;
    Entry *tab;  // (open addressing, size 0: free)
    size_t cap, n;
    Held *held;  // (by id; d NULL: given out)
    size_t nheld;
};

static uint32_t sum_of(const Entry *e) { return (uint32_t)crc32(0x53575031u, (const Bytef *)e, offsetof(Entry, sum)); }

static Entry *slot_of(Entry *tab, size_t cap, uint64_t id) {
    size_t i = (size_t)((id * 0x9E3779B97F4A7C15ull) >> 20) & (cap - 1);
    while (tab[i].size && tab[i].id != id) i = (i + 1) & (cap - 1);
    return &tab[i];
}

static bool tab_put(CachePack *p, const Entry *e) {
    if ((p->n + 1) * 2 > p->cap) {
        size_t cap = p->cap ? p->cap * 2 : 1 << 12;
        Entry *t = calloc(cap, sizeof *t);
        if (!t) return false;
        for (size_t i = 0; i < p->cap; i++)
            if (p->tab[i].size) *slot_of(t, cap, p->tab[i].id) = p->tab[i];
        free(p->tab);
        p->tab = t;
        p->cap = cap;
    }
    Entry *s = slot_of(p->tab, p->cap, e->id);
    if (!s->size) p->n++;
    *s = *e;
    return true;
}

CachePack *cache_pack_open(const char *dir) {
    char path[1200];
    CachePack *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    snprintf(path, sizeof path, "%s/pack.bin", dir);
    p->bin = file_open(path);
    snprintf(path, sizeof path, "%s/pack.idx", dir);
    p->idx = file_open(path);
    if (p->bin == NO_FILE || p->idx == NO_FILE) {
        if (p->bin != NO_FILE) file_close(p->bin);
        if (p->idx != NO_FILE) file_close(p->idx);
        free(p);
        return NULL;
    }
    pthread_mutex_init(&p->m, NULL);
    p->writer = file_lock(p->idx);  // (before the index is read: nothing is added to it after)
    p->end = file_size(p->bin);
    size_t n = (size_t)(file_size(p->idx) / sizeof(Entry));
    p->idx_end = (uint64_t)n * sizeof(Entry);  // (half an entry at the end: written over)
    Entry *e = n ? malloc(n * sizeof *e) : NULL;
    if (n && e && file_at(p->idx, e, n * sizeof *e, 0, false))
        for (size_t i = 0; i < n; i++)
            if (e[i].size && e[i].size <= SIZE_LIMIT && e[i].sum == sum_of(&e[i]) && e[i].at + e[i].size <= p->end) tab_put(p, &e[i]);
    free(e);
    return p;
}

static bool find(CachePack *p, uint64_t id, Entry *e) {
    pthread_mutex_lock(&p->m);
    bool ok = p->cap != 0;
    if (ok) *e = *slot_of(p->tab, p->cap, id), ok = e->size != 0;
    pthread_mutex_unlock(&p->m);
    return ok;
}

bool cache_pack_has(CachePack *p, uint64_t id) {
    Entry e;
    return p && find(p, id, &e) && e.crc != 0;
}

static int by_id(const void *a, const void *b) {
    uint64_t x = ((const Held *)a)->id, y = ((const Held *)b)->id;
    return (x > y) - (x < y);
}
static int by_place(const void *a, const void *b) {
    uint64_t x = ((const Held *)a)->at, y = ((const Held *)b)->at;
    return (x > y) - (x < y);
}

static uint8_t *take_held(CachePack *p, const Entry *e) {
    uint8_t *d = NULL;
    pthread_mutex_lock(&p->m);
    Held k = {.id = e->id}, *h = p->nheld ? bsearch(&k, p->held, p->nheld, sizeof k, by_id) : NULL;
    if (h && h->at == e->at) d = h->d, h->d = NULL;  // (else stored again since)
    pthread_mutex_unlock(&p->m);
    return d;
}

static _Atomic uint64_t reads, reads_ns;
static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
void cache_pack_reads(uint64_t *n, uint64_t *ns) {
    *n = atomic_load(&reads);
    *ns = atomic_load(&reads_ns);
}

uint8_t *cache_pack_get(CachePack *p, uint64_t id, size_t *n) {
    Entry e;
    if (!p || !find(p, id, &e) || !e.crc) return NULL;
    uint8_t *d = take_held(p, &e);
    bool read = d != NULL;
    if (!d && (d = malloc(e.size))) {
        uint64_t t0 = now_ns();
        read = file_at(p->bin, d, e.size, e.at, false);
        atomic_fetch_add(&reads_ns, now_ns() - t0);
        atomic_fetch_add(&reads, 1);
    }
    if (read && (uint32_t)(crc32(0, d, e.size) | 1) == e.crc) {
        *n = e.size;
        return d;
    }
    if (d) {  // (damaged: not there any more, so that it is made and stored again)
        pthread_mutex_lock(&p->m);
        Entry *s = slot_of(p->tab, p->cap, id);
        if (s->at == e.at) s->crc = 0;  // (0: forgotten. A stored crc is odd)
        pthread_mutex_unlock(&p->m);
    }
    free(d);
    return NULL;
}

bool cache_pack_put(CachePack *p, uint64_t id, const void *data, size_t n) {
    if (!p || !p->writer || !n || n > SIZE_LIMIT) return false;
    Entry e = {.id = id, .size = (uint32_t)n, .crc = (uint32_t)(crc32(0, data, (uInt)n) | 1)};
    pthread_mutex_lock(&p->m);
    e.at = p->end;
    e.sum = sum_of(&e);
    bool ok = file_at(p->bin, (void *)data, n, e.at, true) && file_at(p->idx, &e, sizeof e, p->idx_end, true) && tab_put(p, &e);
    if (ok) p->end += n, p->idx_end += sizeof e;  // (else the next one goes over it: a full disk)
    pthread_mutex_unlock(&p->m);
    return ok;
}

// The entries are read one at a time where they are needed, scattered over the file: from a hard drive whose cache
// is empty (the first start after the PC starts) each read is a seek of ~10 ms. Read in file order instead, the drive
// gives the whole file at its full speed. The bytes pass through a buffer, nothing is kept here.
uint64_t cache_pack_read_ahead(const char *dir) {
    char path[1200];
    snprintf(path, sizeof path, "%s/pack.bin", dir);
#ifdef _WIN32
    File f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                         FILE_FLAG_SEQUENTIAL_SCAN, NULL);
#else
    File f = open(path, O_RDONLY | O_CLOEXEC);
#endif
    if (f == NO_FILE) return 0;
    uint64_t end = file_size(f), at = 0;
    const size_t chunk = 4u << 20;
    uint8_t *buf = malloc(chunk);
    while (buf && at < end) {
        size_t n = end - at < chunk ? (size_t)(end - at) : chunk;
        if (!file_at(f, buf, n, at, false)) break;
        at += n;
    }
    free(buf);
    file_close(f);
    return at;
}

// The same for a few of the entries, without counting on the system's file cache: a PC short of memory drops what was
// read ahead before it is used, and it is all read again with a seek each (#1961). What lies between two of them is
// read over when that takes no longer than a seek.
#define READ_OVER (256u << 10)
uint64_t cache_pack_hold(CachePack *p, const uint64_t *ids, size_t n, uint64_t room, uint64_t *need) {
    const size_t chunk = 4u << 20;
    uint64_t sum = 0;
    size_t k = 0;
    *need = 0;
    if (!p) return 0;
    cache_pack_let_go(p);
    Held *h = malloc((n ? n : 1) * sizeof *h);
    uint8_t *buf = malloc(chunk);
    for (size_t i = 0; h && i < n; i++) {
        Entry e;
        if (find(p, ids[i], &e) && e.crc) h[k++] = (Held){.id = e.id, .at = e.at, .size = e.size};
    }
    if (k) qsort(h, k, sizeof *h, by_place);
    n = k, k = 0;
    for (size_t i = 0; i < n; i++)  // (an id twice)
        if (!k || h[k - 1].at != h[i].at) h[k++] = h[i], sum += h[i].size;
    *need = sum;
    if (!buf || !k || sum > room) { free(h); free(buf); return 0; }
    bool ok = true;
    for (size_t i = 0; ok && i < k;) {
        size_t j = i;
        uint64_t at = h[i].at, end = at + h[i].size;
        while (j + 1 < k && h[j + 1].at <= end + READ_OVER) j++, end = h[j].at + h[j].size;
        for (size_t first = i; ok && at < end;) {
            size_t len = end - at < chunk ? (size_t)(end - at) : chunk;
            ok = file_at(p->bin, buf, len, at, false);
            while (first <= j && h[first].at + h[first].size <= at) first++;
            for (size_t m = first; ok && m <= j && h[m].at < at + len; m++) {
                uint64_t from = h[m].at > at ? h[m].at : at, to = h[m].at + h[m].size;
                if (to > at + len) to = at + len;
                if (!h[m].d && !(h[m].d = malloc(h[m].size))) ok = false;
                else memcpy(h[m].d + (from - h[m].at), buf + (from - at), (size_t)(to - from));
            }
            at += len;
        }
        i = j + 1;
    }
    free(buf);
    if (!ok) {  // (as if there were none: each is read when asked for)
        for (size_t i = 0; i < k; i++) free(h[i].d);
        free(h);
        return 0;
    }
    qsort(h, k, sizeof *h, by_id);
    pthread_mutex_lock(&p->m);
    p->held = h;
    p->nheld = k;
    pthread_mutex_unlock(&p->m);
    return sum;
}

void cache_pack_let_go(CachePack *p) {
    if (!p) return;
    pthread_mutex_lock(&p->m);
    Held *h = p->held;
    size_t n = p->nheld;
    p->held = NULL;
    p->nheld = 0;
    pthread_mutex_unlock(&p->m);
    for (size_t i = 0; i < n; i++) free(h[i].d);
    free(h);
}

// Whether the drive dir is on has a seek penalty (a hard drive; unknown: no). Windows only: elsewhere no.
bool cache_pack_on_hard_drive(const char *dir) {
#ifdef _WIN32
    char full[MAX_PATH], vol[MAX_PATH], dev[MAX_PATH + 8];
    if (!GetFullPathNameA(dir, sizeof full, full, NULL) || !GetVolumePathNameA(full, vol, sizeof vol)) return false;
    size_t n = strlen(vol);
    if (n && vol[n - 1] == '\\') vol[--n] = 0;
    snprintf(dev, sizeof dev, "\\\\.\\%s", vol);  // ("D:\" -> "\\.\D:": no rights needed to ask)
    HANDLE h = CreateFileA(dev, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    STORAGE_PROPERTY_QUERY q = {.PropertyId = StorageDeviceSeekPenaltyProperty, .QueryType = PropertyStandardQuery};
    DEVICE_SEEK_PENALTY_DESCRIPTOR d = {0};
    DWORD got = 0;
    bool ok = DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, &d, sizeof d, &got, NULL) && got >= sizeof d;
    CloseHandle(h);
    return ok && d.IncursSeekPenalty;
#else
    (void)dir;
    return false;
#endif
}

void cache_pack_close(CachePack *p) {
    if (!p) return;
    cache_pack_let_go(p);
    file_close(p->bin);
    file_close(p->idx);
    pthread_mutex_destroy(&p->m);
    free(p->tab);
    free(p);
}
