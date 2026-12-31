// Playing straight from the player's .nup (nup_mount.h)
#include "nup_mount.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "gamefs.h"
#include "paths.h"
#include "platform.h"

enum { PARTS = NUP_RECORD_MAX };
typedef struct { char path[1100]; uint64_t size; uint8_t sha[32]; } Part;
typedef struct { Nup *n; bool borrowed; int files; int *item; } Served;  // (the ExeFS's files aren't served: they are on the disk)

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static NupMountState state;
static char mounted_root[1100], first_path[1100], missed_path[1100];
static NupMountState missed;  // (nup_mount_fallback)

static const char *served_path(void *self, int i) { Served *s = self; return nup_file_path(s->n, s->item[i]); }
static uint64_t served_size(void *self, int i) { Served *s = self; return nup_file_size(s->n, s->item[i]); }
static bool served_read(void *self, int i, void *dst, uint64_t n, uint64_t off) {
    Served *s = self;
    if (nup_read(s->n, s->item[i], dst, n, off)) return true;
    static _Atomic int said;
    if (said++ < 20)
        fprintf(stderr, "[nup] can't read %s at %llu (%llu bytes): the .nup is damaged, or its disk is gone\n",
                nup_file_path(s->n, s->item[i]), (unsigned long long)off, (unsigned long long)n);
    return false;
}
static void served_free(void *self) {
    Served *s = self;
    if (!s->borrowed) nup_close(s->n);
    free(s->item), free(s);
}

static bool absolute(const char *p) {
    return p[0] == '/' || p[0] == '\\' || (p[0] && p[1] == ':');
}

// Which setup of the folders beside nup.txt this is: which there are, and when System/ in each was made (its last file put in).
// A line of its own in nup.txt says it, as a comment: SWMM+ reads the file too.
#define KEPT "# extracted copy "
static void folder_stamp(const char *root, char out[17]) {
    static const char *const top[] = {"romfs", "aoc1", "aoc2"};
    uint64_t h = 0xCBF29CE484222325ull;
    for (int i = 0; i < 3; i++) {
        char p[1200];
        struct stat st;
        snprintf(p, sizeof p, "%s/%s/System", root, top[i]);
        uint64_t t = stat(p, &st) ? 0 : (uint64_t)st.st_mtime;
        for (int k = 0; k < 8; k++) h = (h ^ (t >> 8 * k & 0xFF)) * 0x100000001B3ull;
    }
    snprintf(out, 17, "%016llx", (unsigned long long)h);
}
static bool folder_there(const char *root) {
    char p[1200];
    struct stat st;
    snprintf(p, sizeof p, "%s/romfs", root);
    return !stat(p, &st) && S_ISDIR(st.st_mode);
}
static bool folder_same(const char *root) {  // the one nup.txt was written beside
    char p[1200], line[1400], stamp[17];
    bool same = false;
    folder_stamp(root, stamp);
    snprintf(p, sizeof p, "%s/" NUP_RECORD, root);
    FILE *f = fopen(p, "rb");
    while (f && !same && fgets(line, sizeof line, f))
        same = !strncmp(line, KEPT, sizeof KEPT - 1) && !strncmp(line + sizeof KEPT - 1, stamp, 16);
    if (f) fclose(f);
    return same;
}

// nup.txt's lines: "nup <size> <sha256> <path>"; the number of them, 0: there is no such file, -1: not readable as one
static int record_read(const char *root, Part *part) {
    char p[1200], line[1400];
    snprintf(p, sizeof p, "%s/" NUP_RECORD, root);
    FILE *f = fopen(p, "rb");
    if (!f) return 0;
    int n = 0;
    while (n >= 0 && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0] || line[0] == '#') continue;
        unsigned long long size;
        char sha[65];
        int at = 0;
        if (n == PARTS || sscanf(line, "nup %llu %64[0-9a-f] %n", &size, sha, &at) != 2 || !at || strlen(sha) != 64 ||
            !line[at] || strlen(line + at) >= sizeof part->path) { n = -1; break; }
        part[n].size = size;
        for (int i = 0; i < 32; i++) {
            unsigned b;
            sscanf(sha + 2 * i, "%2x", &b);
            part[n].sha[i] = (uint8_t)b;
        }
        strcpy(part[n++].path, line + at);
    }
    fclose(f);
    return n ? n : -1;
}

