// The RomFS image served from the romfs/ folder, on the disk or in the player's .nup (romfs_image.h). The game reads from
// several threads, so a read only holds the lock to find its files' descriptors: the open (a seek or two on a cold hard
// drive) and the pread run outside it, and a descriptor in use is never closed.
#include "romfs_image.h"
#include "game_file_check.h"
#include "gamefs.h"

#include "platform.h"  // (Windows: pread)
#include "romfs_build.h"
#include "rt.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef O_BINARY
#define O_BINARY 0
#endif

// Files kept open (macOS allows 256 open files by default, and the overlay keeps its own open: runtime/services/fs.c)
#define OPEN_FILES 32

typedef struct {
    int file, fd, busy;  // busy: reads using fd right now
    uint64_t used;       // for closing the least recently used
} OpenFile;

struct RomfsImage {
    RomfsLayout layout;
    int bin_fd;  // an older version's romfs.bin; -1: served from the folder
    uint64_t size;
    uint64_t stamp;  // the .nup's or romfs.bin's own; 0: each file has its date
    pthread_mutex_t lock;
    OpenFile open[OPEN_FILES];
    uint64_t tick;
    GfFile **mounted;  // each file, open, when the folder is in a .nup (runtime/gamefs.h); NULL: the disk's
    int check_prefix;  // start of romfs/ or aoc1/ in the host path; -1 for other folders
};

RomfsImage *romfs_image_open(const char *dir, char *why, size_t why_size) {
    RomfsImage *img = calloc(1, sizeof *img);
    img->bin_fd = -1;
    img->check_prefix = -1;
    const char *name = dir;
    for (const char *p = dir; *p; p++)
        if (*p == '/' || *p == '\\') name = p + 1;
    if (!strcmp(name, "romfs") || !strcmp(name, "aoc1")) img->check_prefix = (int)(name - dir);
    pthread_mutex_init(&img->lock, NULL);
    for (int k = 0; k < OPEN_FILES; k++) img->open[k].fd = -1;
    struct stat sb;
    char layout_why[256] = "";
    if (gf_is_dir(dir) && romfs_layout(dir, &img->layout, layout_why, sizeof layout_why)) {
        img->size = img->layout.size;
        if (!gf_mounted(dir)) return img;
        img->stamp = gf_stamp(dir);
        img->mounted = calloc((size_t)img->layout.nfiles, sizeof *img->mounted);
        bool all = img->mounted != NULL;
        for (int i = 0; all && i < img->layout.nfiles; i++) all = (img->mounted[i] = gf_open(img->layout.files[i].path)) != NULL;
        if (all) return img;
        snprintf(layout_why, sizeof layout_why, "its files can't be opened");
    }
    char bin[1100];
    snprintf(bin, sizeof bin, "%s.bin", dir);
    img->bin_fd = open(bin, O_RDONLY | O_BINARY);
    if (img->bin_fd >= 0 && fstat(img->bin_fd, &sb) == 0) {
        img->size = (uint64_t)sb.st_size, img->stamp = (uint64_t)sb.st_mtime;
        return img;
    }
    if (why) snprintf(why, why_size, "%s", layout_why[0] ? layout_why : "no game data folder");
    romfs_image_close(img);
    return NULL;
}

uint64_t romfs_image_size(const RomfsImage *img) { return img->size; }

uint64_t romfs_image_stamp(const RomfsImage *img, uint64_t off) {
    if (img->bin_fd >= 0 || img->mounted) return img->stamp;
    int lo = 0, hi = img->layout.nfiles - 1, at = -1;  // (the last file that begins at off or before: an empty file shares its start)
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (img->layout.files[mid].start <= off) at = mid, lo = mid + 1;
        else hi = mid - 1;
    }
    return at >= 0 ? img->layout.files[at].date : 0;
}

// The open descriptor of file i, marked busy in its slot (*slot), or -1 (*slot: the one to reuse, -1: every slot busy).
// lock held.
static int open_fd(RomfsImage *img, int i, int *slot) {
    int pick = -1;
    for (int k = 0; k < OPEN_FILES; k++) {
        OpenFile *o = &img->open[k];
        if (o->fd >= 0 && o->file == i) {
            o->busy++, o->used = ++img->tick, *slot = k;
            return o->fd;
        }
        if (!o->busy && (pick < 0 || o->used < img->open[pick].used)) pick = k;
    }
    *slot = pick;
    return -1;
}

