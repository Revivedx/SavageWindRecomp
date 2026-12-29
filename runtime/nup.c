// NUP containers, read (nup.h). Little-endian, as every machine Savage Wind runs on; the fields are read byte by byte.
#include "nup.h"

#include <ctype.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "game_file_check.h"
#include "game_versions.h"
#include "gamefs.h"
#include "platform.h"
#include "update_crypto.h"
#define ZSTD_STATIC_LINKING_ONLY  // (ZSTD_d_stableOutBuffer: a file decoded straight into the caller's memory)
#include "zstd/zstd.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

#ifdef _WIN32
#define seek64 _fseeki64
#define tell64 _ftelli64
#else
#define seek64 fseeko
#define tell64 ftello
#endif

enum {
    SUPERBLOCK = 0x80, TOC_HEAD = 0x30, PACKAGE = 0x40, DIRECTORY = 0x18, FILE_RECORD = 0x50,
    MAX_PACKAGES = 256, MAX_FILES = 8, MAX_DEPTH = 32, THREADS = 4, MAX_THREADS = 16
};
#define NONE 0xFFFFFFFFu
#define MAX_TOC (64ull << 20)  // (the game's own, 48,000 files: 5 MB)

typedef struct {  // one .nup file: its index, checked
    char *path;
    uint64_t size, blob;
    uint8_t sha[32];  // its index's
    uint8_t *toc;
    uint32_t packages, dirs, files, slots;
    const uint8_t *package, *dir, *file, *child, *names;
    uint64_t names_size;
    uint32_t *seen;  // a walk's number for each folder it has been in
    uint32_t walk, budget;  // (the children a walk may still read: a tree has each of them once)
} Cont;

typedef struct { const Cont *c; uint32_t file; char *to; uint64_t size; } Item;

typedef struct Reader Reader;
struct Nup {
    Reader *rd;  // reading in place, from the first nup_read on
    pthread_mutex_t rd_make;
    Cont c[MAX_FILES];
    int n;
    Item *item;
    size_t nitem, cap;
    uint64_t bytes;
};

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

static bool read_at(FILE *f, uint64_t at, void *to, size_t n) {
    return !seek64(f, (int64_t)at, SEEK_SET) && fread(to, 1, n, f) == n;
}

// ---- the index
static NupResult open_one(Cont *c, const char *path) {
    uint8_t h[SUPERBLOCK], hash[32];
    memset(c, 0, sizeof *c);
    c->path = strdup(path);
    FILE *f = fopen(path, "rb");
    if (!f) return NUP_UNREADABLE;
    NupResult r = NUP_UNREADABLE;
    int64_t size = !seek64(f, 0, SEEK_END) ? tell64(f) : -1;
    if (size < 0) goto out;
    c->size = (uint64_t)size;
    if (size < 4 || !read_at(f, 0, h, 4)) { r = size < 4 ? NUP_NOT_NUP : NUP_UNREADABLE; goto out; }
    // (the format's unfinished second version: a bare HFS0, or this magic with another number)
    if (!memcmp(h, "HFS0", 4) || (!memcmp(h, "NUP", 3) && h[3] != 1)) { r = NUP_VERSION; goto out; }
    if (memcmp(h, "NUP\x01", 4)) { r = NUP_NOT_NUP; goto out; }
    if (size < SUPERBLOCK || !read_at(f, 0, h, sizeof h)) goto out;
    uint64_t head = le16(h + 4), toc_at = le64(h + 8), toc_size = le64(h + 0x10);
    c->blob = le64(h + 0x38);
    c->packages = le32(h + 0x48);
    if (le64(h + 0x40) != c->size) goto out;  // (cut short: a copy or a download that didn't finish)
    if (le32(h + 0x4C)) { r = NUP_VERSION; goto out; }
    r = NUP_MALFORMED;
    if (head < SUPERBLOCK || toc_at != head || toc_at > c->size || toc_size < TOC_HEAD || toc_size > MAX_TOC ||
        toc_size > c->size - toc_at || (c->blob & 15) || c->blob < toc_at + toc_size || c->blob > c->size ||
        !c->packages || c->packages > MAX_PACKAGES) goto out;
    c->toc = malloc(toc_size);
    if (!c->toc || !read_at(f, toc_at, c->toc, toc_size)) { r = NUP_UNREADABLE; goto out; }
    UcSha256 sha;
    uc_sha256_init(&sha);
    uc_sha256_update(&sha, c->toc, toc_size);
    uc_sha256_final(&sha, hash);
    if (memcmp(hash, h + 0x18, 32)) { r = NUP_UNREADABLE; goto out; }  // (damaged)
    memcpy(c->sha, hash, sizeof c->sha);
    const uint8_t *t = c->toc;
    uint64_t dirs = le64(t + 8), files = le64(t + 0x10), pool = le64(t + 0x18);
    c->names_size = le64(t + 0x20);
    // (each count against the room there is first: no product or sum below can wrap)
    if (memcmp(t, "TOC\x01", 4) || le32(t + 4) != c->packages || !dirs || dirs > toc_size / DIRECTORY ||
        files > toc_size / FILE_RECORD || pool > toc_size || c->names_size > toc_size - pool) goto out;
    uint64_t at_dirs = TOC_HEAD + (uint64_t)c->packages * PACKAGE, at_files = at_dirs + dirs * DIRECTORY,
             at_child = at_files + files * FILE_RECORD;
    if (at_child > pool) goto out;
    c->dirs = (uint32_t)dirs, c->files = (uint32_t)files, c->slots = (uint32_t)((pool - at_child) / 4);
    c->package = t + TOC_HEAD, c->dir = t + at_dirs, c->file = t + at_files, c->child = t + at_child, c->names = t + pool;
    c->seen = calloc(c->dirs, sizeof *c->seen);
    if (!c->seen) { r = NUP_UNREADABLE; goto out; }
    for (uint32_t i = 0; i < c->packages; i++) {
        const uint8_t *p = c->package + (size_t)i * PACKAGE;
        uint32_t root = le32(p + 8), exefs = le32(p + 12), romfs = le32(p + 16);
        if (p[0x18] >= 5) { r = NUP_VERSION; goto out; }
        if (root >= c->dirs || (exefs != NONE && exefs >= c->dirs) || (romfs != NONE && romfs >= c->dirs)) goto out;
    }
    r = NUP_OK;
out:
    fclose(f);
    return r;
}

