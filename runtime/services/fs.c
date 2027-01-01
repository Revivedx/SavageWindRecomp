// fsp-srv: RomFS as a raw storage image, save data and SD card backed by host directories.
//
// RomFS overlay (development): SAVAGEWIND_ROMFS_OVERLAY=<dir>, a folder laid out like the RomFS. Its files replace
// the game's files of the same path, and files the game doesn't have are added (into directories it has). The
// image the game reads stays one virtual RomFS: patched copies of its tables, the host files appended past its end.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include <libavutil/mem.h>
#include <libavutil/sha.h>

#include "../achievements.h"
#include "../codemods.h"
#include "../dlc_check.h"
#include "../benchmark.h"
#include "../game_sites.h"
#include "../framepace.h"
#include "../hle.h"
#include "../ipc.h"
#include "../language.h"
#include "../platform.h"
#include "../nvn/glyphs.h"
#include "../nvn/hw_illust.h"
#include "../nvn/text_upscale.h"
#include "../gamefs.h"
#include "../romfs_image.h"
#include "../settings.h"
#include "../shrine_sensor.h"
#include "../music_volume.h"
#include "archive.h"
#include "actor_patch.h"
#include "armor_look.h"
#include "fs_layout.h"
#include "save_convert.h"
#include "save_history_play.h"
#include "save_profiles.h"
#include "voice_cache.h"
#include "../mods.h"
#include "../paths.h"
#include "../perfcount.h"
#include "../start_watch.h"
#include "../platform.h"
#include "../game_place.h"
#include "../map_stamps.h"

#define FS_PATH_NOT_FOUND MAKE_RESULT(2, 1)
#define FS_PATH_EXISTS MAKE_RESULT(2, 2)
#define FS_TARGET_LOCKED MAKE_RESULT(2, 7)
#define FS_NOT_EMPTY MAKE_RESULT(2, 8)

const char *g_save_dir = "save";

// ------------------------------------------------------------------ RomFS file index (offset -> path)
typedef struct { uint64_t start, size; char *path; int fd; const uint8_t *mem; } Overlay;
// in-image patches (copies of RomFS tables with changes): header, dir meta, file hash, file meta
typedef struct { uint64_t off, size; uint8_t *data; } Patch;
// Lets the runtime see which game files are being streamed (e.g. which level is loading).
typedef struct { uint64_t off, size; char *path; uint32_t meta; } RomFile;
// Files that got bigger than the game's own, by their ResourceSizeTable name, for rstb_patch: redirected voices
// (voice_redirect), the HUD's layout (hud_letters_patch) and the overlay folder's replacements (mod: a mod's own table
// already sizes those)
typedef struct { const char *path; uint64_t grow; bool mod; } GrownFile;
// A RomFS image the game reads and what Savage Wind changes in it: the game's own (base + update, extracted/romfs)
// and each add-on content's (extracted/aoc<index>). Both get the same changes (voices, overlay folder,
// ResourceSizeTable, HUD letters); the functions below work on R, the image being indexed.
typedef struct {
    RomfsImage *img;         // (runtime/romfs_image.h; NULL: not opened)
    const char *ov_sub;      // where its files are in the overlay folder ("": the game's own)
    Patch patches[16];
    int npatches;
    Overlay *ov;
    int ov_n, ov_cap;
    uint8_t *ov_meta;
    uint64_t ov_meta_off, ov_meta_size, ov_end;
    RomFile *rom_files;
    int rom_nfiles;
    uint64_t rom_data_off;
    GrownFile *grown;
    int ngrown;
    uint8_t *rstb_blob;      // the patched ResourceSizeTable served from memory (rstb_patch)
    uint8_t *hud_pack;       // Pack/Bootup.pack with the HUD letters patched (hud_letters_patch)
    size_t hud_pack_size;
    uint8_t *title_pack;     // Pack/Title.pack with the title screen's footer and Achievements button (title_footer_patch)
    uint8_t *voice_banks;    // the text language's voice banks with the chosen voices' lengths (bars_hybrid)
    uint8_t **voice_packs;   // Pack/TitleBG_*.pack with the chosen voices' NV_Custom_NoActor.bars / StaticVoicePack.ssarc
    int nvoice_packs;
    uint8_t **look_packs;    // Actor/Pack/Armor_*.sbactorpack with another armor's look (armor_look_patch)
    int nlook_packs;
    uint8_t *font_arcs[8];   // Font/Font_*.sbfarc with the HUD letters' cells as wide as the letters (font_widths_patch)
} RomImage;
#define AOC_MAX 8
static RomImage images[1 + AOC_MAX];  // [0] the game's, [index] add-on content
static RomImage *R = &images[0];
static FsInventoryClipLayout inventory_clip_layout;
static _Atomic bool inventory_clip_layout_valid;
static _Atomic bool game_image_open;  // images[0] is open and indexed (fs_game_files_open)
static pthread_mutex_t game_file_lock = PTHREAD_MUTEX_INITIALIZER;  // held while fs_game_file reads images[0]

// Reboot: the next boot builds its own index / overlay when the game opens the RomFS again.
RT_ON_RESET(fs_reset) {
    pthread_mutex_lock(&game_file_lock);  // (first: no fs_game_file reads the image while it closes, or after)
    atomic_store_explicit(&game_image_open, false, memory_order_release);
    pthread_mutex_unlock(&game_file_lock);
    for (int k = 0; k <= AOC_MAX; k++) {
        RomImage *m = &images[k];
        for (int i = 0; i < m->ov_n; i++) {
            if (m->ov[i].fd >= 0) close(m->ov[i].fd);
            free(m->ov[i].path);
        }
        for (int i = 0; i < m->npatches; i++) free(m->patches[i].data);  // (ov_meta and the extended table are among these)
        for (int i = 0; i < m->rom_nfiles; i++) free(m->rom_files[i].path);
        free(m->ov), free(m->rom_files), free(m->grown), free(m->rstb_blob), free(m->hud_pack), free(m->title_pack), free(m->voice_banks);
        for (int p = 0; p < m->nvoice_packs; p++) free(m->voice_packs[p]);
        free(m->voice_packs);
        for (int p = 0; p < m->nlook_packs; p++) free(m->look_packs[p]);
        free(m->look_packs);
        for (int f = 0; f < 8; f++) free(m->font_arcs[f]);
        romfs_image_close(m->img);
        *m = (RomImage){0};
    }
    R = &images[0];
    atomic_store_explicit(&inventory_clip_layout_valid, false, memory_order_release);
    g_save_dir = "save";
}

// The overlay layer support lives in runtime/mods.c (mods_find_file, mods_active_*)

static int rom_cmp(const void *a, const void *b) {
    const RomFile *x = a, *y = b;
    return x->off < y->off ? -1 : x->off > y->off;
}

static void rom_dir_path(const uint8_t *dmeta, uint32_t dsize, uint32_t dir, char *out, size_t cap) {
    char parts[16][256];
    int n = 0;
    while (dir != 0 && dir < dsize && n < 16) {  // root (offset 0) has an empty name
        uint32_t parent, namelen;
        memcpy(&parent, dmeta + dir, 4);
        memcpy(&namelen, dmeta + dir + 0x14, 4);
        if (namelen > 255) namelen = 255;
        memcpy(parts[n], dmeta + dir + 0x18, namelen);
        parts[n][namelen] = 0;
        n++;
        dir = parent;
    }
    out[0] = 0;
    for (int i = n - 1; i >= 0; i--) { strlcat(out, parts[i], cap); strlcat(out, "/", cap); }
}

// ---- files the overlay ADDS (names the game's RomFS doesn't have). The game parses the
// RomFS tables itself, so they're extended: a copy of the file-meta table with the new entries appended (linked
// into their directory's file list and the name hash buckets) is placed past the end of the image, the header,
// directory table and hash table are patched to match. Directories the game doesn't have are added the same way: the
// directory table moves past the end of the image too.
static uint32_t romfs_hash(uint32_t parent, const char *name, uint32_t len) {
    uint32_t hash = parent ^ 123456789;
    for (uint32_t i = 0; i < len; i++) { hash = (hash >> 5) | (hash << 27); hash ^= (uint8_t)name[i]; }
    return hash;
}

static int path_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

typedef struct { char rel[1024]; char host[1200]; uint64_t size; } NewFile;

static void walk_new(const char *root, const char *rel, char **known, int nknown,
                     char **seen, int nseen, NewFile **out, int *n, int *cap) {
    char dirp[1200];
    if (rel[0]) snprintf(dirp, sizeof dirp, "%s/%s", root, rel);
    else snprintf(dirp, sizeof dirp, "%s", root);
    DIR *d = opendir(dirp);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        if (!rel[0] && R == &images[0] && !strcmp(e->d_name, "aoc")) continue;  // (the add-on contents' files)
        char r2[1024], h2[1200];
        snprintf(r2, sizeof r2, "%s%s%s", rel, rel[0] ? "/" : "", e->d_name);
        snprintf(h2, sizeof h2, "%s/%s", root, r2);
        struct stat sb;
        if (stat(h2, &sb)) continue;
        if (!rel[0] && !strcmp(e->d_name, CODE_MODS_DIR)) continue;  // (code mods' modules: runtime/codemods.c)
        if (S_ISDIR(sb.st_mode)) { walk_new(root, r2, known, nknown, seen, nseen, out, n, cap); continue; }
        if (!rel[0] && mods_is_ignored_top_file(e->d_name)) continue;
        const char *key = r2;
        if (bsearch(&key, known, nknown, sizeof *known, path_cmp)) continue;  // replaces an existing file
        if (seen && nseen > 0 && bsearch(&key, seen, nseen, sizeof *seen, path_cmp)) continue;  // higher layer won
        if (*n == *cap) { *cap = *cap ? *cap * 2 : 64; *out = realloc(*out, sizeof **out * *cap); }
        strlcpy((*out)[*n].rel, r2, sizeof (*out)[*n].rel);
        strlcpy((*out)[*n].host, h2, sizeof (*out)[*n].host);
        (*out)[*n].size = (uint64_t)sb.st_size;
        (*n)++;
    }
    closedir(d);
}

// directory entry offset for "a/b/c" (NULL-terminated walk from the root, offset 0), -1 if missing
static int64_t dir_lookup(const uint8_t *dm, uint64_t dsz, const char *path) {
    uint32_t cur = 0;
    char buf[1024];
    strlcpy(buf, path, sizeof buf);
    for (char *tok = strtok(buf, "/"); tok; tok = strtok(NULL, "/")) {
        uint32_t child;
        memcpy(&child, dm + cur + 8, 4);
        while (child != 0xFFFFFFFFu && child + 0x18 <= dsz) {
            uint32_t nl;
            memcpy(&nl, dm + child + 0x14, 4);
            if (nl == strlen(tok) && !memcmp(dm + child + 0x18, tok, nl)) break;
            memcpy(&child, dm + child + 4, 4);
        }
        if (child == 0xFFFFFFFFu || child + 0x18 > dsz) return -1;
        cur = child;
    }
    return cur;
}

// The directory "a/b/c", with those of its path that are missing added at the end of the table (dm, room for them
// included) and to the name hash buckets
static uint32_t dir_add(uint8_t *dm, uint64_t *dsz, uint8_t *hash, uint64_t hsz, const char *path) {
    uint32_t cur = 0;
    for (size_t at = 0, len = strlen(path); at < len;) {
        const char *tok = path + at, *slash = strchr(tok, '/');
        uint32_t nl = slash ? (uint32_t)(slash - tok) : (uint32_t)(len - at);
        at += nl + 1;
        char sofar[1024];
        snprintf(sofar, sizeof sofar, "%.*s", (int)(tok - path) + (int)nl, path);
        int64_t have = dir_lookup(dm, *dsz, sofar);
        if (have >= 0) { cur = (uint32_t)have; continue; }
        uint32_t entry = (uint32_t)*dsz, none = 0xFFFFFFFFu, bucket = romfs_hash(cur, tok, nl) % (uint32_t)(hsz / 4);
        uint8_t *e = dm + entry;
        memcpy(e, &cur, 4);
        memcpy(e + 4, dm + cur + 8, 4);  // its parent's first child becomes its sibling
        memcpy(e + 8, &none, 4);
        memcpy(e + 0xC, &none, 4);
        memcpy(e + 0x10, hash + 4 * bucket, 4);
        memcpy(e + 0x14, &nl, 4);
        memcpy(e + 0x18, tok, nl);
        memcpy(dm + cur + 8, &entry, 4);
        memcpy(hash + 4 * bucket, &entry, 4);
        *dsz += 0x18 + ((nl + 3) & ~3u);
        cur = entry;
    }
    return cur;
}

static void add_new_files(const uint64_t *h, const uint8_t *dmeta, uint64_t dsz, uint64_t fsz) {
    int nlayers = mods_active_count();
    if (nlayers <= 0) return;
    char **known = malloc(sizeof *known * R->rom_nfiles);
    for (int i = 0; i < R->rom_nfiles; i++) known[i] = R->rom_files[i].path;
    qsort(known, R->rom_nfiles, sizeof *known, path_cmp);

    char sub[256];
    sub[0] = '\0';
    if (R->ov_sub && R->ov_sub[0]) {
        const char *s = R->ov_sub;
        while (*s == '/' || *s == '\\') s++;
        strlcpy(sub, s, sizeof sub);
        size_t sl = strlen(sub);
        while (sl > 0 && (sub[sl - 1] == '/' || sub[sl - 1] == '\\')) sub[--sl] = '\0';
    }

    NewFile *nf = NULL;
    int n = 0, cap = 0;
    for (int layer = 0; layer < nlayers; layer++) {
        const char *dir = mods_active_dir(layer);
        if (!dir || !*dir) continue;
        char base[1100];
        strlcpy(base, dir, sizeof base);
        size_t bl = strlen(base);
        while (bl > 1 && (base[bl - 1] == '/' || base[bl - 1] == '\\')) base[--bl] = '\0';

        char root[1200];
        if (sub[0]) snprintf(root, sizeof root, "%s/%s", base, sub);
        else strlcpy(root, base, sizeof root);

        char **seen = NULL;
        int nseen = n;
        if (nseen > 0) {
            seen = malloc(sizeof *seen * nseen);
            for (int k = 0; k < nseen; k++) seen[k] = nf[k].rel;
            qsort(seen, nseen, sizeof *seen, path_cmp);
        }

        NewFile *layer_nf = NULL;
        int ln = 0, lcap = 0;
        walk_new(root, "", known, R->rom_nfiles, seen, nseen, &layer_nf, &ln, &lcap);
        free(seen);

        if (ln > 0) {
            if (n + ln > cap) {
                while (cap < n + ln) cap = cap ? cap * 2 : 64;
                nf = realloc(nf, sizeof *nf * cap);
            }
            memcpy(nf + n, layer_nf, sizeof *nf * ln);
            n += ln;
        }
        free(layer_nf);
    }

    free(known);
    if (!n) { free(nf); return; }
    R->rom_files = realloc(R->rom_files, sizeof(RomFile) * (R->rom_nfiles + n));
    uint64_t hoff = h[5], hsz = h[6];
    uint64_t ndsz = dsz, dir_room = 0;  // (a directory on the way to a new file: at most one per two letters of its path)
    for (int i = 0; i < n; i++) {
        char dirp[1024];
        strlcpy(dirp, nf[i].rel, sizeof dirp);
        char *slash = strrchr(dirp, '/');
        if (!slash) continue;
        *slash = 0;
        if (dir_lookup(dmeta, dsz, dirp) < 0) dir_room += (strlen(dirp) / 2 + 1) * 0x18 + strlen(dirp) * 4 + 4;
    }
    uint8_t *dcopy = calloc(1, dsz + dir_room), *hcopy = malloc(hsz), *head = malloc(0x50), *dhash = NULL;
    memcpy(dcopy, dmeta, dsz);
    if (dir_room) {
        dhash = malloc(h[2]);
        if (romfs_image_pread(R->img, dhash, h[2], h[1]) != (ssize_t)h[2]) return;
        for (int i = 0; i < n; i++) {
            char dirp[1024];
            strlcpy(dirp, nf[i].rel, sizeof dirp);
            char *slash = strrchr(dirp, '/');
            if (!slash) continue;
            *slash = 0;
            dir_add(dcopy, &ndsz, dhash, h[2], dirp);
        }
    }
    if (romfs_image_pread(R->img, hcopy, hsz, hoff) != (ssize_t)hsz || romfs_image_pread(R->img, head, 0x50, 0) != 0x50)
        return;
    // the file-meta table to extend: the override-patched copy if there is one
    const uint8_t *base_meta = R->ov_meta;
    uint8_t *tmp = NULL;
    if (!base_meta) { tmp = malloc(fsz); romfs_image_pread(R->img, tmp, fsz, h[7]); base_meta = tmp; }
    uint64_t extra = 0;
    for (int i = 0; i < n; i++) {
        const char *name = strrchr(nf[i].rel, '/');
        name = name ? name + 1 : nf[i].rel;
        extra += 0x20 + ((strlen(name) + 3) & ~3u);
    }
    uint64_t nsz = fsz + extra;
    uint8_t *meta = calloc(1, nsz);
    memcpy(meta, base_meta, fsz);
    free(tmp);
    if (!R->ov_end) R->ov_end = (romfs_image_size(R->img) + 0xF) & ~0xFull;
    uint64_t dir_at = h[3];
    if (ndsz > dsz) {
        dir_at = R->ov_end;
        if (R->ov_n == R->ov_cap) { R->ov_cap = R->ov_cap ? R->ov_cap * 2 : 256; R->ov = realloc(R->ov, sizeof *R->ov * R->ov_cap); }
        R->ov[R->ov_n++] = (Overlay){dir_at, ndsz, NULL, -1, dcopy};
        R->ov_end = (dir_at + ndsz + 0xF) & ~0xFull;
    }
    uint64_t meta_at = R->ov_end;  // the new table first, then the new files' data
    uint64_t data_at = (meta_at + nsz + 0xF) & ~0xFull;
    uint32_t nb = (uint32_t)(hsz / 4);
    uint64_t o = fsz;
    int added = 0;
    for (int i = 0; i < n; i++) {
        char dirp[1024];
        strlcpy(dirp, nf[i].rel, sizeof dirp);
        char *slash = strrchr(dirp, '/');
        const char *name = slash ? slash + 1 : nf[i].rel;
        if (slash) *slash = 0; else dirp[0] = 0;
        int64_t dir = dir_lookup(dcopy, ndsz, dirp);
        if (dir < 0) { LOG("[fs] overlay file %s: its directory couldn't be added, skipped\n", nf[i].rel); continue; }
        uint32_t nl = (uint32_t)strlen(name), d32 = (uint32_t)dir, entry = (uint32_t)o, child;
        memcpy(&child, dcopy + dir + 0xC, 4);  // dir's first file -> becomes our sibling
        uint64_t rel = data_at - R->rom_data_off, size = nf[i].size;
        uint32_t bucket = romfs_hash(d32, name, nl) % nb, prev;
        memcpy(&prev, hcopy + 4 * bucket, 4);
        memcpy(meta + o, &d32, 4);
        memcpy(meta + o + 4, &child, 4);
        memcpy(meta + o + 8, &rel, 8);
        memcpy(meta + o + 0x10, &size, 8);
        memcpy(meta + o + 0x18, &prev, 4);
        memcpy(meta + o + 0x1C, &nl, 4);
        memcpy(meta + o + 0x20, name, nl);
        memcpy(dcopy + dir + 0xC, &entry, 4);
        memcpy(hcopy + 4 * bucket, &entry, 4);
        o += 0x20 + ((nl + 3) & ~3u);
        if (R->ov_n == R->ov_cap) { R->ov_cap = R->ov_cap ? R->ov_cap * 2 : 256; R->ov = realloc(R->ov, sizeof *R->ov * R->ov_cap); }
        R->ov[R->ov_n++] = (Overlay){data_at, size, strdup(nf[i].host), -1, NULL};
        R->rom_files[R->rom_nfiles++] = (RomFile){data_at, size, strdup(nf[i].rel), entry};
        data_at = (data_at + size + 0xF) & ~0xFull;
        added++;
    }
    // the new table goes before the new data (keep the overlay list sorted by start)
    if (R->ov_n == R->ov_cap) { R->ov_cap = R->ov_cap ? R->ov_cap * 2 : 256; R->ov = realloc(R->ov, sizeof *R->ov * R->ov_cap); }
    memmove(R->ov + (R->ov_n - added) + 1, R->ov + (R->ov_n - added), sizeof *R->ov * added);
    R->ov[R->ov_n - added] = (Overlay){meta_at, nsz, NULL, -1, meta};
    R->ov_n++;
    R->ov_end = data_at;
    uint64_t fmeta_off = meta_at, fmeta_size = o;
    memcpy(head + 7 * 8, &fmeta_off, 8);
    memcpy(head + 8 * 8, &fmeta_size, 8);
    memcpy(head + 3 * 8, &dir_at, 8);
    memcpy(head + 4 * 8, &ndsz, 8);
    R->patches[R->npatches++] = (Patch){0, 0x50, head};
    if (dhash) R->patches[R->npatches++] = (Patch){h[1], h[2], dhash};
    if (ndsz == dsz) R->patches[R->npatches++] = (Patch){h[3], dsz, dcopy};
    R->patches[R->npatches++] = (Patch){hoff, hsz, hcopy};
    LOG("[fs] overlay: %d new romfs files\n", added);
    free(nf);
}

// The copy of the file-meta table that replacements patch (made on first use)
static uint8_t *meta_copy(const uint8_t *fmeta, uint64_t foff, uint64_t fsz) {
    if (!R->ov_meta) {
        R->ov_meta = malloc(fsz);
        memcpy(R->ov_meta, fmeta, fsz);
        R->ov_meta_off = foff;
        R->ov_meta_size = fsz;
        R->ov_end = (romfs_image_size(R->img) + 0xF) & ~0xFull;
    }
    return R->ov_meta;
}

static int by_name_after(const void *a, const void *b) {  // (RomFile * by the path after "Voice/<lang>/")
    const RomFile *x = *(RomFile *const *)a, *y = *(RomFile *const *)b;
    return strcmp(strchr(x->path + 6, '/') + 1, strchr(y->path + 6, '/') + 1);
}

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

// One AMTA (a line's metadata) of a little-endian BARS bank: its offset, line name, DATA and MARK sections, or false
typedef struct { uint32_t at, data, mark; const char *name; } Amta;
static bool bars_amta(const uint8_t *d, size_t n, uint32_t i, Amta *a) {
    uint32_t cnt = rd32(d + 12);
    if (16 + (uint64_t)cnt * 12 > n || i >= cnt) return false;
    uint32_t at = rd32(d + 16 + cnt * 4 + i * 8), wave = rd32(d + 20 + cnt * 4 + i * 8);
    if (wave != 0xFFFFFFFFu || (uint64_t)at + 0x1C > n || memcmp(d + at, "AMTA\xFF\xFE", 6)) return false;  // (streamed)
    uint64_t data = at + (uint64_t)rd32(d + at + 0xC), mark = at + (uint64_t)rd32(d + at + 0x10);
    uint64_t strg = at + (uint64_t)rd32(d + at + 0x18);
    if (data + 0x24 > n || memcmp(d + data, "DATA", 4) || mark + 12 > n || memcmp(d + mark, "MARK", 4) ||
        mark + 12 + (uint64_t)rd32(d + mark + 8) * 16 > n || strg + 9 > n || memcmp(d + strg, "STRG", 4) ||
        !memchr(d + strg + 8, 0, n - strg - 8))
        return false;
    *a = (Amta){at, (uint32_t)data, (uint32_t)mark, (const char *)d + strg + 8};
    return true;
}

// The game turns a cutscene subtitle's pages at the markers (AMTA MARK: {id, name, sample, length}) of the line in its
// voice bank, Voice/<lang>/<Demo>.bars; the markers are timed for that folder's own text, tagged with the text languages
// they serve ("USen,EUen", "EUnl"), and the banks hold no audio (that is in Stream_*/). Another language's bank has
// other markers: pt-BR text with Japanese voices showed 5 of King Rhoam's 13 pages (Demo154_1, #169). So the bank
// the game reads stays its own (`own`, patched in place) with each line's DATA (its length in samples, the only field
// that differs) from the chosen voices' bank, and its markers moved by the ratio of the two lengths. Its size doesn't
// change, so the ResourceSizeTable fits. False for a bank laid out otherwise (the NV_Custom_* ones carry their sounds):
// that one is redirected whole.
static bool bars_hybrid(uint8_t *own, size_t on, const uint8_t *vb, size_t vn) {
    if (on < 16 || vn < 16 || memcmp(own, "BARS", 4) || memcmp(vb, "BARS", 4) || memcmp(own + 8, "\xFF\xFE", 2) ||
        memcmp(vb + 8, "\xFF\xFE", 2))
        return false;
    uint32_t cnt = rd32(own + 12), vcnt = rd32(vb + 12);
    Amta a, v;
    for (uint32_t i = 0; i < vcnt; i++)
        if (!bars_amta(vb, vn, i, &v)) return false;
    for (uint32_t i = 0; i < cnt; i++) {
        if (!bars_amta(own, on, i, &a)) return false;
        uint32_t j = 0;
        while (j < vcnt && bars_amta(vb, vn, j, &v) && strcmp(v.name, a.name)) j++;
        if (j == vcnt) continue;  // (a line the voices don't have: left as is)
        uint64_t dn = 8 + (uint64_t)rd32(vb + v.data + 4);
        if (rd32(own + a.data + 4) != dn - 8 || a.data + dn > on || v.data + dn > vn) continue;
        uint64_t len = rd32(own + a.data + 0x20), vlen = rd32(vb + v.data + 0x20);
        memcpy(own + a.data, vb + v.data, dn);
        if (!len) continue;
        for (uint32_t m = 0, nm = rd32(own + a.mark + 8); m < nm; m++)
            for (int f = 8; f <= 12; f += 4) {  // (sample, length)
                uint8_t *p = own + a.mark + 12 + m * 16 + f;
                uint32_t s = (uint32_t)((rd32(p) * vlen + len / 2) / len);
                memcpy(p, &s, 4);
            }
    }
    return true;
}

// Voice/<lang>/StaticVoicePack.ssarc: a hundred of those banks together (Demo154_1's too), which is where the game
// takes them from. The path's own pack (`own`) with each bank as bars_hybrid leaves it, or NULL when it isn't one.
// Replaced whole, as it was from Beta 1 on, a subtitle stayed on its first page (#169 again, #1916). It unpacks to
// the same size as before (and packs to about the same), so the ResourceSizeTable fits.
static uint8_t *static_voice_pack(const uint8_t *own, size_t on, const uint8_t *vb, size_t vn, size_t *out_n) {
    if (on < 16 || vn < 16 || memcmp(own, "Yaz0", 4) || memcmp(vb, "Yaz0", 4)) return NULL;
    size_t an = 0, bn = 0;
    uint8_t *a = yaz0_unpack(own, on, &an), *b = yaz0_unpack(vb, vn, &bn), *out = NULL;
    int cnt = a && b ? sarc_count(a, an) : 0, done = 0;
    for (int k = 0; k < cnt; k++) {
        const char *name = NULL;
        const uint8_t *bank;
        size_t bank_n;
        uint32_t doff, s, e;
        if (!sarc_node(a, an, k, &name, &bank, &bank_n) || !name) continue;
        if (sarc_find(b, bn, name, &doff, &s, &e) < 0) continue;  // (a scene the voices don't have: left as is)
        done += bars_hybrid(a + (bank - a), bank_n, b + doff + s, e - s);
    }
    if (done) out = yaz0_pack_smallest(a, an, own + 8, out_n);
    free(a), free(b);
    return out;
}

