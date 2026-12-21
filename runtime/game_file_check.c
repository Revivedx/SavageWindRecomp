// Game files against a clean dump's sizes and CRC-32s (game_file_check.h)
#include "game_file_check.h"

#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>
#ifdef _WIN32
#include <io.h>
#include <windows.h>
#endif

// The tables, built into the program by the Makefile from runtime/data/game_files_<version>.bin
static const unsigned char k_table_190[] = {
#include "game_files_1.9.0.inc"
};
static const struct { const char *version; const unsigned char *data; size_t size; } k_tables[] = {
    {"1.9.0", k_table_190, sizeof k_table_190},
};

enum { SEC_EXEFS, SEC_ROMFS, SEC_AOC, SECTIONS };
static const char *const SEC_DIR[SECTIONS] = {"exefs", "romfs", "aoc1"};

typedef struct { uint64_t hash; uint32_t size, crc; } Entry;
typedef struct { const unsigned char *at; unsigned n; } Section;

static uint32_t le32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static Entry entry(const Section *s, unsigned i) {
    const unsigned char *p = s->at + (size_t)i * 16;
    return (Entry){(uint64_t)le32(p) | (uint64_t)le32(p + 4) << 32, le32(p + 8), le32(p + 12)};
}

static bool table(const char *version, Section sec[SECTIONS]) {
    for (size_t t = 0; t < sizeof k_tables / sizeof *k_tables; t++) {
        const unsigned char *d = k_tables[t].data;
        size_t n = k_tables[t].size, need = 36;
        if (strcmp(k_tables[t].version, version) || n < need || memcmp(d, "SWGF", 4) || le32(d + 4) != 1) continue;
        for (int s = 0; s < SECTIONS; s++) sec[s].n = le32(d + 24 + s * 4), sec[s].at = d + need, need += (size_t)sec[s].n * 16;
        if (need != n) return false;
        return true;
    }
    return false;
}

uint64_t gfc_path_hash(const char *path) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) h = (h ^ *p) * 0x100000001B3ull;
    return h;
}

static long find(const Section *s, uint64_t hash) {
    for (unsigned lo = 0, hi = s->n; lo < hi;) {
        unsigned mid = lo + (hi - lo) / 2;
        uint64_t h = entry(s, mid).hash;
        if (h == hash) return mid;
        if (h < hash) lo = mid + 1;
        else hi = mid;
    }
    return -1;
}

bool gfc_table_info(const char *version, unsigned counts[3]) {
    Section sec[SECTIONS];
    if (!table(version, sec)) return false;
    for (int s = 0; s < SECTIONS; s++) {
        counts[s] = sec[s].n;
        for (unsigned i = 1; i < sec[s].n; i++)
            if (entry(&sec[s], i - 1).hash >= entry(&sec[s], i).hash) return false;
    }
    return true;
}

bool gfc_entry(const char *version, int section, const char *path, unsigned *index, uint32_t *size) {
    Section sec[SECTIONS];
    if (section < 0 || section >= SECTIONS || !table(version, sec)) return false;
    long at = find(&sec[section], gfc_path_hash(path));
    if (at < 0) return false;
    *index = (unsigned)at, *size = entry(&sec[section], (unsigned)at).size;
    return true;
}

typedef struct {
    char *rel;        // relative to root ("romfs/Pack/Bootup.pack")
    uint64_t size;
    int sec;
    long entry;       // the table's, or -1
    GfcResult result;
} File;

typedef struct {
    File *f;
    size_t n, cap;
} Files;

// Files a folder of the system's own puts in any folder, not the player's: never a reason to stop
static bool system_file(const char *name) {
    return !strcmp(name, "desktop.ini") || !strcmp(name, "Thumbs.db") || !strcmp(name, ".DS_Store") ||
           !strncmp(name, "._", 2);
}

// The ExeFS's own files, in romfs/ as well: some dumps put both in one folder. The game never opens them there, and the
// game code is built from exefs/, so they are no reason to stop either (#1767). path: relative to romfs/
static bool exefs_file(const char *path) {
    return !strcmp(path, "main") || !strcmp(path, "main.npdm") || !strcmp(path, "rtld") || !strcmp(path, "sdk") ||
           (!strncmp(path, "subsdk", 6) && path[6] >= '0' && path[6] <= '9' && !path[7]);
}