// A record's name (a folder's or a file's) as a C string; false: not a plain file name on every system
static bool name_of(const Cont *c, const uint8_t *rec, char out[256]) {
    uint32_t at = le32(rec), n = le32(rec + 4);
    if (!n || n > 255 || at > c->names_size || n > c->names_size - at) return false;
    const uint8_t *s = c->names + at;
    for (uint32_t i = 0; i < n; i++)
        if (s[i] < 0x20 || s[i] == 0x7F || strchr("/\\:*?\"<>|", s[i])) return false;
    if (s[n - 1] == '.' || s[n - 1] == ' ') return false;  // ("." and ".." too; Windows drops them)
    memcpy(out, s, n), out[n] = 0;
    return true;
}

// The tree under a folder: visit(path relative to it, file) for each file. false: not a tree (a folder in it twice,
// deeper than any game's, a child that isn't there) or a name that isn't one; or visit said to stop.
typedef bool (*Visit)(void *ctx, const char *path, uint32_t file);
static bool walk_dir(Cont *c, uint32_t d, char *path, size_t len, int depth, Visit visit, void *ctx) {
    if (depth > MAX_DEPTH || c->seen[d] == c->walk) return false;
    c->seen[d] = c->walk;
    const uint8_t *rec = c->dir + (size_t)d * DIRECTORY;
    uint32_t first = le32(rec + 8), n = le32(rec + 12);
    if (first > c->slots || n > c->slots - first || n > c->budget) return false;
    c->budget -= n;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t id = le32(c->child + ((size_t)first + i) * 4);
        bool folder = id < c->dirs;
        if (!folder && id - c->dirs >= c->files) return false;
        char name[256];
        if (!name_of(c, folder ? c->dir + (size_t)id * DIRECTORY : c->file + (size_t)(id - c->dirs) * FILE_RECORD, name))
            return false;
        size_t k = strlen(name);
        if (len + k + 2 > 1024) return false;
        if (len) path[len] = '/';
        memcpy(path + len + !!len, name, k + 1);
        size_t end = len + !!len + k;
        if (folder ? !walk_dir(c, id, path, end, depth + 1, visit, ctx) : !visit(ctx, path, id - c->dirs)) return false;
        path[len] = 0;
    }
    return true;
}
static bool walk(Cont *c, uint32_t d, Visit visit, void *ctx) {
    char path[1024] = "";
    c->walk++, c->budget = c->slots;
    return walk_dir(c, d, path, 0, 0, visit, ctx);
}

// A folder's child by name: a folder (want_folder) or a file; NONE: no such
static uint32_t child_of(const Cont *c, uint32_t d, const char *want, size_t want_len, bool want_folder) {
    const uint8_t *rec = c->dir + (size_t)d * DIRECTORY;
    uint32_t first = le32(rec + 8), n = le32(rec + 12);
    if (first > c->slots || n > c->slots - first || n > 65536) return NONE;  // (no folder of the game's is that large)
    for (uint32_t i = 0; i < n; i++) {
        uint32_t id = le32(c->child + ((size_t)first + i) * 4);
        bool folder = id < c->dirs;
        if (folder != want_folder || (!folder && id - c->dirs >= c->files)) continue;
        char name[256];
        if (name_of(c, folder ? c->dir + (size_t)id * DIRECTORY : c->file + (size_t)(id - c->dirs) * FILE_RECORD, name) &&
            strlen(name) == want_len && !memcmp(name, want, want_len)) return folder ? id : id - c->dirs;
    }
    return NONE;
}
static uint32_t file_at(const Cont *c, uint32_t d, const char *path) {
    for (const char *s; (s = strchr(path, '/')); path = s + 1)
        if ((d = child_of(c, d, path, (size_t)(s - path), true)) == NONE) return NONE;
    return child_of(c, d, path, strlen(path), false);
}

// ---- a file's contents
typedef struct { uint64_t size, at, stored; uint8_t codec; } Extent;
static NupResult extent(const Cont *c, uint32_t file, Extent *e) {
    const uint8_t *r = c->file + (size_t)file * FILE_RECORD;
    *e = (Extent){le64(r + 8), le64(r + 0x10), le64(r + 0x18), r[0x40]};
    if (e->codec > 1 || r[0x41]) return NUP_VERSION;
    if (!e->size && !e->stored) return NUP_OK;
    if (!e->stored || e->at < c->blob || e->at > c->size || e->stored > c->size - e->at ||
        (e->codec == 0 && e->stored != e->size)) return NUP_MALFORMED;
    return NUP_OK;
}

// Reads a file through to `to` (a FILE) or the buffer (at most cap bytes of it, for the few small ones read here)
typedef struct { uint8_t *in, *out; ZSTD_DStream *z; } Work;
enum { CHUNK = 1 << 20 };
static bool work_make(Work *w) {
    w->in = malloc(CHUNK), w->out = malloc(CHUNK), w->z = ZSTD_createDStream();
    return w->in && w->out && w->z;
}
static void work_free(Work *w) { free(w->in), free(w->out), ZSTD_freeDStream(w->z); }

