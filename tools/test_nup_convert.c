// The game files to a NUP file and back (runtime/nup_convert.c, nup_write.c), on a small made-up game with a table of its own:
// no game files. What it checks above all is what is left when it doesn't go well: the game set up as it was, always.
// test_nup_convert                      all of it
// test_nup_convert <root> <file> <n>    (its own child) converts and dies at the nth piece of progress; file "-": back to a folder
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE  // (syncfs)
#endif
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#include <zlib.h>
#include "../runtime/platform.h"

static int64_t full_at = -1, flip_at = -1;  // a disk with this much room; the byte that reaches the disk as another
static ssize_t test_pwrite(int fd, const void *b, size_t n, off_t at) {
    if (full_at >= 0 && at + (int64_t)n > full_at) { errno = ENOSPC; return -1; }
    if (flip_at >= at && flip_at < at + (int64_t)n) {
        char *c = malloc(n);
        memcpy(c, b, n), c[flip_at - at] ^= 1, flip_at = -1;
        ssize_t r = pwrite(fd, c, n, at);
        free(c);
        return r;
    }
    return pwrite(fd, b, n, at);
}
#define pwrite test_pwrite
#include "../runtime/nup_write.c"
#undef PART
#include "../runtime/nup_convert.c"
#undef pwrite

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; fprintf(stderr, "FAIL line %d: ", __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

// ---- the game
typedef struct { int section; const char *path; uint32_t size, seed; uint32_t crc; } G;
static G game[] = {
    {0, "main", 300000, 1, 0}, {0, "main.npdm", 1600, 2, 0}, {0, "rtld", 9000, 3, 0}, {0, "sdk", 70000, 4, 0},
    {1, "System/Version.txt", 5, 0, 0}, {1, "Pack/Big.pack", 9 << 20, 5, 0}, {1, "Pack/Same1.bin", 50000, 6, 0},
    {1, "Pack/Same2.bin", 50000, 6, 0}, {1, "Movie/Film.mp4", 6 << 20, 0x80000007, 0}, {1, "Movie/Short.mp4", 100000, 0x80000008, 0},
    {1, "a/x.bin", 4 << 20, 9, 0}, {1, "a-b/x.bin", 1000, 10, 0}, {1, "a.bin", 1, 11, 0}, {1, "a/Empty.bin", 0, 12, 0},
    {1, "a/deep/er/One.bin", (4 << 20) + 1, 13, 0},
    {2, "System/AocVersion.txt", 3, 0, 0}, {2, "Pack/AocMainField.pack", 2 << 20, 14, 0}, {2, "Pack/Same3.bin", 50000, 6, 0},
};
enum { GAME = sizeof game / sizeof *game };
static const char *const SECTION[] = {"exefs", "romfs", "aoc1", "aoc2"};

static uint8_t *contents(const G *g) {
    uint8_t *b = malloc(g->size + 1);
    if (!strcmp(g->path, "System/Version.txt")) { memcpy(b, "1.9.0", 5); return b; }
    if (!strcmp(g->path, "System/AocVersion.txt")) { memcpy(b, "3.0", 3); return b; }
    uint32_t x = (g->seed & 0xFFFF) * 2654435761u + 1;
    for (uint32_t i = 0; i < g->size; i++) {
        x ^= x << 13, x ^= x >> 17, x ^= x << 5;
        b[i] = (uint8_t)(g->seed >> 31 ? x >> 11 : (x >> 11) & 7);  // (seeds over 0x80000000: nothing to compress)
    }
    if (!g->section && !strcmp(g->path, "main")) memcpy(b, "NSO0", 4), memcpy(b + 0x40, "\xcd\x57\xb2\x3f\xa4\xbb\xad\x65", 8);
    return b;
}
bool gfc_table_info(const char *version, unsigned counts[3]) {
    (void)version;
    memset(counts, 0, 3 * sizeof *counts);
    for (int i = 0; i < GAME; i++) counts[game[i].section]++;
    return true;
}
uint64_t gfc_path_hash(const char *path) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) h = (h ^ *p) * 0x100000001B3ull;
    return h;
}
bool gfc_entry(const char *version, int section, const char *path, unsigned *index, uint32_t *size) {
    (void)version;
    unsigned n = 0;
    for (int i = 0; i < GAME; i++) {
        if (game[i].section != section) continue;
        if (!strcmp(game[i].path, path)) { *index = n, *size = game[i].size; return true; }
        n++;
    }
    return false;
}
uint32_t gfc_crc(const char *version, int section, unsigned index) {
    (void)version;
    for (int i = 0; i < GAME; i++) if (game[i].section == section && !index--) return game[i].crc;
    return 0;
}
const GfcNpdm *gfc_npdm_known(const char *version) {
    static const GfcNpdm v = {44, 0x100000, 0x01007EF00011E000ull};
    (void)version;
    return &v;
}
bool gfc_media(const char *path, const void *head, size_t n, uint64_t size) { return n && head && n <= size && !strcmp(path, "romfs/Movie/Film.mp4"); }
bool gfc_left_over(const char *name) { return !strcmp(name, ".DS_Store"); }
bool gfc_unused(const char *version, const char *path) { (void)version; return strstr(path, "Dropped") != NULL; }