// The same, but each pair of packs is only made once: the pack inside TitleBG_<lang>.pack is the one in Voice/<lang>, and
// packing one takes longer than reading all the other banks.
typedef struct { uint8_t *own, *vb, *out; size_t on, vn, out_n; } PackMade;
typedef struct { PackMade *packs; int n; bool unread; } VoiceMaking;  // (unread: a file couldn't be read, so nothing is kept)
static uint8_t *static_voice_pack_once(VoiceMaking *w, const uint8_t *own, size_t on, const uint8_t *vb, size_t vn, size_t *out_n) {
    PackMade *p = w->packs, *end = p + w->n;
    while (p < end && (p->on != on || p->vn != vn || memcmp(p->own, own, on) || memcmp(p->vb, vb, vn))) p++;
    if (p == end) {
        w->packs = realloc(w->packs, sizeof *w->packs * (size_t)(w->n + 1));
        p = w->packs + w->n++;
        *p = (PackMade){.own = memcpy(malloc(on + 1), own, on), .vb = memcpy(malloc(vn + 1), vb, vn), .on = on, .vn = vn};
        p->out = static_voice_pack(own, on, vb, vn, &p->out_n);
    }
    if (!p->out) return NULL;
    *out_n = p->out_n;
    return memcpy(malloc(p->out_n), p->out, p->out_n);
}

// ---- kept for the next start (voice_cache.h)
#define VOICE_KEY 1  // one more when bars_hybrid, static_voice_pack or titlebg_voice_pack makes something else of the same files

static uint64_t hash_more(uint64_t h, const void *d, size_t n) {
    for (const uint8_t *p = d; n--; p++) h = (h ^ *p) * 0x100000001B3ull;
    return h;
}

static bool titlebg_name(const char *p) {
    size_t n = strlen(p);
    return !strncmp(p, "Pack/TitleBG_", 13) && n > 5 && !strcmp(p + n - 5, ".pack");
}

// A hash of what the banks are made from: the chosen voices, and which files there are, their sizes and dates (a mod's
// too, where it replaces one of the chosen voices'). 0: a file without a date, so nothing would say that it changed.
static uint64_t voice_key(const char *pre, RomFile **chosen, int nc) {
    uint64_t h = hash_more(0xCBF29CE484222325ull, pre, strlen(pre));
    h = hash_more(h, &(int){VOICE_KEY}, sizeof(int));
    for (int i = 0; i < R->rom_nfiles; i++) {
        const RomFile *f = &R->rom_files[i];
        const char *dot = strrchr(f->path, '.');
        if (!titlebg_name(f->path) && (strncmp(f->path, "Voice/", 6) || !dot || (strcmp(dot, ".bars") && strcmp(dot, ".ssarc")))) continue;
        uint64_t v[3] = {(uint64_t)i, f->size, romfs_image_stamp(R->img, f->off)};
        if (!v[2]) return 0;
        h = hash_more(hash_more(h, v, sizeof v), f->path, strlen(f->path));
    }
    for (int k = 0; k < nc; k++) {
        char host[1200];
        struct stat sb;
        if (!mods_find_file(R->ov_sub, chosen[k]->path, host, sizeof host, NULL, 0) || stat(host, &sb)) continue;
        uint64_t v[2] = {(uint64_t)sb.st_size, (uint64_t)sb.st_mtime};
        h = hash_more(hash_more(h, v, sizeof v), host, strlen(host));
    }
    return h ? h : 1;
}

static uint64_t loaded_size(const uint8_t head[8], uint64_t size);
static void rstb_name(const char *path, char *out, size_t cap);

// TitleBG_<lang>.pack embeds Voice/<vl>/NV_Custom_NoActor.bars (Champion power voices, #1007) and StaticVoicePack.ssarc
// (static_voice_pack).
// One of them (file i) made again with the chosen voice folder's files, its own SARC entry names kept; malloc'd. NULL: the
// chosen language's own, or not a pack like that.
static uint8_t *titlebg_voice_pack(int i, const char *pre, size_t pl, RomFile **chosen, int nc, VoiceMaking *w,
                                   uint64_t *out_n) {
    size_t sz = R->rom_files[i].size;
    if (sz < 0x20 || sz > (16u << 20)) return NULL;
    uint8_t *pack = malloc(sz);
    if (!pack) return NULL;
    if (romfs_image_pread(R->img, pack, sz, R->rom_files[i].off) != (ssize_t)sz) {
        w->unread = true;
        free(pack);
        return NULL;
    }
    if (memcmp(pack, "SARC", 4) || memcmp(pack + 6, "\xFF\xFE", 2)) {
        free(pack);
        return NULL;
    }
    int cnt = sarc_count(pack, sz);
    uint32_t data_off = rd32(pack + 12);
    if (cnt <= 0 || cnt > 64 || data_off < 0x20 + (uint32_t)cnt * 16 || data_off > sz) {
        free(pack);
        return NULL;
    }
    uint8_t *rep[64] = {0};
    const uint8_t *src[64] = {0};
    size_t src_sz[64] = {0};
    bool any = false;
    for (int k = 0; k < cnt; k++) {
        const char *name = NULL;
        if (!sarc_node(pack, sz, k, &name, &src[k], &src_sz[k])) { any = false; break; }
        if (!name || strncmp(name, "Voice/", 6) || !strncmp(name, pre, pl) || !strchr(name + 6, '/')) continue;
        RomFile key = {.path = (char *)name}, *kp = &key;
        RomFile **hit = bsearch(&kp, chosen, nc, sizeof *chosen, by_name_after);
        if (!hit) continue;
        char host[1200];
        struct stat sb;
        bool ov = mods_find_file(R->ov_sub, (*hit)->path, host, sizeof host, NULL, 0) && !stat(host, &sb);
        size_t vn = ov ? (size_t)sb.st_size : (*hit)->size;
        uint8_t *buf = malloc(vn ? vn : 1);
        bool got = false;
        if (buf && ov) {
            FILE *f = fopen(host, "rb");
            got = f && fread(buf, 1, vn, f) == vn;
            if (f) fclose(f);
        } else if (buf) {
            got = romfs_image_pread(R->img, buf, vn, (*hit)->off) == (ssize_t)vn;
        }
        if (got) {
            size_t hn = 0;
            uint8_t *h = static_voice_pack_once(w, src[k], src_sz[k], buf, vn, &hn);
            if (h) free(buf), buf = h, vn = hn;
            rep[k] = buf;
            src[k] = buf;
            src_sz[k] = vn;
            any = true;
        } else {
            w->unread = true;
            free(buf);
        }
    }
    if (!any) {
        for (int k = 0; k < cnt; k++) free(rep[k]);
        free(pack);
        return NULL;
    }
    uint32_t s_off[64], e_off[64];
    size_t out_sz = data_off;
    for (int k = 0; k < cnt; k++) {
        out_sz = (out_sz + 7) & ~7ull;
        s_off[k] = (uint32_t)(out_sz - data_off);
        e_off[k] = (uint32_t)(s_off[k] + src_sz[k]);
        out_sz += src_sz[k];
    }
    uint8_t *out = calloc(1, out_sz);
    if (out) {
        memcpy(out, pack, data_off);
        uint32_t total = (uint32_t)out_sz;
        memcpy(out + 8, &total, 4);
        for (int k = 0; k < cnt; k++) {
            memcpy(out + 0x20 + k * 16 + 8, &s_off[k], 4);
            memcpy(out + 0x20 + k * 16 + 12, &e_off[k], 4);
            if (src_sz[k]) memcpy(out + data_off + s_off[k], src[k], src_sz[k]);
        }
        *out_n = out_sz;
    }
    for (int k = 0; k < cnt; k++) free(rep[k]);
    free(pack);
    return out;
}

static void titlebg_voice_serve(int i, uint8_t *out, uint64_t out_n, const uint8_t *fmeta, uint64_t foff, uint64_t fsz) {
    meta_copy(fmeta, foff, fsz);
    uint64_t rel = R->ov_end - R->rom_data_off, size64 = out_n;
    memcpy(R->ov_meta + R->rom_files[i].meta + 8, &rel, 8);
    memcpy(R->ov_meta + R->rom_files[i].meta + 0x10, &size64, 8);
    if (R->ov_n == R->ov_cap) { R->ov_cap = R->ov_cap ? R->ov_cap * 2 : 256; R->ov = realloc(R->ov, sizeof *R->ov * R->ov_cap); }
    R->ov[R->ov_n++] = (Overlay){R->ov_end, size64, NULL, -1, out};
    R->ov_end = (R->ov_end + size64 + 0xF) & ~0xFull;
    R->voice_packs = realloc(R->voice_packs, sizeof *R->voice_packs * (R->nvoice_packs + 1));
    R->voice_packs[R->nvoice_packs++] = out;
}

// What an earlier start made for file i, taken out of *kept
static bool voice_kept(VoiceMade *kept, int n, int i, VoiceMade *out) {
    for (int k = 0; k < n; k++)
        if (kept[k].file == i && kept[k].data) { *out = kept[k], kept[k].data = NULL; return true; }
    return false;
}

// Voices in another language than the text (runtime/language.c): every Voice/<lang>/<path> but Common's takes the
// data of the chosen folder's <path> when it has one (the .bars banks and the Stream_*/ dialogue streams). (The game reads its text language's folder or a fallback;
// whichever it is, it gets the chosen voices.) Only the file-meta entries change: the data stays in the image, but
// for the banks that keep their own subtitle markers (bars_hybrid), served from memory.
static void voice_redirect(const uint8_t *fmeta, uint64_t foff, uint64_t fsz) {
    const char *vf = language_voice_folder();
    if (!vf) return;
    char pre[64];
    snprintf(pre, sizeof pre, "Voice/%s/", vf);
    size_t pl = strlen(pre);
    RomFile **chosen = malloc(sizeof *chosen * R->rom_nfiles);
    int nc = 0;
    for (int i = 0; i < R->rom_nfiles; i++)
        if (!strncmp(R->rom_files[i].path, pre, pl)) chosen[nc++] = &R->rom_files[i];
    if (!nc) { LOG("[fs] voices: the RomFS has no %s folder, the game's own voices play\n", pre); free(chosen); return; }
    qsort(chosen, nc, sizeof *chosen, by_name_after);
    int n = 0, nh = 0, nov = 0;
    uint64_t *ov_at = calloc(nc, sizeof *ov_at);  // (where a chosen file's overlay copy is appended; 0: not yet)
    uint64_t t0 = plat_now_ns(), key = R == &images[0] ? voice_key(pre, chosen, nc) : 0;  // (the add-on content has no such banks)
    char dir[1100], keep[1200];
    const char *cache = getenv("SAVAGEWIND_CACHE_DIR");
    snprintf(dir, sizeof dir, "%s%s", cache && *cache ? cache : rt_data_root(), cache && *cache ? "" : "/cache");
    snprintf(keep, sizeof keep, "%s/voices.bin", dir);
    mkdir(dir, 0755);
    VoiceMade *kept = NULL;  // (the last start's)
    int nkept = 0;
    bool have = key && voice_cache_load(keep, key, &kept, &nkept);
    if (R == &images[0] && !have)
        LOG("[fs] voices: making the text's banks for %s's voices%s\n", vf, key ? ", kept for the next start (this takes some seconds)" : "");
    VoiceMade *hy = malloc(sizeof *hy * (size_t)(R->rom_nfiles + 1));  // the banks, then the TitleBG packs
    VoiceMaking w = {0};
    for (int i = 0; i < R->rom_nfiles; i++) {
        const char *p = R->rom_files[i].path;
        if (strncmp(p, "Voice/", 6) || !strncmp(p, pre, pl) || !strncmp(p, "Voice/Common/", 13)) continue;
        if (!strchr(p + 6, '/')) continue;
        RomFile *key = &R->rom_files[i], **hit = bsearch(&key, chosen, nc, sizeof *chosen, by_name_after);
        if (!hit) continue;
        // A chosen-folder file the overlay folder replaces (a voice mod) is the one that plays: its host file
        char host[1200];
        struct stat sb;
        bool ov = mods_find_file(R->ov_sub, (*hit)->path, host, sizeof host, NULL, 0) && !stat(host, &sb);
        nov += ov;
        size_t pn = strlen(p), on = R->rom_files[i].size, vn = ov ? (size_t)sb.st_size : (*hit)->size;
        bool pack = !strcmp(strrchr(p, '/'), "/StaticVoicePack.ssarc");
        bool bank = ((pn > 5 && !strcmp(p + pn - 5, ".bars")) || pack) && on < (1u << 20) && vn < (1u << 20);
        if (bank && have && voice_kept(kept, nkept, i, &hy[nh])) { nh++, n++; continue; }
        if (bank && !have) {
            uint8_t *own = malloc(on ? on : 1), *vb = malloc(vn ? vn : 1);
            bool got = false;
            if (ov) {
                FILE *f = fopen(host, "rb");
                got = f && fread(vb, 1, vn, f) == vn;
                if (f) fclose(f);
            } else got = romfs_image_pread(R->img, vb, vn, (*hit)->off) == (ssize_t)vn;
            size_t hn = on;
            bool ok = romfs_image_pread(R->img, own, on, R->rom_files[i].off) == (ssize_t)on && got;
            w.unread |= !ok;
            if (ok && pack) {
                uint8_t *h = static_voice_pack_once(&w, own, on, vb, vn, &hn);
                ok = h != NULL;
                if (h) free(own), own = h;
            } else if (ok) ok = bars_hybrid(own, on, vb, vn);
            free(vb);
            if (ok) { hy[nh++] = (VoiceMade){i, own, hn}; n++; continue; }
            free(own);
        }
        uint8_t *meta = meta_copy(fmeta, foff, fsz);
        if (ov) {  // (the host file appended past the end of the image, as the overlay below does)
            uint64_t *at = &ov_at[hit - chosen], size = vn;  // (one appended copy for every language that plays it)
            if (!*at) {
                if (R->ov_n == R->ov_cap) { R->ov_cap = R->ov_cap ? R->ov_cap * 2 : 256; R->ov = realloc(R->ov, sizeof *R->ov * R->ov_cap); }
                R->ov[R->ov_n++] = (Overlay){R->ov_end, size, strdup(host), -1, NULL};
                *at = R->ov_end;
                R->ov_end = (R->ov_end + size + 0xF) & ~0xFull;
            }
            uint64_t rel = *at - R->rom_data_off;
            memcpy(meta + R->rom_files[i].meta + 8, &rel, 8);
            memcpy(meta + R->rom_files[i].meta + 0x10, &size, 8);
        } else memcpy(meta + R->rom_files[i].meta + 8, fmeta + (*hit)->meta + 8, 16);  // (data offset, size)
        uint64_t own_loaded = on, new_loaded = vn;
        if (pn > 6 && !strcmp(p + pn - 6, ".ssarc") && on >= 8 && vn >= 8) {
            uint8_t h1[8], h2[8];
            if (romfs_image_pread(R->img, h1, 8, R->rom_files[i].off) == 8) own_loaded = loaded_size(h1, on);
            if (ov) {
                FILE *f = fopen(host, "rb");
                if (f) { if (fread(h2, 1, 8, f) == 8) new_loaded = loaded_size(h2, vn); fclose(f); }
            } else if (romfs_image_pread(R->img, h2, 8, (*hit)->off) == 8) new_loaded = loaded_size(h2, vn);
        }
        if (new_loaded > own_loaded) {
            R->grown = realloc(R->grown, sizeof *R->grown * (R->ngrown + 1));
            R->grown[R->ngrown++] = (GrownFile){p, new_loaded - own_loaded};
        }
        n++;
    }
    int np = 0;
    for (int i = 0; i < R->rom_nfiles; i++) {
        if (!titlebg_name(R->rom_files[i].path)) continue;
        VoiceMade *m = &hy[nh + np];
        *m = (VoiceMade){.file = i};
        if (have) voice_kept(kept, nkept, i, m);
        else m->data = titlebg_voice_pack(i, pre, pl, chosen, nc, &w, &m->size);
        np += m->data != NULL;
    }
    for (int k = 0; k < w.n; k++) free(w.packs[k].own), free(w.packs[k].vb), free(w.packs[k].out);
    for (int k = 0; k < nkept; k++) free(kept[k].data);
    free(w.packs), free(kept), free(chosen), free(ov_at);
    if (key && !have && !w.unread && !voice_cache_store(keep, key, hy, nh + np)) LOG("[fs] voices: %s can't be written\n", keep);
    for (int k = nh; k < nh + np; k++) titlebg_voice_serve(hy[k].file, hy[k].data, hy[k].size, fmeta, foff, fsz);
    if (nh) {  // the banks, one after another past the end of the image
        uint8_t *meta = meta_copy(fmeta, foff, fsz);
        uint64_t total = 0;
        for (int k = 0; k < nh; k++) total += (hy[k].size + 0xF) & ~0xFull;
        R->voice_banks = calloc(1, total);
        for (uint64_t k = 0, at = 0; k < (uint64_t)nh; k++) {
            RomFile *f = &R->rom_files[hy[k].file];
            uint64_t rel = R->ov_end + at - R->rom_data_off;
            memcpy(R->voice_banks + at, hy[k].data, hy[k].size);
            memcpy(meta + f->meta + 8, &rel, 8);
            memcpy(meta + f->meta + 0x10, &hy[k].size, 8);
            free(hy[k].data);
            at += (hy[k].size + 0xF) & ~0xFull;
        }
        if (R->ov_n == R->ov_cap) { R->ov_cap = R->ov_cap ? R->ov_cap * 2 : 256; R->ov = realloc(R->ov, sizeof *R->ov * R->ov_cap); }
        R->ov[R->ov_n++] = (Overlay){R->ov_end, total, NULL, -1, R->voice_banks};
        R->ov_end = (R->ov_end + total + 0xF) & ~0xFull;
    }
    free(hy);
    LOG("[fs] voices: %d files play %s's voices (%d banks keep the text's subtitle markers, %d from the overlay folder, %d TitleBG packs; %s in %.2f s)\n",
        n, vf, nh, nov, np, have ? "kept from an earlier start, read" : "made", (plat_now_ns() - t0) / 1e9);
}

// The game sets aside memory for a resource by its path's entry in System/Resource/ResourceSizeTable (the RSTB: the
// file's size plus room for what it builds from it, ~850 bytes for a voice bank). A redirected bank bigger than the
// path's own file then runs out: the 0xa8-byte object that parses it (after the 'BARS' check) gets no memory and the
// game writes through the null pointer ("accessing 0x10": pt-BR text with Japanese voices, at the title screen, where
// it loads the Demo*.bars banks). So the RSTB the game reads is a copy whose entries for those paths grow by as much
// as their data did (and a little: the room varies with alignment), served from memory like Version.txt. Its format:
// Yaz0 over "RSTB", u32 CRC count, u32 name count, {crc32(path), size} sorted by crc32, then {char[128], size}.
// Yaz0 with literal bytes only (a 0xFF flag before every 8): what the game's decoder reads, no search needed
static uint8_t *yaz0_pack_literal(const uint8_t *d, size_t n, size_t *out_n) {
    uint8_t *o = malloc(16 + n + (n + 7) / 8), *w = o;
    memcpy(w, "Yaz0", 4);
    w[4] = (uint8_t)(n >> 24), w[5] = (uint8_t)(n >> 16), w[6] = (uint8_t)(n >> 8), w[7] = (uint8_t)n;
    memset(w + 8, 0, 8);
    w += 16;
    for (size_t i = 0; i < n; i += 8) {
        size_t k = n - i < 8 ? n - i : 8;
        *w++ = 0xFF;
        memcpy(w, d + i, k);
        w += k;
    }
    *out_n = (size_t)(w - o);
    return o;
}

// Yaz0 with back-references (greedy, hash chains over the 4 KB window): for files whose size the game holds to
// (a pack's resources are read into buffers of about their size). hdr: the original's 16 bytes (its alignment).
static uint8_t *yaz0_pack(const uint8_t *d, size_t n, const uint8_t *hdr, size_t *out_n) {
    enum { WIN = 0x1000, MAXM = 0x111, HBITS = 16, DEPTH = 48 };
    uint8_t *o = malloc(16 + n + (n + 7) / 8 + 16);
    int32_t *head = malloc(sizeof *head << HBITS), *prev = malloc(sizeof *prev * WIN);
    memset(head, 0xff, sizeof *head << HBITS);
    memcpy(o, hdr, 16);
    o[4] = (uint8_t)(n >> 24), o[5] = (uint8_t)(n >> 16), o[6] = (uint8_t)(n >> 8), o[7] = (uint8_t)n;
    size_t w = 16, s = 0;
#define YHASH(p) ((uint32_t)((d[p] << 16 | d[(p) + 1] << 8 | d[(p) + 2]) * 2654435761u) >> (32 - HBITS))
#define YADD(p) do { if ((p) + 2 < n) { uint32_t h_ = YHASH(p); prev[(p) & (WIN - 1)] = head[h_]; head[h_] = (int32_t)(p); } } while (0)
    while (s < n) {
        size_t flag_at = w++;
        uint8_t flag = 0;
        for (int b = 0; b < 8 && s < n; b++) {
            size_t best = 0, dist = 0;
            if (s + 2 < n) {
                size_t lim = n - s < MAXM ? n - s : MAXM;
                int32_t c = head[YHASH(s)];
                for (int k = 0; k < DEPTH && c >= 0 && s - (size_t)c <= WIN; k++) {
                    size_t l = 0;
                    while (l < lim && d[c + l] == d[s + l]) l++;
                    if (l > best) { best = l, dist = s - (size_t)c; if (l == lim) break; }
                    int32_t nx = prev[c & (WIN - 1)];
                    if (nx >= c) break;  // (the ring slot was reused: older than the window)
                    c = nx;
                }
            }
            if (best < 3) {
                flag |= (uint8_t)(0x80 >> b);
                o[w++] = d[s];
                YADD(s);
                s++;
                continue;
            }
            size_t dd = dist - 1;
            if (best >= 0x12) {
                o[w++] = (uint8_t)(dd >> 8), o[w++] = (uint8_t)dd, o[w++] = (uint8_t)(best - 0x12);
            } else {
                o[w++] = (uint8_t)((best - 2) << 4 | dd >> 8), o[w++] = (uint8_t)dd;
            }
            for (size_t i = 0; i < best; i++) YADD(s + i);
            s += best;
        }
        o[flag_at] = flag;
    }
#undef YHASH
#undef YADD
    free(head);
    free(prev);
    *out_n = w;
    return o;
}

bool fs_inventory_clip_layout(FsInventoryClipLayout *out) {
    if (!out || !atomic_load_explicit(&inventory_clip_layout_valid, memory_order_acquire)) return false;
    *out = inventory_clip_layout;
    return true;
}

typedef struct { float x, y, sx, sy; unsigned kind; } LayoutPane;
enum { PANE_OTHER, PANE_ROOT, PANE_SLIDE, PANE_INOUT, PANE_CUT, PANE_PORCH_LEFT, PANE_PORCH_MIDDLE };

static bool layout_name(const uint8_t *sec, const char *name) { return !strncmp((const char *)sec + 12, name, 24); }

static bool layout_part(const uint8_t *sec, size_t n, const char *part) {
    size_t k = strlen(part) + 1;
    for (size_t i = 84; i + k <= n; i++) if (!memcmp(sec + i, part, k)) return true;
    return false;
}

// Follow only the named branch of PauseMenu_00's pane hierarchy. Positions and sizes come from the
// player's loaded layout, never from a particular window size or a copied game asset.
static bool pause_inventory_panes(const uint8_t *d, size_t n, float *root_w, float *root_h,
                                  LayoutPane *cut, float *cut_w, float *cut_h, LayoutPane *left) {
    if (n < 20 || memcmp(d, "FLYT", 4) || d[4] != 0xFF || d[5] != 0xFE) return false;
    size_t p = (size_t)d[6] | (size_t)d[7] << 8;
    LayoutPane stack[16] = {{0}}, last = {0}, middle = {0};
    unsigned depth = 0, found = 0;
    while (p + 8 <= n) {
        const uint8_t *sec = d + p;
        uint32_t sz;
        memcpy(&sz, sec + 4, 4);
        if (sz < 8 || sz > n - p) return false;
        if (!memcmp(sec, "pas1", 4)) {
            if (depth == 16) return false;
            stack[depth++] = last;
        } else if (!memcmp(sec, "pae1", 4)) {
            if (!depth) return false;
            depth--;
        } else if (!memcmp(sec, "pan1", 4) || !memcmp(sec, "prt1", 4) ||
                   !memcmp(sec, "pic1", 4) || !memcmp(sec, "txt1", 4) ||
                   !memcmp(sec, "wnd1", 4) || !memcmp(sec, "bnd1", 4)) {
            if (sz < 84) return false;
            float v[10];
            memcpy(v, sec + 44, sizeof v);
            LayoutPane parent = depth ? stack[depth - 1] : (LayoutPane){.sx = 1, .sy = 1};
            last = (LayoutPane){parent.x + parent.sx * v[0], parent.y + parent.sy * v[1],
                                parent.sx * v[6], parent.sy * v[7], PANE_OTHER};
            if (depth == 0 && layout_name(sec, "RootPane")) {
                if (found & 1) return false;
                *root_w = v[8], *root_h = v[9];
                last.kind = PANE_ROOT;
                found |= 1;
            } else if (parent.kind == PANE_ROOT && layout_name(sec, "N_Slide_01")) {
                last.kind = PANE_SLIDE;
            } else if (parent.kind == PANE_SLIDE && layout_name(sec, "N_InOut_00")) {
                last.kind = PANE_INOUT;
            } else if (parent.kind == PANE_INOUT && layout_name(sec, "N_Cut_00")) {
                if (found & 2 || sec[11] != 2) return false;  // center origin; other origins need different bounds
                *cut = last; *cut_w = v[8] * last.sx; *cut_h = v[9] * last.sy;
                last.kind = PANE_CUT;
                found |= 2;
            } else if (parent.kind == PANE_CUT && layout_name(sec, "Pa_PagePorch_00")) {
                if (found & 4 || !layout_part(sec, sz, "PaPage20_00")) return false;
                *left = last;
                last.kind = PANE_PORCH_LEFT;
                found |= 4;
            } else if (parent.kind == PANE_CUT && layout_name(sec, "Pa_PagePorch_01")) {
                if (found & 8 || !layout_part(sec, sz, "PaPage20_00")) return false;
                middle = last;
                last.kind = PANE_PORCH_MIDDLE;
                found |= 8;
            }
        }
        p += sz;
    }
    return p == n && depth == 0 && found == 15 && left->x < middle.x &&
           isfinite(*root_w) && isfinite(*root_h) && *root_w > 0 && *root_h > 0 &&
           isfinite(*cut_w) && isfinite(*cut_h) && *cut_w > 0 && *cut_h > 0 &&
           isfinite(left->x) && isfinite(left->sx) && left->sx > 0;
}

// PaPage20_00 is the grid of inventory items. Its rightmost item column is the part of
// the previous page visible through N_Cut_00's left edge.
static bool pause_inventory_last_column(const uint8_t *d, size_t n, float *x, float *half_w,
                                        float *root_w, float *root_h) {
    if (n < 20 || memcmp(d, "FLYT", 4) || d[4] != 0xFF || d[5] != 0xFE) return false;
    size_t p = (size_t)d[6] | (size_t)d[7] << 8;
    LayoutPane stack[16] = {{0}}, last = {0};
    unsigned depth = 0, count = 0, roots = 0;
    *x = -INFINITY;
    while (p + 8 <= n) {
        const uint8_t *sec = d + p;
        uint32_t sz;
        memcpy(&sz, sec + 4, 4);
        if (sz < 8 || sz > n - p) return false;
        if (!memcmp(sec, "pas1", 4)) {
            if (depth == 16) return false;
            stack[depth++] = last;
        } else if (!memcmp(sec, "pae1", 4)) {
            if (!depth) return false;
            depth--;
        } else if (!memcmp(sec, "pan1", 4) || !memcmp(sec, "prt1", 4) ||
                   !memcmp(sec, "pic1", 4) || !memcmp(sec, "txt1", 4) ||
                   !memcmp(sec, "wnd1", 4) || !memcmp(sec, "bnd1", 4)) {
            if (sz < 84) return false;
            float v[10];
            memcpy(v, sec + 44, sizeof v);
            LayoutPane parent = depth ? stack[depth - 1] : (LayoutPane){.sx = 1, .sy = 1};
            last = (LayoutPane){parent.x + parent.sx * v[0], parent.y + parent.sy * v[1],
                                parent.sx * v[6], parent.sy * v[7], PANE_OTHER};
            if (depth == 0 && layout_name(sec, "RootPane")) {
                if (roots++) return false;
                *root_w = v[8], *root_h = v[9];
                last.kind = PANE_ROOT;
            } else if (parent.kind == PANE_ROOT && !memcmp(sec, "prt1", 4) &&
                       !strncmp((const char *)sec + 12, "Pa_Btn_", 7)) {
                if (!isfinite(last.x) || !isfinite(last.sx) || !isfinite(v[8])) return false;
                if (last.x > *x) *x = last.x, *half_w = v[8] * last.sx * 0.5f;
                count++;
            }
        }
        p += sz;
    }
    return p == n && depth == 0 && roots == 1 && count > 1 &&
           isfinite(*root_w) && isfinite(*root_h) && *root_w > 0 && *root_h > 0 &&
           isfinite(*x) && isfinite(*half_w) && *half_w > 0;
}