static void walk(const char *root, const char *rel, int sec, Files *out) {
    char dir[4096];
    snprintf(dir, sizeof dir, "%s/%s", root, rel);
    DIR *d = opendir(dir);
    if (!d) return;
    for (struct dirent *e; (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || system_file(e->d_name)) continue;
        char r[4096], full[8192];
        snprintf(r, sizeof r, "%s/%s", rel, e->d_name);
        snprintf(full, sizeof full, "%s/%s", root, r);
        struct stat st;
        if (stat(full, &st)) continue;
        if (S_ISDIR(st.st_mode)) { walk(root, r, sec, out); continue; }
        if (out->n == out->cap) out->cap = out->cap ? out->cap * 2 : 4096, out->f = realloc(out->f, out->cap * sizeof *out->f);
        out->f[out->n++] = (File){strdup(r), (uint64_t)st.st_size, sec, -1, GFC_OK};
    }
    closedir(d);
}

typedef struct {
    const char *root;
    Files *files;
    Section *sec;
    atomic_size_t next;
    _Atomic uint64_t done;
    uint64_t total;
    void (*progress)(uint64_t, uint64_t);
} Job;

static void *worker(void *arg) {
    Job *j = arg;
    unsigned char *buf = malloc(1 << 20);
    for (size_t i; buf && (i = atomic_fetch_add(&j->next, 1)) < j->files->n;) {
        File *f = &j->files->f[i];
        if (f->entry < 0) continue;
        Entry e = entry(&j->sec[f->sec], (unsigned)f->entry);
        if (f->size != e.size) { f->result = GFC_DAMAGED; continue; }
        char full[8192];
        snprintf(full, sizeof full, "%s/%s", j->root, f->rel);
        FILE *fp = fopen(full, "rb");
        if (!fp) { f->result = GFC_UNREADABLE; continue; }
        uLong crc = crc32(0, NULL, 0);
        size_t got;
        uint64_t read = 0;
        while ((got = fread(buf, 1, 1 << 20, fp)) > 0) {
            crc = crc32_z(crc, buf, got), read += got;
            uint64_t d = atomic_fetch_add(&j->done, got) + got;
            if (j->progress) j->progress(d, j->total);
        }
        if (ferror(fp) || read != f->size) f->result = GFC_UNREADABLE;
        else if ((uint32_t)crc != e.crc) f->result = GFC_DAMAGED;
        fclose(fp);
    }
    free(buf);
    return NULL;
}

static int by_rel(const void *a, const void *b) { return strcmp(((const File *)a)->rel, ((const File *)b)->rel); }

// Every file with a problem, to the log and the caller; skip: characters of rel left out, "romfs/" in their place
static GfcResult report(const Files *files, size_t skip, char *path, size_t cap, GfcEach each, void *ctx) {
    GfcResult r = GFC_OK;
    unsigned problems = 0;
    for (size_t i = 0; i < files->n; i++) {
        const File *f = &files->f[i];
        if (f->result == GFC_OK) continue;
        char rel[4200];
        snprintf(rel, sizeof rel, "%s%s", skip ? "romfs/" : "", f->rel + skip);
        if (r == GFC_OK) {
            r = f->result;
            if (path && cap) snprintf(path, cap, "%s", rel);
        }
        if (each) each(ctx, f->result, rel);
        if (problems++ < 200)  // (a whole mod or another version's files: the count says the rest)
            fprintf(stderr, "[launcher] game files: %s %s\n", rel, f->result == GFC_EXTRA ? "isn't the game's" :
                    f->result == GFC_DAMAGED ? "is damaged" : "can't be read");
    }
    if (problems > 1) fprintf(stderr, "[launcher] game files: %u with a problem\n", problems);
    return r;
}

GfcResult gfc_check_sizes(const char *romfs, const char *version, char *path, size_t cap, GfcEach each, void *ctx) {
    Section sec[SECTIONS];
    if (path && cap) *path = 0;
    if (!table(version, sec)) return GFC_NO_TABLE;
    Files files = {0};
    walk(romfs, ".", SEC_ROMFS, &files);
    if (files.n) qsort(files.f, files.n, sizeof *files.f, by_rel);
    unsigned known = 0;
    for (size_t i = 0; i < files.n; i++) {
        File *f = &files.f[i];
        f->entry = find(&sec[SEC_ROMFS], gfc_path_hash(f->rel + 2));
        if (f->entry < 0) f->result = exefs_file(f->rel + 2) ? GFC_OK : GFC_EXTRA;
        else if (known++, f->size != entry(&sec[SEC_ROMFS], (unsigned)f->entry).size) f->result = GFC_DAMAGED;
    }
    GfcResult r = report(&files, 2, path, cap, each, ctx);
    if (r == GFC_OK && known < sec[SEC_ROMFS].n) {
        r = GFC_MISSING;
        if (path && cap) snprintf(path, cap, "romfs (%u)", sec[SEC_ROMFS].n - known);
    }
    for (size_t i = 0; i < files.n; i++) free(files.f[i].rel);
    free(files.f);
    return r;
}