// ---- what the program has elsewhere
static bool remove_tree(const char *p) {
    DIR *d = opendir(p);
    if (!d) return !remove(p);
    for (struct dirent *e; (e = readdir(d));) {
        char q[2400];
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(q, sizeof q, "%s/%s", p, e->d_name);
        remove_tree(q);
    }
    closedir(d);
    return !rmdir(p);
}
const char *rt_data_root(void) { return "."; }
#ifdef _WIN32
bool rt_real_path(const char *path, char *out, size_t n) {
    char r[1100];
    HANDLE h = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    DWORD k = h == INVALID_HANDLE_VALUE ? 0 : GetFinalPathNameByHandleA(h, r, sizeof r, 0);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    return k > 4 && k < sizeof r && (size_t)snprintf(out, n, "%s", r + 4) < n;
}
#else
bool rt_real_path(const char *path, char *out, size_t n) {
    char *r = realpath(path, NULL);
    bool ok = r && (size_t)snprintf(out, n, "%s", r) < n;
    free(r);
    return ok;
}
#endif
bool rt_is_link(const char *p) { (void)p; return false; }
bool rt_remove_game_file(const char *root, const char *name) {
    char p[1300];
    snprintf(p, sizeof p, "%s/%s", root, name);
    return !exists(p) || remove_tree(p);
}
bool plat_file_flush(const char *path) { return to_disk(path); }
uint64_t plat_now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }

// ---- making it and looking at it
static void write_file(const char *path, const void *b, size_t n) {
    char p[1300];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; (s = strchr(s, '/')); s++) *s = 0, mkdir(p, 0755), *s = '/';
    FILE *f = fopen(path, "wb");
    if (!f || fwrite(b, 1, n, f) != n || fclose(f)) { fprintf(stderr, "can't write %s\n", path); exit(2); }
}
static void make(const char *root, bool dlc) {
    char p[1300];
    remove_tree(root);
    for (int i = 0; i < GAME; i++) {
        if (game[i].section == 2 && !dlc) continue;
        uint8_t *b = contents(&game[i]);
        snprintf(p, sizeof p, "%s/%s/%s", root, SECTION[game[i].section], game[i].path);
        write_file(p, b, game[i].size);
        free(b);
    }
    if (dlc) snprintf(p, sizeof p, "%s/aoc2/System/AocVersion.txt", root), write_file(p, "3.0", 3);
    snprintf(p, sizeof p, "%s/swgame.code", root), write_file(p, "code", 4);
}
// Every file of the game reads right, the way the game reads them, and from where it should
static bool plays(const char *root, bool dlc, bool from_nup) {
    char p[1300];
    nup_unmount();
    if (nup_mount(root) != (from_nup ? NUP_MOUNT_OK : NUP_MOUNT_NONE)) return false;
    bool ok = true;
    for (int i = 0; i < GAME && ok; i++) {
        if (game[i].section == 2 && !dlc) continue;
        snprintf(p, sizeof p, "%s/%s/%s", root, SECTION[game[i].section], game[i].path);
        size_t n = 0;
        uint8_t *b = contents(&game[i]), *got = gf_load(p, 1 << 28, &n);
        ok = got && n == game[i].size && !memcmp(b, got, n) && gf_mounted(p) == (from_nup && game[i].section);
        if (!ok) fprintf(stderr, "  %s: %s\n", p, got ? "other contents, or from the other place" : "can't be read");
        free(b), free(got);
    }
    snprintf(p, sizeof p, "%s/swgame.code", root);
    ok &= gf_is_file(p, NULL);
    nup_unmount();
    return ok;
}
static bool there(const char *root, const char *name) { char p[1300]; snprintf(p, sizeof p, "%s/%s", root, name); return exists(p); }
static bool nothing_left(const char *root, const char *file) {
    char p[1300];
    snprintf(p, sizeof p, "%s.part", file);
    return !exists(p) && !there(root, NUP_NOTE) && !there(root, NUP_UNPACKED) && !there(root, NUP_UNUSED);
}