static void inventory_layout_from_common(const uint8_t *arc, size_t an) {
    uint32_t adoff, as, ae;
    int pa = sarc_find(arc, an, "blyt/PauseMenu_00.bflyt", &adoff, &as, &ae);
    if (pa < 0) return;
    float root_w = 0, root_h = 0, cut_w = 0, cut_h = 0, page_root_w = 0, page_root_h = 0;
    float last_x = 0, last_half_w = 0;
    LayoutPane cut = {0}, left = {0};
    if (!pause_inventory_panes(arc + adoff + as, ae - as, &root_w, &root_h, &cut, &cut_w, &cut_h, &left)) return;
    if (sarc_find(arc, an, "blyt/PaPage20_00.bflyt", &adoff, &as, &ae) < 0 ||
        !pause_inventory_last_column(arc + adoff + as, ae - as, &last_x, &last_half_w,
                                     &page_root_w, &page_root_h)) return;
    if (fabsf(page_root_w - root_w) > 0.01f || fabsf(page_root_h - root_h) > 0.01f) return;
    FsInventoryClipLayout layout = {
        .root_w = root_w, .root_h = root_h,
        .clip_x = root_w * 0.5f + cut.x - cut_w * 0.5f,
        .clip_y = root_h * 0.5f - cut.y - cut_h * 0.5f,
        .clip_w = cut_w, .clip_h = cut_h,
        .previous_item_x = root_w * 0.5f + left.x + left.sx * last_x,
    };
    // The original left edge crosses the previous item's right half; its center gives a half-item hint.
    if (!isfinite(layout.clip_x) || !isfinite(layout.clip_y) || !isfinite(layout.previous_item_x) ||
        !(layout.clip_x < layout.previous_item_x &&
          layout.previous_item_x < layout.clip_x + last_half_w * left.sx &&
          layout.previous_item_x < layout.clip_x + layout.clip_w)) return;
    inventory_clip_layout = layout;
    atomic_store_explicit(&inventory_clip_layout_valid, true, memory_order_release);
    LOG("[fs] Inventory clip layout: root %.0fx%.0f, pane %.1f %.1f %.1fx%.1f, previous item x %.1f\n",
        root_w, root_h, layout.clip_x, layout.clip_y, layout.clip_w, layout.clip_h, layout.previous_item_x);
}

static void inventory_layout_from_overlay(const char *host) {
    int fd = open(host, O_RDONLY);
    if (fd < 0) return;
    struct stat sb;
    // The replacement is a complete Bootup.pack. Bound the read before trusting its archive sizes.
    if (fstat(fd, &sb) || sb.st_size < 0x20 || sb.st_size > 128 * 1024 * 1024) { close(fd); return; }
    size_t pn = (size_t)sb.st_size, an = 0;
    uint8_t *pack = malloc(pn);
    uint32_t pdoff, ps, pe;
    if (pack && pread(fd, pack, pn, 0) == (ssize_t)pn &&
        sarc_find(pack, pn, "Layout/Common.sblarc", &pdoff, &ps, &pe) >= 0) {
        uint8_t *arc = yaz0_unpack(pack + pdoff + ps, pe - ps, &an);
        if (arc) inventory_layout_from_common(arc, an);
        free(arc);
    }
    free(pack);
    close(fd);
}

// The HUD's prompt with its diamond of the other buttons (Layout/Common.sblarc, PaDoCommandA/B/X/Y_00: "Pick up",
// "Talk", the rune's "Activate", the paraglider) writes the dim A / B / X / Y around it as text in the HUD's normal
// font: the Switch's letters with any button icons. They become the button characters of the icon font
// (External_00.bffnt, U+E040..E043, which glyphs.c redraws for the device in use): the layouts get that font as a
// second one, and those text panes use it. The patched layouts go at the end of the archive, the archive is
// recompressed into Pack/Bootup.pack where it was (what follows it moves by a multiple of 0x2000, so every file keeps
// its alignment) and the pack is served from memory; the archive's ResourceSizeTable entry grows with it.
// SAVAGEWIND_NO_HUD_LETTERS=1: the game's letters.

// (the size each dim icon is drawn at, from the letter's: at 1.5 the wide keys, Space and Shift, reached into the lit
// button's circle, #1799)
#define HUD_ICON_SCALE 1.25f

// One layout (FLYT, little-endian, a single font), patched into out (room for n + 64 bytes); returns its size or 0
static size_t hud_letters_flyt(const uint8_t *b, size_t n, uint8_t *out, int which, const int pos[4], int *panes) {
    static const char icon_font[] = "External_00.bffnt";
    static const float k_act_xy[4][2] = {{26.0f, 0.0f}, {0.0f, -26.0f}, {0.0f, 26.0f}, {-26.0f, 0.0f}};
    static const float k_dim_xy[4][2] = {{26.2f, 0.8f}, {1.0f, -26.0f}, {0.8f, 26.0f}, {-25.5f, -0.2f}};
    if (n < 0x14 || memcmp(b, "FLYT", 4) || b[4] != 0xFF || b[5] != 0xFE) return 0;
    size_t hs = b[6] | b[7] << 8, o = hs, w = hs;
    if (hs > n) return 0;
    memcpy(out, b, hs);
    bool fonts = false;
    bool reorder = pos && (pos[0] != 0 || pos[1] != 1 || pos[2] != 2 || pos[3] != 3);
    int act = reorder && which >= 0 && which < 4 ? pos[which] : which;
    bool west = act == 3;
    // The pane tree (pas1 / pae1 open and close the last pane's children): the open panes' names and positions as
    // written, and where the layout's own button (N_Btn) was. A flash (P_CaptureUse) keeps its place by its button: under
    // the button it moves with it, from N_Attention_00 under it (PaDoCommandY_00) or from the layout (PaDoCommandA_00)
    // it is placed from where the button goes. Written as the button's place plus 60, the ones under the button were
    // moved twice: with A at the bottom its dark backing showed under the prompt and Y's Flurry Rush flash sat off its
    // label (#1390).
    struct { char name[25]; float xy[2]; } tree[16];
    int depth = 0;
    char last_name[25] = "";
    float last_xy[2] = {0, 0}, btn0[2] = {0, 0};
    for (size_t q = hs; q + 84 <= n;) {
        uint32_t qs;
        memcpy(&qs, b + q + 4, 4);
        if (qs < 8 || q + qs > n) break;
        if (!memcmp(b + q, "pan1", 4) && !strncmp((const char *)b + q + 12, "N_Btn", 5)) memcpy(btn0, b + q + 44, 8);
        q += qs;
    }
    while (o + 8 <= n) {
        uint32_t sz;
        memcpy(&sz, b + o + 4, 4);
        if (sz < 8 || o + sz > n) return 0;
        uint8_t *sec = out + w;
        if (!memcmp(b + o, "fnl1", 4)) {
            uint32_t first;
            memcpy(&first, b + o + 12, 4);
            if ((b[o + 8] | b[o + 9] << 8) != 1 || 12 + first >= sz) return 0;
            const char *name0 = (const char *)b + o + 12 + first;
            size_t l0 = strnlen(name0, sz - 12 - first) + 1, l1 = sizeof icon_font;
            uint32_t total = (uint32_t)((12 + 8 + l0 + l1 + 3) & ~3u), off0 = 8, off1 = (uint32_t)(8 + l0);
            memset(sec, 0, total);
            memcpy(sec, "fnl1", 4);
            memcpy(sec + 4, &total, 4);
            sec[8] = 2;
            memcpy(sec + 12, &off0, 4);
            memcpy(sec + 16, &off1, 4);
            memcpy(sec + 20, name0, l0);
            memcpy(sec + 20 + l0, icon_font, l1);
            w += total;
            o += sz;
            fonts = true;
            continue;
        }
        memcpy(sec, b + o, sz);
        if (!memcmp(sec, "pas1", 4)) {
            if (depth < 16) memcpy(tree[depth].name, last_name, sizeof last_name), memcpy(tree[depth].xy, last_xy, 8);
            depth++;
        } else if (!memcmp(sec, "pae1", 4) && depth > 0) {
            depth--;
        }
        if (reorder && !memcmp(sec, "txl1", 4)) {
            for (uint32_t j = 12; j + 18 <= sz; j++)
                if (!memcmp(sec + j, "Nt_KeyBtnSubBase", 16))
                    sec[j + 16] = (act == 0 || act == 3) ? 'A' : 'B';
        }
        if (!memcmp(sec, "txt1", 4) && sz >= 0x68) {
            uint32_t toff;
            memcpy(&toff, sec + 0x64, 4);
            if (toff && toff + 4 <= sz && !sec[toff + 1] && !sec[toff + 2] && !sec[toff + 3]) {
                const char *k = strchr("ABXY", sec[toff]);
                if (k && *k) {
                    int btn = (int)(k - "ABXY");
                    sec[0x5A] = 1, sec[0x5B] = 0;  // (the font: the second)
                    uint16_t c = (uint16_t)glyphs_letter_code(btn);
                    memcpy(sec + toff, &c, 2);
                    float fs[2];  // the font size: an icon fills less of its cell than a letter
                    memcpy(fs, sec + 0x70, 8);
                    // (a letter is taller than wide, 20.4 x 25.5, but the icons of External_00.bffnt are square: both sizes
                    // are the height's, or the three inactive buttons came out as ovals, #476)
                    fs[1] *= HUD_ICON_SCALE, fs[0] = fs[1];
                    memcpy(sec + 0x70, fs, 8);
                    if (reorder && pos[btn] >= 0 && pos[btn] < 4)
                        memcpy(sec + 44, k_dim_xy[pos[btn]], 8);
                    (*panes)++;
                }
            }
        }
        if (reorder && sz >= 84 &&
            (!memcmp(sec, "pan1", 4) || !memcmp(sec, "pic1", 4) || !memcmp(sec, "wnd1", 4) || !memcmp(sec, "txt1", 4))) {
            char name[25] = {0};
            memcpy(name, sec + 12, 24);
            if (!strncmp(name, "P_Base", 6)) {
                float rz = (act == 2 || act == 3) ? 180.0f : 0.0f, sx = act == 2 ? -1.0f : 1.0f;
                memcpy(sec + 64, &rz, 4);
                memcpy(sec + 68, &sx, 4);
            } else if (!strncmp(name, "N_Btn", 5)) {
                memcpy(sec + 44, k_act_xy[act], 8);
            } else if (!strncmp(name, "W_Base", 6)) {
                float wx = west ? 33.0f : -33.0f, wsx = west ? -1.0f : 1.0f;
                memcpy(sec + 44, &wx, 4);
                memcpy(sec + 68, &wsx, 4);
            } else if (!strncmp(name, "T_Guide", 7) && sz >= 96) {
                // A label left of its button (the west one, as in PaDoCommandY_00) hangs from its right end: the pane's
                // origin (pan1 +9) and the text's position in its box (txt1 +0x5C) are right (2), else left (1); the
                // alignment (+0x5D) stays the layout's own. Writing the alignment instead (2 is centred) and a user-data
                // byte for the origin left a west label centred on the button, over its letters (#1055).
                uint8_t at = west ? 2 : 1;
                if (strstr(name, "_01")) {
                    float gx = west ? -23.0f : 21.0f;
                    sec[9] = at, sec[92] = at;
                    memcpy(sec + 44, &gx, 4);
                } else if (strstr(name, "_00")) {
                    float gx[2] = {west ? 37.0f : -39.0f, 0.0f};
                    sec[9] = at, sec[92] = at;
                    memcpy(sec + 44, gx, 8);
                }
            } else if (!strncmp(name, "Nt_KeyTex", 9) && strstr(name, "_01")) {
                float kx[2] = {west ? 60.0f : -60.0f, 0.0f};
                memcpy(sec + 44, kx, 8);
            } else if (!strncmp(name, "N_Capture", 9)) {
                float cx[2] = {k_act_xy[act][0] + (west ? -60.0f : 60.0f), k_act_xy[act][1]};
                memcpy(sec + 44, cx, 8);
            } else if (!strncmp(name, "P_CaptureUse", 12)) {
                int top = depth < 16 ? depth : 16, btn_at = -1;
                for (int d = 0; d < top; d++)
                    if (!strncmp(tree[d].name, "N_Btn", 5)) btn_at = d;
                float up[2] = {0, 0}, xy[2];  // (the panes between the button, or the layout, and this one)
                for (int d = btn_at + 1; d < top; d++) up[0] += tree[d].xy[0], up[1] += tree[d].xy[1];
                memcpy(xy, sec + 44, 8);
                float rel[2] = {xy[0] + up[0], xy[1] + up[1]};  // (from its button, as the game lays it out)
                if (btn_at < 0) rel[0] -= btn0[0], rel[1] -= btn0[1];
                float want[2] = {west ? -fabsf(rel[0]) : fabsf(rel[0]), rel[1]};
                if (btn_at < 0) want[0] += k_act_xy[act][0], want[1] += k_act_xy[act][1];
                float px[2] = {want[0] - up[0], want[1] - up[1]};
                memcpy(sec + 44, px, 8);
            }
        }
        if (sz >= 84 && (!memcmp(sec, "pan1", 4) || !memcmp(sec, "pic1", 4) || !memcmp(sec, "wnd1", 4) ||
                         !memcmp(sec, "txt1", 4) || !memcmp(sec, "prt1", 4) || !memcmp(sec, "bnd1", 4))) {
            memcpy(last_name, sec + 12, 24), last_name[24] = 0;
            memcpy(last_xy, sec + 44, 8);
        }
        w += sz;
        o += sz;
    }
    if (!fonts || w > n + 64) return 0;
    uint32_t total = (uint32_t)w;
    memcpy(out + 0xC, &total, 4);
    return w;
}

// Gameplay > Sharper menus: every BNTX in an archive, its one-channel textures of one level added to the list
// (runtime/nvn/text_upscale.c). BRTI: the header's 0x16 mip count, 0x1c format, 0x24 width and height, 0x70 where the
// table of its levels' data is, from the BNTX's start.
static void menu_tex_bntx(const uint8_t *b, size_t n) {
    for (size_t p = 0x20; p + 0x78 <= n; p += 8) {
        if (memcmp(b + p, "BRTI", 4)) continue;
        uint32_t format = *(const uint32_t *)(b + p + 0x1c), w = *(const uint32_t *)(b + p + 0x24), h = *(const uint32_t *)(b + p + 0x28);
        uint16_t mips = *(const uint16_t *)(b + p + 0x16);
        uint64_t ptrs = *(const uint64_t *)(b + p + 0x70);
        if (mips != 1 || (format >> 8 != 0x1d && format >> 8 != 0x02) || ptrs + 8 > n || w < 16 || h < 16) continue;
        uint64_t at = *(const uint64_t *)(b + ptrs), bytes = (uint64_t)w * h / (format >> 8 == 0x1d ? 2 : 1);
        if (at + bytes <= n) menu_tex_add(b + at, bytes);
    }
}

static void menu_tex_arc(const uint8_t *a, size_t an, int depth) {
    if (an < 0x20 || memcmp(a, "SARC", 4)) return;
    uint32_t cnt = *(const uint16_t *)(a + 0x1A), dd = *(const uint32_t *)(a + 0xC);
    for (uint32_t i = 0; i < cnt && 0x20 + (i + 1) * 16 <= an; i++) {
        uint32_t s = *(const uint32_t *)(a + 0x20 + i * 16 + 8), e = *(const uint32_t *)(a + 0x20 + i * 16 + 12);
        if (e <= s || dd + e > an || e - s < 8) continue;
        const uint8_t *f = a + dd + s;
        if (!memcmp(f, "BNTX", 4)) menu_tex_bntx(f, e - s);
        else if (depth < 3 && !memcmp(f, "SARC", 4)) menu_tex_arc(f, e - s, depth + 1);
        else if (depth < 3 && !memcmp(f, "Yaz0", 4)) {
            size_t un = 0;
            uint8_t *u = yaz0_unpack(f, e - s, &un);
            if (u) menu_tex_arc(u, un, depth + 1);
            free(u);
        }
    }
}

static void menu_tex_scan(void) {
    static bool done;
    if (done || !g_settings.sharper_menus || R != &images[0]) return;
    done = true;
    for (int k = 0; k < R->rom_nfiles; k++) {
        const char *path = R->rom_files[k].path;
        // (most of the menus' art is in the boot pack, the rest in Layout/)
        if (strcmp(path, "Pack/Bootup.pack") && (strncmp(path, "Layout/", 7) || !strstr(path, ".sblarc"))) continue;
        size_t zn = R->rom_files[k].size, an = 0;
        uint8_t *z = malloc(zn), *arc = NULL;
        if (z && romfs_image_pread(R->img, z, zn, R->rom_files[k].off) == (ssize_t)zn) {
            if (!memcmp(z, "SARC", 4)) menu_tex_arc(z, zn, 0);
            else if ((arc = yaz0_unpack(z, zn, &an))) menu_tex_arc(arc, an, 0);
        }
        free(z);
        free(arc);
    }
    LOG("[fs] sharper menus: %d textures found\n", menu_tex_count());
}

// Gameplay > Sharper text: the font sheets in the game's own archives, so that their textures can be told from others
// (runtime/nvn/text_upscale.c). External_00 is left out: glyphs.c redraws those, and Ancient_00's sheet is too small.
static void text_sheets_archive(const char *path, const uint8_t *arc, size_t an, bool overlay) {
    static const char *const fonts[] = {"Normal_00.bffnt", "NormalS_00.bffnt", "Caption_00.bffnt", "Special_00.bffnt"};
    static const int kinds[] = {TEXT_FONT_NORMAL, TEXT_FONT_OUTLINE, TEXT_FONT_CAPTION, TEXT_FONT_OTHER};
    for (size_t i = 0; arc && i < sizeof fonts / sizeof *fonts; i++) {
        uint32_t doff, s, e;
        if (sarc_find(arc, an, fonts[i], &doff, &s, &e) < 0 || e - s < 0x40) continue;
        const uint8_t *f = arc + doff + s;
        size_t n = e - s, p = *(const uint16_t *)(f + 6);
        while (p + 32 <= n) {  // (FFNT sections: TGLP holds the sheets)
            uint32_t size = *(const uint32_t *)(f + p + 4);
            if (!memcmp(f + p, "TGLP", 4)) {  // (its sheets: the layers of one texture in a BNTX, texels after "BRTD")
                size_t off = *(const uint32_t *)(f + p + 28), format = *(const uint16_t *)(f + p + 18);
                uint32_t w = *(const uint16_t *)(f + p + 24), h = *(const uint16_t *)(f + p + 26);
                if (overlay && (!w || !h || off >= n || !f[p + 8] || !f[p + 9] ||
                    (uint32_t)*(const uint16_t *)(f + p + 20) * (f[p + 8] + 1) > w ||
                    (uint32_t)*(const uint16_t *)(f + p + 22) * (f[p + 9] + 1) > h)) break;
                uint64_t bytes = (uint64_t)w * h / (format == 8 ? 1 : 2);  // (8: R8, 12: BC4)
                for (size_t a = off; a + 0x10 + bytes <= n && a < off + 0x2000; a += 4)
                    if (!memcmp(f + a, "BRTD", 4)) {
                        if (overlay && text_sheet_known(f + a + 0x10, bytes)) break;
                        // (its cells: f[p + 8], f[p + 9] in size; cols and rows at p + 20, p + 22)
                        TextSheetInfo *info = calloc(1, sizeof *info);
                        if (info) {
                            *info = (TextSheetInfo){kinds[i], f[p + 8], f[p + 9], *(const uint16_t *)(f + p + 20),
                                                    *(const uint16_t *)(f + p + 22)};
                            snprintf(info->name, sizeof info->name, "%.20s/%s", path + 5, fonts[i]);
                        }
                        text_sheet_add(f + a + 0x10, bytes, info);
                        break;
                    }
                break;
            }
            if (size < 8 || (overlay && size > n - p)) break;
            p += size;
        }
    }
}

static void text_sheets_scan(void) {
    static bool done;
    if (done || !g_settings.sharper_text || R != &images[0]) return;
    done = true;
    for (int k = 0; k < R->rom_nfiles; k++) {
        const char *path = R->rom_files[k].path;
        if (strncmp(path, "Font/Font_", 10) || !strstr(path, ".sbfarc")) continue;
        size_t zn = R->rom_files[k].size, an = 0;
        uint8_t *z = malloc(zn), *arc = NULL;
        if (romfs_image_pread(R->img, z, zn, R->rom_files[k].off) == (ssize_t)zn) arc = yaz0_unpack(z, zn, &an);
        text_sheets_archive(path, arc, an, false);
        free(z);
        free(arc);
    }
    LOG("[fs] sharper text: %d font sheets found\n", text_sheet_count());
}

// The title screen's footer, Layout/Title.sblarc in Pack/Title.pack: a line for the mods, "Mods installed N" (the mods this
// run loaded, runtime/mods.c), under "DLC Ver.3.0" and above the copyright. Title_00.bflyt gets T_Mods_00, a copy of
// T_AoCVersion_00 (its font, colour, size and right edge) shown where that line was (y -303), and the DLC line moves up a
// line (-283). Title_00_VerType.bflan, which puts the version line above the DLC line when there is DLC, puts it a line
// higher too (-283 without DLC, -263 with it). The archive grows by the new pane: its ResourceSizeTable entry grows too.
//
// The same pass adds the title menu's Achievements button (PR #236, by byluki). The menu has seven button parts,
// Pa_SaveFile_00..05 and Pa_SaveFileHardMode_00, all in use with the downloadable content; an eighth, Pa_SaveFile_06 (a
// copy of Pa_SaveFile_05, 40 down), reads Achievements in the menu language: its three text boxes hold it, as the game
// sets the texts of the seven it knows only. The game makes its button like the others' (runtime/ui/game_options.mm
// puts it above Options and has it open the Achievements page). ach: its text (UTF-16), NULL or SAVAGEWIND_NO_TITLE_ACH:
// none.
#define TITLE_FOOTER_UP 20.0f  // (the footer's line height: the version line's own step in Title_00_VerType)
#define TITLE_ACH_PART "Pa_SaveFile_06"

// The Achievements part: a copy of Pa_SaveFile_05's prt1 section s (sz bytes) at c, its texts ach (an UTF-16 units).
// False if the part isn't as expected (c is left to be written over).
static bool title_ach_part(const uint8_t *s, uint32_t sz, uint8_t *c, const uint16_t *ach, int an) {
    memcpy(c, s, sz);
    memset(c + 0xC, 0, 24);
    memcpy(c + 0xC, TITLE_ACH_PART, sizeof TITLE_ACH_PART - 1);
    float y;
    memcpy(&y, c + 0x30, 4);
    y -= 40;
    memcpy(c + 0x30, &y, 4);
    int added = 0;  // (its text boxes: property overrides, txt1 sections in the part, each with its text at [+0x64], a
                    //  buffer of [+0x54] bytes, [+0x56] in use)
    for (uint32_t t = 0x60; t + 0x68 <= sz; t++) {
        if (memcmp(c + t, "txt1", 4)) continue;
        uint32_t tsz, toff;
        memcpy(&tsz, c + t + 4, 4);
        memcpy(&toff, c + t + 0x64, 4);
        uint16_t cap = c[t + 0x54] | c[t + 0x55] << 8;
        if (t + tsz > sz || toff + cap > tsz || cap < 4) return false;
        int m = an < cap / 2 - 1 ? an : cap / 2 - 1;
        memset(c + t + toff, 0, cap);
        memcpy(c + t + toff, ach, (size_t)m * 2);
        uint16_t used = (uint16_t)((m + 1) * 2);
        memcpy(c + t + 0x56, &used, 2);
        added++;
        t += tsz - 1;
    }
    return added == 3;
}

static size_t title_flyt(const uint8_t *b, size_t n, uint8_t *out, size_t cap, const char *text, const uint16_t *ach,
                         int an, bool *ach_added) {
    if (n < 0x14 || memcmp(b, "FLYT", 4) || b[4] != 0xFF || b[5] != 0xFE) return 0;
    uint16_t hs, ns;
    memcpy(&hs, b + 6, 2), memcpy(&ns, b + 0x10, 2);
    const uint8_t *tmpl = NULL;
    size_t at = hs, o = hs;
    bool after_tw = false, inserted = false;
    int added = 1;  // (sections: the mods line, and the Achievements part)
    *ach_added = false;
    memcpy(out, b, hs);
    for (int i = 0; i < ns; i++) {
        uint32_t sz;
        if (o + 8 > n) return 0;
        memcpy(&sz, b + o + 4, 4);
        if (sz < 8 || o + sz > n || at + sz + 0x100 > cap) return 0;
        const uint8_t *s = b + o;
        if (!memcmp(s, "pae1", 4) && after_tw && tmpl && !inserted) {  // (the new pane: before the group's end)
            size_t len = strlen(text), tb = len * 2 + 2, ns2 = 0xA8 + ((tb + 3) & ~(size_t)3);
            uint8_t *p = out + at;
            memcpy(p, tmpl, 0xA8);
            uint32_t s32 = (uint32_t)ns2, zero = 0;
            uint16_t t16 = (uint16_t)tb;
            float y = -303.0f;
            memcpy(p + 4, &s32, 4);
            p[8] |= 1;  // (shown: the DLC line's starts hidden, the animation shows it)
            memset(p + 0xC, 0, 24);
            memcpy(p + 0xC, "T_Mods_00", 9);
            memcpy(p + 0x30, &y, 4);
            memcpy(p + 0x54, &t16, 2), memcpy(p + 0x56, &t16, 2);
            memcpy(p + 0x80, &zero, 4);  // (no text ID: the text is this one)
            memset(p + 0xA8, 0, ns2 - 0xA8);
            for (size_t k = 0; k < len; k++) p[0xA8 + 2 * k] = (uint8_t)text[k];
            at += ns2;
            inserted = true;
        }
        memcpy(out + at, s, sz);
        if (ach && !*ach_added && !memcmp(s, "prt1", 4) && sz >= 0x2c0 && !strncmp((const char *)s + 0xC, "Pa_SaveFile_05", 24) &&
            at + 2 * (size_t)sz + 0x100 <= cap && title_ach_part(s, sz, out + at + sz, ach, an)) {
            at += sz;
            *ach_added = true, added++;
        }
        if (!memcmp(s, "txt1", 4) && sz >= 0xA8) {
            char name[25] = {0};
            memcpy(name, s + 0xC, 24);
            if (!strcmp(name, "T_AoCVersion_00") || !strcmp(name, "T_AoCVersion_00_TW")) {
                float y;
                memcpy(&y, s + 0x30, 4);
                y += TITLE_FOOTER_UP;
                memcpy(out + at + 0x30, &y, 4);
                if (!strcmp(name, "T_AoCVersion_00")) tmpl = s;
                else after_tw = true;
            }
        }
        at += sz, o += sz;
    }
    if (!inserted) return 0;
    uint32_t total = (uint32_t)at;
    uint16_t ns3 = (uint16_t)(ns + added);
    memcpy(out + 0xC, &total, 4);
    memcpy(out + 0x10, &ns3, 2);
    return at;
}

