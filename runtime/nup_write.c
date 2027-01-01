// A NUP container written from the game files set up (nup_write.h)
#include "nup_write.h"

#include <errno.h>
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
#elif defined(__APPLE__)
#include <sys/mount.h>
#else
#include <sys/vfs.h>
#endif

#include "gamefs.h"
#include "platform.h"
#include "update_crypto.h"
#include "zstd/zstd.h"

#ifndef O_BINARY
#define O_BINARY 0
#endif

enum {
    SUPERBLOCK = 0x80, TOC_HEAD = 0x30, PACKAGE = 0x40, DIRECTORY = 0x18, FILE_RECORD = 0x50, MAX_DEPTH = 32,
    CHUNK = 4 << 20,        // (a file up to this is read once)
    LEVEL = 3,
    THREADS_MAX = 6,
    TITLE_BASE = 0, TITLE_ADDON = 2,
};
#define NONE 0xFFFFFFFFu
#define IN_FLIGHT (192ull << 20)  // files being packed at once, added up: what the packing holds in memory

typedef struct { char *name, *path; int section; uint32_t first, n; } Dir;  // path: under root ("romfs/Pack"), NULL: a package's root
typedef struct {
    char *path;        // under root ("romfs/Pack/Bootup.pack")
    const char *name;  // (in path)
    uint64_t size;
    int64_t crc;       // the table's; -1: a file that may be another (GFC_NPDM, GFC_RTLD, the second DLC's)
    uint8_t sha[32], codec;
    uint64_t at, stored;
} File;
typedef struct { uint64_t title; uint32_t root, exefs, romfs; uint8_t kind; uint64_t meta; uint32_t meta_size; } Package;

struct NupFolder {
    char *root;
    const char *version;
    Dir *dir;
    File *file;
    uint32_t *child;  // FILE_CHILD + a file's number, or a folder's
    uint32_t dirs, files, children, dir_cap, file_cap, child_cap;
    Package package[3];
    uint32_t packages;
    uint64_t bytes, blob, end;
    uint8_t head[SUPERBLOCK];
};
#define FILE_CHILD 0x80000000u

static void put(uint8_t *p, uint64_t v, int n) { for (int i = 0; i < n; i++) p[i] = (uint8_t)(v >> 8 * i); }
static uint64_t align16(uint64_t v) { return (v + 15) & ~15ull; }

static bool grow(void *list, uint32_t *cap, uint32_t need, size_t size) {
    if (need <= *cap) return true;
    uint32_t to = *cap ? *cap * 2 : 1024;
    void *p = realloc(*(void **)list, to * size);
    if (!p) return false;
    *(void **)list = p, *cap = to;
    return true;
}

// ---- what each system has its own way for
// The file out to the disk, and out of the system's memory: read next, it comes from the disk. false: it couldn't be written
static bool to_disk(const char *path) {
#ifdef _WIN32
    HANDLE h = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = FlushFileBuffers(h);
    CloseHandle(h);
    // (opened without the cache, with nobody else in it: Windows lets go of what it holds of the file)
    h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, NULL);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    return ok;
#else
    int fd = open(path, O_RDWR);
    if (fd < 0) return false;
    bool ok = !fsync(fd);
#ifdef POSIX_FADV_DONTNEED
    posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
#endif
    close(fd);
    return ok;
#endif
}

// A FAT disk: 4 GB a file at most. Known before the first gigabyte is written
static bool fat_disk(int fd) {
#ifdef _WIN32
    wchar_t name[32] = L"";
    return GetVolumeInformationByHandleW((HANDLE)_get_osfhandle(fd), NULL, 0, NULL, NULL, NULL, name, 32) && !wcsncmp(name, L"FAT", 3);
#else
    struct statfs s;
    if (fstatfs(fd, &s)) return false;
#ifdef __APPLE__
    return !strcmp(s.f_fstypename, "msdos");
#else
    return s.f_type == 0x4D44;  // (MSDOS_SUPER_MAGIC)
#endif
#endif
}

// ---- the folder
static uint32_t add_dir(NupFolder *f, const char *name, const char *path, int section) {
    if (!grow(&f->dir, &f->dir_cap, f->dirs + 1, sizeof *f->dir)) return NONE;
    Dir d = {.name = strdup(name), .path = path ? strdup(path) : NULL, .section = section};
    f->dir[f->dirs] = d;
    return d.name && (d.path || !path) ? f->dirs++ : NONE;
}
static bool add_child(NupFolder *f, uint32_t id) {
    if (!grow(&f->child, &f->child_cap, f->children + 1, sizeof *f->child)) return false;
    f->child[f->children++] = id;
    return true;
}

enum { EXEFS, ROMFS, AOC1, AOC2 };
static const char *const TOP[] = {"exefs", "romfs", "aoc1", "aoc2"};