static NupResult unpack(FILE *in, const Extent *e, Work *w, FILE *to, uint8_t *buf, size_t cap,
                        bool (*wrote)(void *, const uint8_t *, uint64_t), void *ctx) {
    uint64_t left = e->stored, done = 0;
    bool ended = !e->stored;
    if (seek64(in, (int64_t)e->at, SEEK_SET)) return NUP_UNREADABLE;
    ZSTD_DCtx_reset(w->z, ZSTD_reset_session_only);
    while (left) {
        size_t n = left < CHUNK ? (size_t)left : CHUNK;
        if (fread(w->in, 1, n, in) != n) return NUP_UNREADABLE;
        left -= n;
        ZSTD_inBuffer ib = {w->in, n, 0};
        bool more = true;
        while (more) {
            const uint8_t *data = w->in;
            size_t k = n;
            if (e->codec) {
                if (ended) return NUP_DAMAGED;  // (bytes after the one frame)
                ZSTD_outBuffer ob = {w->out, CHUNK, 0};
                size_t r = ZSTD_decompressStream(w->z, &ob, &ib);
                if (ZSTD_isError(r)) return NUP_DAMAGED;
                ended = r == 0;
                data = w->out, k = ob.pos;
                more = ib.pos < ib.size || (ob.pos == ob.size && !ended);  // (a full buffer: there may be more)
            } else more = false;
            if (k > e->size - done) return NUP_DAMAGED;  // (never more than the index says, whatever the frame says)
            if (buf && done < cap) memcpy(buf + done, data, k < cap - done ? k : (size_t)(cap - done));
            if (to && k && fwrite(data, 1, k, to) != k) return NUP_WRITE;
            done += k;
            if (wrote && !wrote(ctx, data, k)) return NUP_CANCELLED;
        }
    }
    return done == e->size && (ended || !e->codec) ? NUP_OK : NUP_DAMAGED;
}

// The start of a small file, n bytes at most (NUL after them); false: can't be read
static bool peek(const Cont *c, uint32_t file, char *out, size_t n, size_t *got) {
    Extent e;
    Work w;
    *got = 0;
    memset(out, 0, n + 1);
    if (extent(c, file, &e) != NUP_OK || e.size > (256ull << 20)) return false;
    FILE *f = fopen(c->path, "rb");
    if (!f) return false;
    bool ok = work_make(&w);
    if (ok && e.codec == 0) {
        size_t k = e.size < n ? (size_t)e.size : n;
        ok = read_at(f, e.at, out, k);
    } else if (ok) ok = unpack(f, &e, &w, NULL, (uint8_t *)out, n, NULL, NULL) == NUP_OK;
    if (ok) *got = e.size < n ? (size_t)e.size : n;
    work_free(&w);
    fclose(f);
    return ok;
}

// A version text's contents without a byte order mark, spaces and line ends
static bool version_text(const Cont *c, uint32_t file, char out[64]) {
    char raw[64];
    size_t n;
    out[0] = 0;
    if (file == NONE || !peek(c, file, raw, sizeof raw - 1, &n)) return false;
    char *a = raw, *b = raw + strlen(raw);
    if (!strncmp(a, "\xEF\xBB\xBF", 3)) a += 3;
    while (a < b && isspace((unsigned char)*a)) a++;
    while (b > a && isspace((unsigned char)b[-1])) *--b = 0;
    snprintf(out, 64, "%s", a);
    return true;
}

// ---- which files
static bool add_item(Nup *n, const Cont *c, uint32_t file, const char *dir, const char *path, uint64_t size) {
    if (n->nitem == n->cap) {
        size_t cap = n->cap ? n->cap * 2 : 8192;
        Item *p = realloc(n->item, cap * sizeof *p);
        if (!p) return false;
        n->item = p, n->cap = cap;
    }
    size_t k = strlen(dir) + strlen(path) + 2;
    char *to = malloc(k);
    if (!to) return false;
    snprintf(to, k, "%s/%s", dir, path);
    n->item[n->nitem++] = (Item){c, file, to, size};
    n->bytes += size;
    return true;
}

typedef struct {
    Nup *n;
    const Cont *c;
    const char *version, *dir;  // the game's version; the folder to write to ("romfs")
    int section;                // game_file_check.h's
    uint8_t *have;              // the section's files found so far (1: in this layer, 2: in one before)
    bool strict;                // files the game doesn't have and could read are an error (a mod), not skipped
    NupResult r;
    char *found;
    size_t cap;
    unsigned unused;            // files left out, for the log
} Layer;

static bool junk(const char *path) {
    const char *s = strrchr(path, '/');
    return gfc_left_over(s ? s + 1 : path);
}

static bool layer_file(void *ctx, const char *path, uint32_t file) {
    Layer *l = ctx;
    unsigned at;
    uint32_t size;
    Extent e;
    if (!gfc_entry(l->version, l->section, path, &at, &size)) {
        if (!l->strict || junk(path)) return true;
        if (gfc_unused(l->version, path)) {  // (strict: romfs/)
            if (l->unused++ < 200) fprintf(stderr, "[launcher] NUP: %s/%s isn't the game's, and the game doesn't read it: left out\n", l->dir, path);
            return true;
        }
        l->r = NUP_EXTRA;
    } else if (l->have[at] == 2) return true;  // (the update's own comes first)
    else if (l->have[at]) l->r = NUP_MALFORMED;  // (twice in one folder)
    else if ((l->r = extent(l->c, file, &e)) == NUP_OK && e.size != size) {
        // (another main.npdm or rtld is taken, as from a folder: gfc_check)
        if (l->section == 0 && ((!strcmp(path, GFC_NPDM) && e.size <= GFC_NPDM_MAX) ||
                                (!strcmp(path, GFC_RTLD) && e.size <= GFC_RTLD_MAX))) size = (uint32_t)e.size;
        else l->r = NUP_DAMAGED;
    }
    if (l->r == NUP_OK) {
        l->have[at] = 1;
        if (add_item(l->n, l->c, file, l->dir, path, size)) return true;
        l->r = NUP_UNREADABLE;
    }
    snprintf(l->found, l->cap, "%s/%s", l->dir, path);
    return false;
}