static bool title_flan(uint8_t *b, size_t n) {  // the version line's two places, a line higher (in place)
    float from[2] = {-283.0f, -303.0f}, to[2] = {-283.0f + TITLE_FOOTER_UP, -303.0f + TITLE_FOOTER_UP};
    for (int k = 0; k < 2; k++) {  // (-283 first: -303 becomes -283)
        uint8_t *hit = NULL;
        int count = 0;
        for (size_t i = 0; i + 4 <= n; i += 4)
            if (!memcmp(b + i, &from[k], 4)) hit = b + i, count++;
        if (count != 1) return false;
        memcpy(hit, &to[k], 4);
    }
    return true;
}

static void title_footer_patch(const uint8_t *fmeta, uint64_t foff, uint64_t fsz) {
    static const char pack_path[] = "Pack/Title.pack";
    int k = 0;
    while (k < R->rom_nfiles && strcmp(R->rom_files[k].path, pack_path)) k++;
    char host[1200];
    if (k == R->rom_nfiles || getenv("SAVAGEWIND_NO_TITLE_FOOTER")) return;
    if (mods_find_file(R->ov_sub, pack_path, host, sizeof host, NULL, 0)) {
        LOG("[fs] title footer: a mod replaces %s, left as it is\n", pack_path);
        return;
    }
    char text[48];
    snprintf(text, sizeof text, "Mods installed %d", mods_session_mod_count());
    uint16_t ach[16];
    int ach_n = 0;
    if (g_settings.achievements && !getenv("SAVAGEWIND_NO_TITLE_ACH")) {  // (none while they are off; UTF-8 to UTF-16: the Basic Multilingual Plane)
        extern const char *rt_tr(const char *en);  // (runtime/ui/game_options.mm)
        for (const unsigned char *q = (const unsigned char *)rt_tr("Achievements"); *q && ach_n < 16;) {
            uint32_t ch = *q++;
            int more = ch >= 0xE0 ? 2 : ch >= 0xC0 ? 1 : 0;
            if (more) ch &= more == 2 ? 0x0F : 0x1F;
            for (; more && (*q & 0xC0) == 0x80; more--) ch = ch << 6 | (*q++ & 0x3F);
            ach[ach_n++] = (uint16_t)ch;
        }
    }
    bool ach_added = false;
    size_t pn = R->rom_files[k].size, an = 0, zn = 0, nn = 0;
    uint8_t *pack = malloc(pn), *arc = NULL, *arc2 = NULL, *z2 = NULL;
    uint32_t pdoff, ps, pe, adoff, ls, le, ms, me;
    int node = -1, li = -1, mi = -1;
    const char *why = NULL;
    if (romfs_image_pread(R->img, pack, pn, R->rom_files[k].off) == (ssize_t)pn)
        node = sarc_find(pack, pn, "Layout/Title.sblarc", &pdoff, &ps, &pe);
    if (node >= 0) arc = yaz0_unpack(pack + pdoff + ps, pe - ps, &an);
    if (arc) {
        li = sarc_find(arc, an, "blyt/Title_00.bflyt", &adoff, &ls, &le);
        mi = sarc_find(arc, an, "anim/Title_00_VerType.bflan", &adoff, &ms, &me);
    }
    if (node < 0 || !arc) why = "no Layout/Title.sblarc";
    else if (li < 0 || mi < 0) why = "its layout or animation not found";
    if (!why) {
        size_t cap = an + 0x80 + 2 * (le - ls) + 0x400;  // (the archive, then the layout again with the new panes)
        arc2 = calloc(1, cap);
        memcpy(arc2, arc, an);
        nn = (an + 0x7F) & ~(size_t)0x7F;  // (the new layout at the end, as the archive aligns its files)
        size_t ln = title_flyt(arc + adoff + ls, le - ls, arc2 + nn, cap - nn, text, ach_n ? ach : NULL, ach_n, &ach_added);
        if (!ln) why = "the layout isn't as expected";
        else if (!title_flan(arc2 + adoff + ms, me - ms)) why = "the animation isn't as expected";
        else {
            uint32_t s = (uint32_t)(nn - adoff), e = (uint32_t)(nn - adoff + ln), total = (uint32_t)(nn + ln);
            memcpy(arc2 + 0x20 + li * 16 + 8, &s, 4);
            memcpy(arc2 + 0x20 + li * 16 + 12, &e, 4);
            nn += ln;
            memcpy(arc2 + 8, &total, 4);
        }
    }
    if (why) {
        LOG("[fs] title footer: %s, left as it is\n", why);
        free(pack), free(arc), free(arc2);
        return;
    }
    z2 = yaz0_pack(arc2, nn, pack + pdoff + ps, &zn);
    uint64_t old = pe - ps, delta = zn > old ? (zn - old + 0x1FFF) & ~0x1FFFull : 0;
    size_t qn = pn + delta;
    free(R->title_pack);
    R->title_pack = calloc(1, qn);
    memcpy(R->title_pack, pack, pdoff + ps);
    memcpy(R->title_pack + pdoff + ps, z2, zn);
    memcpy(R->title_pack + pdoff + pe + delta, pack + pdoff + pe, pn - pdoff - pe);
    uint32_t cnt = pack[0x1A] | pack[0x1B] << 8, ne = (uint32_t)(ps + zn), q32 = (uint32_t)qn;
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t s, e;
        memcpy(&s, R->title_pack + 0x20 + i * 16 + 8, 4);
        memcpy(&e, R->title_pack + 0x20 + i * 16 + 12, 4);
        if (i == (uint32_t)node) { memcpy(R->title_pack + 0x20 + i * 16 + 12, &ne, 4); continue; }
        if (s >= pe) s += (uint32_t)delta, e += (uint32_t)delta;
        memcpy(R->title_pack + 0x20 + i * 16 + 8, &s, 4);
        memcpy(R->title_pack + 0x20 + i * 16 + 12, &e, 4);
    }
    memcpy(R->title_pack + 8, &q32, 4);
    free(pack), free(arc), free(arc2), free(z2);
    meta_copy(fmeta, foff, fsz);
    uint64_t rel = R->ov_end - R->rom_data_off, size = qn;
    memcpy(R->ov_meta + R->rom_files[k].meta + 8, &rel, 8);
    memcpy(R->ov_meta + R->rom_files[k].meta + 0x10, &size, 8);
    if (R->ov_n == R->ov_cap) { R->ov_cap = R->ov_cap ? R->ov_cap * 2 : 256; R->ov = realloc(R->ov, sizeof *R->ov * R->ov_cap); }
    R->ov[R->ov_n++] = (Overlay){R->ov_end, size, NULL, -1, R->title_pack};
    R->ov_end = (R->ov_end + size + 0xF) & ~0xFull;
    R->grown = realloc(R->grown, sizeof *R->grown * (R->ngrown + 1));
    R->grown[R->ngrown++] = (GrownFile){"Layout/Title.blarc", nn - an};
    if (delta) {  // (the pack too, when a mod's ResourceSizeTable has an entry for it)
        R->grown = realloc(R->grown, sizeof *R->grown * (R->ngrown + 1));
        R->grown[R->ngrown++] = (GrownFile){pack_path, delta};
    }
    LOG("[fs] title footer: \"%s\" under the DLC line%s (archive %zu -> %zu bytes)\n", text,
        ach_added ? ", Achievements button (" TITLE_ACH_PART ")" : ach_n ? ", no Achievements button (Pa_SaveFile_05 not as expected)" : "",
        an, nn);
}

// A button pack made for the Wii U (Home > Better controllers: Proofeek's Ultimate Xbox / PS5 UI) brings its
// controller's drawing for the Controls page as the Wii U's page: PaAllControllerTips_00 (the GamePad's), with its own
// pictures (GamePadIllust_00/01) and the lines drawn to them. The Switch game shows PaAllControllerTipsNN_00, which the
// pack leaves as the game's: its drawing never showed, and the device's drawing (hw_illust.c) came with the Switch's
// lines, which the pack's own Bootup.pack keeps from being moved. The NN page becomes the pack's Wii U page (its
// titles in every language, the animations the NN page's), at the end of the archive as the HUD letters' layouts, the
// archive recompressed into the mod's Bootup.pack, served from memory. Returns true when it did.
static bool controls_page_from_pack(const char *host, int k, const uint8_t *fmeta, uint64_t foff, uint64_t fsz) {
    FILE *f = fopen(host, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long fl = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fl < 0x20 || fl > 128l * 1024 * 1024) { fclose(f); return false; }
    size_t pn = (size_t)fl, an = 0, nn = 0, zn = 0;
    uint8_t *pack = malloc(pn), *arc = NULL, *arc2 = NULL, *z2 = NULL;
    bool got = pack && fread(pack, 1, pn, f) == pn;
    fclose(f);
    uint32_t pdoff, ps, pe, adoff, s0, e0;
    int node = got ? sarc_find(pack, pn, "Layout/Common.sblarc", &pdoff, &ps, &pe) : -1;
    if (node >= 0) arc = yaz0_unpack(pack + pdoff + ps, pe - ps, &an);
    if (!arc || sarc_find(arc, an, "blyt/PaAllControllerTips_00.bflyt", &adoff, &s0, &e0) < 0) {
        free(pack), free(arc);
        return false;
    }
    uint32_t ns, ne0;
    int li = sarc_find(arc, an, "blyt/PaAllControllerTipsNN_00.bflyt", &adoff, &ns, &ne0);
    const uint8_t *wu = arc + adoff + s0;
    size_t at = (an + 0x7F) & ~(size_t)0x7F, ln = e0 - s0;
    if (li < 0 || ln < 0x14 || memcmp(wu, "FLYT", 4) || wu[4] != 0xFF || wu[5] != 0xFE) {
        LOG("[fs] Controls page: the button pack's Wii U page isn't as expected, the Switch's stays\n");
        free(pack), free(arc);
        return false;
    }
    arc2 = malloc(at + ln);
    memcpy(arc2, arc, an);
    memset(arc2 + an, 0, at - an);
    memcpy(arc2 + at, wu, ln);
    nn = at + ln;
    uint32_t s = (uint32_t)(at - adoff), e = (uint32_t)(nn - adoff);
    memcpy(arc2 + 0x20 + li * 16 + 8, &s, 4);
    memcpy(arc2 + 0x20 + li * 16 + 12, &e, 4);
    uint32_t total = (uint32_t)nn;
    memcpy(arc2 + 8, &total, 4);
    z2 = yaz0_pack(arc2, nn, pack + pdoff + ps, &zn);
    uint64_t old = pe - ps, delta = zn > old ? (zn - old + 0x1FFF) & ~0x1FFFull : 0;
    size_t qn = pn + delta;
    free(R->hud_pack);
    R->hud_pack = calloc(1, qn);
    R->hud_pack_size = qn;
    memcpy(R->hud_pack, pack, pdoff + ps);
    memcpy(R->hud_pack + pdoff + ps, z2, zn);
    memcpy(R->hud_pack + pdoff + pe + delta, pack + pdoff + pe, pn - pdoff - pe);
    uint32_t cnt = pack[0x1A] | pack[0x1B] << 8, ne = (uint32_t)(ps + zn), q32 = (uint32_t)qn;
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t s, e;
        memcpy(&s, R->hud_pack + 0x20 + i * 16 + 8, 4);
        memcpy(&e, R->hud_pack + 0x20 + i * 16 + 12, 4);
        if (i == (uint32_t)node) { memcpy(R->hud_pack + 0x20 + i * 16 + 12, &ne, 4); continue; }
        if (s >= pe) s += (uint32_t)delta, e += (uint32_t)delta;
        memcpy(R->hud_pack + 0x20 + i * 16 + 8, &s, 4);
        memcpy(R->hud_pack + 0x20 + i * 16 + 12, &e, 4);
    }
    memcpy(R->hud_pack + 8, &q32, 4);
    free(pack), free(arc), free(arc2), free(z2);
    meta_copy(fmeta, foff, fsz);
    uint64_t rel = R->ov_end - R->rom_data_off, size = qn;
    memcpy(R->ov_meta + R->rom_files[k].meta + 8, &rel, 8);
    memcpy(R->ov_meta + R->rom_files[k].meta + 0x10, &size, 8);
    if (R->ov_n == R->ov_cap) { R->ov_cap = R->ov_cap ? R->ov_cap * 2 : 256; R->ov = realloc(R->ov, sizeof *R->ov * R->ov_cap); }
    R->ov[R->ov_n++] = (Overlay){R->ov_end, size, NULL, -1, R->hud_pack};
    R->ov_end = (R->ov_end + size + 0xF) & ~0xFull;
    R->grown = realloc(R->grown, sizeof *R->grown * (R->ngrown + 1));
    R->grown[R->ngrown++] = (GrownFile){"Layout/Common.blarc", nn - an};
    if (delta) {  // (the pack too: a mod's ResourceSizeTable holds its Bootup.pack to its size)
        R->grown = realloc(R->grown, sizeof *R->grown * (R->ngrown + 1));
        R->grown[R->ngrown++] = (GrownFile){"Pack/Bootup.pack", delta};
    }
    LOG("[fs] Controls page: the button pack's own drawing and lines (its Wii U page, archive %zu -> %zu bytes)\n", an, nn);
    return true;
}

static const char *const k_hud_layouts[4] = {"blyt/PaDoCommandA_00.bflyt", "blyt/PaDoCommandB_00.bflyt",
                                             "blyt/PaDoCommandX_00.bflyt", "blyt/PaDoCommandY_00.bflyt"};

// A texture of a BNTX by its name: what describes it (BRTI) and its data
static bool bntx_find(const uint8_t *b, size_t n, const char *name, const uint8_t **brti, const uint8_t **data, uint32_t *size) {
    size_t nl = strlen(name);
    for (size_t p = 0x20; p + 0x78 <= n; p += 8) {
        if (memcmp(b + p, "BRTI", 4)) continue;
        uint64_t at, ptrs, d;
        memcpy(&at, b + p + 0x60, 8), memcpy(&ptrs, b + p + 0x70, 8);
        if (at > n || n - at < 2 + nl + 1 || (size_t)(b[at] | b[at + 1] << 8) != nl || memcmp(b + at + 2, name, nl)) continue;
        if (ptrs > n || n - ptrs < 8) return false;
        memcpy(&d, b + ptrs, 8), memcpy(size, b + p + 0x50, 4);
        if (!*size || d > n || n - d < *size) return false;
        *brti = b + p, *data = b + d;
        return true;
    }
    return false;
}

// Why a mod's Layout/Common.sblarc keeps its HUD buttons as they are, or NULL: they go where button_layout says only
// with one chosen by hand, and only if the four letters' pictures and layouts are the game's, byte for byte (a mod with
// buttons of its own may have them for another place)
static const char *hud_mod_keeps(const uint8_t *game, size_t gn, const uint8_t *mod, size_t mn) {
    if (g_settings.button_layout <= BUTTON_LAYOUT_AUTO || g_settings.button_layout >= BUTTON_LAYOUT_COUNT) return "button_layout is auto";
    uint32_t gd, gs, ge, md, ms, me;
    for (int i = 0; i < 4; i++)
        if (sarc_find(game, gn, k_hud_layouts[i], &gd, &gs, &ge) < 0 || sarc_find(mod, mn, k_hud_layouts[i], &md, &ms, &me) < 0 ||
            ge - gs != me - ms || memcmp(game + gd + gs, mod + md + ms, ge - gs))
            return "its button layouts are its own";
    if (sarc_find(game, gn, "timg/__Combined.bntx", &gd, &gs, &ge) < 0 || sarc_find(mod, mn, "timg/__Combined.bntx", &md, &ms, &me) < 0)
        return "its pictures weren't found";
    static const char *const pictures[4] = {"Nt_KeyTexA_00^d", "Nt_KeyTexB_00^d", "Nt_KeyTexX_00^d", "Nt_KeyTexY_00^d"};
    for (int i = 0; i < 4; i++) {
        const uint8_t *gt, *mt, *gp, *mp;
        uint32_t gz, mz;
        if (!bntx_find(game + gd + gs, ge - gs, pictures[i], &gt, &gp, &gz) || !bntx_find(mod + md + ms, me - ms, pictures[i], &mt, &mp, &mz))
            return "its letters' pictures weren't found";
        // (0x10 to 0x5C: format, size, mips and channels, no pointers)
        if (gz != mz || memcmp(gt + 0x10, mt + 0x10, 0x4C) || memcmp(gp, mp, gz)) return "its letters' pictures are its own";
    }
    return NULL;
}

static uint8_t *file_read(const char *host, size_t max, size_t *n) {
    FILE *f = fopen(host, "rb");
    if (!f) return NULL;
    long fl = fseek(f, 0, SEEK_END) ? -1 : ftell(f);
    uint8_t *b = fl > 0 && (size_t)fl <= max && !fseek(f, 0, SEEK_SET) ? malloc((size_t)fl) : NULL;
    if (b && fread(b, 1, (size_t)fl, f) != (size_t)fl) free(b), b = NULL;
    fclose(f);
    if (b) *n = (size_t)fl;
    return b;
}

static void hud_letters_patch(const uint8_t *fmeta, uint64_t foff, uint64_t fsz) {
    static const char pack_path[] = "Pack/Bootup.pack";
    int k = 0;
    while (k < R->rom_nfiles && strcmp(R->rom_files[k].path, pack_path)) k++;
    char host[1200];
    if (k == R->rom_nfiles) return;
    const bool mod = mods_find_file(R->ov_sub, pack_path, host, sizeof host, NULL, 0);
    if (mod) {
        if (R != &images[0]) return;
        inventory_layout_from_overlay(host);
        if (controls_page_from_pack(host, k, fmeta, foff, fsz) || g_settings.button_layout == BUTTON_LAYOUT_AUTO) return;
    }
    uint64_t t0 = plat_now_ns();
    size_t pn = R->rom_files[k].size, zn = 0, an = 0, nn = 0;
    uint8_t *pack = malloc(pn), *arc = NULL, *arc2 = NULL, *z2 = NULL;
    uint32_t pdoff, ps, pe, adoff, as, ae;
    int node = -1, panes = 0;
    if (romfs_image_pread(R->img, pack, pn, R->rom_files[k].off) == (ssize_t)pn)
        node = sarc_find(pack, pn, "Layout/Common.sblarc", &pdoff, &ps, &pe);
    if (node >= 0) arc = yaz0_unpack(pack + pdoff + ps, pe - ps, &an);
    if (R == &images[0] && arc && !mod) inventory_layout_from_common(arc, an);
    if (mod && arc) {  // (from here on the pack is the mod's)
        size_t mpn = 0, man = 0;
        uint8_t *mpack = file_read(host, 128u << 20, &mpn), *marc = NULL;
        node = mpack ? sarc_find(mpack, mpn, "Layout/Common.sblarc", &pdoff, &ps, &pe) : -1;
        if (node >= 0) marc = yaz0_unpack(mpack + pdoff + ps, pe - ps, &man);
        const char *keeps = marc ? hud_mod_keeps(arc, an, marc, man) : "no Layout/Common.sblarc in it";
        free(pack), free(arc);
        pack = mpack, pn = mpn, arc = marc, an = man;
        if (keeps) {
            LOG("[fs] HUD buttons: a mod's %s, left where they are (%s)\n", pack_path, keeps);
            free(pack), free(arc);
            return;
        }
    }
    if (getenv("SAVAGEWIND_NO_HUD_LETTERS")) { free(pack), free(arc); return; }
    const char *why = node < 0 ? "no Layout/Common.sblarc" : !arc ? "archive not readable" : NULL;
    int pos[4];
    glyphs_hud_positions(pos);
    if (!why) {
        arc2 = malloc(an + 4 * (0x80 + 0x2000));
        memcpy(arc2, arc, an);
        nn = an;
        for (int i = 0; i < 4 && !why; i++) {
            int li = sarc_find(arc, an, k_hud_layouts[i], &adoff, &as, &ae);
            if (li < 0 || ae - as > 0x2000 - 64) { why = "layout not found"; break; }
            size_t at = (nn + 0x7F) & ~(size_t)0x7F;
            memset(arc2 + nn, 0, at - nn);
            nn = at;
            size_t ln = hud_letters_flyt(arc + adoff + as, ae - as, arc2 + nn, i, pos, &panes);
            if (!ln) { why = "layout not as expected"; break; }
            uint32_t s = (uint32_t)(nn - adoff), e = (uint32_t)(nn - adoff + ln);
            memcpy(arc2 + 0x20 + li * 16 + 8, &s, 4);
            memcpy(arc2 + 0x20 + li * 16 + 12, &e, 4);
            nn += ln;
        }
    }
    if (!why && panes != 12) why = "letters not as expected";
    if (arc && !why && !mod) {  // the Controls page's lines and the tips' marks to the device's buttons (runtime/nvn/hw_illust.c)
        static const char *const lay[] = {"blyt/PaAllControllerTipsNN_00.bflyt", "blyt/PaMessageTipsDrcImageNN_00.bflyt"};
        int dev = glyphs_console();
        for (int i = dev >= 0 ? 0 : 1; i < 2; i++) {  // (HW_LAYOUT_CONTROLS, _TIPS; the Switch's: the tips' face marks)
            int li = sarc_find(arc, an, lay[i], &adoff, &as, &ae);
            int moved = li >= 0 ? hw_illust_layout(dev, i, arc2 + adoff + as, ae - as, pos) : 0;
            if (dev >= 0 || moved)
                LOG("[fs] %s: %d panes moved to device %d's buttons%s\n", i ? "Tips" : "Controls page", moved, dev,
                    moved ? "" : " (layout not as expected)");
        }
    }
    if (why) {
        LOG("[fs] HUD letters: %s, the game's letters stay\n", why);
        free(pack), free(arc), free(arc2);
        return;
    }
    uint32_t total = (uint32_t)nn;
    memcpy(arc2 + 8, &total, 4);
    z2 = yaz0_pack(arc2, nn, pack + pdoff + ps, &zn);
    // the pack: the new archive where the old one was, what follows moved by delta (a multiple of 0x2000)
    uint64_t old = pe - ps, delta = zn > old ? (zn - old + 0x1FFF) & ~0x1FFFull : 0;
    size_t qn = pn + delta;
    free(R->hud_pack);
    R->hud_pack = calloc(1, qn);
    R->hud_pack_size = qn;
    memcpy(R->hud_pack, pack, pdoff + ps);
    memcpy(R->hud_pack + pdoff + ps, z2, zn);
    memcpy(R->hud_pack + pdoff + pe + delta, pack + pdoff + pe, pn - pdoff - pe);
    uint32_t cnt = pack[0x1A] | pack[0x1B] << 8, ne = (uint32_t)(ps + zn), q32 = (uint32_t)qn;
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t s, e;
        memcpy(&s, R->hud_pack + 0x20 + i * 16 + 8, 4);
        memcpy(&e, R->hud_pack + 0x20 + i * 16 + 12, 4);
        if (i == (uint32_t)node) { memcpy(R->hud_pack + 0x20 + i * 16 + 12, &ne, 4); continue; }
        if (s >= pe) s += (uint32_t)delta, e += (uint32_t)delta;
        memcpy(R->hud_pack + 0x20 + i * 16 + 8, &s, 4);
        memcpy(R->hud_pack + 0x20 + i * 16 + 12, &e, 4);
    }
    memcpy(R->hud_pack + 8, &q32, 4);
    free(pack), free(arc), free(arc2), free(z2);
    meta_copy(fmeta, foff, fsz);
    uint64_t rel = R->ov_end - R->rom_data_off, size = qn;
    memcpy(R->ov_meta + R->rom_files[k].meta + 8, &rel, 8);
    memcpy(R->ov_meta + R->rom_files[k].meta + 0x10, &size, 8);
    if (R->ov_n == R->ov_cap) { R->ov_cap = R->ov_cap ? R->ov_cap * 2 : 256; R->ov = realloc(R->ov, sizeof *R->ov * R->ov_cap); }
    R->ov[R->ov_n++] = (Overlay){R->ov_end, size, NULL, -1, R->hud_pack};
    R->ov_end = (R->ov_end + size + 0xF) & ~0xFull;
    R->grown = realloc(R->grown, sizeof *R->grown * (R->ngrown + 1));
    R->grown[R->ngrown++] = (GrownFile){"Layout/Common.blarc", nn - an};
    if (delta) {  // (the pack too: a mod's ResourceSizeTable holds its Bootup.pack to its size, and the pack no longer fit)
        R->grown = realloc(R->grown, sizeof *R->grown * (R->ngrown + 1));
        R->grown[R->ngrown++] = (GrownFile){"Pack/Bootup.pack", delta};
    }
    glyphs_hud_positions_built(pos);
    LOG("[fs] HUD letters: %d button letters%s use the icon font (archive %zu -> %zu bytes, pack +%llu KB, %.0f ms)\n",
        panes, mod ? " of a mod's Pack/Bootup.pack" : "", (size_t)old, zn, (unsigned long long)(delta >> 10), (plat_now_ns() - t0) / 1e6);
}

// The HUD diamond's letters are spare cells of the icon font (glyphs_letter_code): the power button, an arrow and two
// empty squares, narrower than a letter or with no advance at all, so the letters drawn into them came out clipped and
// off centre. Each font archive (Font/Font_*.sbfarc, Yaz0 over SARC) with External_00.bffnt gets those cells' widths
// (CWDH: left, glyph width, advance) set to the letters'; same size unpacked, so the ResourceSizeTable stays.
// A mod's own External_00 (a button pack, Home > Better controllers): glyphs.c learns its sheet so that its icons follow
// the bindings too
static void font_pack_note(const char *host, const char *path) {
    FILE *fp = fopen(host, "rb");
    if (!fp) return;
    uint8_t *z = NULL, *arc = NULL;
    size_t zn = 0, an = 0;
    if (!fseek(fp, 0, SEEK_END)) {
        long n = ftell(fp);
        if (n > 16 && n < (64l << 20) && !fseek(fp, 0, SEEK_SET) && (z = malloc((size_t)n)) && fread(z, 1, (size_t)n, fp) == (size_t)n)
            zn = (size_t)n;
    }
    fclose(fp);
    if (zn && !memcmp(z, "Yaz0", 4)) arc = yaz0_unpack(z, zn, &an);
    uint32_t doff, s, e;
    if (arc && sarc_find(arc, an, "External_00.bffnt", &doff, &s, &e) >= 0 && e > s && doff + e <= an)
        glyphs_pack_font(arc + doff + s, e - s);
    // The stock scan runs only once per process. Learn the translation's different sheet hashes
    // even when Arabic was first selected on an in-place restart.
    if (arc && g_settings.sharper_text && language_arabic() && !strcmp(path, "Font/Font_US.sbfarc"))
        text_sheets_archive(path, arc, an, true);
    free(z), free(arc);
}