static _Atomic int pieces;
static int stop_at, die_at;
static void count(uint64_t done, uint64_t total) { (void)done, (void)total; if (++pieces == die_at) _exit(9); }
static bool stopped(void) { return stop_at && pieces >= stop_at; }
static NupRun run_with(int threads) { return (NupRun){.progress = count, .cancelled = stopped, .threads = threads}; }

static NupResult convert(const char *root, const char *file, int threads, char *found) {
    NupRun r = run_with(threads);
    pieces = 0;
    return nup_convert(root, "1.9.0", file, &r, NULL, found, 300, NULL, NULL);
}
static NupResult back(const char *root, char *found) {
    NupRun r = run_with(3);
    pieces = 0;
    return nup_back_to_folder(root, &r, NULL, found, 300);
}
static uint8_t *load(const char *p, size_t *n) {
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END), *n = (size_t)ftell(f), rewind(f);
    uint8_t *b = malloc(*n + 1);
    if (fread(b, 1, *n, f) != *n) *n = 0;
    fclose(f);
    return b;
}
static bool same_file(const char *a, const char *b) {
    size_t n = 0, m = 0;
    uint8_t *x = load(a, &n), *y = load(b, &m);
    bool ok = x && y && n == m && !memcmp(x, y, n);
    free(x), free(y);
    return ok;
}

// A folder at "to" that is really "from", a path from here (Windows: a junction, which needs no rights)
static bool link_folder(const char *from, const char *to) {
#ifdef _WIN32
    char cmd[1400], real[1100];
    if (!rt_real_path(from, real, sizeof real)) return false;
    snprintf(cmd, sizeof cmd, "mklink /J \"%s\" \"%s\" >nul", to, real);
    for (char *s = strchr(cmd, '"') + 1; *s != '"'; s++) if (*s == '/') *s = '\\';
    return !system(cmd);
#else
    char *real = realpath(from, NULL);
    bool ok = real && !symlink(real, to);
    free(real);
    return ok;
#endif
}
static bool unlink_folder(const char *p) {
#ifdef _WIN32
    return !rmdir(p);
#else
    return !unlink(p);
#endif
}