bool nup_record_write(const char *root, const Nup *n, bool kept) {
    char p[1200], tmp[1200], real_root[1100];
    snprintf(p, sizeof p, "%s/" NUP_RECORD, root), snprintf(tmp, sizeof tmp, "%s/" NUP_RECORD ".new", root);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    fprintf(f, "# Savage Wind plays the game from this .nup file. To use another one, or to move it, choose it again in\n"
               "# Savage Wind Configuration.\n");
    if (kept) {
        char stamp[17];
        folder_stamp(root, stamp);
        fprintf(f, KEPT "%s\n", stamp);
    }
    bool ok = true, have_root = rt_real_path(rt_data_root(), real_root, sizeof real_root);
    for (int k = 0; k < nup_parts(n); k++) {
        const char *path;
        uint64_t size;
        uint8_t sha[32];
        char full[1100], hex[65];
        nup_part(n, k, &path, &size, sha);
        if (!rt_real_path(path, full, sizeof full)) { ok = false; break; }
        size_t r = have_root ? strlen(real_root) : 0;
        const char *name = r && !strncmp(full, real_root, r) && (full[r] == '/' || full[r] == '\\') ? full + r + 1 : full;
        for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", sha[i]);
        ok &= !strpbrk(name, "\r\n") && fprintf(f, "nup %llu %s %s\n", (unsigned long long)size, hex, name) > 0;
    }
    ok &= !fclose(f);
    if (ok) ok = plat_file_flush(tmp), remove(p), ok = ok && !rename(tmp, p);
    if (!ok) remove(tmp);
    return ok;
}

int nup_record_paths(const char *root, char path[][1100], int max) {
    Part part[PARTS];
    int n = record_read(root, part);
    for (int k = 0; k < n && k < max; k++) snprintf(path[k], 1100, "%s", part[k].path);
    return n < 0 ? 0 : n < max ? n : max;
}

bool nup_record_same(const char *root, const Nup *n) {
    Part part[PARTS];
    int parts = record_read(root, part);
    if (parts <= 0 || parts != nup_parts(n)) return false;
    for (int k = 0; k < parts; k++) {
        const char *p;
        uint64_t size;
        uint8_t sha[32];
        bool found = false;
        nup_part(n, k, &p, &size, sha);
        for (int i = 0; i < parts; i++) found |= part[i].size == size && !memcmp(part[i].sha, sha, 32);
        if (!found) return false;
    }
    return true;
}

// Serves n's files under root: all of them, or all but the ExeFS's. n is taken unless borrowed, on failure too.
static bool serve(const char *root, Nup *n, bool all) {
    char abs_root[2300];
    Served *s = calloc(1, sizeof *s);
    if (s) s->item = malloc(((size_t)nup_files(n) + 1) * sizeof *s->item), s->n = n, s->borrowed = all;
    if (!s || !s->item) {
        free(s);
        if (!all) nup_close(n);
        return false;
    }
    for (int i = 0; i < nup_files(n); i++)
        if (all || strncmp(nup_file_path(n, i), "exefs/", 6)) s->item[s->files++] = i;
    if (absolute(root)) snprintf(abs_root, sizeof abs_root, "%s", root);
    else snprintf(abs_root, sizeof abs_root, "%s/%s", rt_data_root(), root);
    uint64_t stamp = 0xCBF29CE484222325ull;  // (its parts' SHA-256, together)
    for (int k = 0; k < nup_parts(n); k++) {
        const char *part;
        uint64_t size;
        uint8_t sha[32];
        nup_part(n, k, &part, &size, sha);
        for (int i = 0; i < 32; i++) stamp = (stamp ^ sha[i]) * 0x100000001B3ull;
    }
    GfPack pack = {s, s->files, served_path, served_size, served_read, served_free, stamp};
    return gf_mount(root, abs_root, &pack);
}