static void font_widths_patch(const uint8_t *fmeta, uint64_t foff, uint64_t fsz) {
    if (R == &images[0]) glyphs_pack_font(NULL, 0);
    for (int k = 0; R == &images[0] && k < R->rom_nfiles; k++) {
        const char *p = R->rom_files[k].path;
        size_t pl = strlen(p);
        char host[1200];
        if (!strncmp(p, "Font/Font_", 10) && pl >= 7 && !strcmp(p + pl - 7, ".sbfarc") &&
            mods_find_file(R->ov_sub, p, host, sizeof host, NULL, 0))
            font_pack_note(host, p);
    }
    if (getenv("SAVAGEWIND_NO_HUD_LETTERS")) return;
    int done = 0, nf = 0, mods = 0;
    for (int k = 0; k < R->rom_nfiles && nf < 8; k++) {
        const char *p = R->rom_files[k].path;
        size_t pl = strlen(p);
        if (strncmp(p, "Font/Font_", 10) || pl < 7 || strcmp(p + pl - 7, ".sbfarc")) continue;
        char host[1200];
        // (a mod's own font, a translation's: its copy gets the widths. Left as it was, the dim B and Y were drawn from
        // those cells' own places, off centre and over the A, #1799)
        bool mod = mods_find_file(R->ov_sub, p, host, sizeof host, NULL, 0);
        FILE *hf = mod ? fopen(host, "rb") : NULL;
        long hn = hf && !fseek(hf, 0, SEEK_END) ? ftell(hf) : -1;
        size_t zn = mod ? (hn > 0 ? (size_t)hn : 0) : R->rom_files[k].size, an = 0, outn = 0;
        if (zn < 16 || zn > (64u << 20)) { if (hf) fclose(hf); continue; }
        uint8_t *z = malloc(zn), *arc = NULL, *out = NULL;
        bool got = z && (mod ? !fseek(hf, 0, SEEK_SET) && fread(z, 1, zn, hf) == zn
                             : romfs_image_pread(R->img, z, zn, R->rom_files[k].off) == (ssize_t)zn);
        if (hf) fclose(hf);
        if (got && !memcmp(z, "Yaz0", 4)) arc = yaz0_unpack(z, zn, &an);
        uint32_t doff, s, e;
        bool changed = false;
        if (arc && sarc_find(arc, an, "External_00.bffnt", &doff, &s, &e) >= 0 && e > s && doff + e <= an) {
            uint8_t *f = arc + doff + s;
            size_t n = e - s;
            for (size_t o = 0x14; o + 0x10 <= n; ) {  // (FFNT: the sections follow its 0x14-byte header)
                uint32_t sz;
                memcpy(&sz, f + o + 4, 4);
                if (sz < 8 || o + sz > n) break;
                if (!memcmp(f + o, "CWDH", 4)) {
                    uint16_t lo = f[o + 8] | f[o + 9] << 8, hi = f[o + 10] | f[o + 11] << 8;
                    for (int b = 0; b < 4; b++) {
                        int cell = glyphs_letter_index(b), letter = b;  // (A B X Y: glyphs 0-3)
                        if (cell < lo || cell > hi || letter < lo || 0x10 + 3 * (size_t)(cell - lo) + 3 > sz) continue;
                        memcpy(f + o + 0x10 + 3 * (cell - lo), f + o + 0x10 + 3 * (letter - lo), 3);
                        changed = true;
                    }
                    break;
                }
                o += sz;
            }
        }
        if (changed) out = yaz0_pack(arc, an, z, &outn);
        if (out) {
            R->font_arcs[nf++] = out;
            meta_copy(fmeta, foff, fsz);
            uint64_t rel = R->ov_end - R->rom_data_off, size = outn;
            memcpy(R->ov_meta + R->rom_files[k].meta + 8, &rel, 8);
            memcpy(R->ov_meta + R->rom_files[k].meta + 0x10, &size, 8);
            if (R->ov_n == R->ov_cap) { R->ov_cap = R->ov_cap ? R->ov_cap * 2 : 256; R->ov = realloc(R->ov, sizeof *R->ov * R->ov_cap); }
            R->ov[R->ov_n++] = (Overlay){R->ov_end, size, NULL, -1, out};
            R->ov_end = (R->ov_end + size + 0xF) & ~0xFull;
            done++, mods += mod;
        }
        free(z), free(arc);
    }
    if (nf || done) LOG("[fs] HUD letters: %d font archive(s) with the letters' widths (%d of them a mod's)\n", done, mods);
}

// (Savage Wind+) Video > Haze: the air's haze. BOTW's outdoor haze is its atmospheric scattering, set per climate in
// Pack/TitleBG.pack's WorldMgr/normal.bwinfo (AAMP, 20 climates): CalcMie and CalcRayleigh (the white and the blue of
// the air: lower, clearer; at 0.6x the sky darkens and turns teal) and CalcSfParamNear (0 or below: the haze close by,
// least at 0). The setting's share k of the game's haze gives those 0.7 + 0.3 k times theirs and k times the near one.
// k stays at 75 % or more (HAZE_MIN): at 50 % (0.85x) the sky, the far mountains and the ground already turn
// green-teal on the Great Plateau at day, so 0-50 are left out. The file is read at the start: one patch over its
// bytes, the same size.
static uint32_t crc32_str(const char *s) { return (uint32_t)crc32(0, (const uint8_t *)s, (uInt)strlen(s)); }
static size_t haze_done[512];  // (the value offsets changed so far)
static void haze_walk_list(uint8_t *d, size_t n, size_t o, const uint32_t h[3], const float f[3], int *changed, int depth) {
    if (o + 12 > n || depth > 8) return;
    uint16_t lo, ln, oo, on;
    memcpy(&lo, d + o + 4, 2), memcpy(&ln, d + o + 6, 2), memcpy(&oo, d + o + 8, 2), memcpy(&on, d + o + 10, 2);
    for (uint32_t i = 0; i < on; i++) {
        size_t ob = o + (size_t)oo * 4 + i * 8;
        if (ob + 8 > n) return;
        uint16_t po, pn;
        memcpy(&po, d + ob + 4, 2), memcpy(&pn, d + ob + 6, 2);
        for (uint32_t j = 0; j < pn; j++) {
            size_t pb = ob + (size_t)po * 4 + j * 8;
            if (pb + 8 > n) return;
            uint32_t ph, w;
            memcpy(&ph, d + pb, 4), memcpy(&w, d + pb + 4, 4);
            size_t vo = pb + (size_t)(w & 0xFFFFFF) * 4;
            if (w >> 24 != 1 || vo + 4 > n) continue;  // (floats only)
            bool seen = false;  // (AAMP shares equal values: one value is the data of several parameters)
            for (int k = 0; k < *changed && !seen; k++) seen = haze_done[k] == vo;
            if (seen) continue;
            for (int k = 0; k < 3; k++)
                if (ph == h[k] && *changed < 512) {
                    haze_done[*changed] = vo;
                    float v;
                    memcpy(&v, d + vo, 4);
                    v *= f[k];
                    memcpy(d + vo, &v, 4);
                    (*changed)++;
                }
        }
    }
    (void)lo, (void)ln, (void)depth;  // (the root's objects only: the climates. Lists under it hold values of the same
                                      //  names that this scaling turned teal)
}
static void haze_patch(void) {
    int pct = g_settings.haze < HAZE_MIN ? HAZE_MIN : g_settings.haze > HAZE_MAX ? HAZE_MAX : g_settings.haze;
    if (g_settings.haze_low >= 0 && g_settings.haze_low < HAZE_MIN) {  // (savagewind.ini's haze_low: the player's call, #915)
        pct = g_settings.haze_low;
        LOG("[fs] haze: %d %% from savagewind.ini's haze_low (below the menu's %d %%)\n", pct, HAZE_MIN);
    }
    if (pct == 100 || R != &images[0] || R->npatches >= 16) return;
    static const char pack_path[] = "Pack/TitleBG.pack", name[] = "WorldMgr/normal.bwinfo";
    int k = 0;
    while (k < R->rom_nfiles && strcmp(R->rom_files[k].path, pack_path)) k++;
    char host[1200];
    if (k == R->rom_nfiles || mods_find_file(R->ov_sub, pack_path, host, sizeof host, NULL, 0)) return;
    uint8_t head[0x20];
    if (romfs_image_pread(R->img, head, 0x20, R->rom_files[k].off) != 0x20 || memcmp(head, "SARC", 4)) return;
    uint32_t doff;
    memcpy(&doff, head + 0xC, 4);
    if (doff > (16u << 20) || doff > R->rom_files[k].size) return;
    uint8_t *tab = malloc(doff);  // (the tables: the data starts at doff)
    uint32_t ds = 0, de = 0;
    bool found = false;
    if (tab && romfs_image_pread(R->img, tab, doff, R->rom_files[k].off) == (ssize_t)doff) {
        uint32_t cnt = tab[0x1A] | tab[0x1B] << 8;
        size_t names = 0x20 + (size_t)cnt * 16 + 8;
        for (uint32_t i = 0; i < cnt && names <= doff && !found; i++) {
            uint32_t attr;
            memcpy(&attr, tab + 0x20 + i * 16 + 4, 4);
            size_t at = names + (size_t)(attr & 0xFFFFFF) * 4;
            if (!(attr >> 24) || at + sizeof name > doff || memcmp(tab + at, name, sizeof name)) continue;
            memcpy(&ds, tab + 0x20 + i * 16 + 8, 4), memcpy(&de, tab + 0x20 + i * 16 + 12, 4);
            found = de > ds && de - ds < (4u << 20);
        }
    }
    free(tab);
    if (!found) { LOG("[fs] haze: %s not found, the game's haze stays\n", name); return; }
    size_t n = de - ds;
    uint64_t at = R->rom_files[k].off + doff + ds;
    uint8_t *d = malloc(n);
    if (!d || romfs_image_pread(R->img, d, n, at) != (ssize_t)n || memcmp(d, "AAMP", 4)) { free(d); return; }
    float kk = pct / 100.0f, sc = 0.7f + 0.3f * kk;
    const uint32_t h[3] = {crc32_str("CalcMie"), crc32_str("CalcRayleigh"), crc32_str("CalcSfParamNear")};
    const float f[3] = {sc, sc, kk};
    uint32_t pio;
    memcpy(&pio, d + 0x14, 4);
    int changed = 0;
    haze_walk_list(d, n, 0x30 + (size_t)pio, h, f, &changed, 0);
    if (!changed) { free(d); LOG("[fs] haze: no climate values found, the game's haze stays\n"); return; }
    if (getenv("SAVAGEWIND_HAZE_DUMP")) {  // (tests) the patched file, to compare
        FILE *df = fopen(getenv("SAVAGEWIND_HAZE_DUMP"), "wb");
        if (df) fwrite(d, 1, n, df), fclose(df);
    }
    R->patches[R->npatches++] = (Patch){at, n, d};
    LOG("[fs] haze %d %%: %d climate values (scattering x%.2f, near haze x%.2f)\n", pct, changed, sc, kk);
}

// The shrine sensor's volume is applied live in the mixer (runtime/shrine_sensor.c, runtime/services/audio.c): here
// its sound's ADPCM coefficients are noted from both copies of M_UI.bars (in Pack/Bootup.pack and the loose file),
// as the game reads them (a mod's overlay first), so the mixer can tell its voices apart.
static int shrine_sensor_note_range(uint64_t at, size_t n) {
    if (n == 0 || n >= (32u << 20)) return 0;
    uint8_t *d = malloc(n);
    int found = d && romfs_image_pread(R->img, d, n, at) == (ssize_t)n ? shrine_sensor_note_bars(d, n) : 0;
    free(d);
    return found;
}

static int shrine_sensor_note_host(const char *host) {
    FILE *f = fopen(host, "rb");
    if (!f) return 0;
    int found = 0;
    if (!fseek(f, 0, SEEK_END)) {
        long n = ftell(f);
        uint8_t *d = n > 0 && n < (32l << 20) ? malloc((size_t)n) : NULL;
        if (d && !fseek(f, 0, SEEK_SET) && fread(d, 1, (size_t)n, f) == (size_t)n) found = shrine_sensor_note_bars(d, (size_t)n);
        free(d);
    }
    fclose(f);
    return found;
}

// Game files damaged the same way in copies that go around (a bad dump: every report has the same SHA-256, and the
// size is right). The game crashes when it loads one, with nothing in the crash that says why: they are checked once
// at start, and a crash right after reading one names the file (fs_damaged_note, runtime/dispatch.c). Mods that
// replace the file are left alone. #368, #1025, #879: King Rhoam's cutscene on the Great Plateau.
static const struct { const char *path, *sha256, *where; } k_damaged[] = {
    {"Event/Demo154_2.sbeventpack", "e74e7826f33b2cabf0fc62cc5989728a492583511a9782b424c4970ee30650da",
     "the old man's cutscene on top of the Temple of Time (before the paraglider)"},
};
static int damaged_found = -1;  // (index in k_damaged)

static void damaged_files_check(void) {
    if (R != &images[0]) return;
    char host[1200];
    for (int k = 0; k < (int)(sizeof k_damaged / sizeof *k_damaged); k++) {
        int i = 0;
        while (i < R->rom_nfiles && strcmp(R->rom_files[i].path, k_damaged[k].path)) i++;
        if (i == R->rom_nfiles || mods_find_file(R->ov_sub, k_damaged[k].path, host, sizeof host, NULL, 0)) continue;
        size_t sz = R->rom_files[i].size;
        uint8_t *buf = sz && sz <= (64u << 20) ? malloc(sz) : NULL;
        struct AVSHA *sha = av_sha_alloc();
        uint8_t d[32];
        char hex[65] = "";
        if (buf && sha && av_sha_init(sha, 256) >= 0 && romfs_image_pread(R->img, buf, sz, R->rom_files[i].off) == (ssize_t)sz) {
            av_sha_update(sha, buf, sz);
            av_sha_final(sha, d);
            for (int j = 0; j < 32; j++) snprintf(hex + j * 2, 3, "%02x", d[j]);
        }
        free(buf);
        av_free(sha);
        if (strcmp(hex, k_damaged[k].sha256)) continue;
        damaged_found = k;
        LOG("[fs] DAMAGED GAME FILE: %s (SHA-256 %.12s..., a known bad dump). The game crashes in %s. Dump the game "
            "from your Switch again and set up the game files again.\n", k_damaged[k].path, hex, k_damaged[k].where);
    }
}

// For a crash: what to tell the player when the game read a known damaged file just before it (NULL otherwise)
const char *fs_damaged_note(void) {
    extern int fs_recent_files(const char **out, int max);
    if (damaged_found < 0) return NULL;
    const char *files[8];
    int n = fs_recent_files(files, 8);
    for (int i = 0; i < n; i++) {
        if (!files[i] || strcmp(files[i], k_damaged[damaged_found].path)) continue;
        static char note[512];
        snprintf(note, sizeof note, "your game files have a damaged copy of %s (a known bad dump), which crashes %s. "
                 "Dump the game from your Switch again and set up the game files again.", k_damaged[damaged_found].path,
                 k_damaged[damaged_found].where);
        return note;
    }
    return NULL;
}

static void shrine_sensor_note(void) {
    if (R != &images[0]) return;
    static const char pack_path[] = "Pack/Bootup.pack", name[] = "Sound/Resource/M_UI.bars";
    int found = 0;
    char host[1200];

    // In Pack/Bootup.pack: the HUD letters' copy in memory (R->hud_pack) when there is one, else the RomFS's
    if (R->hud_pack && R->hud_pack_size) {
        uint32_t doff = 0, ds = 0, de = 0;
        if (sarc_find(R->hud_pack, R->hud_pack_size, name, &doff, &ds, &de) >= 0 && de > ds &&
            (size_t)doff + de <= R->hud_pack_size)
            found += shrine_sensor_note_bars(R->hud_pack + doff + ds, de - ds);
    } else {
        int k = 0;
        while (k < R->rom_nfiles && strcmp(R->rom_files[k].path, pack_path)) k++;
        uint8_t head[0x20];
        uint32_t doff = 0, ds = 0, de = 0;
        if (k < R->rom_nfiles && !mods_find_file(R->ov_sub, pack_path, host, sizeof host, NULL, 0) &&
            romfs_image_pread(R->img, head, 0x20, R->rom_files[k].off) == 0x20 && !memcmp(head, "SARC", 4)) {
            memcpy(&doff, head + 0xC, 4);
            uint8_t *tab = doff <= (16u << 20) && doff <= R->rom_files[k].size ? malloc(doff) : NULL;
            if (tab && romfs_image_pread(R->img, tab, doff, R->rom_files[k].off) == (ssize_t)doff) {
                uint32_t cnt = tab[0x1A] | tab[0x1B] << 8;
                size_t names = 0x20 + (size_t)cnt * 16 + 8;
                for (uint32_t i = 0; i < cnt && names <= doff; i++) {
                    uint32_t attr;
                    memcpy(&attr, tab + 0x20 + i * 16 + 4, 4);
                    size_t at = names + (size_t)(attr & 0xFFFFFF) * 4;
                    if (!(attr >> 24) || at + sizeof name > doff || memcmp(tab + at, name, sizeof name)) continue;
                    memcpy(&ds, tab + 0x20 + i * 16 + 8, 4), memcpy(&de, tab + 0x20 + i * 16 + 12, 4);
                    if (de > ds) found += shrine_sensor_note_range(R->rom_files[k].off + doff + ds, de - ds);
                    break;
                }
            }
            free(tab);
        }
    }

    // The loose Sound/Resource/M_UI.bars (a mod's own copy when it has one)
    if (mods_find_file(R->ov_sub, name, host, sizeof host, NULL, 0)) found += shrine_sensor_note_host(host);
    else {
        int k = 0;
        while (k < R->rom_nfiles && strcmp(R->rom_files[k].path, name)) k++;
        if (k < R->rom_nfiles) found += shrine_sensor_note_range(R->rom_files[k].off, R->rom_files[k].size);
    }

    if (found) LOG("[fs] shrine sensor: %d channel%s known, volume %d%% (live)\n", found, found == 1 ? "" : "s",
                   g_settings.shrine_sensor_volume);
    else LOG("[fs] shrine sensor: its sound was not found, the volume setting does nothing\n");
}

// An RSTB entry: names first (paths whose crc32 collides), then the crc32 table (sorted). NULL when it has none.
static uint32_t *rstb_entry(uint8_t *d, uint32_t ncrc, uint32_t nname, const char *path) {
    for (uint32_t i = 0; i < nname; i++)
        if (!strncmp((const char *)d + 12 + ncrc * 8 + i * 132, path, 128))
            return (uint32_t *)(d + 12 + ncrc * 8 + i * 132 + 128);
    uint32_t crc = (uint32_t)crc32(0, (const Bytef *)path, (uInt)strlen(path));
    for (uint32_t lo = 0, hi = ncrc; lo < hi;) {
        uint32_t mid = (lo + hi) / 2, c;
        memcpy(&c, d + 12 + mid * 8, 4);
        if (c == crc) return (uint32_t *)(d + 12 + mid * 8 + 4);
        if (c < crc) lo = mid + 1;
        else hi = mid;
    }
    return NULL;
}

// A mod's table (the overlay folder's) under the game's own (#1547): a table a mod manager left behind once its mods
// were gone, or one made for other files, had shrine entries smaller than the files the game loads, and entering a
// shrine stayed on the loading screen forever (the loader waits for room it never gets). Each of its entries gets at
// least the game's size; a mod's bigger entries stay, and entries it lacks stay out (the game sizes those from the file).
static void rstb_floor(uint8_t *d, uint32_t ncrc, uint32_t nname, const uint8_t *g, size_t gn) {
    uint32_t gcrc = 0, gname = 0, raised = 0;
    if (gn >= 12) memcpy(&gcrc, g + 4, 4), memcpy(&gname, g + 8, 4);
    if (gn < 12 || memcmp(g, "RSTB", 4) || 12 + (uint64_t)gcrc * 8 + (uint64_t)gname * 132 > gn) return;
    for (uint32_t i = 0, j = 0; i < ncrc && j < gcrc;) {  // (both sorted by crc32)
        uint32_t ca, cb, va, vb;
        memcpy(&ca, d + 12 + (uint64_t)i * 8, 4), memcpy(&cb, g + 12 + (uint64_t)j * 8, 4);
        if (ca < cb) { i++; continue; }
        if (cb < ca) { j++; continue; }
        memcpy(&va, d + 12 + (uint64_t)i * 8 + 4, 4), memcpy(&vb, g + 12 + (uint64_t)j * 8 + 4, 4);
        if (va < vb) memcpy(d + 12 + (uint64_t)i * 8 + 4, &vb, 4), raised++;
        i++, j++;
    }
    for (uint32_t k = 0; k < gname; k++) {
        const uint8_t *ge = g + 12 + (uint64_t)gcrc * 8 + (uint64_t)k * 132;
        char name[129];
        memcpy(name, ge, 128), name[128] = 0;
        uint32_t *e = rstb_entry(d, ncrc, nname, name), gv, mv;
        if (!e) continue;
        memcpy(&gv, ge + 128, 4), memcpy(&mv, e, 4);
        if (mv < gv) memcpy(e, &gv, 4), raised++;
    }
    if (raised)
        LOG("[fs] overlay: %u ResourceSizeTable entries smaller than the game's given the game's sizes (a table left "
            "from other mods makes loads wait forever, #1547)\n", raised);
}

// The packs in Pack/ have no entry in the game's table: it sizes them from the file. A table a mod manager wrote for a
// mod's own TitleBG.pack kept that entry once the mod was off, smaller than the game's pack, and the pack no longer
// loaded: a read at 0x38 while the game started, unless the mod was on again (SWMMPlus #20). An entry smaller than a
// mod's own Dungeon pack (HD texture packs) never let the shrine load: its pack wasn't read and the loading screen
// stayed forever (SWMMPlus #16). An entry for a pack gets at least the room the file the game will read takes, a mod's
// or its own.
static void rstb_pack_floor(uint8_t *d, uint32_t ncrc, uint32_t nname) {
    int raised = 0;
    for (int i = 0; i < R->rom_nfiles; i++) {
        const char *p = R->rom_files[i].path;
        size_t n = strlen(p);
        if (n < 10 || strncmp(p, "Pack/", 5) || strcmp(p + n - 5, ".pack")) continue;
        uint32_t *e = rstb_entry(d, ncrc, nname, p), v;
        uint64_t size = R->rom_files[i].size;
        if (R->ov_meta) memcpy(&size, R->ov_meta + R->rom_files[i].meta + 0x10, 8);  // (the overlay's file, when it has one)
        uint64_t need = ((size + 31) & ~31ull) + 0x1000;
        if (!e || need > UINT32_MAX) continue;
        memcpy(&v, e, 4);
        if (v >= need) continue;
        v = (uint32_t)need;
        memcpy(e, &v, 4);
        raised++;
    }
    if (raised) LOG("[fs] overlay: %d pack entries in the mods' ResourceSizeTable smaller than the packs, raised (shrines never loaded, the "
                    "game crashed at start)\n", raised);
}

// The biggest pack DungeonPackMgr may load from the mods in use (kernel.c shrine_extra). It asks at start, before the
// add-on content is mounted, so this looks in the overlay folders themselves.
uint64_t fs_shrine_pack_max(void) {
    static const char *const subs[] = {"", "aoc/0010"}, *const more[] = {"RemainsFire", "RemainsWater", "RemainsWind", "RemainsElectric", "FinalTrial"};
    uint64_t most = 0;
    for (size_t k = 0; k < 2; k++)
        for (int i = 0; i < 137 + 5; i++) {  // (Dungeon000-136: 120 up are the DLC's)
            char p[64], host[4096];
            struct stat sb;
            if (i < 137) snprintf(p, sizeof p, "Pack/Dungeon%03d.pack", i);
            else snprintf(p, sizeof p, "Pack/%s.pack", more[i - 137]);
            if (mods_find_file(subs[k], p, host, sizeof host, NULL, 0) && !stat(host, &sb) && (uint64_t)sb.st_size > most)
                most = (uint64_t)sb.st_size;
        }
    return most;
}

// A RomFS with the DLC merged into it (#188, #242): some dumping guides copy the DLC's RomFS over the game's, so its
// main-map files (Map/MainField/D-7/D-7_Dynamic.smubin...) are the DLC's versions, a few KB bigger than the game's.
// On the console the game reads those from the DLC (aoc:/0010/...), sized by their own "Aoc/0010/<path>" entries,
// which the game's RSTB has. Read from the game's own paths, the game finds them bigger than those paths' entries,
// can't load them and retries for ever: a white screen after "Open your eyes" (the Great Plateau's map sections).
// Such a RomFS has the DLC's System/AocVersion.txt or Pack/AocMainField.pack; there each path's entry grows to its
// Aoc/0010 entry when that one is bigger.
static bool romfs_has_dlc_merged(void) {
    static const char *const marks[] = {"System/AocVersion.txt", "Pack/AocMainField.pack"};
    char host[1200];
    for (int m = 0; m < 2; m++) {
        if (mods_find_file(R->ov_sub, marks[m], host, sizeof host, NULL, 0)) return true;
        for (int i = 0; i < R->rom_nfiles; i++)
            if (!strcmp(R->rom_files[i].path, marks[m])) return true;
    }
    return false;
}

// The RSTB's name for a RomFS path: Yaz0-compressed files drop the 's' their extension starts with
// (D-7_Dynamic.smubin -> D-7_Dynamic.mubin); .sarc is the one extension that really starts with an 's'.
static void rstb_name(const char *path, char *out, size_t cap) {
    snprintf(out, cap, "%s", path);
    char *dot = strrchr(out, '.');
    if (dot && dot[1] == 's' && strcmp(dot, ".sarc") && !strchr(dot, '/')) memmove(dot + 1, dot + 2, strlen(dot + 2) + 1);
}

// A file's size once loaded: a Yaz0 file's header gives it, any other is its size
static uint64_t loaded_size(const uint8_t head[8], uint64_t size) {
    return memcmp(head, "Yaz0", 4) ? size : (uint64_t)head[4] << 24 | head[5] << 16 | head[6] << 8 | head[7];
}

// The overlay folder's replacement for RomFS file i (host) loads bigger than the game's own: the game's loader takes a
// file's room from the ResourceSizeTable, so it fails to load it (a mod's bigger font or text archive, #898) unless the
// mod brings its own table. Its entry grows by the difference (rstb_patch), the game's entry keeping what it needs over
// the file's size (PR #907).
static void mod_grown(int i, const char *host, uint64_t host_size) {
    uint8_t mine[8] = {0}, theirs[8] = {0};
    FILE *f = fopen(host, "rb");
    if (!f) return;
    size_t got = fread(theirs, 1, 8, f);
    fclose(f);
    if (got < 8 || R->rom_files[i].size < 8 || romfs_image_pread(R->img, mine, 8, R->rom_files[i].off) != 8) return;
    uint64_t own = loaded_size(mine, R->rom_files[i].size), mod = loaded_size(theirs, host_size);
    if (mod <= own) return;
    char name[300];
    rstb_name(R->rom_files[i].path, name, sizeof name);
    R->grown = realloc(R->grown, sizeof *R->grown * (R->ngrown + 1));
    R->grown[R->ngrown++] = (GrownFile){strdup(name), mod - own, true};
}

// Room the model loader gets on top of the ResourceSizeTable's size for each model (.bfres), in KB. The loader makes a
// temporary heap from a model's entry and allocates one node per material from it without checking for failure; in
// the Gerudo desert (the Wasteland Tower save) a few models (FldObj_RuinStatueKnight_A-03) overflow it, and the
// allocation returns NULL: "access violation: write at 0x8" about one load in five. 64 KB held for 20 loads in a row
// (unpatched, a crash came within 7 loads each time); 256 KB held for 20. SAVAGEWIND_RSTB_MODEL_KB=n changes it, 0 leaves the table as it is.
#define RSTB_MODEL_KB 64

static uint32_t rstb_model_grow(void) {
    const char *e = getenv("SAVAGEWIND_RSTB_MODEL_KB");
    long kb = e && *e ? atol(e) : RSTB_MODEL_KB;
    return kb > 0 ? (uint32_t)kb << 10 : 0;
}