GfcResult gfc_check(const char *root, const char *version, bool with_dlc, void (*progress)(uint64_t, uint64_t),
                    char *path, size_t cap, GfcEach each, void *ctx) {
    Section sec[SECTIONS];
    if (path && cap) *path = 0;
    if (!table(version, sec)) return GFC_NO_TABLE;
    Files files = {0};
    for (int s = 0; s < SECTIONS; s++)
        if (s != SEC_AOC || with_dlc) walk(root, SEC_DIR[s], s, &files);
    if (files.n) qsort(files.f, files.n, sizeof *files.f, by_rel);
    // Each file to its table entry; the entries seen, for the missing ones
    unsigned char *seen[SECTIONS];
    for (int s = 0; s < SECTIONS; s++) seen[s] = calloc(sec[s].n + 1, 1);
    Job job = {root, &files, sec, 0, 0, 0, progress};
    for (size_t i = 0; i < files.n; i++) {
        File *f = &files.f[i];
        f->entry = find(&sec[f->sec], gfc_path_hash(f->rel + strlen(SEC_DIR[f->sec]) + 1));
        if (f->entry >= 0) seen[f->sec][f->entry] = 1, job.total += f->size;
        else if (f->sec == SEC_ROMFS && !exefs_file(f->rel + strlen("romfs/"))) f->result = GFC_EXTRA;  // (exefs and aoc1: other files there are left alone)
    }
    pthread_t th[4];
    int started = 0;
    for (; started < 4; started++)
        if (pthread_create(&th[started], NULL, worker, &job)) break;
    if (!started) worker(&job);
    for (int t = 0; t < started; t++) pthread_join(th[t], NULL);
    GfcResult r = report(&files, 0, path, cap, each, ctx);
    // A missing file: its path isn't in the table, only its hash - the player is told which folder and how many
    for (int s = 0; s < SECTIONS && r == GFC_OK; s++) {
        if (s == SEC_AOC && !with_dlc) continue;
        unsigned missing = 0;
        for (unsigned i = 0; i < sec[s].n; i++) missing += !seen[s][i];
        if (missing) {
            r = GFC_MISSING;
            if (path && cap) snprintf(path, cap, "%s (%u)", SEC_DIR[s], missing);
        }
    }
    fprintf(stderr, "[launcher] game files checked: %zu files, %llu MB, %s%s\n", files.n,
            (unsigned long long)(job.total >> 20), r == GFC_OK ? "all the game's own" : "problem: ",
            r == GFC_OK || !path ? "" : path);
    for (int s = 0; s < SECTIONS; s++) free(seen[s]);
    for (size_t i = 0; i < files.n; i++) free(files.f[i].rel);
    free(files.f);
    return r;
}

// The crash can interrupt an open (or another report): a single try, never wait for the interrupted thread.
static atomic_flag recent_lock = ATOMIC_FLAG_INIT;
_Static_assert(ATOMIC_BOOL_LOCK_FREE == 2, "the crash check needs lock-free flags");
static _Atomic bool recent_ready;
static Section recent_sec[SECTIONS];
static struct { char host[1200], rel[256]; Entry expected; bool known; } recent[8];
static unsigned recent_next, recent_count;
#ifdef _WIN32
static HANDLE recent_log;
#endif

void gfc_recent_init(const char *version) {
    atomic_store(&recent_ready, false);
    if (atomic_flag_test_and_set(&recent_lock)) return;
    recent_next = recent_count = 0;
    bool ready = version && table(version, recent_sec);
#ifdef _WIN32
    recent_log = (HANDLE)_get_osfhandle(_fileno(stderr));  // stderr may have been redirected by freopen
#endif
    // Initialise zlib's CRC table outside the crash path, including builds with DYNAMIC_CRC_TABLE.
    if (ready) (void)crc32(0, (const unsigned char *)"", 1);
    atomic_store(&recent_ready, ready);
    atomic_flag_clear(&recent_lock);
}