// The same, opening the file when it isn't (*slot -1: the caller closes it). Takes the lock; the open runs without it.
static int file_fd(RomfsImage *img, int i, int *slot) {
    pthread_mutex_lock(&img->lock);
    int fd = open_fd(img, i, slot);
    pthread_mutex_unlock(&img->lock);
    if (fd >= 0) return fd;
    *slot = -1;
    int mine = open(img->layout.files[i].path, O_RDONLY | O_BINARY), old = -1;
    if (mine < 0) return -1;
    if (img->check_prefix >= 0) gfc_recent_open(img->layout.files[i].path, img->layout.files[i].path + img->check_prefix);
    pthread_mutex_lock(&img->lock);
    fd = open_fd(img, i, slot);  // (another thread may have opened it meanwhile)
    if (fd >= 0) old = mine;
    else if (*slot >= 0) {
        old = img->open[*slot].fd;
        img->open[*slot] = (OpenFile){i, mine, 1, ++img->tick};
    }
    pthread_mutex_unlock(&img->lock);
    if (old >= 0) close(old);
    return fd >= 0 ? fd : mine;
}

static bool read_file(RomfsImage *img, int i, uint8_t *dst, uint64_t n, uint64_t off) {
    if (img->mounted) return gf_pread(img->mounted[i], dst, n, off) == (int64_t)n;
    int slot, fd = file_fd(img, i, &slot);
    if (fd < 0) return false;
    bool ok = pread(fd, dst, n, (off_t)off) == (ssize_t)n;
    pthread_mutex_lock(&img->lock);
    if (slot >= 0) img->open[slot].busy--;
    else close(fd);
    pthread_mutex_unlock(&img->lock);
    return ok;
}

static ssize_t image_pread(RomfsImage *img, void *dst_, uint64_t n, uint64_t off) {
    if (img->bin_fd >= 0) return pread(img->bin_fd, dst_, n, (off_t)off);
    const RomfsLayout *l = &img->layout;
    uint8_t *dst = dst_;
    memset(dst, 0, n);
    uint64_t end = off + n;
    if (off < ROMFS_DATA_START) memcpy(dst, l->header + off, (end < ROMFS_DATA_START ? end : ROMFS_DATA_START) - off);
    uint64_t ta = l->tables_off, tb = ta + l->tables_size;
    if (off < tb && end > ta) {
        uint64_t a = off > ta ? off : ta, b = end < tb ? end : tb;
        memcpy(dst + (a - off), l->tables + (a - ta), b - a);
    }
    // the files overlapping [off, end): the first by binary search, then in order
    int lo = 0, hi = l->nfiles - 1, first = l->nfiles;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (l->files[mid].start + l->files[mid].size > off) first = mid, hi = mid - 1;
        else lo = mid + 1;
    }
    for (int i = first; i < l->nfiles && l->files[i].start < end; i++) {
        const RomfsLayoutFile *f = &l->files[i];
        uint64_t a = off > f->start ? off : f->start, b = end < f->start + f->size ? end : f->start + f->size;
        if (a >= b) continue;
        if (!read_file(img, i, dst + (a - off), b - a, a - f->start)) {
            LOG("[romfs] can't read %s\n", f->path);
            return -1;
        }
    }
    return (ssize_t)n;
}

static void (*_Atomic timed_by)(uint64_t ns, uint64_t bytes);
void romfs_image_time(void (*f)(uint64_t ns, uint64_t bytes)) { atomic_store(&timed_by, f); }

ssize_t romfs_image_pread(RomfsImage *img, void *dst, uint64_t n, uint64_t off) {
    void (*timed)(uint64_t, uint64_t) = atomic_load_explicit(&timed_by, memory_order_relaxed);
    if (!timed) return image_pread(img, dst, n, off);
    uint64_t t0 = plat_now_ns();
    ssize_t r = image_pread(img, dst, n, off);
    timed(plat_now_ns() - t0, n);
    return r;
}

void romfs_image_close(RomfsImage *img) {
    if (!img) return;
    for (int k = 0; k < OPEN_FILES; k++)
        if (img->open[k].fd >= 0) close(img->open[k].fd);
    if (img->bin_fd >= 0) close(img->bin_fd);
    for (int i = 0; img->mounted && i < img->layout.nfiles; i++) gf_close(img->mounted[i]);
    free(img->mounted);
    romfs_layout_free(&img->layout);
    pthread_mutex_destroy(&img->lock);
    free(img);
}