typedef struct { char *name; bool is_dir; uint64_t size; } Entry;
typedef struct { Entry *e; uint32_t n, cap; bool failed; const NupFolder *f; const char *rel; int section; } Entries;

// The files in romfs/ that the game doesn't read stay out of the .nup, as of the setup's copy (gfc_unused), and so does a
// folder with nothing else in it. It stops at the first file of another kind: a folder of the game's costs one listing.
typedef struct { const NupFolder *f; const char *rel; bool romfs, some, other; } Unused;
static bool unused_entry(void *ctx, const char *name, bool is_dir, uint64_t size);
// Whether nothing in a folder is the game's or a mod's: only files the game doesn't read (in romfs/), or no file at all, as
// in the folders SWMM+ makes for a mod's new ones.
static bool unused_dir(const NupFolder *f, const char *rel, bool romfs, bool *some) {
    char full[4096];
    Unused u = {.f = f, .rel = rel, .romfs = romfs};
    if ((size_t)snprintf(full, sizeof full, "%s/%s", f->root, rel) >= sizeof full || strlen(rel) > 1024) return false;
    bool ok = gf_list(full, unused_entry, &u) && !u.other;
    *some |= u.some;
    return ok;
}
static bool unused_file(const NupFolder *f, const char *rel) { return gfc_unused(f->version, strchr(rel, '/') + 1); }
static bool unused_entry(void *ctx, const char *name, bool is_dir, uint64_t size) {
    Unused *u = ctx;
    char rel[2048];
    (void)size;
    if (gfc_left_over(name)) return true;
    if ((size_t)snprintf(rel, sizeof rel, "%s/%s", u->rel, name) >= sizeof rel) u->other = true;
    else if (is_dir) u->other |= !unused_dir(u->f, rel, u->romfs, &u->some);
    else if (u->romfs && unused_file(u->f, rel)) u->some = true;
    else u->other = true;
    return !u->other;
}

static bool take_entry(void *ctx, const char *name, bool is_dir, uint64_t size) {
    Entries *l = ctx;
    char rel[2048];
    if (gfc_left_over(name)) return true;
    bool romfs = l->section == ROMFS, some = !is_dir;
    if ((size_t)snprintf(rel, sizeof rel, "%s/%s", l->rel, name) < sizeof rel &&
        (is_dir ? unused_dir(l->f, rel, romfs, &some) : romfs && unused_file(l->f, rel))) {
        fprintf(stderr, some ? "[nup] %s: isn't the game's, and the game doesn't read it: left out\n" : "[nup] %s/: no file in it: left out\n", rel);
        return true;
    }
    char *s = strdup(name);
    if (!s || !grow(&l->e, &l->cap, l->n + 1, sizeof *l->e)) { free(s); l->failed = true; return false; }
    l->e[l->n++] = (Entry){s, is_dir, size};
    return true;
}
static int by_name(const void *a, const void *b) { return strcmp(((const Entry *)a)->name, ((const Entry *)b)->name); }

typedef struct { NupResult r; char *found; size_t cap; GfcEach each; void *ctx; unsigned known[3]; bool aoc2; } Listing;
static void problem(Listing *l, NupResult r, GfcResult g, const char *path) {
    fprintf(stderr, "[nup] %s: %s\n", path, g == GFC_EXTRA ? "isn't the game's" : g == GFC_DAMAGED ? "has another size than the game's" : "can't be read");
    if (l->each) l->each(l->ctx, g, path);
    if (l->r != NUP_OK) return;
    l->r = r;
    snprintf(l->found, l->cap, "%s", path);
}

