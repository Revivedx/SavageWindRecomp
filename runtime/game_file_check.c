// Game files against a clean dump's sizes and CRC-32s (game_file_check.h)
#include "game_file_check.h"

#include <dirent.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <zlib.h>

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

GfcResult gfc_check(const char *root, const char *version, bool with_dlc, void (*progress)(uint64_t, uint64_t),
                    char *path, size_t cap) {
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
        else if (f->sec == SEC_ROMFS) f->result = GFC_EXTRA;  // (exefs and aoc1: other files there are left alone)
    }
    pthread_t th[4];
    int started = 0;
    for (; started < 4; started++)
        if (pthread_create(&th[started], NULL, worker, &job)) break;
    if (!started) worker(&job);
    for (int t = 0; t < started; t++) pthread_join(th[t], NULL);
    GfcResult r = GFC_OK;
    for (size_t i = 0; i < files.n && r == GFC_OK; i++)
        if (files.f[i].result != GFC_OK) {
            r = files.f[i].result;
            if (path && cap) snprintf(path, cap, "%s", files.f[i].rel);
        }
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