// Adds one section's files from its layers, the first that has each; every one of the game's must be in some
static NupResult add_section(Nup *n, const char *version, int section, const char *dir, Cont *const *c, const uint32_t *root,
                             int layers, char *found, size_t cap) {
    unsigned counts[3], missing = 0;
    if (!gfc_table_info(version, counts)) return NUP_OTHER_VERSION;
    uint8_t *have = calloc(counts[section] + 1, 1);
    if (!have) return NUP_UNREADABLE;
    NupResult r = NUP_OK;
    for (int i = 0; i < layers && r == NUP_OK; i++) {
        // (only the game's own romfs, updated: what the base game had and the update dropped isn't an extra file)
        Layer l = {n, c[i], version, dir, section, have, section == 1 && i == 0, NUP_OK, found, cap, 0};
        if (!walk(c[i], root[i], layer_file, &l)) r = l.r != NUP_OK ? l.r : NUP_MALFORMED;
        for (unsigned k = 0; k < counts[section]; k++) if (have[k]) have[k] = 2;
    }
    unsigned at;
    uint32_t size;
    if (section == 0 && gfc_entry(version, 0, GFC_RTLD, &at, &size)) have[at] = 2;  // (not used: it may be missing)
    for (unsigned k = 0; k < counts[section]; k++) missing += !have[k];
    free(have);
    if (r == NUP_OK && missing) {
        snprintf(found, cap, "%s (%u)", dir, missing);
        r = NUP_MISSING;
    }
    return r;
}

typedef struct { Cont *c; uint32_t dir; char version[64]; } Tree;

// A DLC's RomFS: System/AocVersion.txt and no System/Version.txt, as in a folder (runtime/dlc_check.c). The one with
// the data of both has Pack/AocMainField.pack; the other is that one file.
static void dlc_tree(Cont *c, uint32_t dir, Tree *data, Tree *mark) {
    uint32_t v = file_at(c, dir, "System/AocVersion.txt");
    if (v == NONE || file_at(c, dir, "System/Version.txt") != NONE) return;
    Tree *t = file_at(c, dir, "Pack/AocMainField.pack") != NONE ? data : mark;
    char text[64];
    version_text(c, v, text);
    if (t->c && strcmp(text, "3.0")) return;  // (an older one beside it)
    t->c = c, t->dir = dir;
    snprintf(t->version, sizeof t->version, "%s", text);
}