static void rstb_patch(const uint8_t *fmeta, uint64_t foff, uint64_t fsz) {
    static const char rstb_path[] = "System/Resource/ResourceSizeTable.product.srsizetable";
    bool merged = R == &images[0] && romfs_has_dlc_merged();
    uint32_t model_grow = R == &images[0] ? rstb_model_grow() : 0;
    if (!R->ngrown && !merged && !model_grow) return;
    int k = 0;
    while (k < R->rom_nfiles && strcmp(R->rom_files[k].path, rstb_path)) k++;
    char host[1200];
    if (k == R->rom_nfiles && R != &images[0]) {  // (an add-on content's voices are streams: sized from the file)
        LOG("[fs] voices: %d bigger files, none in a ResourceSizeTable\n", R->ngrown);
        return;
    }
    if (k == R->rom_nfiles) { LOG("[fs] voices: no %s, %d bigger banks left as they are\n", rstb_path, R->ngrown); return; }
    // A mod's table (the overlay folder's) needs the same growth: without it the game can't load what grew here
    struct stat over;
    bool from_overlay = mods_find_file(R->ov_sub, rstb_path, host, sizeof host, NULL, 0) && !stat(host, &over);
    size_t zn = from_overlay ? (size_t)over.st_size : R->rom_files[k].size, n = 0;
    uint8_t *z = malloc(zn), *d = NULL;
    if (from_overlay) {
        FILE *f = fopen(host, "rb");
        if (f && fread(z, 1, zn, f) == zn) d = yaz0_unpack(z, zn, &n);
        if (f) fclose(f);
    } else if (romfs_image_pread(R->img, z, zn, R->rom_files[k].off) == (ssize_t)zn) {
        d = yaz0_unpack(z, zn, &n);
    }
    free(z);
    uint32_t ncrc = 0, nname = 0;
    if (d && n >= 12) memcpy(&ncrc, d + 4, 4), memcpy(&nname, d + 8, 4);
    if (!d || memcmp(d, "RSTB", 4) || 12 + (uint64_t)ncrc * 8 + (uint64_t)nname * 132 > n) {
        LOG("[fs] voices: ResourceSizeTable not as expected, %d bigger banks left as they are\n", R->ngrown);
        free(d);
        return;
    }
    if (from_overlay) {
        size_t gzn = R->rom_files[k].size, gn = 0;
        uint8_t *gz = malloc(gzn), *g = NULL;
        if (gz && romfs_image_pread(R->img, gz, gzn, R->rom_files[k].off) == (ssize_t)gzn) g = yaz0_unpack(gz, gzn, &gn);
        free(gz);
        if (g) rstb_floor(d, ncrc, nname, g, gn);
        free(g);
        rstb_pack_floor(d, ncrc, nname);
    }
    int changed = 0, dlc_changed = 0, mods = 0;
    uint64_t added = 0, dlc_added = 0;
    for (int g = 0; g < R->ngrown; g++) {
        if (R->grown[g].mod && from_overlay) continue;
        char rname[300];
        rstb_name(R->grown[g].path, rname, sizeof rname);
        uint32_t grow = (uint32_t)((R->grown[g].grow + 31) & ~31ull) + 32, *size = rstb_entry(d, ncrc, nname, rname);
        if (!size) continue;  // (no entry: the game sizes it from the file, the dialogue streams)
        uint32_t v;
        memcpy(&v, size, 4);
        if ((uint64_t)v + grow > UINT32_MAX) continue;
        v += grow;
        memcpy(size, &v, 4);
        changed++;
        added += grow;
        mods += R->grown[g].mod;
    }
    if (mods) LOG("[fs] overlay: %d ResourceSizeTable entries grown for files bigger than the game's own\n", mods);
    if (merged) {
        char name[300], aoc[320];
        for (int i = 0; i < R->rom_nfiles; i++) {
            rstb_name(R->rom_files[i].path, name, sizeof name);
            snprintf(aoc, sizeof aoc, "Aoc/0010/%s", name);
            uint32_t *base = rstb_entry(d, ncrc, nname, name), *dlc = base ? rstb_entry(d, ncrc, nname, aoc) : NULL;
            if (!dlc) continue;
            uint32_t bv, dv;
            memcpy(&bv, base, 4), memcpy(&dv, dlc, 4);
            if (dv <= bv) continue;
            memcpy(base, &dv, 4);
            dlc_changed++;
            dlc_added += dv - bv;
        }
        LOG("[fs] the RomFS has the DLC merged into it: %d ResourceSizeTable entries grown to the DLC's (%llu KB)\n",
            dlc_changed, (unsigned long long)(dlc_added >> 10));
    }
    if (model_grow) {
        int mg = 0;
        char name[300];
        for (int i = 0; i < R->rom_nfiles; i++) {
            size_t pl = strlen(R->rom_files[i].path);
            if (pl < 8 || strcmp(R->rom_files[i].path + pl - 7, ".sbfres")) continue;
            rstb_name(R->rom_files[i].path, name, sizeof name);
            uint32_t *e = rstb_entry(d, ncrc, nname, name), v;
            if (!e) continue;
            memcpy(&v, e, 4), v += model_grow, memcpy(e, &v, 4);
            mg++;
        }
        LOG("[fs] ResourceSizeTable: %d model entries grown by %u KB\n", mg, model_grow >> 10);
    }
    size_t bn = 0;
    free(R->rstb_blob);
    R->rstb_blob = yaz0_pack_literal(d, n, &bn);
    free(d);
    meta_copy(fmeta, foff, fsz);
    uint64_t rel = R->ov_end - R->rom_data_off, size = bn;
    memcpy(R->ov_meta + R->rom_files[k].meta + 8, &rel, 8);
    memcpy(R->ov_meta + R->rom_files[k].meta + 0x10, &size, 8);
    if (R->ov_n == R->ov_cap) { R->ov_cap = R->ov_cap ? R->ov_cap * 2 : 256; R->ov = realloc(R->ov, sizeof *R->ov * R->ov_cap); }
    R->ov[R->ov_n++] = (Overlay){R->ov_end, size, NULL, -1, R->rstb_blob};
    R->ov_end = (R->ov_end + size + 0xF) & ~0xFull;
    if (R->ngrown)
        LOG("[fs] voices, HUD layout and mods: %d files bigger than the game's own, %d ResourceSizeTable entries "
            "grown (%llu KB in all)\n", R->ngrown, changed, (unsigned long long)(added >> 10));
}

// ---- Gameplay > Armor look: every piece of armor for the head (chest, legs) is served with the look of the chosen one
// (armor_look.c), so whatever Link puts on looks like it
// A file as the game would read it: the mod's that replaces it, or the game's
static uint8_t *file_as_played(const char *path, int k, size_t *n) {
    char host[1200];
    size_t zn = 0;
    uint8_t *z = NULL;
    if (mods_find_file(R->ov_sub, path, host, sizeof host, NULL, 0)) {
        FILE *f = fopen(host, "rb");
        if (!f) return NULL;
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        rewind(f);
        zn = size > 0 ? (size_t)size : 0;
        if ((z = malloc(zn ? zn : 1)) && fread(z, 1, zn, f) != zn) free(z), z = NULL;
        fclose(f);
    } else {
        zn = R->rom_files[k].size;
        if ((z = malloc(zn ? zn : 1)) && romfs_image_pread(R->img, z, zn, R->rom_files[k].off) != (ssize_t)zn) free(z), z = NULL;
    }
    *n = zn;
    return z;
}
// An armor's pack, unpacked
static uint8_t *armor_pack(const char *path, int k, size_t *n) {
    size_t zn = 0;
    uint8_t *z = file_as_played(path, k, &zn), *d = z ? yaz0_unpack(z, zn, n) : NULL;
    free(z);
    return d;
}

// A file served from memory (z, zn bytes, freed with the image)
static bool armor_serve(int k, uint8_t *z, size_t zn, const uint8_t *fmeta, uint64_t foff, uint64_t fsz) {
    uint8_t **packs = z ? realloc(R->look_packs, sizeof *packs * (size_t)(R->nlook_packs + 1)) : NULL;
    if (packs) R->look_packs = packs;
    if (!packs) { free(z); return false; }
    R->look_packs[R->nlook_packs++] = z;
    meta_copy(fmeta, foff, fsz);
    uint64_t rel = R->ov_end - R->rom_data_off, size = zn;
    memcpy(R->ov_meta + R->rom_files[k].meta + 8, &rel, 8);
    memcpy(R->ov_meta + R->rom_files[k].meta + 0x10, &size, 8);
    if (R->ov_n == R->ov_cap) { R->ov_cap = R->ov_cap ? R->ov_cap * 2 : 256; R->ov = realloc(R->ov, sizeof *R->ov * R->ov_cap); }
    R->ov[R->ov_n++] = (Overlay){R->ov_end, size, NULL, -1, z};
    R->ov_end = (R->ov_end + size + 0xF) & ~0xFull;
    return true;
}
static uint8_t *armor_pack_again(int k, const uint8_t *d, size_t n, size_t *zn) {
    uint8_t head[16] = {0};
    return d && romfs_image_pread(R->img, head, 16, R->rom_files[k].off) == 16 ? yaz0_pack(d, n, head, zn) : NULL;
}

static const char info_path[] = "Actor/ActorInfo.product.sbyml";
// false: ActorInfo is not served from memory by this
static bool armor_look_patch(const uint8_t *fmeta, uint64_t foff, uint64_t fsz) {
    const struct { const char *look, *part; } slots[] = {
        {g_settings.look_head, "_Head"}, {g_settings.look_upper, "_Upper"}, {g_settings.look_lower, "_Lower"}};
    if (!slots[0].look[0] && !slots[1].look[0] && !slots[2].look[0]) return false;
    int ik = 0;
    while (ik < R->rom_nfiles && strcmp(R->rom_files[ik].path, info_path)) ik++;
    size_t in = 0, zn = 0;
    uint8_t *info = ik < R->rom_nfiles ? armor_pack(info_path, ik, &in) : NULL;
    if (!info) { LOG("[fs] armor look: no ActorInfo, every armor as worn\n"); return false; }
    for (int s = 0; s < 3; s++) {
        const char *look = slots[s].look;
        if (!look[0]) continue;
        char path[160];
        snprintf(path, sizeof path, "Actor/Pack/%s.sbactorpack", look);
        int lk = 0, done = 0, failed = 0;
        while (lk < R->rom_nfiles && strcmp(R->rom_files[lk].path, path)) lk++;
        size_t ln = 0, bytes = 0;
        uint8_t *lp = lk < R->rom_nfiles ? armor_pack(path, lk, &ln) : NULL;
        if (!lp || !strstr(look, slots[s].part) || !armor_look_info(info, in, slots[s].part, look)) {
            LOG("[fs] armor look: %s is not in the game files as expected, armor there as worn\n", look);
            free(lp);
            continue;
        }
        for (int i = 0; i < R->rom_nfiles; i++) {
            const char *p = R->rom_files[i].path;
            char real[64];
            if (i == lk || strncmp(p, "Actor/Pack/Armor_", 17) || p[17] < '0' || p[17] > '9') continue;
            snprintf(real, sizeof real, "%.*s", (int)strcspn(p + 11, "."), p + 11);
            if (!strstr(real, slots[s].part)) continue;
            size_t rn = 0, n = 0;
            uint32_t link = 0, param = 0;
            uint8_t *rp = armor_pack(p, i, &rn);
            uint8_t *d = rp ? armor_look_pack(real, rp, rn, look, lp, ln, &n, &link, &param) : NULL;
            uint8_t *z = armor_pack_again(i, d, n, &zn);
            free(rp), free(d);
            if (!armor_serve(i, z, zn, fmeta, foff, fsz)) { failed++; continue; }
            // their room in the ResourceSizeTable (rstb_patch): the pack, and the two files in it that are the armor's own
            char name[3][160];
            snprintf(name[0], sizeof name[0], "%s", p);
            snprintf(name[1], sizeof name[1], "Actor/ActorLink/%s.bxml", real);
            snprintf(name[2], sizeof name[2], "Actor/GeneralParamList/%s.bgparamlist", real);
            const uint64_t grow[3] = {n > rn ? n - rn : 0, link, param};
            R->grown = realloc(R->grown, sizeof *R->grown * (R->ngrown + 3));
            for (int g = 0; g < 3; g++)
                if (grow[g]) R->grown[R->ngrown++] = (GrownFile){strdup(name[g]), grow[g]};
            done++, bytes += zn;
        }
        free(lp);
        LOG("[fs] armor look: %d packs look like %s (%zu KB)%s\n", done, look, bytes >> 10, failed ? ", some left as they are" : "");
    }
    actor_info_patch(info, in);
    uint8_t *z = armor_pack_again(ik, info, in, &zn);
    free(info);
    bool served = armor_serve(ik, z, zn, fmeta, foff, fsz);
    if (!served) LOG("[fs] armor look: ActorInfo could not be packed\n");
    return served;
}

// The table of all actors with actor_patch.c's change, when the armor looks above haven't served it with theirs
static void actor_info_patches(const uint8_t *fmeta, uint64_t foff, uint64_t fsz) {
    int k = 0;
    while (k < R->rom_nfiles && strcmp(R->rom_files[k].path, info_path)) k++;
    size_t n = 0, zn = 0;
    uint8_t *d = k < R->rom_nfiles ? armor_pack(info_path, k, &n) : NULL;
    uint8_t *z = d && actor_info_patch(d, n) ? armor_pack_again(k, d, n, &zn) : NULL;
    armor_serve(k, z, zn, fmeta, foff, fsz);
    free(d);
}

// The map unit inside Pack/TitleBG.pack, over its bytes there: the pack keeps its size. When it has no room for the
// changed unit, the file after it is packed smaller (its contents stay) and begins later. name: the unit's path.
static void actor_map_in_pack(const char *actor, char *name, size_t name_size) {
    static const char pack_path[] = "Pack/TitleBG.pack";
    int k = 0;
    while (k < R->rom_nfiles && strcmp(R->rom_files[k].path, pack_path)) k++;
    uint8_t h[0x20];
    if (k == R->rom_nfiles || romfs_image_pread(R->img, h, 0x20, R->rom_files[k].off) != 0x20 || memcmp(h, "SARC", 4)) return;
    const uint64_t file = R->rom_files[k].off, size = R->rom_files[k].size;
    uint32_t doff, cnt = h[0x1A] | h[0x1B] << 8, me = 0, at[2] = {0}, next[2] = {~0u, 0}, next_i = 0;
    memcpy(&doff, h + 0xC, 4);
    size_t names = 0x20 + (size_t)cnt * 16 + 8;
    uint8_t *tab = doff <= 16u << 20 && doff < size && names <= doff ? malloc((size_t)doff + 1) : NULL;
    if (!tab || romfs_image_pread(R->img, tab, doff, file) != (ssize_t)doff) { free(tab); return; }
    tab[doff] = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        uint32_t attr;
        memcpy(&attr, tab + 0x20 + i * 16 + 4, 4);
        size_t s = names + (size_t)(attr & 0xFFFFFF) * 4;
        if (!(attr >> 24) || s >= doff || crc32_str((char *)tab + s) != ACTOR_PATCH_MAP) continue;
        snprintf(name, name_size, "%s", (char *)tab + s);
        me = i, memcpy(at, tab + 0x20 + i * 16 + 8, 8);
    }
    for (uint32_t i = 0; at[1] && i < cnt; i++) {
        uint32_t r[2];
        memcpy(r, tab + 0x20 + i * 16 + 8, 8);
        if (r[0] >= at[1] && r[0] < next[0]) next_i = i, memcpy(next, r, 8);
    }
    free(tab);
    char host[1200];
    if (at[1] <= at[0] || next[1] <= next[0] || next[1] - at[0] > 8u << 20 || (uint64_t)doff + next[1] > size ||
        R->npatches + 3 > 16 || mods_find_file(R->ov_sub, pack_path, host, sizeof host, NULL, 0)) return;
    size_t all = next[1] - at[0], follow = next[0] - at[0], n = 0, mn = 0, zn = 0, fn = 0, fz = 0, begin = follow;
    uint8_t *d = malloc(all), *u = NULL, *m = NULL, *z = NULL, *f = NULL, *fp = NULL;
    if (d && romfs_image_pread(R->img, d, all, file + doff + at[0]) == (ssize_t)all && (u = yaz0_unpack(d, at[1] - at[0], &n)) &&
        (m = map_unit_patch(u, n, actor, &mn)) && (z = yaz0_pack_smallest(m, mn, d + 8, &zn)) && zn > follow) {
        begin = (zn + 0xF) & ~(size_t)0xF;
        begin += (next[0] - (at[0] + begin)) & 0xF;  // (at the same place within 16 bytes as it was)
        f = yaz0_unpack(d + follow, all - follow, &fn);
        fp = f ? yaz0_pack_smallest(f, fn, d + follow + 8, &fz) : NULL;
    }
    if (z && (zn <= follow || (fp && begin + fz <= all))) {
        uint32_t *r = malloc(8), *r2 = malloc(8);
        memcpy(d, z, zn);
        if (fp) memmove(d + begin, fp, fz);
        r[0] = at[0], r[1] = at[0] + (uint32_t)zn, r2[0] = at[0] + (uint32_t)begin, r2[1] = fp ? r2[0] + (uint32_t)fz : next[1];
        R->patches[R->npatches++] = (Patch){file + 0x20 + me * 16 + 8, 8, (uint8_t *)r};
        R->patches[R->npatches++] = (Patch){file + 0x20 + next_i * 16 + 8, 8, (uint8_t *)r2};
        R->patches[R->npatches++] = (Patch){file + doff + at[0], all, d};
        d = NULL;
    }
    free(d), free(u), free(m), free(z), free(f), free(fp);
}

// Runtime actor parameter patches (actor_patch.c): an actor's pack and the map unit it is in, with a mod's changes to
// them kept. An add-on content's maps are sized by the game's own table, laid out first.
static void actor_patches(const uint8_t *fmeta, uint64_t foff, uint64_t fsz) {
    static char actor[64];
    if (R == &images[0]) actor[0] = 0;
    int pack = -1, map = -1, maps = -1;
    for (int i = 0; i < R->rom_nfiles; i++) {
        const char *p = R->rom_files[i].path;
        if (!strcmp(p, "Pack/AocMainField.pack")) maps = i;
        if (strncmp(p, "Actor/Pack/", 11) && strncmp(p, "Map/MainField/", 14)) continue;
        uint32_t crc = (uint32_t)crc32(0, (const Bytef *)p, (uInt)strlen(p));
        if (crc == ACTOR_PATCH_PACK) pack = i;
        if (crc == ACTOR_PATCH_MAP) map = i;
    }
    size_t n = 0, zn = 0, mn = 0;
    if (R == &images[0] && pack >= 0) {
        uint8_t *d = armor_pack(R->rom_files[pack].path, pack, &n);
        uint8_t *z = d && actor_params_patch(d, n) ? armor_pack_again(pack, d, n, &zn) : NULL;
        if (armor_serve(pack, z, zn, fmeta, foff, fsz)) {
            const char *b = R->rom_files[pack].path + 11;
            snprintf(actor, sizeof actor, "%.*s", (int)strcspn(b, "."), b);
            actor_patch_name(actor);
        }
        free(d);
    }
    if (!actor[0]) return;
    if (R == &images[0]) {
        static const char *const dirs[] = {"", "Aoc/0010/"};
        char path[200] = "";
        actor_map_in_pack(actor, path, sizeof path);
        R->grown = realloc(R->grown, sizeof *R->grown * (R->ngrown + 2));
        for (int k = 0; path[0] && k < 2; k++) {
            char name[300];
            snprintf(name, sizeof name, "%s%s", dirs[k], path);
            R->grown[R->ngrown++] = (GrownFile){strdup(name), ACTOR_PATCH_MAP_GROW};
        }
    }
    if (maps >= 0) {  // (the game reads the unit here, and the file beside it only if it isn't: a mod can take it out)
        uint8_t *d = file_as_played(R->rom_files[maps].path, maps, &n), *m = d ? map_pack_patch(d, n, actor, &mn) : NULL;
        free(d);
        if (armor_serve(maps, m, mn, fmeta, foff, fsz)) return;
    }
    if (map < 0) return;
    uint8_t *d = armor_pack(R->rom_files[map].path, map, &n), *m = d ? map_unit_patch(d, n, actor, &mn) : NULL;
    uint8_t *z = m ? armor_pack_again(map, m, mn, &zn) : NULL;
    armor_serve(map, z, zn, fmeta, foff, fsz);
    free(d), free(m);
}

static void rom_index(void) {
    uint64_t h[10];
    if (romfs_image_pread(R->img, h, sizeof h, 0) != (ssize_t)sizeof h) return;
    // header: size, dir hash (off,size), dir meta (off,size), file hash (off,size), file meta (off,size), data off
    uint64_t doff = h[3], dsz = h[4], foff = h[7], fsz = h[8];
    R->rom_data_off = h[9];
    uint8_t *dmeta = malloc(dsz), *fmeta = malloc(fsz);
    if (romfs_image_pread(R->img, dmeta, dsz, doff) != (ssize_t)dsz ||
        romfs_image_pread(R->img, fmeta, fsz, foff) != (ssize_t)fsz)
        return;
    int cap = 4096;
    R->rom_files = malloc(sizeof(RomFile) * cap);
    for (uint64_t o = 0; o + 0x20 <= fsz;) {
        uint32_t parent, namelen;
        uint64_t data, size;
        memcpy(&parent, fmeta + o, 4);
        memcpy(&data, fmeta + o + 8, 8);
        memcpy(&size, fmeta + o + 0x10, 8);
        memcpy(&namelen, fmeta + o + 0x1C, 4);
        char dir[1024], name[256];
        rom_dir_path(dmeta, (uint32_t)dsz, parent, dir, sizeof dir);
        uint32_t nl = namelen > 255 ? 255 : namelen;
        memcpy(name, fmeta + o + 0x20, nl);
        name[nl] = 0;
        if (R->rom_nfiles == cap) { cap *= 2; R->rom_files = realloc(R->rom_files, sizeof(RomFile) * cap); }
        char *path = malloc(strlen(dir) + nl + 1);
        strcpy(path, dir);
        strcat(path, name);
        R->rom_files[R->rom_nfiles++] = (RomFile){R->rom_data_off + data, size, path, (uint32_t)o};
        o += 0x20 + ((namelen + 3) & ~3u);
    }
    voice_redirect(fmeta, foff, fsz);
    // Overlay: replacement files are served from the overlay folder. The file-meta table is patched
    // (in a copy) to point them at data appended past the end of the image; reads there go to host files.
    for (int i = 0; i < R->rom_nfiles; i++) {
        char host[1200];
        if (!mods_find_file(R->ov_sub, R->rom_files[i].path, host, sizeof host, NULL, 0)) continue;
        struct stat sb;
        if (stat(host, &sb)) continue;
        if (R == &images[0]) mod_grown(i, host, (uint64_t)sb.st_size);
        meta_copy(fmeta, foff, fsz);
        uint64_t rel = R->ov_end - R->rom_data_off, size = (uint64_t)sb.st_size;
        memcpy(R->ov_meta + R->rom_files[i].meta + 8, &rel, 8);
        memcpy(R->ov_meta + R->rom_files[i].meta + 0x10, &size, 8);
        if (R->ov_n == R->ov_cap) { R->ov_cap = R->ov_cap ? R->ov_cap * 2 : 256; R->ov = realloc(R->ov, sizeof *R->ov * R->ov_cap); }
        R->ov[R->ov_n].start = R->ov_end;
        R->ov[R->ov_n].size = size;
        R->ov[R->ov_n].path = strdup(host);
        R->ov[R->ov_n].fd = -1;
        R->ov[R->ov_n].mem = NULL;
        R->ov_n++;
        R->ov_end = (R->ov_end + size + 0xF) & ~0xFull;
    }
    // The title screen's version line shows System/Version.txt ("1.8.2") through "Ver.%s": it reads "Savage Wind
    // <major>.<minor>" instead (the "Ver." goes in fs_title_version_patch), unless the overlay folder replaces the
    // file. The game keeps that file's text in 16 bytes, so the whole version comes from rt_title_version_text where
    // the game code has that patch; this is what is left without it.
    for (int i = 0; i < R->rom_nfiles; i++) {
        if (strcmp(R->rom_files[i].path, "System/Version.txt")) continue;
        char host[1200];
        struct stat sb;
        if (mods_find_file(R->ov_sub, R->rom_files[i].path, host, sizeof host, NULL, 0) && !stat(host, &sb)) break;
        extern const char *rt_version(void);  // (runtime/ui/launcher.mm)
        static char text[64];
        const char *v = rt_version(), *dot = strchr(v, '.');
        int n = dot ? (int)strcspn(dot + 1, ".-") + (int)(dot - v) + 1 : (int)strlen(v);  // (up to the second '.')
        snprintf(text, sizeof text, "Savage Wind %.*s", n, v);
        if (strlen(text) > 15) snprintf(text, sizeof text, "Savage Wind");
        meta_copy(fmeta, foff, fsz);
        uint64_t rel = R->ov_end - R->rom_data_off, size = strlen(text);
        memcpy(R->ov_meta + R->rom_files[i].meta + 8, &rel, 8);
        memcpy(R->ov_meta + R->rom_files[i].meta + 0x10, &size, 8);
        if (R->ov_n == R->ov_cap) { R->ov_cap = R->ov_cap ? R->ov_cap * 2 : 256; R->ov = realloc(R->ov, sizeof *R->ov * R->ov_cap); }
        R->ov[R->ov_n++] = (Overlay){R->ov_end, size, NULL, -1, (const uint8_t *)text};
        R->ov_end = (R->ov_end + size + 0xF) & ~0xFull;
        break;
    }
    hud_letters_patch(fmeta, foff, fsz);
    if (R == &images[0]) title_footer_patch(fmeta, foff, fsz);
    font_widths_patch(fmeta, foff, fsz);
    actor_patches(fmeta, foff, fsz);
    if (R == &images[0] && !armor_look_patch(fmeta, foff, fsz)) actor_info_patches(fmeta, foff, fsz);
    text_sheets_scan();
    menu_tex_scan();
    if (R == &images[0] && !atomic_load_explicit(&inventory_clip_layout_valid, memory_order_acquire))
        LOG("[fs] Inventory clip layout unavailable; using the game's clipping\n");
    rstb_patch(fmeta, foff, fsz);
    haze_patch();
    shrine_sensor_note();
    damaged_files_check();
    if (R->ov_n) LOG("[fs] overlay: %d romfs files replaced\n", R->ov_n);
    if (R->ov_meta) { R->patches[R->npatches++] = (Patch){R->ov_meta_off, R->ov_meta_size, R->ov_meta}; }
    add_new_files(h, dmeta, dsz, fsz);
    qsort(R->rom_files, R->rom_nfiles, sizeof *R->rom_files, rom_cmp);
    free(dmeta);
    free(fmeta);
    LOG("[fs] romfs index: %d files\n", R->rom_nfiles);
}

// The title screen's version line: main formats System/Version.txt with "Ver.%s" (title_version_format; 1.8.2
// 0x71014b854e in the Ghidra project, read by FUN_7100d4b57c and FUN_7100d4bca0); "%s" leaves just "Savage Wind
// <version>". Called once main is loaded; anything else at that address is left alone.
void fs_title_version_patch(void) {
    char *fmt = (char *)(uintptr_t)g_site.title_version_format;
    if (memcmp(fmt, "Ver.%s", 7)) { LOG("[fs] title version: \"Ver.%%s\" not found, left as is\n"); return; }
    memcpy(fmt, "%s", 3);
}

// The version line's own text (tools/patches.py _title_version_text, where main loads System/Version.txt's for it):
// "Savage Wind" and the whole version without -alpha.N / -beta.N, "Savage Wind 0.6.0". The game keeps Version.txt's
// text in 16 bytes, which cut it to "Savage Wind 0.6". orig: the game's own, when there is nothing here.
uint64_t rt_title_version_text(uint64_t orig) {
    static char text[48];
    if (!text[0]) {
        extern const char *rt_version(void);  // (runtime/ui/launcher.mm)
        const char *v = rt_version();
        snprintf(text, sizeof text, "Savage Wind %.*s", (int)strcspn(v, "-+ "), v);
    }
    return text[0] ? (uint64_t)(uintptr_t)text : orig;
}