static bool list_dir(NupFolder *f, uint32_t at, Listing *l) {  // false: no memory
    char full[4096], rel[2048];
    const int section = f->dir[at].section;
    Entries in = {.f = f, .rel = f->dir[at].path, .section = section};
    snprintf(full, sizeof full, "%s/%s", f->root, f->dir[at].path);
    if (!gf_list(full, take_entry, &in)) problem(l, NUP_UNREADABLE, GFC_UNREADABLE, f->dir[at].path);
    if (in.n) qsort(in.e, in.n, sizeof *in.e, by_name);
    bool ok = !in.failed;
    f->dir[at].first = f->children, f->dir[at].n = in.n;
    int depth = 0;
    for (const char *s = f->dir[at].path; *s; s++) depth += *s == '/';
    if (!in.n && !in.failed && l->r != NUP_UNREADABLE) {
        snprintf(rel, sizeof rel, "%s/", f->dir[at].path);
        problem(l, NUP_EXTRA, GFC_EXTRA, rel);
    }
    for (uint32_t i = 0; i < in.n && ok; i++) {
        const Entry *e = &in.e[i];
        if ((size_t)snprintf(rel, sizeof rel, "%s/%s", f->dir[at].path, e->name) >= sizeof rel || depth > MAX_DEPTH) {
            problem(l, NUP_EXTRA, GFC_EXTRA, f->dir[at].path);
            break;
        }
        if (e->is_dir) {
            uint32_t d = add_dir(f, e->name, rel, section);
            ok = d != NONE && add_child(f, d);
            continue;
        }
        const char *in_section = strchr(rel, '/') + 1;
        unsigned index = 0;
        uint32_t size = 0;
        int64_t crc = -1;
        if (section == AOC2) {
            if (strcmp(in_section, "System/AocVersion.txt")) problem(l, NUP_EXTRA, GFC_EXTRA, rel);
            else if (e->size > 64) problem(l, NUP_DAMAGED, GFC_DAMAGED, rel);
            else l->aoc2 = true;
        } else if (!gfc_entry(f->version, section, in_section, &index, &size)) problem(l, NUP_EXTRA, GFC_EXTRA, rel);
        else {
            l->known[section]++;
            // (another main.npdm or rtld is taken, as the setup does: gfc_check)
            bool npdm = section == EXEFS && !strcmp(in_section, GFC_NPDM), rtld = section == EXEFS && !strcmp(in_section, GFC_RTLD);
            if (npdm || rtld) {
                if (e->size > (npdm ? GFC_NPDM_MAX : GFC_RTLD_MAX)) problem(l, NUP_DAMAGED, GFC_DAMAGED, rel);
            } else if (e->size != size) problem(l, NUP_DAMAGED, GFC_DAMAGED, rel);
            else crc = gfc_crc(f->version, section, index);
        }
        char *path = strdup(rel);
        ok = path && grow(&f->file, &f->file_cap, f->files + 1, sizeof *f->file) && add_child(f, FILE_CHILD + f->files);
        if (!ok) { free(path); break; }
        f->file[f->files++] = (File){.path = path, .name = strrchr(path, '/') + 1, .size = e->size, .crc = crc};
        f->bytes += e->size;
    }
    for (uint32_t i = 0; i < in.n; i++) free(in.e[i].name);
    free(in.e);
    return ok;
}

static bool add_package(NupFolder *f, uint64_t title, uint8_t kind, const int *tops, const char *const *names, int n) {
    Package p = {.title = title, .root = add_dir(f, kind == TITLE_BASE ? "base" : TOP[tops[0]], NULL, tops[0]), .exefs = NONE, .romfs = NONE, .kind = kind};
    if (p.root == NONE) return false;
    f->dir[p.root].first = f->children, f->dir[p.root].n = (uint32_t)n;
    for (int i = 0; i < n; i++) {
        uint32_t d = add_dir(f, names[i], TOP[tops[i]], tops[i]);
        if (d == NONE || !add_child(f, d)) return false;
        if (tops[i] == EXEFS) p.exefs = d;
        else p.romfs = d;
    }
    f->package[f->packages++] = p;
    return true;
}

static size_t read_start(const NupFolder *f, const char *path, void *to, size_t n) {
    char full[4096];
    snprintf(full, sizeof full, "%s/%s", f->root, path);
    FILE *in = fopen(full, "rb");
    size_t got = in ? fread(to, 1, n, in) : 0;
    if (in) fclose(in);
    return got;
}

NupFolder *nup_folder_open(const char *root, const char *version, NupResult *result, char *found, size_t cap, GfcEach each, void *ctx) {
    Listing l = {.r = NUP_OK, .found = found, .cap = cap, .each = each, .ctx = ctx};
    char p[4096];
    bool aoc[2];
    unsigned counts[3];
    const GfcNpdm *id = gfc_npdm_known(version);
    NupFolder *f = calloc(1, sizeof *f);
    if (cap) *found = 0;
    *result = NUP_NO_MEMORY;
    if (!f || !(f->root = strdup(root))) goto fail;
    f->version = version;
    *result = NUP_OTHER_VERSION;
    if (!id || !gfc_table_info(version, counts)) goto fail;
    for (int i = 0; i < 2; i++) snprintf(p, sizeof p, "%s/%s", root, TOP[AOC1 + i]), aoc[i] = gf_is_dir(p);
    *result = NUP_ONE_DLC;
    if (aoc[0] != aoc[1]) goto fail;
    *result = NUP_NO_MEMORY;
    if (!add_package(f, id->program, TITLE_BASE, (const int[]){EXEFS, ROMFS}, (const char *const[]){"exefs", "romfs"}, 2)) goto fail;
    for (int i = 0; i < 2 && aoc[0]; i++)  // (a DLC's id: its game's + 0x1000, + its number)
        if (!add_package(f, id->program + 0x1001 + (uint64_t)i, TITLE_ADDON, (const int[]){AOC1 + i}, (const char *const[]){"romfs"}, 1)) goto fail;
    for (uint32_t d = 0; d < f->dirs; d++)  // (it grows as it goes)
        if (f->dir[d].path && !list_dir(f, d, &l)) goto fail;
    for (int s = EXEFS; s <= AOC1 && l.r == NUP_OK; s++) {
        unsigned index, missing = s == AOC1 && !aoc[0] ? 0 : counts[s] - l.known[s];
        uint32_t size;
        if (s == EXEFS && missing && gfc_entry(version, EXEFS, GFC_RTLD, &index, &size)) {  // (not used: it may be missing)
            snprintf(p, sizeof p, "%s/exefs/" GFC_RTLD, root);
            missing -= !gf_is_file(p, NULL);
        }
        if (missing) l.r = NUP_MISSING, snprintf(found, cap, "%s (%u)", TOP[s], missing);
    }
    if (l.r == NUP_OK && aoc[0]) {
        char text[65] = "";
        if (!l.aoc2) l.r = NUP_MISSING, snprintf(found, cap, "aoc2 (1)");
        else {
            size_t n = read_start(f, "aoc2/System/AocVersion.txt", text, 64);
            while (n && (unsigned char)text[n - 1] <= ' ') n--;
            text[n] = 0;
            const char *t = !strncmp(text, "\xEF\xBB\xBF", 3) ? text + 3 : text;
            if (strcmp(t, "3.0")) l.r = NUP_DLC_VERSION, snprintf(found, cap, "%s", t);
        }
    }
    if ((*result = l.r) != NUP_OK) goto fail;
    return f;
fail:
    nup_folder_close(f);
    return NULL;
}