int main(int argc, char **argv) {
    for (int i = 0; i < GAME; i++) { uint8_t *b = contents(&game[i]); game[i].crc = (uint32_t)crc32(crc32(0, NULL, 0), b, game[i].size); free(b); }
    char found[300] = "", p[600], cmd[1400];
    if (argc == 4) {
        die_at = atoi(argv[3]);
        return strcmp(argv[2], "-") ? convert(argv[1], argv[2], 3, found) : back(argv[1], found);
    }
    static const char *const base = "nup convert test";
    remove_tree(base), mkdir(base, 0755);
    char root[100], file[100], other[100];
    snprintf(root, sizeof root, "%s/extracted", base), snprintf(file, sizeof file, "%s/The game.nup", base), snprintf(other, sizeof other, "%s/other.nup", base);
    NupResult r;

    // There and back, with and without the DLC; the same file whatever the number of threads
    for (int dlc = 0; dlc < 2; dlc++) {
        make(root, dlc);
        CHECK(plays(root, dlc, false), "the test's own folder");
        r = convert(root, file, 1, found);
        CHECK(r == NUP_OK, "converting: %d %s", r, found);
        int all = pieces;
        CHECK(nothing_left(root, file) && plays(root, dlc, true) && there(root, "romfs"), "playing from it, the folder kept");
        remove_tree("nup convert test/2");
        snprintf(p, sizeof p, "%s/2", base), make(p, dlc);
        r = convert(p, other, 5, found);
        CHECK(r == NUP_OK && same_file(file, other), "another copy, more threads: %d, %s", r, same_file(file, other) ? "same" : "another file");
        remove(other), remove_tree(p);

        // The .nup away: the folder kept is played from. Without it, the .nup is needed
        rename(file, other);
        CHECK(plays(root, dlc, false), "the .nup away, the folder there");
        nup_mount(root);
        CHECK(nup_mount_fallback(p, sizeof p) == NUP_MOUNT_MISSING && strstr(p, "The game.nup"), "it isn't said: %s", p);
        rename(other, file);
        CHECK(nup_mount(root) == NUP_MOUNT_OK && nup_delete_folder(root), "deleting the folder");
        CHECK(!there(root, "romfs") && !there(root, "aoc1") && !there(root, "aoc2") && there(root, "exefs/main") && nothing_left(root, file) &&
              plays(root, dlc, true), "without the folder");
        rename(file, other);
        nup_unmount();
        CHECK(nup_mount(root) == NUP_MOUNT_MISSING, "the .nup away, and no folder");
        rename(other, file);

        // Stopped on the way back, at every step; then all the way
        int stops = 0;
        for (stop_at = 1; stop_at < 200; stop_at += 1 + stop_at / 3) {
            r = back(root, found);
            if (r != NUP_CANCELLED) break;
            stops++;
            CHECK(nothing_left(root, file) && !there(root, "romfs") && plays(root, dlc, true), "back, stopped at %d", stop_at);
        }
        stop_at = 0;
        CHECK(stops > 3, "only %d stops", stops);
        if (there(root, NUP_RECORD)) r = back(root, found);
        CHECK(r == NUP_OK && nothing_left(root, file) && !there(root, NUP_RECORD) && exists(file) && plays(root, dlc, false), "back: %d %s", r, found);

        // With the folder kept: compared, not written again
        remove(file);
        r = convert(root, file, 3, found);
        CHECK(r == NUP_OK && back(root, found) == NUP_OK && !there(root, NUP_RECORD) && plays(root, dlc, false), "back to a kept folder: %s", found);
        remove(file);

        // Stopped at every step of the way there
        for (stop_at = 1, stops = 0; stop_at < all; stop_at += 1 + stop_at / 4, stops++) {
            r = convert(root, file, 3, found);
            CHECK(r == NUP_CANCELLED && !exists(file) && nothing_left(root, file) && !there(root, NUP_RECORD) && plays(root, dlc, false), "stopped at %d: %d", stop_at, r);
        }
        stop_at = 0;
        CHECK(stops > 4, "only %d stops", stops);

        // Ended there and then, as by a power cut: the folder is played from, and the next start tidies up
        for (int at = 1, ends = 0; at < all; at += 1 + at / 3) {
            snprintf(cmd, sizeof cmd, "%s\"%s\" \"%s\" \"%s\" %d%s", PLAT_EXE_SUFFIX[0] ? "\"" : "", argv[0], root, file, at, PLAT_EXE_SUFFIX[0] ? "\"" : "");
            int code = system(cmd);
            if (exists(file)) break;
            CHECK(code && there(root, NUP_NOTE) && plays(root, dlc, false), "ended at %d (%d)", at, code);
            ends++;
            nup_convert_clean(root);
            CHECK(nothing_left(root, file) && plays(root, dlc, false), "tidied after %d", at);
            CHECK(ends < 100, "never through");
        }
        if (!exists(file)) CHECK(convert(root, file, 3, found) == NUP_OK, "%s", found);
        CHECK(nup_mount(root) == NUP_MOUNT_OK && nup_delete_folder(root), "deleting");
        for (int at = 1; there(root, NUP_RECORD) && at < 400; at += 1 + at / 3) {
            snprintf(cmd, sizeof cmd, "%s\"%s\" \"%s\" - %d%s", PLAT_EXE_SUFFIX[0] ? "\"" : "", argv[0], root, at, PLAT_EXE_SUFFIX[0] ? "\"" : "");
            int code = system(cmd);
            if (!there(root, NUP_RECORD)) break;
            CHECK(code && there(root, NUP_NOTE) && plays(root, dlc, true), "back, ended at %d (%d)", at, code);
            nup_convert_clean(root);
            CHECK(nothing_left(root, file) && plays(root, dlc, true), "back, tidied after %d", at);
        }
        CHECK(plays(root, dlc, there(root, NUP_RECORD)), "after them all");
        remove(file);
    }

    // No room, at the start, in the middle and at the very end; a byte that reaches the disk as another
    make(root, true);
    CHECK(convert(root, file, 2, found) == NUP_OK, "%s", found);
    struct stat st;
    stat(file, &st);
    remove(file), snprintf(p, sizeof p, "%s/" NUP_RECORD, root), remove(p);
    int64_t size = st.st_size;
    for (int i = 0; i < 6; i++) {
        full_at = (int64_t[]){0, 100, 5000, size / 3, size - 100000, size - 1}[i];
        r = convert(root, file, 3, found);
        CHECK((r == NUP_FULL || (!full_at && r == NUP_WRITE)) && !exists(file) && nothing_left(root, file) && plays(root, true, false), "no room after %lld: %d", (long long)full_at, r);
    }
    full_at = -1;
    int caught = 0;
    for (int i = 0; i < 40; i++) {
        flip_at = 0x80 + (size - 0x80) * i / 40 + 7;
        r = convert(root, file, 3, found);
        if (r != NUP_OK) {
            caught++;
            CHECK(!exists(file) && nothing_left(root, file) && plays(root, true, false), "another byte, %d: %s", r, found);
        } else {  // (padding, or the description other programs read: nothing of the game's)
            CHECK(plays(root, true, true), "another byte not noticed, and it matters");
            remove(file), remove(p);
        }
    }
    flip_at = -1;
    CHECK(caught >= 38, "%d of 40 noticed", caught);

    // What isn't the game's own is said, and nothing is made
#define REFUSED(want, text) do { r = convert(root, file, 2, found); \
        CHECK(r == (want) && !strcmp(found, text) && !exists(file) && nothing_left(root, file) && !there(root, NUP_RECORD), "%d %s, not %d %s", r, found, want, text); } while (0)