// Virtual RomFS image read: original bytes, with the patched file table and appended replacement files.
static ssize_t romfs_read(RomImage *m, uint8_t *dst, uint64_t size, uint64_t off) {
    if (!m->ov_n && !m->npatches) return romfs_image_pread(m->img, dst, size, off);
    uint64_t done = 0;
    while (done < size) {
        uint64_t o = off + done, n = size - done;
        if (m->ov_n && o >= m->ov[0].start) {  // appended region
            int i = 0;
            while (i < m->ov_n && !(o >= m->ov[i].start && o < m->ov[i].start + ((m->ov[i].size + 0xF) & ~0xFull))) i++;
            if (i == m->ov_n) { memset(dst + done, 0, n); done += n; break; }
            uint64_t in = o - m->ov[i].start, avail = ((m->ov[i].size + 0xF) & ~0xFull) - in;
            if (n > avail) n = avail;
            ssize_t r;
            if (m->ov[i].mem) {  // in-memory blob (the extended file table)
                r = in < m->ov[i].size ? (ssize_t)(n < m->ov[i].size - in ? n : m->ov[i].size - in) : 0;
                memcpy(dst + done, m->ov[i].mem + in, (size_t)r);
            } else {
                // (opened for this read only: kept open, each mod file read held a descriptor to the end, and a
                // texture pack of 3668 files passed Linux's usual 1024 after two hours of travel; every file read
                // then failed and the game froze, #1538)
                int fd = in < m->ov[i].size ? open(m->ov[i].path, O_RDONLY) : -1;
                r = fd >= 0 ? pread(fd, dst + done, n < m->ov[i].size - in ? n : m->ov[i].size - in, (off_t)in) : 0;
                if (fd >= 0) close(fd);
            }
            if (r < 0) r = 0;
            if ((uint64_t)r < n) memset(dst + done + r, 0, n - r);
        } else {
            if (m->ov_n && o + n > m->ov[0].start) n = m->ov[0].start - o;
            ssize_t r = romfs_image_pread(m->img, dst + done, n, o);
            if (r < 0) r = 0;
            if ((uint64_t)r < n) memset(dst + done + r, 0, n - r);
            // overlay the patched tables (file meta, and with added files: header, dir meta, file hash)
            for (int k = 0; k < m->npatches; k++) {
                uint64_t a = o > m->patches[k].off ? o : m->patches[k].off;
                uint64_t b = o + n < m->patches[k].off + m->patches[k].size ? o + n : m->patches[k].off + m->patches[k].size;
                if (a < b) memcpy(dst + done + (a - o), m->patches[k].data + (a - m->patches[k].off), b - a);
            }
        }
        done += n;
    }
    return (ssize_t)done;
}

// Image offset where the game's RomFS file containing `off` starts (~0 if none).
static uint64_t romfs_file_start(uint64_t off) {
    const RomImage *m = &images[0];
    int lo = 0, hi = m->rom_nfiles - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (off < m->rom_files[mid].off) hi = mid - 1;
        else if (off >= m->rom_files[mid].off + m->rom_files[mid].size) lo = mid + 1;
        else return m->rom_files[mid].off;
    }
    return ~0ull;
}

// The game's own RomFS image is open (the game opens it soon after it starts; a reboot closes it): fs_game_file can read
// it from any thread
bool fs_game_files_open(void) { return atomic_load_explicit(&game_image_open, memory_order_acquire); }

// A whole file of the game's own RomFS image, as the image has it (not the overlay folder's), malloc'd (free it); NULL
// if it isn't there, or the image isn't open. For host features that read the player's game data (runtime/items.c,
// runtime/collectibles_table.c), from any thread: a reboot waits for a read in progress before it closes the image.
uint8_t *fs_game_file(const char *path, size_t *out_n) {
    RomImage *m = &images[0];
    uint8_t *d = NULL;
    pthread_mutex_lock(&game_file_lock);
    for (int k = 0; fs_game_files_open() && k < m->rom_nfiles; k++) {
        if (strcmp(m->rom_files[k].path, path)) continue;
        size_t n = m->rom_files[k].size;
        d = malloc(n ? n : 1);
        if (d && romfs_image_pread(m->img, d, n, m->rom_files[k].off) == (ssize_t)n) *out_n = n;
        else free(d), d = NULL;
        break;
    }
    pthread_mutex_unlock(&game_file_lock);
    return d;
}

// The files of the game's own RomFS image whose path starts with prefix, one a call, from any thread: the first at
// index k or later, its path in out and its size in *size; returns its index (ask again with it plus one), or -1 when
// there is no other, or the image isn't open. For host features that go through many of the player's files
// (runtime/nvn/vulkan/rt_glass.c).
int fs_game_file_next(int k, const char *prefix, char *out, size_t cap, uint64_t *size) {
    RomImage *m = &images[0];
    int found = -1;
    size_t pl = strlen(prefix);
    pthread_mutex_lock(&game_file_lock);
    for (; fs_game_files_open() && k >= 0 && k < m->rom_nfiles && found < 0; k++) {
        const char *path = m->rom_files[k].path;
        if (strncmp(path, prefix, pl) || strlen(path) >= cap) continue;
        strcpy(out, path);
        *size = m->rom_files[k].size;
        found = k;
    }
    pthread_mutex_unlock(&game_file_lock);
    return found;
}

// Path of the file of image m containing image offset `off` (NULL if none).
static const char *image_file_at(const RomImage *m, uint64_t off) {
    int lo = 0, hi = m->rom_nfiles - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (off < m->rom_files[mid].off) hi = mid - 1;
        else if (off >= m->rom_files[mid].off + m->rom_files[mid].size) lo = mid + 1;
        else return m->rom_files[mid].path;
    }
    return NULL;
}

// Music volume (runtime/music_volume.c): at the game's first read of a music file of image m, its channels'
// coefficients are noted from the file as the game reads it (a mod's copy first): a stream's header and INFO block, or a
// whole bank. Each file once; a file that is not music costs the path test only.
static void music_note_read(RomImage *m, uint64_t off) {
    int lo = 0, hi = m->rom_nfiles - 1;
    const RomFile *f = NULL;
    while (lo <= hi && !f) {
        int mid = (lo + hi) / 2;
        if (off < m->rom_files[mid].off) hi = mid - 1;
        else if (off >= m->rom_files[mid].off + m->rom_files[mid].size) lo = mid + 1;
        else f = &m->rom_files[mid];
    }
    if (!f || (!music_path(f->path) && !voice_path(f->path) && !scene_path(f->path))) return;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static const RomFile *done[2048];
    static int ndone;
    pthread_mutex_lock(&lock);
    int seen = 0;
    for (int i = 0; i < ndone && !seen; i++) seen = done[i] == f;
    if (!seen && ndone < 2048) done[ndone++] = f;
    pthread_mutex_unlock(&lock);
    if (seen) return;
    size_t pl = strlen(f->path), n = f->size;
    if (pl > 6 && !strcasecmp(f->path + pl - 6, ".bfstm") && n > 0x10000) n = 0x10000;   // (header and INFO block)
    if (!n || n > (32u << 20)) return;
    uint8_t *d = malloc(n);
    if (d && romfs_read(m, d, n, f->off) == (ssize_t)n) music_note_file(f->path, d, n);
    free(d);
}

// The last RomFS files the game read, newest last, for a crash report (runtime/dispatch.c): a file that makes the
// game's parser run out of its resource heap names itself only this way (#363).
static const char *recent_files[8];
static _Atomic unsigned recent_n;
int fs_recent_files(const char **out, int max) {
    unsigned n = atomic_load(&recent_n);
    int k = 0;
    for (unsigned i = n > 8 ? n - 8 : 0; i < n && k < max; i++) out[k++] = recent_files[i & 7];
    return k;
}

// Path of the game's RomFS file containing image offset `off` (NULL if none).
const char *romfs_file_at(uint64_t off) { return image_file_at(&images[0], off); }

// SAVAGEWIND_LOG_READS=<ms>: each read of the game's files that took that long or longer, with when it ended (0: every one)
static void log_read(const RomImage *m, uint64_t off, uint64_t size, uint64_t start) {
    static double from = -2;
    if (from == -2) {
        const char *e = getenv("SAVAGEWIND_LOG_READS");
        from = e ? atof(e) : -1;
    }
    if (from < 0) return;
    uint64_t end = plat_now_ns();
    double ms = (end - start) / 1e6;
    if (ms < from) return;
    const char *path = image_file_at(m, off);
    LOG("[fs] read t=%.3f %.2f ms %llu bytes at %llx%s %s\n", end / 1e9, ms, (unsigned long long)size,
        (unsigned long long)off, m == &images[0] ? "" : " aoc", path ? path : "(tables)");
}

// ------------------------------------------------------------------ IStorage (raw RomFS image)
typedef struct { RomImage *img; uint64_t size; } Storage;

static void storage(Service *s, IpcReq *req, IpcResp *resp) {
    Storage *st = s->state;
    RomImage *m = st->img;
    switch (req->cmd) {
    case 0: {  // Read(offset, size) -> B buffer
        uint64_t off = IN(uint64_t, 0), size = IN(uint64_t, 8);
        IpcBuf *b = out_buf(req, 0);
        if (!b) { resp->result = MAKE_RESULT(2, 6001); break; }
        if (size > b->size) size = b->size;
        kernel_watch_write("romfs read", b->addr, size);
        // As on the console, a thread waiting for a file lets its core go. Holding it, a read from a cold hard drive
        // stopped every game thread of that core, the main one too, and with it the frame (#1580)
        kernel_host_work_begin();
        uint64_t ft0 = plat_now_ns();
#ifdef _WIN32
        // (the heap's pages commit as they are touched: a mod's file, or any from one romfs.bin, read into pages nothing had
        // touched yet failed and the game got zeros)
        if (plat_guest_sparse_heap_enabled()) plat_commit(b->addr, size);
#endif
        guest_os_write_begin(b->addr, size);  // (opt tex_track: pread into read-only pages fails)
        ssize_t n = romfs_read(m, (uint8_t *)(uintptr_t)b->addr, size, off);
        guest_os_write_end();
        perfcount_add(PC_FILE_READS, 1), perfcount_add(PC_FILE_NS, plat_now_ns() - ft0);
        if (n > 0) perfcount_add(PC_FILE_BYTES, (uint64_t)n);
        if (n < 0) LOG("[fs] storage read failed at %llx: %s\n", off, strerror(errno));
        if (n > 0) music_note_read(m, off);
        log_read(m, off, size, ft0);
        kernel_host_work_end();
        if (m != &images[0]) {  // (add-on content: its shrines and Divine Beasts)
            const char *path = image_file_at(m, off);
            static const char *last;
            if (path && path != last) {
                last = path;
                if (getenv("SAVAGEWIND_LOG_FILES")) LOG("[fs] read aoc %s\n", path);
                game_place_on_read(path);
            }
            break;
        }
        {
            const char *path = romfs_file_at(off);
            static const char *last;
            if (path && path != last) {
                last = path;
                recent_files[atomic_load(&recent_n) & 7] = path, atomic_fetch_add(&recent_n, 1);
                if (getenv("SAVAGEWIND_LOG_FILES")) LOG("[fs] read %s\n", path);
                game_place_on_read(path);
            }
            // SAVAGEWIND_LOG_STREAMS=1: every read of a stream's header (a .bfstm read from its start: the sound
            // system opening it, once per playback of a BGM or other streamed sound)
            static int log_streams = -1;
            if (log_streams < 0) log_streams = getenv("SAVAGEWIND_LOG_STREAMS") ? 1 : 0;
            size_t pl = path && log_streams ? strlen(path) : 0;
            if (pl > 6 && !strcmp(path + pl - 6, ".bfstm") && romfs_file_start(off) == off)
                LOG("[fs] stream %s (%.2f s)\n", path, plat_now_ns() / 1e9);
        }
        static uint64_t reads, bytes;
        reads++;
        bytes += size;
        if ((reads & (reads - 1)) == 0) LOG("[fs] romfs reads: %llu (%llu KB)\n", reads, bytes >> 10);
        break;
    }
    case 4: OUT(uint64_t, 0) = m->ov_n ? m->ov_end : st->size; resp_size(resp, 8); break;  // GetSize
    default: LOG("[fs] IStorage cmd %u (ok)\n", req->cmd);
    }
}

// Opens image k from the folder dir (indexed and patched the first time); NULL when it can't be read.
static Service *open_image(int k, const char *dir, const char *name) {
    RomImage *m = &images[k];
    if (!m->img) {
        char why[256] = "";
        uint64_t t0 = plat_now_ns();
        m->img = romfs_image_open(dir, why, sizeof why);
        if (!m->img) {
            LOG("[fs] cannot read %s: %s\n", dir, why);
            return NULL;
        }
        LOG("[fs] romfs image %s: %llu MB, laid out in %.2f s\n", dir, (unsigned long long)(romfs_image_size(m->img) >> 20),
            (plat_now_ns() - t0) / 1e9);
        m->ov_sub = k ? "aoc/0010/" : "";  // (the add-on content's place in a mod's folder, as on the Wii U)
        R = m;
        rom_index();
        R = &images[0];
        if (!k) atomic_store_explicit(&game_image_open, true, memory_order_release), start_watch_step("the game's files are open");
    }
    Storage *st = calloc(1, sizeof *st);
    st->img = m;
    st->size = romfs_image_size(m->img);
    return service_new(name, storage, st);
}

static Service *open_romfs_storage(void) {
    Service *s = open_image(0, g_romfs_dir, "IStorage(romfs)");  // extracted/romfs
    if (!s) FATAL("cannot read the game data in %s (set up the game files on the start screen)\n", g_romfs_dir);
    return s;
}

// ------------------------------------------------------------------ add-on content (DLC)
// Each add-on content index the game can mount has its own RomFS, next to the game's: extracted/aoc<index> (the
// setup copies it from the DLC's romfs folder). Its data id is the add-on content base id + index. As on the
// console, it stays its own image (the game mounts it apart and asks for it by id); it gets the same changes as the
// game's.
static void aoc_dir(int index, char *out, size_t n) {
    const char *slash = strrchr(g_romfs_dir, '/');
    int dir = slash ? (int)(slash - g_romfs_dir) : 0;
    snprintf(out, n, "%.*s%saoc%d", dir, g_romfs_dir, slash ? "/" : "", index);
}

uint64_t fs_aoc_base_id(void) { return (g_program_id & ~0xFFFull) + 0x1000; }

// Whether the DLC set up can be given to the game at all (#1180): an aoc1 without the DLC's data (a missing folder
// such as Game/ or Pack/, no System/AocVersion.txt, or the second pack's 1-file folder in aoc1's place) made the game
// crash on the start screen as soon as it mounted it; without it the game runs, as with no DLC. Only missing videos
// (aoc1/Movie) still give it: the DLC plays, its cutscenes don't. Checked once, after the start screen's setup.
static bool aoc_usable(void) {
    static int usable = -1;
    if (usable < 0) {
        char root[1100];
        const char *slash = strrchr(g_romfs_dir, '/');
        snprintf(root, sizeof root, "%.*s", slash ? (int)(slash - g_romfs_dir) : 1, slash ? g_romfs_dir : ".");
        RtDlcCheck c = rt_dlc_check(root);
        usable = !(c.state == RT_DLC_SWAPPED || (c.state == RT_DLC_INCOMPLETE && strcmp(c.detail, "aoc1/Movie")));
        if (!usable)
            LOG("[fs] add-on content left out: the DLC set up is %s (%s): the game runs without it. Set the DLC up "
                "again on the start screen\n", rt_dlc_state_name(c.state), c.detail[0] ? c.detail : "aoc1 and aoc2");
    }
    return usable;
}

bool fs_aoc_present(int index) {
    if (index < 1 || index > AOC_MAX || !g_romfs_dir) return false;
    if (!aoc_usable()) return false;
    char dir[1100];
    aoc_dir(index, dir, sizeof dir);
    return gf_is_dir(dir);
}

static Service *open_aoc_storage(int index) {
    char dir[1100];
    aoc_dir(index, dir, sizeof dir);
    Service *s = open_image(index, dir, "IStorage(aoc)");
    LOG("[fs] add-on content %d: %s%s\n", index, dir, s ? "" : " (missing)");
    extern void rt_title_menu_dlc(void);  // (runtime/ui/game_options.mm: the title menu's Downloadable Content button)
    if (s) rt_title_menu_dlc();
    return s;
}

// ------------------------------------------------------------------ host-directory filesystem
typedef struct { char root[1024]; bool save_history; } HostFs;
static bool g_save_history_session;
static atomic_bool g_save_history_dirty, g_save_history_retention;
static pthread_mutex_t save_history_lock = PTHREAD_MUTEX_INITIALIZER;

// Only the native Load transition can arm the one read of the archived data.
static pthread_mutex_t history_play_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic HistoryPlayStatus history_play_status;
static struct {
    uint8_t *data;
    size_t size;
    char id[65];
    uint64_t deadline;
    unsigned slot;
    bool master;
} history_play;

static void history_play_clear(HistoryPlayStatus status) {  // (lock held)
    free(history_play.data);
    history_play.data = NULL;
    atomic_store(&history_play_status, status);
}

RT_ON_RESET(history_play_reset) {
    pthread_mutex_lock(&history_play_lock);
    history_play_clear(HISTORY_PLAY_IDLE);
    pthread_mutex_unlock(&history_play_lock);
}

bool fs_history_play_available(void) {
    return g_site.history_pause_poll && g_save_history_session;
}

bool fs_history_play_ready(void) {
    return fs_history_play_available() && framepace_save_load_ui() &&
           !framepace_loading_ui() && !LD8(g_site.history_dialog_done);
}

HistoryPlayStatus fs_history_play_status(void) {
    pthread_mutex_lock(&history_play_lock);
    if (history_play.data && plat_now_ns() > history_play.deadline)
        history_play_clear(HISTORY_PLAY_INTERRUPTED);
    HistoryPlayStatus status = atomic_load(&history_play_status);
    pthread_mutex_unlock(&history_play_lock);
    return status;
}

// The native confirmation callback will proceed through the anchor slot after this succeeds.
bool fs_history_play_native(const char *id, int source_slot, unsigned anchor_slot, bool master) {
    if (!fs_history_play_ready() || anchor_slot >= 8) return false;
    size_t size;
    bool mode;
    uint8_t *data = sc_load_entry_read(sp_session_save_dir(), source_slot, id, &size, &mode);
    pthread_mutex_lock(&history_play_lock);
    bool armed = data && mode == master && !history_play.data && fs_history_play_ready();
    if (armed) {
        history_play.data = data;
        history_play.size = size;
        history_play.slot = anchor_slot;
        history_play.master = master;
        strcpy(history_play.id, id);
        history_play.deadline = plat_now_ns() + 30000000000ull;
        atomic_store(&history_play_status, HISTORY_PLAY_LOADING);
    } else {
        free(data);
    }
    pthread_mutex_unlock(&history_play_lock);
    return armed;
}

bool fs_history_play_request(const char *id) {
    if (!fs_history_play_ready()) return false;
    size_t size;
    bool master;
    uint8_t *data = sc_history_read(sp_session_save_dir(), id, &size, &master);
    pthread_mutex_lock(&history_play_lock);
    bool queued = data && !history_play.data && fs_history_play_ready();
    if (queued) {
        history_play.data = data;
        history_play.size = size;
        history_play.master = master;
        strcpy(history_play.id, id);
        history_play.deadline = plat_now_ns() + 5000000000ull;
        atomic_store(&history_play_status, HISTORY_PLAY_QUEUED);
    } else {
        if (!history_play.data)
            history_play_clear(data ? HISTORY_PLAY_INTERRUPTED : HISTORY_PLAY_BAD_SAVE);
        free(data);
    }
    pthread_mutex_unlock(&history_play_lock);
    return queued;
}

void rt_history_confirm(Cpu *cpu, int title) {
    if (atomic_load(&history_play_status) != HISTORY_PLAY_QUEUED || !!title != framepace_title_ui()) return;
    pthread_mutex_lock(&history_play_lock);
    if (atomic_load(&history_play_status) != HISTORY_PLAY_QUEUED) goto done;
    uint64_t manager = LD64(g_site.history_save_manager);
    if (plat_now_ns() > history_play.deadline || !manager || !fs_history_play_ready()) {
        history_play_clear(HISTORY_PLAY_INTERRUPTED);
        goto done;
    }

    // Ask the game for its first visible slot in the active difficulty. It supplies the normal load context,
    // including the difficulty, and remains on disk while the Load transition reads the archived payload.
    Cpu call = *cpu;
    call.x[0] = manager;
    call.x[1] = call.x[2] = 0;
    guest_call(&call, g_site.history_slot_info);
    uint64_t record = call.x[0];
    if (!record || !LD8(record + 0x300) || (LD8(record + 0x304) != 0) != history_play.master) {
        history_play_clear(HISTORY_PLAY_WRONG_MODE);
        goto done;
    }
    unsigned slot = LD32(record + 0x2fc);
    if (slot >= 8) {
        history_play_clear(HISTORY_PLAY_INTERRUPTED);
        goto done;
    }
    history_play.slot = slot;
    history_play.deadline = plat_now_ns() + 30000000000ull;
    atomic_store(&history_play_status, HISTORY_PLAY_LOADING);
    ST32(g_site.history_dialog_row, 0);
    ST32(g_site.history_dialog_slot, slot);
    ST8(g_site.history_dialog_confirmed, 1);
    ST8(g_site.history_dialog_done, 1);
done:
    pthread_mutex_unlock(&history_play_lock);
}

static uint8_t *history_play_file(const char *relative, uint64_t *size) {
    if (atomic_load(&history_play_status) != HISTORY_PLAY_LOADING) return NULL;
    uint8_t *data = NULL;
    pthread_mutex_lock(&history_play_lock);
    if (atomic_load(&history_play_status) == HISTORY_PLAY_LOADING) {
        char expected[] = "/0/game_data.sav";
        expected[1] += history_play.slot;
        if (plat_now_ns() > history_play.deadline) {
            history_play_clear(HISTORY_PLAY_INTERRUPTED);
        } else if (!strcmp(relative, expected)) {
            data = history_play.data;
            *size = history_play.size;
            history_play.data = NULL;
            atomic_store(&history_play_status, HISTORY_PLAY_IDLE);
            LOG("[saves] loading manual checkpoint %.64s through slot %u\n", history_play.id, history_play.slot);
        }
    }
    pthread_mutex_unlock(&history_play_lock);
    return data;
}

static void capture_manual_saves(void) {
    if (!atomic_load(&g_save_history_retention)) return;
    ScReport r = {0};
    if (sc_history_capture(sp_session_save_dir(), &r) != SC_OK) {
        fprintf(stderr, "[saves] manual history: %s\n", r.detail);
        atomic_store(&g_save_history_dirty, true);  // retry on the next commit
    }
    sc_report_free(&r);
}

void fs_manual_history_set_retention(bool retain) {
    atomic_store(&g_save_history_retention, retain);
}

void fs_manual_history_start(bool have_save_lock) {
    g_save_history_session = have_save_lock;
    fs_manual_history_set_retention(g_settings.retain_manual_saves);
    atomic_store(&g_save_history_dirty, false);
    if (g_save_history_session) capture_manual_saves();
}
typedef struct { int fd; char path[1100]; uint8_t *patched; uint64_t patched_size; bool written, save_written, album_written, aside, cut; } HostFile;  // (written: since its last Flush; aside, cut: save_aside)

// The game wrote a file of a save (game_data.sav, or caption.sav next to it: Master Mode's mark): the achievements
// read the save now, as played - before the game may load it back (after Ganon's end it does at once)
static void save_written(const char *path) {
    size_t n = strlen(path);
    if (n >= 13 && !strcmp(path + n - 13, "game_data.sav")) {
        ach_game_wrote(path);
        map_stamps_save_written(path);
    } else if (n >= 11 && !strcmp(path + n - 11, "caption.sav") && n < 1100) {
        char g[1100];
        snprintf(g, sizeof g, "%.*sgame_data.sav", (int)(n - 11), path);
        if (!access(g, F_OK)) ach_game_wrote(g);
    }
}
// (test only) runtime/services/test_warp.c: game_data.sav read with some values rewritten (SAVAGEWIND_TEST_WARP...)
bool test_warp_active(void);
void test_warp_patch(uint8_t *data, uint64_t size);
typedef struct { DIR *d; char path[1024]; int mode; } HostDir;

static const char *in_path(IpcReq *req, int i) {
    if (i < req->nx) return (const char *)(uintptr_t)req->x[i].addr;
    if (i < req->na) return (const char *)(uintptr_t)req->a[i].addr;
    return "";
}

static void host_path(HostFs *fs, const char *p, char *out, size_t n) {
    snprintf(out, n, "%s%s%s", fs->root, p[0] == '/' ? "" : "/", p);
}

static uint32_t errno_result(void) {
    if (errno == ENOENT || errno == ENOTDIR) return FS_PATH_NOT_FOUND;
    if (errno == EEXIST) return FS_PATH_EXISTS;
    if (errno == ENOTEMPTY) return FS_NOT_EMPTY;
    return MAKE_RESULT(2, 4000);
}

static bool is_save_path(const char *p) {
    size_t n = g_save_dir ? strlen(g_save_dir) : 0;
    return n && !strncmp(p, g_save_dir, n) && (p[n] == '/' || p[n] == '\\' || !p[n]);
}

extern void save_disk_full_notice(void);  // (ui/menu.mm)
extern void save_disk_failing_notice(void);  // (ui/menu.mm)
extern void save_not_written_notice(void);  // (ui/menu.mm)

#ifdef __linux__
static bool disk_full(int e) { return e == ENOSPC || e == EDQUOT; }
static bool not_allowed(int e) { return e == EACCES || e == EPERM || e == EROFS; }
static bool may_recover(int e) { return disk_full(e) || e == EIO; }
#endif

// A save operation that failed: whether to try again (it waited). On Windows another program can hold a save file for a
// moment (OneDrive's sync of a Desktop folder, an antivirus scan, a backup): opening, writing or renaming it then fails
// with EACCES. The game takes any error there as fatal: an SDK assertion in SaveMgrThread, "svcBreak(reason=0)" while
// "Saving..." showed (#568, #567; the same here with the save files held open by another process). So those errors
// are retried for up to 30 s (only the save thread waits: the game goes on with "Saving..." up). Errors the game
// expects (a file that doesn't exist yet, or already does) aren't logged.
static bool fs_retry(int *tries, const char *op, const char *path) {
    int e = errno;
    if (e == ENOENT || e == ENOTDIR || e == EEXIST || e == ENOTEMPTY) return false;
#ifdef _WIN32
    if ((e == EACCES || e == EBUSY || e == EPERM) && *tries < 600) {
        if (!(*tries)++) LOG("[fs] %s %s: %s, another program may hold it; trying again for up to 30 s\n", op, path, strerror(e));
        plat_sleep_until_ns(plat_now_ns() + 50000000ull);
        errno = e;
        return true;
    }
#endif
#ifdef __linux__
    // A full or failing disk closed the game in the middle of a save; the saving thread waits here instead, with a notice
    // each second, until the disk takes the write or the game is left.
    if (strcmp(op, "read") && strcmp(op, "open") && strcmp(op, "size of") && may_recover(e) &&
        is_save_path(path) && !g_rt_unwind) {
        if (!*tries) LOG("[fs] %s %s: %s; the save waits\n", op, path, strerror(e));
        if (*tries % 20 == 0) {
            if (disk_full(e)) save_disk_full_notice();
            else save_disk_failing_notice();
        }
        (*tries)++;
        plat_sleep_until_ns(plat_now_ns() + 50000000ull);
        errno = e;
        return true;
    }
    *tries = 0;
#endif
    LOG("[fs] %s %s failed: %s%s\n", op, path, strerror(e),
        *tries ? " (still held by another program: OneDrive, an antivirus or a backup tool can lock the save folder)" : "");
    errno = e;
    return false;
}

// The result of a write that failed. On Linux the game closes on an error of 3000 or more and plays on, without that
// save, on a lower one, so a save path gets FS_TARGET_LOCKED instead of 4000, and a notice when writing is not allowed.
static uint32_t write_result(const char *path) {
#ifdef __linux__
    int e = errno;
#endif
    uint32_t r = errno_result();
#ifdef __linux__
    if (is_save_path(path) && r == MAKE_RESULT(2, 4000)) {
        if (!may_recover(e)) save_not_written_notice();
        return FS_TARGET_LOCKED;
    }
#else
    (void)path;
#endif
    return r;
}

