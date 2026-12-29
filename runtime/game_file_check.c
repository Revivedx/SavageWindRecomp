// Game files against a clean dump's sizes and CRC-32s (game_file_check.h)
#include "game_file_check.h"
#include "gamefs.h"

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
static const unsigned char k_names_190[] = {
#include "game_names_1.9.0.inc"
};
static const struct { const char *version; const unsigned char *data; size_t size; const unsigned char *names; size_t names_size; } k_tables[] = {
    {"1.9.0", k_table_190, sizeof k_table_190, k_names_190, sizeof k_names_190},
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

uint32_t gfc_crc(const char *version, int section, unsigned index) {
    Section sec[SECTIONS];
    return table(version, sec) && index < sec[section].n ? entry(&sec[section], index).crc : 0;
}

bool gfc_npdm_read(const void *data, size_t n, GfcNpdm *out) {
    const unsigned char *d = data;
    if (n < 0x80 || memcmp(d, "META", 4)) return false;
    size_t aci = le32(d + 0x70);  // ACI0: the program id at +0x10
    if (aci > n || n - aci < 0x18 || memcmp(d + aci, "ACI0", 4)) return false;
    *out = (GfcNpdm){d[0xE], le32(d + 0x1C), le32(d + aci + 0x10) | (uint64_t)le32(d + aci + 0x14) << 32};
    return true;
}
const GfcNpdm *gfc_npdm_known(const char *version) {
    static const GfcNpdm v190 = {44, 0x100000, 0x01007EF00011E000ull};
    return version && !strcmp(version, "1.9.0") ? &v190 : NULL;
}
bool gfc_npdm_same(const GfcNpdm *a, const GfcNpdm *b) {
    return a->priority == b->priority && a->stack == b->stack && a->program == b->program;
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

// (the names inside the packs: "SWGN", u32 format, char version[16], u32 count, then their CRC-32s, sorted)
static const unsigned char *pack_names(const char *version, unsigned *n) {
    for (size_t t = 0; t < sizeof k_tables / sizeof *k_tables; t++) {
        const unsigned char *d = k_tables[t].names;
        if (strcmp(k_tables[t].version, version) || k_tables[t].names_size < 28 || memcmp(d, "SWGN", 4) || le32(d + 4) != 1) continue;
        *n = le32(d + 24);
        return k_tables[t].names_size == 28 + (size_t)*n * 4 ? d + 28 : NULL;
    }
    return NULL;
}

bool gfc_unused(const char *version, const char *path) {
    Section sec[SECTIONS];
    unsigned n;
    const unsigned char *names = pack_names(version, &n);
    if (!names || !table(version, sec)) return false;
    uint64_t hash = gfc_path_hash(path);
    if (find(&sec[SEC_ROMFS], hash) >= 0 || find(&sec[SEC_AOC], hash) >= 0) return false;
    uint32_t crc = (uint32_t)crc32(0, (const unsigned char *)path, (uInt)strlen(path));
    for (unsigned lo = 0, hi = n; lo < hi;) {
        unsigned mid = lo + (hi - lo) / 2;
        uint32_t at = le32(names + (size_t)mid * 4);
        if (at == crc) return false;
        if (at < crc) lo = mid + 1;
        else hi = mid;
    }
    return true;
}

// Files a folder of the system's own puts in any folder, not the player's: never a reason to stop
bool gfc_left_over(const char *name) {
    static const char *const names[] = {"desktop.ini", "Thumbs.db", ".DS_Store", ".directory", ".listing"};
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) if (!strcmp(name, names[i])) return true;
    return !strncmp(name, "._", 2);  // (macOS: a file's extra data, "._" and its name)
}
static bool system_file(const char *name) { return gfc_left_over(name); }

// The ExeFS's own files, in romfs/ as well: some dumps put both in one folder. The game never opens them there, and the
// game code is built from exefs/, so they are no reason to stop either (#1767). path: relative to romfs/
static bool exefs_file(const char *path) {
    return !strcmp(path, "main") || !strcmp(path, "main.npdm") || !strcmp(path, "rtld") || !strcmp(path, "sdk") ||
           (!strncmp(path, "subsdk", 6) && path[6] >= '0' && path[6] <= '9' && !path[7]);
}

static bool words(const unsigned char *b, size_t at, const uint32_t *want, size_t n) {
    for (size_t i = 0; i < n; i++) if (le32(b + at + 4 * i) != want[i]) return false;
    return true;
}
// A streamed song's header, compared with the one its own few values call for: channels, parts, blocks, the frames of the last
// block. In all 688 of the game's songs every place and size follows from those, up to the file's end. The game's sound code
// follows them unchecked and crashed on a header with random values. What is free, as the sound itself: the rate, where it
// loops, the decoder's values.
static bool song_header(const unsigned char *b, size_t n, uint64_t size) {
    enum { D = 8, S = D + 0x18, C = D + 0x64, BLOCK = 0x2000, FRAMES = 0x3800 };  // (places in INFO: what it holds, the stream's values, the channels)
    if (n < 0x60 || memcmp(b, "FSTM\xFF\xFE", 6) || (b[16] != 3 && b[16] != 4)) return false;
    const uint32_t info = b[16] == 4 ? 0x60 : 0x40;
    if (n < info + C) return false;
    const unsigned char *s = b + info + S;
    const uint32_t loop = s[1], ch = s[2], parts = s[3], blocks = le32(s + 16), last = le32(s + 32);
    if (ch < 1 || ch > 6 || loop > 1 || (parts != 0) != (b[16] == 4) || !blocks || blocks > size / BLOCK + 1 || !last || last > FRAMES) return false;
    const uint32_t last_size = last / 14 * 8 + (last % 14 ? 1 + (last % 14 + 1) / 2 : 0), last_pad = (last_size + 31) & ~31u;
    const uint32_t info_size = (C + 4 + 62 * ch + 63) & ~63u, seek = info + info_size, seek_size = (8 + blocks * ch * 4 + 31) & ~31u;
    const uint32_t regn = seek + seek_size, regn_size = parts ? 0x20 + 0x100 * parts : 0, data = regn + regn_size;
    const uint64_t data_size = 0x20 + ((uint64_t)(blocks - 1) * BLOCK + last_pad) * ch;
    if (data + data_size != size || size > UINT32_MAX || (uint64_t)data + 8 > n) return false;

    const uint32_t file[] = {info << 16 | 0xFEFF, 0x40000, (uint32_t)size, b[16], 0x4000, info, info_size, 0x4001, seek, seek_size};
    if (!words(b, 4, file, sizeof file / 4)) return false;
    const uint32_t part_ref[] = {0x4003, regn, regn_size}, data_ref[] = {0x4002, data, (uint32_t)data_size};
    if (parts && !words(b, 0x2C, part_ref, 3)) return false;
    if (!words(b, parts ? 0x38 : 0x2C, data_ref, 3)) return false;
    if (memcmp(b + info, "INFO", 4) || le32(b + info + 4) != info_size || memcmp(b + seek, "SEEK", 4) || le32(b + seek + 4) != seek_size) return false;
    if (memcmp(b + data, "DATA", 4) || le32(b + data + 4) != (uint32_t)data_size) return false;
    if (parts && (memcmp(b + regn, "REGN", 4) || le32(b + regn + 4) != regn_size)) return false;

    const uint32_t rate = le32(s + 4), start = le32(s + 8), frames = (blocks - 1) * FRAMES + last;
    const uint32_t places[] = {0x4100, 0x18, 0, 0xFFFFFFFF, 0x0101, 0x64}, stream[] = {frames, blocks, BLOCK, FRAMES, last_size, last, last_pad, 4, FRAMES, 0x1F00, 0x18};
    if (!words(b, info + D, places, 6) || !words(s, 12, stream, 11) || s[0] != 2) return false;
    if (rate < 8000 || rate > 48000 || start >= frames || (loop ? start % FRAMES : start)) return false;
    // Then where the parts are, and the loop as it was made: its start is moved to a block's, and its end by as much
    const uint32_t moved = start - le32(s + 68), tail[] = {0x100, 0, parts ? 0x18 : 0xFFFFFFFF, start - moved, frames - moved};
    if (!words(s, 56, tail, 5) || moved >= FRAMES) return false;
    for (uint32_t i = 0; i < parts; i++) {
        const unsigned char *r = b + regn + 0x20 + 0x100 * i;
        if (le32(r) >= le32(r + 4) || le32(r + 4) > frames) return false;
    }
    if (le32(b + info + C) != ch) return false;
    for (uint32_t i = 0; i < ch; i++) {
        const uint32_t ref[] = {0x4102, 4 + 8 * ch + 8 * i}, value[] = {0x0300, 8 * (ch - i) + 46 * i};
        if (!words(b, info + C + 4 + 8 * i, ref, 2) || !words(b, info + C + ref[1], value, 2)) return false;
    }
    return true;
}

bool gfc_media(const char *path, const void *head, size_t n, uint64_t size) {
    static const struct { const char *dir, *ext; } kind[] = {{"romfs/Movie/", ".webm"}, {"romfs/Sound/Resource/Stream/", ".bfstm"}};
    for (size_t i = 0; i < sizeof kind / sizeof *kind; i++) {
        size_t d = strlen(kind[i].dir), e = strlen(kind[i].ext), len = strlen(path);
        if (len > d + e && !memcmp(path, kind[i].dir, d) && !strchr(path + d, '/') && !strcmp(path + len - e, kind[i].ext)) return i == 0 || song_header(head, n, size);
    }
    return false;
}

typedef struct { const char *root, *rel; int sec; Files *out; } Walk;
static void walk(const char *root, const char *rel, int sec, Files *out);
static bool walk_entry(void *ctx, const char *name, bool is_dir, uint64_t size) {
    Walk *w = ctx;
    char r[4096];
    if (system_file(name) || (size_t)snprintf(r, sizeof r, "%s/%s", w->rel, name) >= sizeof r) return true;
    if (is_dir) { walk(w->root, r, w->sec, w->out); return true; }
    Files *out = w->out;
    if (out->n == out->cap) out->cap = out->cap ? out->cap * 2 : 4096, out->f = realloc(out->f, out->cap * sizeof *out->f);
    out->f[out->n++] = (File){strdup(r), size, w->sec, -1, GFC_OK};
    return true;
}
static void walk(const char *root, const char *rel, int sec, Files *out) {  // (runtime/gamefs.h: a folder's, or a .nup's)
    char dir[4096];
    if ((size_t)snprintf(dir, sizeof dir, "%s/%s", root, rel) < sizeof dir) gf_list(dir, walk_entry, &(Walk){root, rel, sec, out});
}

typedef struct {
    const char *root;
    Files *files;
    Section *sec;
    atomic_size_t next;
    _Atomic uint64_t done;
    uint64_t total;
    void (*progress)(uint64_t, uint64_t);
    GfcNpdm npdm;    // exefs/main.npdm's, when it could be read (one file: one thread)
    bool npdm_read;
} Job;
static bool is_npdm(const File *f) { return f->sec == SEC_EXEFS && !strcmp(f->rel, "exefs/" GFC_NPDM); }
static bool is_rtld(const File *f) { return f->sec == SEC_EXEFS && !strcmp(f->rel, "exefs/" GFC_RTLD); }

static void *worker(void *arg) {
    Job *j = arg;
    unsigned char *buf = malloc(1 << 20);
    for (size_t i; buf && (i = atomic_fetch_add(&j->next, 1)) < j->files->n;) {
        File *f = &j->files->f[i];
        if (f->entry < 0) continue;
        Entry e = entry(&j->sec[f->sec], (unsigned)f->entry);
        if (f->size != e.size && !is_npdm(f)) { f->result = GFC_DAMAGED; continue; }
        char full[8192];
        snprintf(full, sizeof full, "%s/%s", j->root, f->rel);
        GfFile *fp = gf_open(full);
        if (!fp) { f->result = GFC_UNREADABLE; continue; }
        uLong crc = crc32(0, NULL, 0);
        int64_t got;
        uint64_t read = 0;
        while ((got = gf_pread(fp, buf, 1 << 20, read)) > 0) {
            crc = crc32_z(crc, buf, (size_t)got), read += (uint64_t)got;
            uint64_t d = atomic_fetch_add(&j->done, (uint64_t)got) + (uint64_t)got;
            if (j->progress) j->progress(d, j->total);
            if (is_npdm(f) && read == (uint64_t)got) j->npdm_read = gfc_npdm_read(buf, (size_t)got, &j->npdm);
        }
        if (got < 0 || read != f->size) f->result = GFC_UNREADABLE;
        else if ((uint32_t)crc != e.crc) {
            got = gf_pread(fp, buf, GFC_HEAD, 0);
            f->result = gfc_media(f->rel, buf, got > 0 ? (size_t)got : 0, f->size) ? GFC_DIFFERENT : GFC_DAMAGED;
        }
        gf_close(fp);
    }
    free(buf);
    return NULL;
}

static int by_rel(const void *a, const void *b) { return strcmp(((const File *)a)->rel, ((const File *)b)->rel); }

// Every file with a problem, to the log and the caller; skip: characters of rel left out, "romfs/" in their place
static GfcResult report(const Files *files, size_t skip, char *path, size_t cap, GfcEach each, void *ctx) {
    GfcResult r = GFC_OK;
    unsigned problems = 0, different = 0;
    for (size_t i = 0; i < files->n; i++) {
        const File *f = &files->f[i];
        if (f->result == GFC_OK) continue;
        char rel[4200];
        snprintf(rel, sizeof rel, "%s%s", skip ? "romfs/" : "", f->rel + skip);
        if (f->result == GFC_DIFFERENT) {
            if (each) each(ctx, f->result, rel);
            if (different++ < 200) fprintf(stderr, "[launcher] game files: %s has other contents than the one Savage Wind knows (a video or a song: no reason to stop)\n", rel);
            continue;
        }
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
    if (different) fprintf(stderr, "[launcher] game files: %u videos or songs with other contents\n", different);
    return r;
}

// The files the game doesn't read, in the log; what: what is done about them
static void log_unused(const char *rel, unsigned *n, const char *what) {
    if ((*n)++ < 200) fprintf(stderr, "[launcher] game files: romfs/%s isn't the game's, and the game doesn't read it: %s\n", rel, what);
}

GfcResult gfc_check_sizes(const char *romfs, const char *version, char *path, size_t cap, GfcEach each, void *ctx) {
    Section sec[SECTIONS];
    if (path && cap) *path = 0;
    if (!table(version, sec)) return GFC_NO_TABLE;
    Files files = {0};
    walk(romfs, ".", SEC_ROMFS, &files);
    if (files.n) qsort(files.f, files.n, sizeof *files.f, by_rel);
    unsigned known = 0, unused = 0;
    for (size_t i = 0; i < files.n; i++) {
        File *f = &files.f[i];
        f->entry = find(&sec[SEC_ROMFS], gfc_path_hash(f->rel + 2));
        if (f->entry < 0) {
            if (exefs_file(f->rel + 2)) continue;
            if (gfc_unused(version, f->rel + 2)) log_unused(f->rel + 2, &unused, "left out");
            else f->result = GFC_EXTRA;
        } else if (known++, f->size != entry(&sec[SEC_ROMFS], (unsigned)f->entry).size) f->result = GFC_DAMAGED;
    }
    if (unused) fprintf(stderr, "[launcher] game files: %u in romfs/ that the game doesn't read, left out\n", unused);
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
    Job job = {root, &files, sec, 0, 0, 0, progress, {0}, false};
    unsigned unused = 0;  // (in Savage Wind's own copy, or the player's folder used as it is: nothing is deleted there)
    for (size_t i = 0; i < files.n; i++) {
        File *f = &files.f[i];
        f->entry = find(&sec[f->sec], gfc_path_hash(f->rel + strlen(SEC_DIR[f->sec]) + 1));
        if (f->entry >= 0) seen[f->sec][f->entry] = 1, job.total += f->size;
        else if (f->sec == SEC_ROMFS && !exefs_file(f->rel + strlen("romfs/"))) {  // (exefs and aoc1: other files there are left alone)
            if (gfc_unused(version, f->rel + strlen("romfs/"))) log_unused(f->rel + strlen("romfs/"), &unused, "going on");
            else f->result = GFC_EXTRA;
        }
    }
    pthread_t th[4];
    int started = 0;
    for (; started < 4; started++)
        if (pthread_create(&th[started], NULL, worker, &job)) break;
    if (!started) worker(&job);
    for (int t = 0; t < started; t++) pthread_join(th[t], NULL);
    bool others = unused, media = false;  // (others: a file that isn't the game's own, and needn't be)
    const GfcNpdm *known = gfc_npdm_known(version);
    long rtld = find(&sec[SEC_EXEFS], gfc_path_hash(GFC_RTLD));
    if (rtld >= 0 && !seen[SEC_EXEFS][rtld]) {
        seen[SEC_EXEFS][rtld] = 1, others = true;
        fprintf(stderr, "[launcher] game files: exefs/" GFC_RTLD " isn't there, and isn't used: going on\n");
    }
    for (size_t i = 0; i < files.n; i++) {
        media |= files.f[i].result == GFC_DIFFERENT;
        if (files.f[i].result != GFC_DAMAGED) continue;
        if (is_rtld(&files.f[i])) {
            files.f[i].result = GFC_OK, others = true;
            fprintf(stderr, "[launcher] game files: exefs/" GFC_RTLD " isn't a clean dump's (%llu bytes), and isn't used: going on\n",
                    (unsigned long long)files.f[i].size);
        }
        if (!known || !is_npdm(&files.f[i])) continue;
        files.f[i].result = GFC_OK, others = true;
        fprintf(stderr, "[launcher] game files: exefs/" GFC_NPDM " isn't a clean dump's (%llu bytes), %s: going on\n",
                (unsigned long long)files.f[i].size, !job.npdm_read ? "and can't be understood, so the version's own values are used" :
                gfc_npdm_same(&job.npdm, known) ? "but what is used from it is right" :
                "and what is used from it is wrong, so the version's own values are used");
    }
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
            (unsigned long long)(job.total >> 20), r != GFC_OK ? "problem: " :
            media ? "the game's own but for those videos or songs" :
            others ? "all that is used is the game's own" : "all the game's own",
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