#define AT(rel) (snprintf(p, sizeof p, "%s/%s", root, rel), p)
    write_file(AT("romfs/Actor/Mod.pack"), "mod", 3); REFUSED(NUP_EXTRA, "romfs/Actor/Mod.pack");
    remove_tree(AT("romfs/Actor")); write_file(AT("aoc1/Navi/Mod.txt"), "mod", 3); REFUSED(NUP_EXTRA, "aoc1/Navi/Mod.txt");
    remove_tree(AT("aoc1/Navi")); write_file(AT("exefs/subsdk9"), "mod", 3); REFUSED(NUP_EXTRA, "exefs/subsdk9");
    // The empty folders SWMM+ makes for a mod's new ones stay out, on the way back too; beside them a mod's file is said
    remove(p), mkdir(AT("romfs/savagewind-code"), 0755), mkdir(AT("romfs/savagewind-code/002 Mod"), 0755), mkdir(AT("romfs/savagewind-code/002 Mod/In"), 0755);
    mkdir(AT("romfs/savagewind-code/003"), 0755), mkdir(AT("aoc1/Navi"), 0755), mkdir(AT("aoc1/Navi/In"), 0755);
    CHECK(convert(root, file, 2, found) == NUP_OK, "folders with nothing in them: %s", found);
    CHECK(nup_back_to_folder(root, NULL, NULL, found, sizeof found) == NUP_OK && !there(root, NUP_RECORD), "and back: %s", found);
    remove(file);
    CHECK(convert(root, file, 2, found) == NUP_OK, "again: %s", found);
    write_file(AT("romfs/savagewind-code/002 Mod/In/a"), "mod", 3);
    r = nup_back_to_folder(root, NULL, NULL, found, sizeof found);
    CHECK(r == NUP_DIFFERENT && !strcmp(found, "romfs/savagewind-code/002 Mod/In/a") && there(root, NUP_RECORD), "back with a mod's file: %d %s", r, found);
    remove(file), remove(AT(NUP_RECORD)); REFUSED(NUP_EXTRA, "romfs/savagewind-code/002 Mod/In/a");
    remove_tree(AT("romfs/savagewind-code")), remove_tree(AT("aoc1/Navi"));
    write_file(AT("exefs/subsdk9"), "mod", 3);
    remove(p); write_file(AT("romfs/.DS_Store"), "x", 1);
    CHECK(convert(root, file, 2, found) == NUP_OK, "a file the system leaves: %s", found);
    remove(file), remove(p), remove(AT(NUP_RECORD));
    // Files the game doesn't read (#1847) stay out, with the folders that hold nothing else; beside a mod's, that one is said
    mkdir(AT("romfs/Acd_1"), 0755), mkdir(AT("romfs/Acd_1/In"), 0755);
    write_file(AT("romfs/Acd_1/In/Dropped.nacp"), "x", 1), write_file(AT("romfs/Dropped.txt"), "x", 1);
    CHECK(convert(root, file, 2, found) == NUP_OK, "files the game doesn't read: %s", found);
    remove(file), remove(AT(NUP_RECORD));
    write_file(AT("romfs/Acd_1/Mod.pack"), "mod", 3); REFUSED(NUP_EXTRA, "romfs/Acd_1/Mod.pack");
    remove_tree(AT("romfs/Acd_1")), remove(AT("romfs/Dropped.txt"));
    write_file(AT("romfs/a-b/x.bin"), "short", 5); REFUSED(NUP_DAMAGED, "romfs/a-b/x.bin");
    make(root, true);
    FILE *f = fopen(AT("romfs/Pack/Big.pack"), "r+b");
    fseek(f, 8 << 20, SEEK_SET), fputc(0xEE, f), fclose(f);  // (the right size, one other byte)
    REFUSED(NUP_DAMAGED, "romfs/Pack/Big.pack");
    // A video with other contents (gfc_media) is packed as it is, and comes back as it was
    make(root, true);
    f = fopen(AT("romfs/Movie/Film.mp4"), "r+b");
    fseek(f, 5 << 20, SEEK_SET), fputc(0xEE, f), fseek(f, 0, SEEK_CUR), fputc(0xEF, f), fclose(f);
    CHECK(convert(root, file, 2, found) == NUP_OK, "a video with other contents: %s", found);
    CHECK(nup_mount(root) == NUP_MOUNT_OK && nup_delete_folder(root) && !exists(AT("romfs/Movie/Film.mp4")), "its folder deleted");
    nup_unmount();
    CHECK(back(root, found) == NUP_OK, "a video with other contents, back: %s", found);
    f = fopen(AT("romfs/Movie/Film.mp4"), "rb");
    CHECK(f && !fseek(f, 5 << 20, SEEK_SET) && fgetc(f) == 0xEE && fgetc(f) == 0xEF, "the same contents after both");
    if (f) fclose(f);
    remove(file), make(root, true), snprintf(p, sizeof p, "%s/romfs/Pack/Big.pack", root);
    remove(p); REFUSED(NUP_MISSING, "romfs (1)");
    make(root, true), remove(AT("romfs/a-b/x.bin")); REFUSED(NUP_MISSING, "romfs (1)");  // (its folder is empty now)
    make(root, true), remove_tree(AT("aoc2")); REFUSED(NUP_ONE_DLC, "");
    make(root, true), write_file(AT("aoc2/System/AocVersion.txt"), "2.0", 3); REFUSED(NUP_DLC_VERSION, "2.0");
    make(root, true), remove(AT("exefs/sdk")); REFUSED(NUP_MISSING, "exefs (1)");
    make(root, true), remove(AT("exefs/rtld")), write_file(AT("exefs/main.npdm"), "META another", 12);
    CHECK(convert(root, file, 2, found) == NUP_OK, "no rtld, another main.npdm: %s", found);
    remove(AT(NUP_RECORD));
    r = convert(root, file, 2, found);
    CHECK(r == NUP_EXISTS && exists(file), "a file with that name: %d", r);
    remove(file);

    // A kept folder that was changed since isn't gone back to, nor is anything deleted
    make(root, true);
    CHECK(convert(root, file, 3, found) == NUP_OK, "%s", found);
    f = fopen(AT("romfs/a/x.bin"), "r+b"), fputc(0xEE, f), fclose(f);
    r = back(root, found);
    CHECK(r == NUP_DIFFERENT && !strcmp(found, "romfs/a/x.bin") && there(root, NUP_RECORD) && exists(p), "changed since: %d %s", r, found);

    // An older version, which doesn't know nup.txt, sets up from another folder, this time with the DLC: that is what is played
    remove(file), make(root, false);
    CHECK(convert(root, file, 3, found) == NUP_OK && plays(root, false, true), "converted, and the folder kept: %s", found);
    usleep(1100000);  // (when a folder was made is known to the second)
    for (int i = 0; i < 2; i++) remove_tree(AT(SECTION[i]));
    snprintf(p, sizeof p, "%s/2", base), make(p, true);
    for (int i = 0; i < 4; i++) {
        char from[600];
        snprintf(from, sizeof from, "%s/2/%s", base, SECTION[i]);
        CHECK(!rename(from, AT(SECTION[i])), "%s", from);
    }
    CHECK(there(root, NUP_RECORD) && plays(root, true, false), "another folder than the one that was kept");
    nup_mount(root);
    CHECK(nup_mount_fallback(NULL, 0) == NUP_MOUNT_NONE, "and nothing is wrong with that");
    remove_tree(AT("romfs"));
    CHECK(plays(root, false, true), "without it, the .nup again");
    // ...and so is one beside a nup.txt that says nothing of a folder (set up from a .nup)
    make(root, false), remove(file), remove(AT(NUP_RECORD));
    CHECK(convert(root, file, 3, found) == NUP_OK, "%s", found);
    NupResult opened;
    const char *one = file;
    Nup *n = nup_open(&one, 1, &opened, found, sizeof found);
    CHECK(n && nup_record_write(root, n, false) && plays(root, false, false), "a folder beside a nup.txt without one");
    nup_close(n);

    // What deleting the folder frees: nothing of the files another folder has too
    uint64_t freed = 0, all = 0;
    for (int i = 0; i < GAME; i++) all += game[i].section == 1 ? game[i].size : 0;
    CHECK(nup_folder_freed(root, NULL, &freed) && freed == all, "freed: %llu of %llu", (unsigned long long)freed, (unsigned long long)all);
    snprintf(p, sizeof p, "%s/link", base);