#ifdef __linux__
// Whether the save folder refuses writes: a read-only folder or file system, or one owned by another user. The player asks
// to save, and is told on screen when the folder can't be written to, because the game would say it saved all the same.
bool fs_save_refused(void) {
    char p[1200];
    struct stat sb;
    snprintf(p, sizeof p, "%s/save_0", g_save_dir);
    if (stat(p, &sb) || !S_ISDIR(sb.st_mode)) snprintf(p, sizeof p, "%s", g_save_dir);
    if (!access(p, W_OK | X_OK) || !not_allowed(errno)) return false;
    LOG("[fs] %s can't be written to: not saved\n", p);
    save_not_written_notice();
    return true;
}
#endif

// A write to a save file, all of it. A disk that fills up takes the part that fits and returns its size, no error: the
// rest is asked for again, so the error comes and the game doesn't take a cut save for a good one.
static bool write_whole(int fd, const char *data, int64_t size, int64_t off, const char *path) {
    int tries = 0;
    for (int64_t done = 0; done < size;) {
        ssize_t w = pwrite(fd, data + done, (size_t)(size - done), off + done);
        if (w > 0) {
            done += w;
            continue;
        }
        if (!w) errno = ENOSPC;
        if (errno != EINTR && !fs_retry(&tries, "write", path)) return false;
    }
    return true;
}

// A read of a save file, all of it or up to its end; -1 with errno when the disk fails it. A bad sector takes what comes
// before it and returns that size, no error: the rest is asked for again, so the error comes and a save that
// couldn't be read isn't taken for a short one.
static ssize_t read_whole(int fd, char *data, int64_t size, int64_t off, const char *path) {
    int tries = 0;
    int64_t done = 0;
    while (done < size) {
        ssize_t n = pread(fd, data + done, (size_t)(size - done), off + done);
        if (!n) break;
        if (n > 0) done += n;
        else if (errno != EINTR && !fs_retry(&tries, "read", path)) return -1;
    }
    return (ssize_t)done;
}

// Flush (nn::fs::IFile::Flush: the game flushes each file of a save, five a save) puts the file on the disk. Its data is
// already in the system's cache (pwrite), and the flush to the disk (_commit, FlushFileBuffers on Windows) waited on
// the thread saving: 1-3 ms a file on an NVMe drive, far more on a SATA SSD or a hard disk, so "Saving..." hitched
// (PR #881). It goes to a thread of its own, which opens the file again by its path, so the game's handle is never
// held: the save still reaches the disk moments later. Queued twice before its flush starts: flushed once.
#define FLUSH_QUEUE 32
static char *flush_queue[FLUSH_QUEUE];
static int flush_n;
static pthread_mutex_t flush_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t flush_cv = PTHREAD_COND_INITIALIZER;

static void *flusher(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&flush_lock);
        while (!flush_n) pthread_cond_wait(&flush_cv, &flush_lock);
        char *path = flush_queue[0];
        memmove(flush_queue, flush_queue + 1, sizeof *flush_queue * (size_t)--flush_n);
        pthread_mutex_unlock(&flush_lock);
        if (!plat_file_flush(path) && errno != ENOENT) LOG("[fs] flush %s failed: %s\n", path, strerror(errno));
        free(path);
    }
    return NULL;
}

// False when it can't be queued (no thread, or the queue is full): the caller flushes it itself
static bool flush_later(const char *path) {
    static int started;  // 0 not yet, 1 running, -1 couldn't start
    pthread_mutex_lock(&flush_lock);
    if (!started) {
        pthread_t t;
        started = pthread_create(&t, NULL, flusher, NULL) ? -1 : 1;
        if (started > 0) pthread_detach(t);
    }
    bool queued = false;
    for (int i = 0; i < flush_n && !queued; i++) queued = !strcmp(flush_queue[i], path);
    if (!queued && started > 0 && flush_n < FLUSH_QUEUE && (flush_queue[flush_n] = strdup(path))) flush_n++, queued = true;
    if (queued) pthread_cond_signal(&flush_cv);
    pthread_mutex_unlock(&flush_lock);
    return queued;
}

// The playthrough itself, not what goes with it. Any error reading a file closes the game: right for this one, which taken
// for empty would start a new game in its slot, unsaid. Without a slot's caption or the options it plays on with blank
// ones, so those only leave a line in the log.
static bool is_playthrough(const char *p) {
    size_t n = strlen(p);
    return n >= 13 && !strcmp(p + n - 13, "game_data.sav");
}

extern void save_unreadable_notice(void);  // (ui/menu.mm)

// A slot the player asks to load (native_save_history.c): false when its playthrough is there and the disk fails to read it.
bool fs_slot_readable(unsigned slot) {
    char p[2048], b[65536];
    snprintf(p, sizeof p, "%s/save_0/%u/game_data.sav", g_save_dir, slot);
    int fd, tries = 0;
    while ((fd = open(p, O_RDONLY)) < 0 && fs_retry(&tries, "open", p)) {}
    if (fd < 0) return errno == ENOENT || errno == ENOTDIR;
    ssize_t n;
    for (int64_t off = 0; (n = read_whole(fd, b, sizeof b, off, p)) > 0;) off += n;
    close(fd);
    return !n;
}

#ifdef __linux__
// A .sav the game writes whole goes to <path>.new, which takes its place once closed (save_replace): the older save
// stays until then, whatever stops the new one. 0 for what is written in place: a part of a file, a link, or a folder
// that takes no new file. -1 with errno when <path>.new can't be made: nothing is written.
static int save_aside(HostFile *f, int64_t size) {
    size_t n = strlen(f->path);
    struct stat sb;
    if (f->aside) return 1;
    if (!is_save_path(f->path) || n < 4 || strcmp(f->path + n - 4, ".sav") || lstat(f->path, &sb) ||
        !S_ISREG(sb.st_mode) || (size && size < sb.st_size)) return 0;
    char p[1110];
    snprintf(p, sizeof p, "%s.new", f->path);
    int fd, tries = 0;
    while ((fd = open(p, O_CREAT | O_TRUNC | O_RDWR, sb.st_mode & 0777)) < 0 && fs_retry(&tries, "create", p)) {}
    if (fd < 0) return not_allowed(errno) ? 0 : -1;
    fchmod(fd, sb.st_mode & 07777);  // (whatever the umask)
    close(f->fd);
    f->fd = fd;
    return f->aside = true;
}

// The new save, closed: on the disk, then in the older one's place. Flushed here, not later (flush_later): a power cut
// after the exchange would leave neither. A flush that failed isn't tried again: the kernel drops what it couldn't write.
static bool save_replace(HostFile *f) {
    char p[1110];
    snprintf(p, sizeof p, "%s.new", f->path);
    int tries = 0, r = -1;
    if (!f->cut && (r = fsync(f->fd))) LOG("[fs] flush %s failed: %s\n", p, strerror(errno));
    while (!r && (r = rename(p, f->path)) && fs_retry(&tries, "replace", f->path)) r = 0;
    if (!r) return true;
    if (!f->cut) save_not_written_notice();
    unlink(p);
    LOG("[fs] save: %s stays as it was\n", f->path);
    return false;
}
#endif

// The game closed the file's session: its host descriptor (a Windows handle each) and the copy of the save go.
static void file_close(Service *s) {
    HostFile *f = s->state;
    if (!f) return;
    s->state = NULL;
#ifdef __linux__
    if (f->aside) {
        kernel_host_work_begin();  // (a flush, and maybe a wait: the game's other threads of the core go on)
        if (!save_replace(f)) f->save_written = false;
        kernel_host_work_end();
    }
#endif
    if (f->fd >= 0 && close(f->fd)) LOG("[fs] close %s failed: %s\n", f->path, strerror(errno));
    if (f->save_written) save_written(f->path);
    if (f->album_written) {
        extern void photo_album_export(const char *save_path);
        photo_album_export(f->path);
    }
    free(f->patched);
    free(f);
}

static void dir_close(Service *s) {
    HostDir *d = s->state;
    if (!d) return;
    s->state = NULL;
    if (d->d) closedir(d->d);
    free(d);
}

static void file_op(Service *s, IpcReq *req, IpcResp *resp) {
    HostFile *f = s->state;
    switch (req->cmd) {
    case 0: {  // Read(option, offset, size) -> B
        int64_t off = IN(int64_t, 8), size = IN(int64_t, 16);
        IpcBuf *b = out_buf(req, 0);
        if ((uint64_t)size > b->size) size = (int64_t)b->size;
        kernel_watch_write("file read", b->addr, (uint64_t)size);
        #ifdef _WIN32
                if (plat_guest_sparse_heap_enabled()) plat_commit(b->addr, (uint64_t)size);
        #endif
        ssize_t n;
        if (f->patched) {  // (test warp or manual checkpoint)
            n = off >= 0 && (uint64_t)off < f->patched_size ? (ssize_t)((uint64_t)size < f->patched_size - (uint64_t)off ? (uint64_t)size : f->patched_size - (uint64_t)off) : 0;
            if (n > 0) memcpy((void *)(uintptr_t)b->addr, f->patched + off, (size_t)n);
        } else if (f->fd < 0) {
            n = 0;
        } else {
            uint64_t ft0 = plat_now_ns();
            // A playthrough the disk doesn't give: the game starts a new one on 0 bytes and closes on an error. So it waits
            // here, with a notice up, for the disk to come back. (a reboot from the menu cancels)
            for (;;) {
                guest_os_write_begin(b->addr, size > 0 ? (uint64_t)size : 0);  // (opt tex_track: pread into read-only pages fails)
                n = read_whole(f->fd, (char *)(uintptr_t)b->addr, size, off, f->path);
                guest_os_write_end();
                if (n < 0 && is_save_path(f->path)) save_unreadable_notice();
                if (n >= 0 || !is_playthrough(f->path) || g_rt_unwind) break;
                for (int i = 0; i < 100 && !g_rt_unwind; i++) plat_sleep_until_ns(plat_now_ns() + 50000000ull);
            }
            perfcount_add(PC_FILE_READS, 1), perfcount_add(PC_FILE_NS, plat_now_ns() - ft0);
            if (n > 0) perfcount_add(PC_FILE_BYTES, (uint64_t)n);
        }
        if (strstr(f->path, "savedata")) {
            LOG("[save] read %s off %lld size %lld -> guest %llx\n", f->path, (long long)off, (long long)size, (unsigned long long)b->addr);
        }
        OUT(int64_t, 0) = n < 0 ? 0 : n;
        resp_size(resp, 8);
        break;
    }
    case 1: {  // Write(option, offset, size) <- A
        if (f->fd < 0 || (is_save_path(f->path) && bench_drops_save())) break;
        int64_t off = IN(int64_t, 8), size = IN(int64_t, 16);
        IpcBuf *a = in_buf(req, 0);
        if (strstr(f->path, "savedata"))
            LOG("[save] write %s off %lld size %lld <- guest %llx\n", f->path, (long long)off, (long long)size, (unsigned long long)a->addr);
#ifdef __linux__
        if (!off && size && save_aside(f, size) < 0) {
            resp->result = write_result(f->path);
            break;
        }
#endif
        if (!write_whole(f->fd, (const char *)(uintptr_t)a->addr, size, off, f->path)) resp->result = write_result(f->path), f->cut = true;
        else if (is_save_path(f->path)) ach_autosave_note_write();  // (#1275)
        f->written = true;
        free(f->patched);  // (the game saved: its own data from now on)
        f->patched = NULL;
        break;
    }
    case 2:  // Flush
        if (f->aside) break;  // (when it's closed: save_replace)
        if (f->fd >= 0 && f->written && !(is_save_path(f->path) && bench_drops_save()) && !flush_later(f->path) && fsync(f->fd))
            LOG("[fs] flush %s failed: %s\n", f->path, strerror(errno));  // (only said, as the flusher does)
        f->written = false;
        break;
    case 3: {
        if (f->fd < 0 || (is_save_path(f->path) && bench_drops_save())) break;
#ifdef __linux__
        if (!IN(int64_t, 0)) {
            if (save_aside(f, 0) < 0) {
                resp->result = write_result(f->path);
                break;
            }
            f->cut = false;
        }
#endif
        int tries = 0, r;
        while ((r = ftruncate(f->fd, IN(int64_t, 0))) && fs_retry(&tries, "resize", f->path)) {}
        if (r) resp->result = write_result(f->path), f->cut = true;
        f->written = true;
        break;
    }
    case 4: {
        struct stat sb = {0};
        int tries = 0, r = 0;
        while (!f->patched && f->fd >= 0 && (r = fstat(f->fd, &sb)) && fs_retry(&tries, "size of", f->path)) {}
        if (r && is_playthrough(f->path)) { resp->result = errno_result(); break; }
        OUT(int64_t, 0) = f->patched ? (int64_t)f->patched_size : r ? 0 : sb.st_size;
        resp_size(resp, 8);
        break;
    }
    default: LOG("[fs] IFile cmd %u (ok)\n", req->cmd);
    }
}

// (the disk's work, and the waits of fs_retry, with the thread's core let go: see storage)
static void file(Service *s, IpcReq *req, IpcResp *resp) {
    kernel_host_work_begin();
    file_op(s, req, resp);
    kernel_host_work_end();
}

static void directory(Service *s, IpcReq *req, IpcResp *resp) {
    HostDir *d = s->state;
    switch (req->cmd) {
    case 0: {  // Read -> B buffer of 0x310-byte entries
        IpcBuf *b = out_buf(req, 0);
        uint8_t *out = (uint8_t *)(uintptr_t)b->addr;
        int64_t max = (int64_t)(b->size / 0x310), n = 0;
        struct dirent *e;
        while (n < max && (e = readdir(d->d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
#ifdef _WIN32  // no d_type
            char full[2048];
            struct stat es;
            snprintf(full, sizeof full, "%s/%s", d->path, e->d_name);
            bool isdir = !stat(full, &es) && S_ISDIR(es.st_mode);
#else
            bool isdir = e->d_type == DT_DIR;
#endif
            if ((isdir && !(d->mode & 1)) || (!isdir && !(d->mode & 2))) continue;
            uint8_t *ent = out + n * 0x310;
            memset(ent, 0, 0x310);
            strncpy((char *)ent, e->d_name, 0x300);
            ent[0x304] = isdir ? 0 : 1;
            if (!isdir) {
                char p[2048];
                struct stat sb;
                snprintf(p, sizeof p, "%s/%s", d->path, e->d_name);
                if (!stat(p, &sb)) *(int64_t *)(ent + 0x308) = sb.st_size;
            }
            n++;
        }
        OUT(int64_t, 0) = n;
        resp_size(resp, 8);
        break;
    }
    case 1: {  // GetEntryCount
        long pos = telldir(d->d);
        rewinddir(d->d);
        int64_t n = 0;
        struct dirent *e;
        while ((e = readdir(d->d)))
            if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) n++;
        seekdir(d->d, pos);
        OUT(int64_t, 0) = n;
        resp_size(resp, 8);
        break;
    }
    }
}

static int rm_rf(const char *p, bool keep_root) {
    DIR *d = opendir(p);
    if (!d) return unlink(p);
    int failed = 0;  // errno of the first one that stays
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char c[2048];
        snprintf(c, sizeof c, "%s/%s", p, e->d_name);
        if (rm_rf(c, false) && errno != ENOENT && !failed) failed = errno;
    }
    closedir(d);
    if (!failed) return keep_root ? 0 : rmdir(p);
    errno = failed;
    return -1;
}

// Gameplay > Default compendium pictures: the player's picture of a Hyrule Compendium entry (pict_book/<entry>.jpg in the
// save) is read as the one the game sells for that entry (UI/PictureBook/<entry>.jpg, a mod's first). The save keeps the
// player's own, back with the option off. NULL: not one of those, or no such picture.
static uint8_t *compendium_picture(const char *path, uint64_t *size) {
    if (!g_settings.compendium_default_pictures || !is_save_path(path)) return NULL;
    const char *at = strstr(path, "/pict_book/");
    size_t len = strlen(path), n = 0;
    if (!at || len < 4 || strcmp(path + len - 4, ".jpg")) return NULL;
    char rel[256], host[1200];
    if (snprintf(rel, sizeof rel, "UI/PictureBook/%s", at + 11) >= (int)sizeof rel || strchr(at + 11, '/')) return NULL;
    if (!mods_find_file("", rel, host, sizeof host, NULL, 0)) snprintf(host, sizeof host, "%s/%s", g_romfs_dir ? g_romfs_dir : "", rel);
    uint8_t *data = gf_load(host, 4u << 20, &n);
    *size = n;
    return data;
}

static void filesystem_op(Service *s, IpcReq *req, IpcResp *resp) {
    HostFs *fs = s->state;
    char p[2048], p2[2048];
    host_path(fs, in_path(req, 0), p, sizeof p);
    static int log_saves = -1;  // SAVAGEWIND_LOG_SAVES=1: what the game creates, deletes and renames in its save folder
    if (log_saves < 0) log_saves = getenv("SAVAGEWIND_LOG_SAVES") && strcmp(getenv("SAVAGEWIND_LOG_SAVES"), "0");
    if (log_saves && (req->cmd <= 6 || req->cmd == 13)) {
        static const char *const what[] = {"create", "delete", "mkdir", "rmdir", "rmdir -r", "rename", "rename dir"};
        if (req->cmd == 5 || req->cmd == 6) host_path(fs, in_path(req, 1), p2, sizeof p2);
        LOG("[fs] save: %s %s%s%s\n", req->cmd == 13 ? "clean dir" : what[req->cmd], p,
            req->cmd == 5 || req->cmd == 6 ? " -> " : "", req->cmd == 5 || req->cmd == 6 ? p2 : "");
    }
    if (is_save_path(p) && (req->cmd <= 6 || req->cmd == 13 || (req->cmd == 8 && (IN(uint32_t, 0) & 2))) && bench_drops_save()) {
        if (req->cmd == 8) {
            HostFile *f = calloc(1, sizeof *f);
            f->fd = -1;
            strlcpy(f->path, p, sizeof f->path);
            Service *fsvc = service_new("IFile", file, f);
            fsvc->on_close = file_close;
            ipc_return_object(resp, fsvc);
        }
        return;
    }
    if (fs->save_history && (req->cmd <= 6 || req->cmd == 13 ||
                             (req->cmd == 8 && (IN(uint32_t, 0) & 2))))
        atomic_store(&g_save_history_dirty, true);
    int tries = 0, r;
    switch (req->cmd) {
    case 0: {  // CreateFile(option, size)
        int fd;
        while ((fd = open(p, O_CREAT | O_EXCL | O_RDWR, 0644)) < 0 && fs_retry(&tries, "create", p)) {}
        if (fd < 0) { resp->result = write_result(p); break; }
        while ((r = ftruncate(fd, IN(int64_t, 8))) && fs_retry(&tries, "resize", p)) {}
        if (r) {  // not left there half made: made again, it would be one that exists already
            resp->result = write_result(p);
            close(fd);
            unlink(p);
        } else if (close(fd)) {
            LOG("[fs] close %s failed: %s\n", p, strerror(errno));
        }
        break;
    }
    case 1:
        while ((r = unlink(p)) && fs_retry(&tries, "delete", p)) {}
        if (r) resp->result = write_result(p);
        break;
    case 2:
        while ((r = mkdir(p, 0755)) && fs_retry(&tries, "create folder", p)) {}
        if (r) resp->result = write_result(p);
        break;
    case 3:
        while ((r = rmdir(p)) && fs_retry(&tries, "delete folder", p)) {}
        if (r) resp->result = write_result(p);
        break;
    case 4:
        while ((r = rm_rf(p, false)) && fs_retry(&tries, "delete folder", p)) {}
        if (r) resp->result = write_result(p);
        break;
    case 5: case 6:
        host_path(fs, in_path(req, 1), p2, sizeof p2);
        while ((r = rename(p, p2)) && fs_retry(&tries, "rename", p)) {}
        if (r) resp->result = write_result(p);
        else if (strlen(p2) >= 13 && !strcmp(p2 + strlen(p2) - 13, "game_data.sav")) ach_set_active(p2);  // (saved via a temp file)
        if (!r) {
            save_written(p2);
            if (is_save_path(p2) && (strstr(p2, "/album/") || strstr(p2, "\\album\\")) && strlen(p2) >= 4 &&
                !strcmp(p2 + strlen(p2) - 4, ".jpg")) {
                extern void photo_album_export(const char *save_path);
                photo_album_export(p2);
            }
        }
        break;
    case 7: {  // GetEntryType
        struct stat sb;
        if (stat(p, &sb)) {
            if (errno != ENOENT && errno != ENOTDIR) LOG("[fs] look for %s failed: %s\n", p, strerror(errno));
            resp->result = FS_PATH_NOT_FOUND;
            break;
        }
        OUT(uint32_t, 0) = S_ISDIR(sb.st_mode) ? 0 : 1;
        resp_size(resp, 4);
        break;
    }
    case 8: {  // OpenFile(mode)
        uint32_t mode = IN(uint32_t, 0);
        int fd;
        while ((fd = open(p, (mode & 2) ? O_RDWR : O_RDONLY)) < 0 &&
               fs_retry(&tries, (mode & 2) ? "open to write" : "open", p)) {}
        if (fd < 0) { resp->result = (mode & 2) ? write_result(p) : errno_result(); break; }
        HostFile *f = calloc(1, sizeof *f);
        f->fd = fd;
        strlcpy(f->path, p, sizeof f->path);
        size_t pl = strlen(p);
        if ((mode & 2) && is_save_path(p) && strstr(p, ".sav")) kernel_save_thread();
        f->save_written = (mode & 2) && ((pl >= 13 && !strcmp(p + pl - 13, "game_data.sav")) ||
                                         (pl >= 11 && !strcmp(p + pl - 11, "caption.sav")));
        f->album_written = (mode & 2) && is_save_path(p) && (strstr(p, "/album/") || strstr(p, "\\album\\")) &&
                           pl >= 4 && !strcmp(p + pl - 4, ".jpg");
        if (pl >= 13 && !strcmp(p + pl - 13, "game_data.sav")) {  // the playthrough being played (achievements)
            ach_set_active(p);
            if (!(mode & 2)) actor_patch_save_read();
            if (!(mode & 2)) ach_game_loaded(p);  // (opened to read: loaded; to write, it's being saved over)
            if (log_saves) LOG("[fs] save: open %s %s\n", mode & 2 ? "write" : "read", p);
        }
        if (fs->save_history && !(mode & 2))
            f->patched = history_play_file(p + strlen(fs->root), &f->patched_size);
        if (!f->patched && !(mode & 2)) f->patched = compendium_picture(p, &f->patched_size);
        if (!f->patched && pl >= 13 && !strcmp(p + pl - 13, "game_data.sav") && test_warp_active()) {
            struct stat sb;
            if (!fstat(fd, &sb) && sb.st_size > 0 && (f->patched = malloc((size_t)sb.st_size)) &&
                pread(fd, f->patched, (size_t)sb.st_size, 0) == (ssize_t)sb.st_size) {
                f->patched_size = (uint64_t)sb.st_size;
                test_warp_patch(f->patched, f->patched_size);
            } else {
                free(f->patched);
                f->patched = NULL;
            }
        }
        if (pl >= 13 && !strcmp(p + pl - 13, "game_data.sav") && !(mode & 2)) {
            char from[1300] = "";  // (a manual checkpoint's folder: save_convert.c sc_history_read)
            if (f->patched && fs->save_history)
                snprintf(from, sizeof from, "%s-manual-history/%s", sp_session_save_dir(), history_play.id);
            map_stamps_save_read(p, f->patched, f->patched_size, *from ? from : NULL);
        }
        Service *fsvc = service_new("IFile", file, f);
        fsvc->on_close = file_close;
        ipc_return_object(resp, fsvc);
        break;
    }
    case 9: {  // OpenDirectory(mode)
        DIR *d = opendir(p);
        if (!d) { resp->result = errno_result(); break; }
        HostDir *hd = calloc(1, sizeof *hd);
        hd->d = d;
        hd->mode = (int)IN(uint32_t, 0);
        snprintf(hd->path, sizeof hd->path, "%s", p);
        Service *dsvc = service_new("IDirectory", directory, hd);
        dsvc->on_close = dir_close;
        ipc_return_object(resp, dsvc);
        break;
    }
    case 10:  // Commit: the files of a slot have been written
        if (log_saves && is_save_path(p)) LOG("[fs] save: commit %s\n", fs->root);
        if (fs->save_history && atomic_load(&g_save_history_retention) && atomic_load(&g_save_history_dirty)) {
            pthread_mutex_lock(&save_history_lock);
            if (atomic_exchange(&g_save_history_dirty, false)) capture_manual_saves();
            pthread_mutex_unlock(&save_history_lock);
        }
        break;
    case 11: case 12: OUT(int64_t, 0) = 0x40000000; resp_size(resp, 8); break;
    case 13:
        if (rm_rf(p, true) && errno != ENOENT) LOG("[fs] empty folder %s failed: %s\n", p, strerror(errno));
        break;
    case 14: memset(resp->data, 0, 0x20); resp_size(resp, 0x20); break;
    default: LOG("[fs] IFileSystem cmd %u (ok)\n", req->cmd);
    }
}

static void filesystem(Service *s, IpcReq *req, IpcResp *resp) {  // (its core let go, as file)
    kernel_host_work_begin();
    filesystem_op(s, req, resp);
    kernel_host_work_end();
}

static Service *open_host_fs(const char *sub) {
    HostFs *fs = calloc(1, sizeof *fs);
    g_save_dir = sp_session_save_dir();  // SAVAGEWIND_SAVE_DIR (test runs use a scratch copy), else the active save profile
    fs->save_history = g_save_history_session && !strcmp(sub, "save_0");
    snprintf(fs->root, sizeof fs->root, "%s/%s", g_save_dir, sub);
    char cmd[1200];
    snprintf(cmd, sizeof cmd, "%s", fs->root);
    for (char *q = cmd + 1; *q; q++)
        if (*q == '/') { *q = 0; mkdir(cmd, 0755); *q = '/'; }
    mkdir(cmd, 0755);
    LOG("[fs] mounted host directory %s\n", fs->root);
    return service_new("IFileSystem", filesystem, fs);
}

// ------------------------------------------------------------------ fsp-srv
SERVICE("fsp-srv", fsp_srv) {
    (void)s;
    switch (req->cmd) {
    case 1: break;  // SetCurrentProcess
    case 18: ipc_return_object(resp, open_host_fs("sdcard")); break;
    case 22: break;  // CreateSaveDataFileSystem
    case 51: case 53: {  // OpenSaveDataFileSystem(space, attribute)
        uint8_t type = IN(uint8_t, 0x8 + 0x18);  // attribute.type
        char sub[64];
        snprintf(sub, sizeof sub, "save_%u", type);
        ipc_return_object(resp, open_host_fs(sub));
        break;
    }
    case 200: ipc_return_object(resp, open_romfs_storage()); break;  // OpenDataStorageByCurrentProcess
    case 202: {  // OpenDataStorageByDataId: add-on content, or system data archives (not available)
        uint64_t id = IN(uint64_t, 8), base = fs_aoc_base_id();
        Service *aoc = id > base && id <= base + AOC_MAX && aoc_usable() ? open_aoc_storage((int)(id - base)) : NULL;
        if (aoc) { ipc_return_object(resp, aoc); break; }
        LOG("[fs] OpenDataStorageByDataId %llx (not available)\n", (unsigned long long)id);
        resp->result = MAKE_RESULT(2, 1001);
        break;
    }
    case 1005: OUT(uint32_t, 0) = 0; resp_size(resp, 4); break;  // GetGlobalAccessLogMode
    case 1003: case 1004: case 1006: break;
    case 1011: memset(resp->data, 0, 0x10); resp_size(resp, 0x10); break;
    default: LOG("[fs] fsp-srv cmd %u (ok)\n", req->cmd);
    }
}