void nup_folder_close(NupFolder *f) {
    if (!f) return;
    for (uint32_t i = 0; i < f->dirs; i++) free(f->dir[i].name), free(f->dir[i].path);
    for (uint32_t i = 0; i < f->files; i++) free(f->file[i].path);
    free(f->dir), free(f->file), free(f->child), free(f->root), free(f);
}
uint64_t nup_folder_bytes(const NupFolder *f) { return f->bytes; }
bool nup_folder_dlc(const NupFolder *f) { return f->packages > 1; }
const uint8_t *nup_folder_index_sha(const NupFolder *f) { return f->head + 0x18; }

// ---- packing
typedef struct {
    NupFolder *f;
    const NupRun *run;
    int fd;
    pthread_mutex_t lock;
    pthread_cond_t moved;
    uint32_t next, turn;     // the file to take; the file whose place in the .nup is given next: always in the folder's order
    uint64_t in_flight, at;
    uint32_t *same, slots;   // files by their hash: one with the same contents as another shares its place
    _Atomic uint64_t done;
    NupResult r;
    char *found;
    size_t cap;
} Pack;

static NupResult write_error(void) {
    return errno == ENOSPC
#ifdef EDQUOT
                   || errno == EDQUOT
#endif
               ? NUP_FULL : errno == EFBIG ? NUP_FILE_LIMIT : NUP_WRITE;
}
static NupResult write_all(int fd, const void *data, uint64_t n, uint64_t at) {
    for (uint64_t done = 0; done < n;) {
        size_t k = n - done < (64u << 20) ? (size_t)(n - done) : 64u << 20;
        errno = 0;
        ssize_t w = pwrite(fd, (const char *)data + done, k, (off_t)(at + done));
        if (w <= 0) return write_error();
        done += (uint64_t)w;
    }
    return NUP_OK;
}
static bool read_all(int fd, void *to, size_t n, uint64_t at) {
    for (size_t done = 0; done < n;) {
        ssize_t k = pread(fd, (char *)to + done, n - done, (off_t)(at + done));
        if (k <= 0) return false;
        done += (size_t)k;
    }
    return true;
}

static void pack_fail(Pack *p, NupResult r, const char *what) {
    pthread_mutex_lock(&p->lock);
    if (p->r == NUP_OK) p->r = r, snprintf(p->found, p->cap, "%s", what);
    pthread_cond_broadcast(&p->moved);
    pthread_mutex_unlock(&p->lock);
}

typedef struct { uint8_t *in; ZSTD_CCtx *z; } Tools;