NupResult nup_plan(Nup *n, NupContents *out, char *found, size_t cap) {
    static const struct { const char *name, *id; bool ok; } versions[] = {
#define NUP_VERSION_ENTRY(v, id, ok, files, bytes) {v, id, ok},
        GAME_VERSIONS(NUP_VERSION_ENTRY)
#undef NUP_VERSION_ENTRY
    };
    memset(out, 0, sizeof *out);
    if (cap) *found = 0;
    for (size_t i = 0; i < n->nitem; i++) free(n->item[i].to);
    n->nitem = 0, n->bytes = 0;

    // The game: the package whose main module is the supported version's, whatever the package says it is
    Cont *game = NULL;
    uint32_t exefs = NONE, layer[1 + MAX_FILES];
    Cont *layer_c[1 + MAX_FILES];
    int layers = 0;
    bool mains = false;
    Tree data = {0}, mark = {0};
    for (int k = 0; k < n->n; k++) {
        Cont *c = &n->c[k];
        for (uint32_t i = 0; i < c->packages; i++) {
            const uint8_t *p = c->package + (size_t)i * PACKAGE;
            uint32_t ex = le32(p + 12), rom = le32(p + 16), root = le32(p + 8);
            uint32_t m = ex != NONE ? child_of(c, ex, "main", 4, false) : NONE;
            char h[0x49], id[17];
            size_t got;
            if (m != NONE && !game && peek(c, m, h, 0x48, &got) && got == 0x48 && !memcmp(h, "NSO0", 4)) {
                for (int b = 0; b < 8; b++) snprintf(id + 2 * b, 3, "%02x", (uint8_t)h[0x40 + b]);
                for (size_t v = 0; v < sizeof versions / sizeof *versions; v++)
                    if (versions[v].ok && !strcmp(versions[v].id, id)) {
                        game = c, exefs = ex, out->version = versions[v].name;
                        if (rom != NONE) layer_c[0] = c, layer[0] = rom, layers = 1;
                    }
                if (!game) snprintf(found, cap, "%s", id);
                mains = true;
            }
            // The DLC: a package of its own, or a folder beside the game's (a folder packed as it is)
            if (rom != NONE) dlc_tree(c, rom, &data, &mark);
            const uint8_t *rec = c->dir + (size_t)root * DIRECTORY;
            uint32_t first = le32(rec + 8), kids = le32(rec + 12);
            if (first > c->slots || kids > c->slots - first) return NUP_MALFORMED;
            for (uint32_t s = 0; s < kids && s < 16; s++) {
                uint32_t d = le32(c->child + ((size_t)first + s) * 4);
                if (d < c->dirs && d != rom && d != ex) dlc_tree(c, d, &data, &mark);
            }
            if (rom == NONE) dlc_tree(c, root, &data, &mark);
        }
    }
    if (!game && mains) return NUP_OTHER_VERSION;
    if (!game && !data.c && !mark.c) return NUP_NO_GAME;
    if (cap) *found = 0;

    NupResult r;
    if (game) {
        bool first = layers > 0;
        for (int k = 0; k < n->n; k++)  // (then the base game's own, under the update)
            for (uint32_t i = 0; i < n->c[k].packages; i++) {
                const uint8_t *p = n->c[k].package + (size_t)i * PACKAGE;
                uint32_t rom = le32(p + 16);
                if (p[0x18] != 0 || rom == NONE || (first && &n->c[k] == layer_c[0] && rom == layer[0])) continue;
                if (layers <= MAX_FILES) layer_c[layers] = &n->c[k], layer[layers++] = rom;
            }
        if (!layers) return NUP_NO_GAME;
        for (int i = 0; i < layers; i++)
            if (file_at(layer_c[i], layer[i], "System/AocVersion.txt") != NONE ||
                file_at(layer_c[i], layer[i], "Pack/AocMainField.pack") != NONE) return NUP_DLC_MERGED;
        // The RomFS's own version first: another version's would only be "damaged" at its first different file
        for (int i = 0; i < layers; i++) {
            uint32_t v = file_at(layer_c[i], layer[i], "System/Version.txt");
            char text[64];
            if (v == NONE) continue;
            if (!version_text(layer_c[i], v, text)) return NUP_UNREADABLE;
            if (strcmp(text, out->version)) { snprintf(found, cap, "romfs %s", text); return NUP_OTHER_VERSION; }
            break;
        }
        Cont *const ec[1] = {game};
        if ((r = add_section(n, out->version, 0, "exefs", ec, &exefs, 1, found, cap)) != NUP_OK) return r;
        if ((r = add_section(n, out->version, 1, "romfs", layer_c, layer, layers, found, cap)) != NUP_OK) return r;
        out->game = true;
    } else
        for (size_t v = 0; v < sizeof versions / sizeof *versions; v++)
            if (versions[v].ok) out->version = versions[v].name;  // (the DLC's files are the same table's)
    if (data.c || mark.c) {
        if (!data.c || !mark.c) return NUP_ONE_DLC;
        const Tree *bad = strcmp(data.version, "3.0") ? &data : strcmp(mark.version, "3.0") ? &mark : NULL;
        if (bad) { snprintf(found, cap, "%s", bad->version); return NUP_DLC_VERSION; }
        if ((r = add_section(n, out->version, 2, "aoc1", &data.c, &data.dir, 1, found, cap)) != NUP_OK) return r;
        Extent e;
        uint32_t v = file_at(mark.c, mark.dir, "System/AocVersion.txt");
        if ((r = extent(mark.c, v, &e)) != NUP_OK) return r;
        if (e.size > 64) { snprintf(found, cap, "aoc2/System/AocVersion.txt"); return NUP_DAMAGED; }
        if (!add_item(n, mark.c, v, "aoc2", "System/AocVersion.txt", e.size)) return NUP_UNREADABLE;
        out->dlc = true;
    }
    out->files = (unsigned)n->nitem, out->bytes = n->bytes;
    return NUP_OK;
}

// ---- writing them
typedef struct {
    Nup *n;
    const char *root, *only;
    const NupRun *run;
    uint8_t (*sha)[32];
    atomic_size_t next;
    atomic_int workers;
    _Atomic uint64_t done;
    uint64_t total;
    atomic_int result;
    pthread_mutex_t lock;
    char *found;
    size_t cap;
} Job;

bool nup_in_folder(const char *path, const char *only) {
    bool but = only && *only == '!';
    size_t k = only ? strlen(only += but) : 0;
    return !k || (!strncmp(path, only, k) && path[k] == '/') != but;
}

typedef struct { Job *j; UcSha256 sha; } JobFile;
static bool job_wrote(void *ctx, const uint8_t *data, uint64_t k) {
    JobFile *f = ctx;
    Job *j = f->j;
    if (j->sha) uc_sha256_update(&f->sha, data, k);
    uint64_t d = atomic_fetch_add(&j->done, k) + k;
    if (j->run->progress) j->run->progress(d, j->total);
    return !j->run->cancelled || !j->run->cancelled();
}

static void job_fail(Job *j, NupResult r, const char *what) {
    pthread_mutex_lock(&j->lock);
    if (atomic_load(&j->result) == NUP_OK) {
        atomic_store(&j->result, r);
        snprintf(j->found, j->cap, "%s", what);
    }
    pthread_mutex_unlock(&j->lock);
}