static NupMountState mount_record(const char *root) {
    Part part[PARTS];
    char found[700] = "";
    struct stat st;
    int parts = record_read(root, part);
    if (!parts) return NUP_MOUNT_NONE;
    if (parts < 0) { fprintf(stderr, "[nup] %s/" NUP_RECORD " can't be read\n", root); return NUP_MOUNT_BAD; }
    snprintf(first_path, sizeof first_path, "%s", part[0].path);
    const char *paths[PARTS];
    for (int k = 0; k < parts; k++) {
        paths[k] = part[k].path;
        if (stat(paths[k], &st)) { fprintf(stderr, "[nup] %s isn't there\n", paths[k]); return NUP_MOUNT_MISSING; }
        if ((uint64_t)st.st_size != part[k].size) { fprintf(stderr, "[nup] %s is another file now (its size)\n", paths[k]); return NUP_MOUNT_CHANGED; }
    }
    uint64_t t0 = plat_now_ns();
    NupResult r;
    NupContents c = {0};
    Nup *n = nup_open(paths, parts, &r, found, sizeof found);
    for (int k = 0; n && k < parts; k++) {
        const char *p;
        uint64_t size;
        uint8_t sha[32];
        nup_part(n, k, &p, &size, sha);
        if (memcmp(sha, part[k].sha, 32)) {
            fprintf(stderr, "[nup] %s is another file now (its index)\n", paths[k]);
            nup_close(n);
            return NUP_MOUNT_CHANGED;
        }
    }
    if (n) r = nup_plan(n, &c, found, sizeof found);
    if (r != NUP_OK || !c.game) {
        fprintf(stderr, "[nup] %s: problem %d %s\n", paths[0], (int)r, found);
        nup_close(n);
        return NUP_MOUNT_BAD;
    }
    int files = nup_files(n);
    if (!serve(root, n, false)) return NUP_MOUNT_BAD;
    fprintf(stderr, "[nup] playing from %s: game %s%s, %d files, ready in %.2f s\n", paths[0], c.version,
            c.dlc ? " and its DLC" : "", files, (double)(plat_now_ns() - t0) / 1e9);
    return NUP_MOUNT_OK;
}

static NupMountState mount_now(const char *root) {
    Part part[PARTS];
    static bool said;
    const bool there = folder_there(root);
    if (there && !folder_same(root)) {  // (set up after the .nup, or with none)
        if (!said && record_read(root, part)) fprintf(stderr, "[nup] %s has another extracted copy than the .nup of " NUP_RECORD ": playing from it\n", root), said = true;
        return NUP_MOUNT_NONE;
    }
    NupMountState s = mount_record(root);
    if (!there || s == NUP_MOUNT_OK || s == NUP_MOUNT_NONE) return s;
    // The extracted copy the .nup was made from: the same game
    if (!said) fprintf(stderr, "[nup] playing from the extracted copy in %s instead\n", root);
    said = true;
    missed = s;
    snprintf(missed_path, sizeof missed_path, "%s", first_path);
    first_path[0] = 0;
    return NUP_MOUNT_NONE;
}

NupMountState nup_mount(const char *root) {
    pthread_mutex_lock(&lock);
    if (state != NUP_MOUNT_OK || strcmp(mounted_root, root)) {
        gf_mount(NULL, NULL, NULL);
        first_path[0] = 0, missed = NUP_MOUNT_NONE;
        snprintf(mounted_root, sizeof mounted_root, "%s", root);
        state = mount_now(root);
    }
    NupMountState s = state;
    pthread_mutex_unlock(&lock);
    return s;
}

bool nup_mount_check(const char *root, Nup *n) {
    pthread_mutex_lock(&lock);
    state = NUP_MOUNT_NONE, mounted_root[0] = first_path[0] = 0;
    bool ok = serve(root, n, true);
    pthread_mutex_unlock(&lock);
    return ok;
}

void nup_unmount(void) {
    pthread_mutex_lock(&lock);
    gf_mount(NULL, NULL, NULL);
    missed = NUP_MOUNT_NONE;
    state = NUP_MOUNT_NONE, mounted_root[0] = first_path[0] = 0;
    pthread_mutex_unlock(&lock);
}

NupMountState nup_mount_state(void) {
    pthread_mutex_lock(&lock);
    NupMountState s = state;
    pthread_mutex_unlock(&lock);
    return s;
}

NupMountState nup_mount_fallback(char *path, size_t cap) {
    pthread_mutex_lock(&lock);
    NupMountState s = missed;
    if (cap) snprintf(path, cap, "%s", s == NUP_MOUNT_NONE ? "" : missed_path);
    pthread_mutex_unlock(&lock);
    return s;
}

const char *nup_mount_path(void) { return first_path; }