// Reads the file whole: its hash, its CRC-32 against the game's, and out: its zstd frame, if that is smaller (else codec 0)
static NupResult pack_file(Pack *p, File *x, int fd, Tools *t, uint8_t *out) {
    UcSha256 sha;
    uLong crc = crc32(0, NULL, 0);
    ZSTD_outBuffer ob = {out, (size_t)x->size, 0};
    bool smaller = x->size > 0;
    uc_sha256_init(&sha);
    ZSTD_CCtx_reset(t->z, ZSTD_reset_session_only);
    ZSTD_CCtx_setPledgedSrcSize(t->z, x->size);
    for (uint64_t at = 0; at < x->size;) {
        size_t n = x->size - at < CHUNK ? (size_t)(x->size - at) : CHUNK;
        if (!read_all(fd, t->in, n, at)) return NUP_UNREADABLE;
        at += n;
        uc_sha256_update(&sha, t->in, n), crc = crc32_z(crc, t->in, n);
        ZSTD_inBuffer ib = {t->in, n, 0};
        for (size_t left = 1; smaller && (at == x->size ? left != 0 : ib.pos < ib.size);) {
            left = ZSTD_compressStream2(t->z, &ob, &ib, at == x->size ? ZSTD_e_end : ZSTD_e_continue);
            if (ZSTD_isError(left)) return NUP_NO_MEMORY;
            if (ob.pos == ob.size) smaller = false;
        }
        uint64_t d = atomic_fetch_add(&p->done, n) + n;
        if (p->run->progress) p->run->progress(d, p->f->bytes);
        if (p->run->cancelled && p->run->cancelled()) return NUP_CANCELLED;
    }
    char more;
    if (pread(fd, &more, 1, (off_t)x->size) != 0) return NUP_DAMAGED;  // (longer than it was)
    uc_sha256_final(&sha, x->sha);
    if (x->crc >= 0 && (uint32_t)crc != (uint32_t)x->crc) {
        size_t n = x->size < GFC_HEAD ? (size_t)x->size : GFC_HEAD;
        if (!read_all(fd, t->in, n, 0)) return NUP_UNREADABLE;
        if (!gfc_media(x->path, t->in, n, x->size)) return NUP_DAMAGED;
        fprintf(stderr, "[nup] %s has other contents than the one Savage Wind knows (a video or a song): packed as it is\n", x->path);
    }
    x->codec = smaller, x->stored = smaller ? ob.pos : x->size;
    return NUP_OK;
}

// The file's place in the .nup (lock held); true: it has to be written there
static bool place(Pack *p, uint32_t i) {
    File *x = &p->f->file[i];
    if (!x->size) return false;
    uint32_t s;
    memcpy(&s, x->sha, 4);
    for (s %= p->slots; p->same[s] != NONE; s = (s + 1) % p->slots) {
        const File *y = &p->f->file[p->same[s]];
        if (memcmp(y->sha, x->sha, 32) || y->size != x->size) continue;
        x->at = y->at, x->stored = y->stored, x->codec = y->codec;
        return false;
    }
    p->same[s] = i;
    x->at = p->at, p->at = align16(p->at + x->stored);
    return true;
}

static void *pack_worker(void *arg) {
    Pack *p = arg;
    NupFolder *f = p->f;
    Tools t = {malloc(CHUNK), ZSTD_createCCtx()};
    if (p->run->thread_start) p->run->thread_start();
    if (!t.in || !t.z || ZSTD_isError(ZSTD_CCtx_setParameter(t.z, ZSTD_c_compressionLevel, LEVEL)) ||
        ZSTD_isError(ZSTD_CCtx_setParameter(t.z, ZSTD_c_checksumFlag, 1))) pack_fail(p, NUP_NO_MEMORY, "");
    for (;;) {
        pthread_mutex_lock(&p->lock);
        while (p->r == NUP_OK && p->next < f->files && p->in_flight && p->in_flight + f->file[p->next].size > IN_FLIGHT)
            pthread_cond_wait(&p->moved, &p->lock);
        uint32_t i = p->next;
        bool go = p->r == NUP_OK && i < f->files;
        if (go) p->next++, p->in_flight += f->file[i].size;
        pthread_mutex_unlock(&p->lock);
        if (!go) break;
        File *x = &f->file[i];
        char full[4096];
        snprintf(full, sizeof full, "%s/%s", f->root, x->path);
        int fd = open(full, O_RDONLY | O_BINARY);
        uint8_t *out = malloc((size_t)x->size + 1);
        NupResult r = fd < 0 ? NUP_UNREADABLE : !out ? NUP_NO_MEMORY : pack_file(p, x, fd, &t, out);
        bool write = false;
        if (r == NUP_OK) {
            pthread_mutex_lock(&p->lock);
            while (p->r == NUP_OK && p->turn != i) pthread_cond_wait(&p->moved, &p->lock);
            if (p->r == NUP_OK) write = place(p, i), p->turn++;
            pthread_cond_broadcast(&p->moved);
            pthread_mutex_unlock(&p->lock);
        }
        if (write && x->codec) r = write_all(p->fd, out, x->stored, x->at);
        else if (write)
            for (uint64_t at = 0; at < x->size && r == NUP_OK;) {  // (as it is: read again, unless t.in still has all of it)
                size_t n = x->size - at < CHUNK ? (size_t)(x->size - at) : CHUNK;
                if (x->size > CHUNK && !read_all(fd, t.in, n, at)) r = NUP_UNREADABLE;
                else r = write_all(p->fd, t.in, n, x->at + at), at += n;
                if (r == NUP_OK && p->run->cancelled && p->run->cancelled()) r = NUP_CANCELLED;
            }
        if (r != NUP_OK) pack_fail(p, r, x->path);
        free(out);
        if (fd >= 0) close(fd);
        pthread_mutex_lock(&p->lock);
        p->in_flight -= x->size;
        pthread_cond_broadcast(&p->moved);
        pthread_mutex_unlock(&p->lock);
    }
    free(t.in);
    ZSTD_freeCCtx(t.z);
    return NULL;
}