static void *extract_worker(void *ctx) {
    Job *j = ctx;
    Work w;
    FILE *in[MAX_FILES] = {0};
    if (j->run->thread_start) j->run->thread_start();
    int me = atomic_fetch_add(&j->workers, 1);
    if (!work_make(&w)) job_fail(j, NUP_UNREADABLE, "memory");
    for (size_t i; atomic_load(&j->result) == NUP_OK && (i = atomic_fetch_add(&j->next, 1)) < j->n->nitem;) {
        const Item *it = &j->n->item[i];
        if (!nup_in_folder(it->to, j->only)) continue;
        int k = (int)(it->c - j->n->c);
        char to[2300], part[2400];
        Extent e;
        NupResult r = extent(it->c, it->file, &e);
        if (r == NUP_OK && !in[k] && !(in[k] = fopen(it->c->path, "rb"))) r = NUP_UNREADABLE;
        if (r == NUP_OK && j->root && (size_t)snprintf(to, sizeof to, "%s/%s", j->root, it->to) >= sizeof to) r = NUP_WRITE;
        // (never into a file that is there: an older copy can be a hard link to the player's own. gamefs.h, gf_put)
        if (r == NUP_OK && j->root) gf_part(part, sizeof part, to, me), remove(part);
        FILE *f = r == NUP_OK && j->root ? fopen(part, "wbx") : NULL;
        if (r == NUP_OK && j->root && !f) r = NUP_WRITE;
        if (r == NUP_OK) {
            JobFile jf = {.j = j};
            uc_sha256_init(&jf.sha);
            r = unpack(in[k], &e, &w, f, NULL, 0, job_wrote, &jf);
            if (f && fclose(f) && r == NUP_OK) r = NUP_WRITE;
            bool held;
            if (f && r != NUP_OK) remove(part);
            else if (f && !gf_put(part, to, &held)) r = held ? NUP_HELD : NUP_WRITE;
            if (r == NUP_OK && j->sha) uc_sha256_final(&jf.sha, j->sha[i]);
        }
        if (r != NUP_OK) job_fail(j, r, it->to);
    }
    for (int k = 0; k < MAX_FILES; k++) if (in[k]) fclose(in[k]);
    work_free(&w);
    return NULL;
}

static int by_place(const void *a, const void *b) {  // (in the order they are in the file: a hard disk reads on)
    const Item *x = a, *y = b;
    if (x->c != y->c) return x->c < y->c ? -1 : 1;
    uint64_t p = le64(x->c->file + (size_t)x->file * FILE_RECORD + 0x10), q = le64(y->c->file + (size_t)y->file * FILE_RECORD + 0x10);
    return p != q ? (p < q ? -1 : 1) : strcmp(x->to, y->to);
}

static bool make_dirs(const char *root, const char *rel, char *last, size_t cap) {
    const char *s = strrchr(rel, '/');
    if (!s || (strlen(last) == (size_t)(s - rel) && !strncmp(last, rel, (size_t)(s - rel)))) return true;
    char p[2300];
    for (const char *q = rel; (q = strchr(q, '/')); q++) {
        if ((size_t)snprintf(p, sizeof p, "%s/%.*s", root, (int)(q - rel), rel) >= sizeof p) return false;
        mkdir(p, 0755);
    }
    struct stat st;
    if (stat(p, &st) || !S_ISDIR(st.st_mode)) return false;
    snprintf(last, cap, "%.*s", (int)(s - rel), rel);
    return true;
}

NupResult nup_extract(Nup *n, const char *root, const char *only, const NupRun *run, uint8_t (*sha)[32], char *found, size_t cap) {
    static const NupRun plain;
    char last[1100] = "";
    if (cap) *found = 0;
    for (size_t i = 0; root && i < n->nitem; i++)
        if (nup_in_folder(n->item[i].to, only) && !make_dirs(root, n->item[i].to, last, sizeof last)) {
            snprintf(found, cap, "%s", n->item[i].to);
            return NUP_WRITE;
        }
    if (n->nitem) qsort(n->item, n->nitem, sizeof *n->item, by_place);
    Job j = {.n = n, .root = root, .only = only, .run = run ? run : &plain, .sha = sha, .found = found, .cap = cap};
    for (size_t i = 0; i < n->nitem; i++) if (nup_in_folder(n->item[i].to, only)) j.total += n->item[i].size;
    pthread_mutex_init(&j.lock, NULL);
    pthread_t th[MAX_THREADS];
    int started = 0, threads = j.run->threads <= 0 ? THREADS : j.run->threads < MAX_THREADS ? j.run->threads : MAX_THREADS;
    for (; started < threads; started++)
        if (pthread_create(&th[started], NULL, extract_worker, &j)) break;
    if (!started) extract_worker(&j);
    for (int t = 0; t < started; t++) pthread_join(th[t], NULL);
    pthread_mutex_destroy(&j.lock);
    return (NupResult)atomic_load(&j.result);
}

// ---- reading them where they are
// The game reads a file whole in one go, or in pieces one after another (512 KB; a stream of music 384 KB), some files
// twice; a stream also goes to another place and on from there, in turns with its start. A frame can only be decoded from
// its start, so:
//  - a whole file goes straight into the caller's memory;
//  - otherwise a cursor stays where the last piece ended, with what it decoded before: all of it up to KEEP, the last
//    HISTORY bytes or more of a larger file. A place behind that is another cursor's, from the start.
// So the largest files (music of 96 MB) are never in memory whole. A file that isn't compressed is only a pread.
enum { CURSORS = 24, FDS = 12, FEED = 256 << 10, KEEP = 8 << 20, RING = 4 << 20, HISTORY = 1 << 20 };
#define HELD_MAX (64ull << 20)  // cursors nobody is using go, the oldest first, to stay under this

typedef struct {
    int item;       // -1: free
    bool busy, ended;
    uint64_t used, held;
    Extent e;
    ZSTD_DCtx *z;   // (NULL once ended)
    uint8_t *in, *buf;
    ZSTD_inBuffer ib;
    uint64_t fed, base, pos;  // stored bytes read; buf holds the file's bytes [base, pos)
    size_t cap;
} Cursor;

struct Reader {
    pthread_mutex_t lock;
    Cursor cur[CURSORS];
    struct { int fd, k; } idle[FDS];  // the .nup files open and in nobody's use (Windows runs one read at a time on each)
    int nidle;
    uint64_t tick;
};