#ifdef _WIN32
    CHECK(CreateHardLinkA(p, "nup convert test/extracted/romfs/Pack/Big.pack", NULL), "a hard link");
#else
    CHECK(!link("nup convert test/extracted/romfs/Pack/Big.pack", p), "a hard link");
#endif
    CHECK(nup_folder_freed(root, NULL, &freed) && freed == all - (9 << 20), "freed with a link: %llu", (unsigned long long)freed);

    // A .nup never goes where the folder that is deleted afterwards is, whatever that place is called
    char door[200], in[700];
    remove(p), remove(file), make(root, true);
    snprintf(door, sizeof door, "%s/door", base);
#define NOT_THERE(text) do { r = convert(root, in, 2, found); \
        CHECK(r == NUP_INSIDE && !exists(in) && nothing_left(root, in) && !there(root, NUP_RECORD) && plays(root, true, false), "%s: %d", text, r); } while (0)
    for (int i = 0; i < 6; i++) {
        snprintf(in, sizeof in, "%s%s/x.nup", root, (const char *const[]){"/romfs", "/aoc1/Pack", "/aoc2", "/exefs", "", "/romfs/../aoc1"}[i]);
        NOT_THERE(in);
    }
    CHECK(link_folder(AT("romfs/a"), door), "a link");
    snprintf(in, sizeof in, "%s/x.nup", door);
    NOT_THERE("through a link");
    CHECK(unlink_folder(door), "the link away");