// A package's description for other programs (SPEC.md 5): nothing of the player's in it
static size_t meta_of(const NupFolder *f, const Package *k, uint8_t *to, size_t cap) {
    static const char name[] = "The Legend of Zelda: Breath of the Wild";
    size_t n = 0;
#define TLV(type, data, size) do { if (n + 8 + (size) <= cap) put(to + n, type, 4), put(to + n + 4, size, 4), memcpy(to + n + 8, data, size), n += 8 + (size); } while (0)
    if (k->kind != TITLE_BASE) { TLV(4, "3.0", 3); return n; }
    uint8_t *npdm = malloc(GFC_NPDM_MAX), nso[0x60];
    size_t got = npdm ? read_start(f, "exefs/" GFC_NPDM, npdm, GFC_NPDM_MAX) : 0;
    if (got) TLV(1, npdm, got);
    free(npdm);
    TLV(4, f->version, strlen(f->version));
    TLV(5, name, sizeof name - 1);
    if (read_start(f, "exefs/main", nso, sizeof nso) == sizeof nso) TLV(7, nso + 0x40, 0x20);
#undef TLV
    return n;
}

typedef struct { uint8_t *b; uint64_t n; uint32_t *slot, slots; } Names;
static uint32_t name_at(Names *p, const char *s) {  // (each name once)
    uint32_t n = (uint32_t)strlen(s), h = (uint32_t)(gfc_path_hash(s) % p->slots);
    for (; p->slot[h] != NONE; h = (h + 1) % p->slots)
        if (!memcmp(p->b + p->slot[h], s, n + 1)) return p->slot[h];
    p->slot[h] = (uint32_t)p->n;
    memcpy(p->b + p->n, s, n + 1), p->n += n + 1;
    return p->slot[h];
}

// The index. NULL: no memory. (its size doesn't depend on what the packing finds)
static uint8_t *index_make(const NupFolder *f, uint64_t *size) {
    uint64_t at_dirs = TOC_HEAD + (uint64_t)f->packages * PACKAGE, at_files = at_dirs + (uint64_t)f->dirs * DIRECTORY,
             at_child = at_files + (uint64_t)f->files * FILE_RECORD, pool = at_child + (uint64_t)f->children * 4, names = 0;
    for (uint32_t i = 0; i < f->dirs; i++) names += strlen(f->dir[i].name) + 1;
    for (uint32_t i = 0; i < f->files; i++) names += strlen(f->file[i].name) + 1;
    Names nm = {.slots = (f->dirs + f->files) * 2 + 1};
    uint8_t *t = calloc(1, pool + names + 1);
    nm.slot = malloc(nm.slots * sizeof *nm.slot);
    if (!t || !nm.slot) { free(t), free(nm.slot); return NULL; }
    memset(nm.slot, 0xFF, nm.slots * sizeof *nm.slot);
    nm.b = t + pool;
    for (uint32_t i = 0; i < f->packages; i++) {
        const Package *k = &f->package[i];
        uint8_t *p = t + TOC_HEAD + (size_t)i * PACKAGE;
        put(p, k->title, 8), put(p + 8, k->root, 4), put(p + 12, k->exefs, 4), put(p + 16, k->romfs, 4);
        p[0x18] = k->kind;
        put(p + 0x20, k->meta, 8), put(p + 0x28, k->meta_size, 4);
    }
    for (uint32_t i = 0; i < f->dirs; i++) {
        uint8_t *p = t + at_dirs + (size_t)i * DIRECTORY;
        put(p, name_at(&nm, f->dir[i].name), 4), put(p + 4, strlen(f->dir[i].name), 4), put(p + 8, f->dir[i].first, 4), put(p + 12, f->dir[i].n, 4);
    }
    for (uint32_t i = 0; i < f->files; i++) {
        const File *x = &f->file[i];
        uint8_t *p = t + at_files + (size_t)i * FILE_RECORD;
        put(p, name_at(&nm, x->name), 4), put(p + 4, strlen(x->name), 4), put(p + 8, x->size, 8);
        put(p + 0x10, x->at, 8), put(p + 0x18, x->stored, 8);
        memcpy(p + 0x20, x->sha, 32);
        p[0x40] = x->codec;
    }
    for (uint32_t i = 0; i < f->children; i++) {
        uint32_t id = f->child[i];
        put(t + at_child + (size_t)i * 4, id & FILE_CHILD ? f->dirs + (id & ~FILE_CHILD) : id, 4);
    }
    put(t, 0x01434F54, 4), put(t + 4, f->packages, 4), put(t + 8, f->dirs, 8), put(t + 0x10, f->files, 8);
    put(t + 0x18, pool, 8), put(t + 0x20, nm.n, 8);
    free(nm.slot);
    *size = pool + nm.n;
    return t;
}