static _Atomic uint64_t st_reads, st_decoded, st_ns, st_held, st_held_max;
void nup_stats(NupStats *s) { *s = (NupStats){st_reads, st_decoded, st_ns, st_held, st_held_max}; }
static void held(int64_t d) {
    uint64_t v = atomic_fetch_add(&st_held, (uint64_t)d) + (uint64_t)d, m = atomic_load(&st_held_max);
    while (v > m && !atomic_compare_exchange_weak(&st_held_max, &m, v)) {}
}

static bool read_nup(Nup *n, int k, void *dst, uint64_t len, uint64_t at) {
    Reader *r = n->rd;
    for (int again = 0; again < 2; again++) {  // (once more on a new descriptor: a disk that went to sleep or came back)
        int fd = -1;
        pthread_mutex_lock(&r->lock);
        for (int i = r->nidle - 1; i >= 0 && fd < 0 && !again; i--)
            if (r->idle[i].k == k) fd = r->idle[i].fd, r->idle[i] = r->idle[--r->nidle];
        pthread_mutex_unlock(&r->lock);
        if (fd < 0 && (fd = open(n->c[k].path, O_RDONLY | O_BINARY)) < 0) return false;
        uint64_t done = 0;
        while (done < len) {
            size_t want = len - done < (256u << 20) ? (size_t)(len - done) : 256u << 20;
            ssize_t got = pread(fd, (char *)dst + done, want, (off_t)(at + done));
            if (got <= 0) break;
            done += (uint64_t)got;
        }
        if (done == len) {
            pthread_mutex_lock(&r->lock);
            bool room = r->nidle < FDS;
            if (room) r->idle[r->nidle].fd = fd, r->idle[r->nidle++].k = k;
            pthread_mutex_unlock(&r->lock);
            if (!room) close(fd);
            return true;
        }
        close(fd);
    }
    return false;
}

static void cursor_free(Cursor *c) {
    ZSTD_freeDCtx(c->z);
    free(c->in), free(c->buf);
    held(-(int64_t)c->held);
    *c = (Cursor){.item = -1};
}

// A whole file straight into dst
static bool decode_whole(Nup *n, int k, const Extent *e, uint8_t *dst) {
    ZSTD_DCtx *z = ZSTD_createDCtx();
    size_t feed = e->stored < FEED ? (size_t)e->stored : FEED;
    uint8_t *in = malloc(feed);
    bool ok = z && in && !ZSTD_isError(ZSTD_DCtx_setParameter(z, ZSTD_d_stableOutBuffer, 1));
    ZSTD_outBuffer ob = {dst, (size_t)e->size, 0};
    uint64_t fed = 0;
    size_t left = 1;
    while (ok && fed < e->stored) {
        size_t m = e->stored - fed < feed ? (size_t)(e->stored - fed) : feed;
        ok = left && read_nup(n, k, in, m, e->at + fed);
        fed += m;
        ZSTD_inBuffer ib = {in, m, 0};
        while (ok && ib.pos < ib.size) {
            size_t was = ib.pos, out = ob.pos;
            left = ZSTD_decompressStream(z, &ob, &ib);
            ok = !ZSTD_isError(left) && (left || ib.pos == ib.size) && (ib.pos > was || ob.pos > out);
        }
    }
    ok = ok && !left && ob.pos == ob.size;
    free(in);
    ZSTD_freeDCtx(z);
    return ok;
}

// Some more of the file into the cursor's memory. false: damaged, or the .nup can't be read
static bool cursor_step(Nup *n, int k, Cursor *c) {
    if (c->pos - c->base == c->cap && c->pos < c->e.size) {
        memmove(c->buf, c->buf + c->cap - HISTORY, HISTORY);
        c->base = c->pos - HISTORY;
    }
    for (;;) {
        if (c->ib.pos == c->ib.size && c->fed < c->e.stored) {
            size_t m = c->e.stored - c->fed < FEED ? (size_t)(c->e.stored - c->fed) : FEED;
            if (!read_nup(n, k, c->in, m, c->e.at + c->fed)) return false;
            c->fed += m;
            c->ib = (ZSTD_inBuffer){c->in, m, 0};
        }
        size_t was = c->ib.pos, at = (size_t)(c->pos - c->base);
        ZSTD_outBuffer ob = {c->buf, c->cap, at};
        size_t left = ZSTD_decompressStream(c->z, &ob, &c->ib);
        if (ZSTD_isError(left)) return false;
        c->pos += ob.pos - at;
        if (c->pos > c->e.size) return false;  // (more than the index says)
        if (!left) {
            if (c->pos != c->e.size || c->ib.pos != c->ib.size || c->fed != c->e.stored) return false;
            c->ended = true;
            return true;
        }
        if (ob.pos > at && c->pos < c->e.size) return true;
        // (the whole file is out: on to the frame's end, and its checksum when it has one)
        if (ob.pos == at && c->ib.pos == was && (c->ib.pos < c->ib.size || c->fed == c->e.stored)) return false;  // (cut short)
    }
}

// Frees cursors nobody uses, the oldest first, until `more` bytes fit under HELD_MAX (and, for a new one, a place is free).
// lock held. The free place, or NULL
static Cursor *cursors_trim(Reader *r, uint64_t more) {
    for (;;) {
        Cursor *old = NULL, *place = NULL;
        uint64_t sum = more;
        for (int k = 0; k < CURSORS; k++) {
            Cursor *c = &r->cur[k];
            sum += c->held;
            if (c->item < 0) place = c;
            else if (!c->busy && (!old || c->used < old->used)) old = c;
        }
        if ((sum <= HELD_MAX && (place || !more)) || !old) return place;
        cursor_free(old);
    }
}