void gfc_recent_open(const char *host, const char *rel) {
    if (!atomic_load(&recent_ready) || atomic_flag_test_and_set(&recent_lock)) return;
    size_t hn = strnlen(host, sizeof recent[0].host), rn = strnlen(rel, sizeof recent[0].rel);
    int s = !strncmp(rel, "romfs/", 6) ? SEC_ROMFS : !strncmp(rel, "aoc1/", 5) ? SEC_AOC : -1;
    if (hn < sizeof recent[0].host && rn < sizeof recent[0].rel && s >= 0) {
        unsigned i = recent_next;
        memcpy(recent[i].host, host, hn + 1), memcpy(recent[i].rel, rel, rn + 1);
        long at = find(&recent_sec[s], gfc_path_hash(rel + strlen(SEC_DIR[s]) + 1));
        recent[i].known = at >= 0;
        if (at >= 0) recent[i].expected = entry(&recent_sec[s], (unsigned)at);
        recent_next = (i + 1) & 7;
        if (recent_count < 8) recent_count++;
    }
    atomic_flag_clear(&recent_lock);
}

static bool recent_damaged(const char *host, Entry e, uint64_t *budget) {
    uint64_t size;
#ifdef _WIN32
    // Avoid the CRT descriptor/stdio locks and buffers when a fault interrupted an I/O operation.
    HANDLE fd = CreateFileA(host, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (fd == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER n;
    if (GetFileType(fd) != FILE_TYPE_DISK || !GetFileSizeEx(fd, &n)) { CloseHandle(fd); return false; }
    size = (uint64_t)n.QuadPart;
#else
    int fd = open(host, O_RDONLY | O_NONBLOCK);
    if (fd < 0) return false;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) { close(fd); return false; }
    size = (uint64_t)st.st_size;
#endif
    bool damaged = size != e.size;
    if (!damaged && size <= *budget) {
        unsigned char buf[16384];
        uint32_t crc = 0;
        bool complete = true;
        for (uint64_t left = size; left;) {
            unsigned want = left < sizeof buf ? (unsigned)left : sizeof buf;
            *budget -= want;
#ifdef _WIN32
            DWORD got;
            bool ok = ReadFile(fd, buf, want, &got, NULL) && got == want;
#else
            bool ok = read(fd, buf, want) == (ssize_t)want;
#endif
            if (!ok) { complete = false; break; }
            crc = (uint32_t)crc32(crc, buf, want);
            left -= want;
        }
        damaged = complete && crc != e.crc;
    }
#ifdef _WIN32
    CloseHandle(fd);
#else
    close(fd);
#endif
    return damaged;
}

GfcResult gfc_recent_check(char *path, size_t cap) {
    if (path && cap) *path = 0;
    if (!atomic_load(&recent_ready)) return GFC_NO_TABLE;
    if (atomic_flag_test_and_set(&recent_lock)) return GFC_OK;
    uint64_t budget = 64u << 20;
    GfcResult r = GFC_OK;
    for (unsigned n = 0; n < recent_count; n++) {
        unsigned i = (recent_next + 7 - n) & 7;
        if (!recent[i].known || !recent_damaged(recent[i].host, recent[i].expected, &budget)) continue;
        if (path && cap) {
            size_t len = strlen(recent[i].rel);
            if (len >= cap) len = cap - 1;
            memcpy(path, recent[i].rel, len), path[len] = 0;
        }
        r = GFC_DAMAGED;
        break;
    }
    atomic_flag_clear(&recent_lock);
    return r;
}

void gfc_recent_report(void) {
    char path[256];
    if (gfc_recent_check(path, sizeof path) != GFC_DAMAGED) return;
    // Reuse the launcher's existing message and repair advice (already in the translation tables).
    static const char head[] = "FATAL: A game file is damaged: ";
    static const char hint[] = ". It isn't the game's own: damaged when the game was dumped or copied, or changed by a mod. "
                              "Copy that file again from your dump (or dump the game again), then choose Set up game files. "
                              "Mods go in the Mods tab, never into the game files.\n";
    char note[sizeof head + sizeof path + sizeof hint];
    size_t n = sizeof head - 1, pn = strlen(path);
    memcpy(note, head, n);
    for (size_t i = 0; i < pn; i++) note[n++] = (unsigned char)path[i] < 0x20 ? '?' : path[i];
    memcpy(note + n, hint, sizeof hint - 1), n += sizeof hint - 1;
#ifdef _WIN32
    DWORD written;
    WriteFile(recent_log, note, (DWORD)n, &written, NULL);
#else
    (void)write(STDERR_FILENO, note, n);
#endif
}