static int threads_for(const NupRun *run) {
    int n = run->threads > 0 ? run->threads : 4;
    return n < THREADS_MAX ? n : THREADS_MAX;
}

NupResult nup_folder_write(NupFolder *f, const char *file, const uint8_t id[16], const NupRun *run, char *found, size_t cap) {
    static const NupRun plain;
    uint64_t toc_size = 0;
    if (cap) *found = 0;
    uint8_t *toc = index_make(f, &toc_size);
    Pack p = {.f = f, .run = run ? run : &plain, .fd = -1, .r = NUP_OK, .found = found, .cap = cap, .slots = f->files * 2 + 1};
    p.same = malloc(p.slots * sizeof *p.same);
    pthread_mutex_init(&p.lock, NULL), pthread_cond_init(&p.moved, NULL);
    if (!toc || !p.same) { p.r = NUP_NO_MEMORY; goto done; }
    memset(p.same, 0xFF, p.slots * sizeof *p.same);
    f->blob = p.at = align16(SUPERBLOCK + toc_size);
    p.fd = open(file, O_RDWR | O_CREAT | O_EXCL | O_BINARY, 0644);
    if (p.fd < 0) { p.r = errno == EEXIST ? NUP_EXISTS : write_error(); goto done; }
    memset(f->head, 0, sizeof f->head);
    memcpy(f->head, NUP_UNFINISHED, 8), memcpy(f->head + 8, id, 16);
    if ((p.r = write_all(p.fd, f->head, sizeof f->head, 0)) != NUP_OK) goto done;
    if (fat_disk(p.fd)) { p.r = NUP_FILE_LIMIT; goto done; }
    pthread_t th[THREADS_MAX];
    int started = 0, threads = threads_for(p.run);
    for (; started < threads; started++) if (pthread_create(&th[started], NULL, pack_worker, &p)) break;
    if (!started) pack_worker(&p);
    for (int t = 0; t < started; t++) pthread_join(th[t], NULL);
    for (uint32_t i = 0; i < f->packages && p.r == NUP_OK; i++) {
        static const size_t room = GFC_NPDM_MAX + 512;
        uint8_t *m = calloc(1, room);
        size_t n = m ? meta_of(f, &f->package[i], m, room) : 0;
        f->package[i].meta = p.at, f->package[i].meta_size = (uint32_t)n;
        p.r = !m ? NUP_NO_MEMORY : write_all(p.fd, m, align16(n), p.at);
        p.at += align16(n);
        free(m);
    }
    if (p.r != NUP_OK) goto done;
    f->end = p.at;
    free(toc);
    toc = index_make(f, &toc_size);
    if (!toc) { p.r = NUP_NO_MEMORY; goto done; }
    if ((p.r = write_all(p.fd, toc, toc_size, SUPERBLOCK)) == NUP_OK && fsync(p.fd)) p.r = write_error();
    uint8_t *h = f->head;
    memset(h, 0, sizeof f->head);
    memcpy(h, "NUP\x01", 4);
    put(h + 4, SUPERBLOCK, 2), put(h + 6, 1, 2), put(h + 8, SUPERBLOCK, 8), put(h + 0x10, toc_size, 8);
    UcSha256 s;
    uc_sha256_init(&s), uc_sha256_update(&s, toc, toc_size), uc_sha256_final(&s, h + 0x18);
    put(h + 0x38, f->blob, 8), put(h + 0x40, f->end, 8), put(h + 0x48, f->packages, 4);
    uint8_t what[13] = {0}, hash[32];
    uc_sha256_init(&s);
    for (uint32_t i = 0; i < f->packages; i++) put(what, f->package[i].title, 8), what[12] = f->package[i].kind, uc_sha256_update(&s, what, 13);
    uc_sha256_final(&s, hash);
    memcpy(h + 0x50, hash, 16);
done:
    if (p.fd >= 0 && close(p.fd) && p.r == NUP_OK) p.r = write_error();
    free(toc), free(p.same);
    pthread_mutex_destroy(&p.lock), pthread_cond_destroy(&p.moved);
    return p.r;
}

NupResult nup_folder_seal(NupFolder *f, const char *file) {
    int fd = open(file, O_RDWR | O_BINARY);
    if (fd < 0) return NUP_WRITE;
    NupResult r = write_all(fd, f->head, sizeof f->head, 0);
    if (r == NUP_OK && fsync(fd)) r = write_error();
    if (close(fd) && r == NUP_OK) r = write_error();
    return r;
}