// The cursor to read file i at off with, marked busy: the nearest one behind it, else a new one. NULL: no memory, or
// every one is in use
static Cursor *cursor_for(Reader *r, int i, const Extent *e, uint64_t off) {
    Cursor *best = NULL;
    pthread_mutex_lock(&r->lock);
    for (int k = 0; k < CURSORS; k++) {
        Cursor *c = &r->cur[k];
        if (c->item == i && !c->busy && c->base <= off && (!best || c->pos > best->pos)) best = c;
    }
    if (!best) {
        size_t cap = e->size <= KEEP ? (size_t)e->size : RING;
        best = cursors_trim(r, cap + FEED);
        if (best) {
            Cursor c = {.item = i, .e = *e, .cap = cap, .z = ZSTD_createDCtx(), .buf = malloc(cap),
                        .in = malloc(e->stored < FEED ? (size_t)e->stored : FEED)};
            if (c.z && c.buf && c.in) c.held = cap + FEED, held((int64_t)c.held), *best = c;
            else c.held = 0, cursor_free(&c), best = NULL;
        }
    }
    if (best) best->busy = true, best->used = ++r->tick;
    pthread_mutex_unlock(&r->lock);
    return best;
}

static bool reader_make(Nup *n) {
    pthread_mutex_lock(&n->rd_make);
    if (!n->rd) {
        Reader *r = calloc(1, sizeof *r);
        if (r) {
            pthread_mutex_init(&r->lock, NULL);
            for (int k = 0; k < CURSORS; k++) r->cur[k].item = -1;
        }
        n->rd = r;
    }
    bool ok = n->rd != NULL;
    pthread_mutex_unlock(&n->rd_make);
    return ok;
}

bool nup_read(Nup *n, int i, void *dst_, uint64_t len, uint64_t off) {
    uint8_t *dst = dst_;
    Extent e;
    if (i < 0 || (size_t)i >= n->nitem) return false;
    const Item *it = &n->item[i];
    int k = (int)(it->c - n->c);
    if (extent(it->c, it->file, &e) != NUP_OK || off > e.size || len > e.size - off || !reader_make(n)) return false;
    if (!len) return true;
    if (!e.codec) return read_nup(n, k, dst, len, e.at + off);
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    bool ok = true;
    uint64_t decoded = 0;
    if (!off && len == e.size) {
        ok = decode_whole(n, k, &e, dst);
        decoded = len;
    } else {
        Cursor *c = cursor_for(n->rd, i, &e, off);
        uint64_t from = c ? c->pos : 0;
        if (!c) {  // (every cursor in use: this one time, the whole of it)
            uint8_t *all = malloc((size_t)e.size);
            ok = all && decode_whole(n, k, &e, all);
            if (ok) memcpy(dst, all + off, (size_t)len);
            free(all);
            decoded = e.size, len = 0;
        }
        while (ok && len) {
            if (off < c->pos) {
                uint64_t m = c->pos - off < len ? c->pos - off : len;
                memcpy(dst, c->buf + (off - c->base), (size_t)m);
                dst += m, off += m, len -= m;
            } else ok = !c->ended && cursor_step(n, k, c);
        }
        if (c) {
            decoded = c->pos - from;
            pthread_mutex_lock(&n->rd->lock);
            if (!ok) cursor_free(c);
            else {
                uint64_t now = c->cap + (c->ended ? 0 : FEED + ZSTD_sizeof_DCtx(c->z));
                if (c->ended) ZSTD_freeDCtx(c->z), free(c->in), c->z = NULL, c->in = NULL;
                held((int64_t)(now - c->held));
                c->held = now, c->busy = false;
                cursors_trim(n->rd, 0);
            }
            pthread_mutex_unlock(&n->rd->lock);
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    st_reads++, st_decoded += decoded, st_ns += (uint64_t)((b.tv_sec - a.tv_sec) * 1000000000ll + (b.tv_nsec - a.tv_nsec));
    return ok;
}

int nup_files(const Nup *n) { return (int)n->nitem; }
const char *nup_file_path(const Nup *n, int i) { return n->item[i].to; }
uint64_t nup_file_size(const Nup *n, int i) { return n->item[i].size; }
int nup_parts(const Nup *n) { return n->n; }
void nup_part(const Nup *n, int k, const char **path, uint64_t *size, uint8_t sha[32]) {
    *path = n->c[k].path, *size = n->c[k].size;
    memcpy(sha, n->c[k].sha, 32);
}

Nup *nup_open(const char *const *paths, int npaths, NupResult *result, char *found, size_t cap) {
    Nup *n = calloc(1, sizeof *n);
    if (n) pthread_mutex_init(&n->rd_make, NULL);
    *result = NUP_UNREADABLE;
    if (cap) *found = 0;
    for (int i = 0; n && i < npaths && i < MAX_FILES; i++) {
        n->n = i + 1;
        if ((*result = open_one(&n->c[i], paths[i])) == NUP_OK) continue;
        snprintf(found, cap, "%s", paths[i]);
        nup_close(n);
        return NULL;
    }
    if (n && !n->n) free(n), n = NULL;
    return n;
}

void nup_close(Nup *n) {
    if (!n) return;
    if (n->rd) {
        for (int k = 0; k < CURSORS; k++) if (n->rd->cur[k].item >= 0) cursor_free(&n->rd->cur[k]);
        for (int i = 0; i < n->rd->nidle; i++) close(n->rd->idle[i].fd);
        pthread_mutex_destroy(&n->rd->lock);
        free(n->rd);
    }
    pthread_mutex_destroy(&n->rd_make);
    for (int i = 0; i < n->n; i++) free(n->c[i].path), free(n->c[i].toc), free(n->c[i].seen);
    for (size_t i = 0; i < n->nitem; i++) free(n->item[i].to);
    free(n->item);
    free(n);
}