#ifdef _WIN32
    snprintf(in, sizeof in, "%s/EXTRACTED/RomFS/x.nup", base);
    NOT_THERE("in capitals");
#endif
    snprintf(in, sizeof in, "%s/extracted too", base), mkdir(in, 0755), strcat(in, "/x.nup");
    CHECK(convert(root, in, 2, found) == NUP_OK && plays(root, true, true), "a folder whose name only begins the same: %s", found);
    remove(in), remove(AT(NUP_RECORD));

    // ...and one the player moved in there since keeps the folder from being deleted, and the way back from starting
    for (int link = 0; link < 2; link++) {
        char at[700];
        make(root, true), mkdir(door, 0755);
        snprintf(in, sizeof in, "%s/x.nup", door), snprintf(at, sizeof at, "%s/romfs/x.nup", root);
        CHECK(convert(root, in, 3, found) == NUP_OK, "%s", found);
        nup_unmount();
        CHECK(!rename(in, at) && !rmdir(door), "moving it");
        if (link) CHECK(link_folder(AT("romfs"), door), "a link");  // (nup.txt still has the name it had)
        else {
            one = at;
            n = nup_open(&one, 1, &opened, found, sizeof found);
            CHECK(n && nup_record_write(root, n, true), "chosen again");
            nup_close(n);
        }
        CHECK(nup_mount(root) == NUP_MOUNT_OK && nup_inside_folder(root) && !nup_delete_folder(root), "deleted with the .nup in it (link %d)", link);
        CHECK(exists(at) && there(root, "romfs/Pack/Big.pack") && there(root, "aoc1/Pack/Same3.bin") && nothing_left(root, at) && plays(root, true, true), "not as it was (link %d)", link);
        r = back(root, found);
        CHECK(r == NUP_INSIDE && exists(at) && there(root, NUP_RECORD), "back, with the .nup in the folder: %d", r);
        CHECK(nup_inside_game_files(root), "all of the game files deleted with the .nup in them (link %d)", link);
        nup_unmount();
        CHECK(!rename(at, other) && !nup_inside_game_files(root), "the .nup isn't there: they can go (link %d)", link);
        CHECK(!rename(other, at), "back in");
        nup_unmount();
        if (link) CHECK(unlink_folder(door), "the link away");
    }
    // In exefs/, which only the deletion of all the game files takes away; and beside them all, in no folder that is deleted
    for (int i = 0; i < 2; i++) {
        make(root, true), snprintf(in, sizeof in, "%s/x.nup", base);
        CHECK(convert(root, in, 3, found) == NUP_OK, "%s", found);
        char at[700];
        snprintf(at, sizeof at, i ? "%s/x.nup" : "%s/exefs/x.nup", root), one = at;
        CHECK(!rename(in, at) && (n = nup_open(&one, 1, &opened, found, sizeof found)) && nup_record_write(root, n, true), "chosen there");
        nup_close(n);
        CHECK(nup_inside_game_files(root) == !i && !nup_inside_folder(root), "%s", at);
        remove(at);
    }
    // In what is left of a copy that was deleted, which the way back would take away
    make(root, true), snprintf(in, sizeof in, "%s/x.nup", base);
    CHECK(convert(root, in, 3, found) == NUP_OK && nup_mount(root) == NUP_MOUNT_OK && nup_delete_folder(root), "deleting: %s", found);
    nup_unmount(), mkdir(AT("aoc1"), 0755);
    char rest[700];
    snprintf(rest, sizeof rest, "%s/aoc1/x.nup", root), one = rest;
    CHECK(!rename(in, rest) && (n = nup_open(&one, 1, &opened, found, sizeof found)) && nup_record_write(root, n, false), "chosen there");
    nup_close(n);
    r = back(root, found);
    CHECK(r == NUP_INSIDE && exists(rest) && nothing_left(root, rest) && plays(root, true, true), "back, with the .nup in a rest: %d", r);
    // Not to be found: nothing is deleted for it
    CHECK(!rename(rest, in), "out again");
    make(root, true);
    CHECK(convert(root, file, 3, found) == NUP_OK && nup_mount(root) == NUP_MOUNT_OK, "%s", found);
    if (!rename(file, other)) {  // (Windows may keep an open file where it is)
        CHECK(!nup_inside_folder(root) && !nup_delete_folder(root) && there(root, "romfs/Pack/Big.pack"), "deleted without the .nup");
        nup_unmount(), rename(other, file);
    }
    nup_unmount(), remove(in), remove(file), remove(AT(NUP_RECORD));

    // The note never leads to a file that isn't the unfinished one
    snprintf(cmd, sizeof cmd, "file %s/mine.part\nid 00\nindex \n", base);
    write_file(AT(NUP_NOTE), cmd, strlen(cmd));
    char mine[200];
    snprintf(mine, sizeof mine, "%s/mine.part", base), write_file(mine, "the player's", 12);
    nup_convert_clean(root);
    CHECK(exists(mine) && !there(root, NUP_NOTE), "somebody else's file");
    snprintf(cmd, sizeof cmd, "file %s/gone/x.part\nid 00\n", base), write_file(AT(NUP_NOTE), cmd, strlen(cmd));
    nup_convert_clean(root);
    CHECK(there(root, NUP_NOTE), "a disk that isn't there now: the note stays");
    remove(p);

    nup_unmount();
    if (!fails) remove_tree(base);
    printf(fails ? "%d FAILED\n" : "test_nup_convert: ok\n", fails);
    return fails != 0;
}