// ---- comparing
NupResult nup_folder_compare(NupFolder *f, const char *file, const NupRun *run, char *found, size_t cap) {
    NupResult r;
    NupContents c;
    to_disk(file);
    Nup *n = nup_open(&file, 1, &r, found, cap);
    uint8_t (*sha)[32] = NULL;
    if (n) r = nup_plan(n, &c, found, cap);
    if (r == NUP_OK && (c.files != f->files || c.dlc != nup_folder_dlc(f) || c.bytes != f->bytes)) r = NUP_DIFFERENT;
    if (r == NUP_OK && !(sha = malloc((size_t)c.files * sizeof *sha))) r = NUP_NO_MEMORY;
    if (r == NUP_OK) r = nup_extract(n, NULL, NULL, run, sha, found, cap);
    // (the reader has them in another order: by path, both)
    uint32_t slots = f->files * 2 + 1, *slot = r == NUP_OK ? malloc(slots * sizeof *slot) : NULL;
    if (r == NUP_OK && !slot) r = NUP_NO_MEMORY;
    if (r == NUP_OK) {
        memset(slot, 0xFF, slots * sizeof *slot);
        for (uint32_t i = 0; i < f->files; i++) {
            uint32_t h = (uint32_t)(gfc_path_hash(f->file[i].path) % slots);
            while (slot[h] != NONE) h = (h + 1) % slots;
            slot[h] = i;
        }
        for (int i = 0; i < nup_files(n) && r == NUP_OK; i++) {
            const char *path = nup_file_path(n, i);
            uint32_t h = (uint32_t)(gfc_path_hash(path) % slots);
            while (slot[h] != NONE && strcmp(f->file[slot[h]].path, path)) h = (h + 1) % slots;
            if (slot[h] == NONE || memcmp(f->file[slot[h]].sha, sha[i], 32)) r = NUP_DIFFERENT, snprintf(found, cap, "%s", path);
        }
    }
    free(slot), free(sha);
    nup_close(n);
    return r;
}

typedef struct {
    const Nup *n;
    const char *root, *only;
    uint8_t (*sha)[32];
    const NupRun *run;
    atomic_int next;
    _Atomic uint64_t done;
    uint64_t total;
    pthread_mutex_t lock;
    _Atomic int r;
    char *found;
    size_t cap;
} Reread;

static void *reread_worker(void *arg) {
    Reread *j = arg;
    uint8_t *buf = malloc(1 << 20);
    if (j->run->thread_start) j->run->thread_start();
    for (int i; j->r == NUP_OK && (i = atomic_fetch_add(&j->next, 1)) < nup_files(j->n);) {
        const char *path = nup_file_path(j->n, i);
        if (!nup_in_folder(path, j->only)) continue;
        char full[4096];
        uint8_t got[32];
        uint64_t size = nup_file_size(j->n, i), at = 0;
        NupResult r = buf ? NUP_OK : NUP_NO_MEMORY;
        snprintf(full, sizeof full, "%s/%s", j->root, path);
        if (r == NUP_OK && !to_disk(full)) r = write_error();
        int fd = r == NUP_OK ? open(full, O_RDONLY | O_BINARY) : -1;
        if (r == NUP_OK && fd < 0) r = NUP_UNREADABLE;
        UcSha256 s;
        uc_sha256_init(&s);
        ssize_t k = 0;
        while (r == NUP_OK && (k = pread(fd, buf, 1 << 20, (off_t)at)) > 0) {
            uc_sha256_update(&s, buf, (size_t)k), at += (uint64_t)k;
            uint64_t d = atomic_fetch_add(&j->done, (uint64_t)k) + (uint64_t)k;
            if (j->run->progress) j->run->progress(d, j->total);
            if (j->run->cancelled && j->run->cancelled()) r = NUP_CANCELLED;
        }
        uc_sha256_final(&s, got);
        if (r == NUP_OK && (k < 0 || at != size || memcmp(got, j->sha[i], 32))) r = NUP_DIFFERENT;
        if (fd >= 0) close(fd);
        if (r == NUP_OK) continue;
        pthread_mutex_lock(&j->lock);
        if (j->r == NUP_OK) j->r = r, snprintf(j->found, j->cap, "%s", path);
        pthread_mutex_unlock(&j->lock);
    }
    free(buf);
    return NULL;
}

NupResult nup_extracted_compare(const Nup *n, const char *root, const char *only, uint8_t (*sha)[32], const NupRun *run,
                                char *found, size_t cap) {
    static const NupRun plain;
    Reread j = {.n = n, .root = root, .only = only, .sha = sha, .run = run ? run : &plain, .r = NUP_OK, .found = found, .cap = cap};
    if (cap) *found = 0;
    for (int i = 0; i < nup_files(n); i++) if (nup_in_folder(nup_file_path(n, i), only)) j.total += nup_file_size(n, i);
    pthread_mutex_init(&j.lock, NULL);
    pthread_t th[THREADS_MAX];
    int started = 0, threads = threads_for(j.run);
    for (; started < threads; started++) if (pthread_create(&th[started], NULL, reread_worker, &j)) break;
    if (!started) reread_worker(&j);
    for (int t = 0; t < started; t++) pthread_join(th[t], NULL);
    pthread_mutex_destroy(&j.lock);
    return (NupResult)j.r;
}
