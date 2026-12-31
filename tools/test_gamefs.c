// The game's files by path (runtime/gamefs.c): from a folder, and from a pack mounted in its place, which must look the
// same to every reader and to the RomFS image's layout (runtime/romfs_build.c). No game files.
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "gamefs.h"
#include "romfs_build.h"
#ifdef _WIN32
#include <direct.h>
#define mkdir(p, m) _mkdir(p)
#endif

static int fails;
#define CHECK(c, ...) do { if (!(c)) fails++, printf("line %d: ", __LINE__), printf(__VA_ARGS__), printf("\n"); } while (0)

#define DISK "test_gamefs_dir"
// (as extracted: "Sound-x" and "Sound.x" sort before "Sound/", after it as folders)
static const struct { const char *path, *data; } FILES[] = {
    {"romfs/System/Version.txt", "1.9.0\r\n"}, {"romfs/Pack/Bootup.pack", "bootup"}, {"romfs/Pack/Actor/a.sbactorpack", "actor"},
    {"romfs/Sound/Resource/x.bars", "x bars"}, {"romfs/Sound-x", "dash"}, {"romfs/Sound.y", "dot"}, {"romfs/empty.bin", ""},
    {"romfs/Movie/Demo.webm", "movie"}, {"aoc1/System/AocVersion.txt", "3.0"}, {"aoc1/0010/Map/m.smubin", "map"}};
enum { NFILES = sizeof FILES / sizeof *FILES };

static atomic_int freed, reads;
static const char *pack_path(void *s, int i) { (void)s; return FILES[i].path; }
static uint64_t pack_size(void *s, int i) { (void)s; return strlen(FILES[i].data); }
static bool pack_read(void *s, int i, void *dst, uint64_t n, uint64_t off) {
    (void)s;
    atomic_fetch_add(&reads, 1);
    if (off + n > strlen(FILES[i].data)) { fails++; return false; }
    memcpy(dst, FILES[i].data + off, (size_t)n);
    return strcmp(FILES[i].path, "romfs/Sound.y") != 0;  // (one that can't be read)
}
static void pack_free(void *s) { (void)s; atomic_fetch_add(&freed, 1); }
static const GfPack PACK = {NULL, NFILES, pack_path, pack_size, pack_read, pack_free, 77};

typedef struct { int files, dirs, stop; uint64_t bytes; char names[400]; } Seen;
static bool see(void *ctx, const char *name, bool is_dir, uint64_t size) {
    Seen *s = ctx;
    is_dir ? s->dirs++ : s->files++;
    s->bytes += size;
    strcat(strcat(s->names, name), is_dir ? "/ " : " ");
    return !s->stop || s->files + s->dirs < s->stop;
}
static bool holds(const char *path, const char *want) {
    size_t n = 0;
    uint8_t *d = gf_load(path, 100, &n);
    bool ok = d && n == strlen(want) && !strcmp((char *)d, want);
    free(d);
    return ok;
}
static void make_folder(void) {
    mkdir(DISK, 0755);
    for (int i = 0; i < NFILES; i++) {
        char p[300];
        snprintf(p, sizeof p, DISK "/%s", FILES[i].path);
        for (char *s = strchr(p, '/'); (s = strchr(s + 1, '/')) != NULL; *s = '/') *s = 0, mkdir(p, 0755);
        FILE *f = fopen(p, "wb");
        if (!f || fputs(FILES[i].data, f) < 0 || fclose(f)) { printf("can't write %s\n", p); exit(1); }
    }
}
static void remove_folder(void) {
    for (int i = 0; i < NFILES; i++) {
        char p[300];
        snprintf(p, sizeof p, DISK "/%s", FILES[i].path);
        remove(p);
        for (char *s; (s = strrchr(p, '/')) != NULL;) *s = 0, rmdir(p);
    }
}

static void same_everywhere(const char *root, const char *what) {
    char p[600];
#define AT(rel) (snprintf(p, sizeof p, "%s/" rel, root), p)
    CHECK(holds(AT("romfs/System/Version.txt"), "1.9.0\r\n"), "%s: a file", what);
    CHECK(holds(AT("romfs/../aoc1/System/AocVersion.txt"), "3.0"), "%s: by way of ..", what);
    CHECK(holds(AT("romfs//Pack/./Bootup.pack"), "bootup"), "%s: // and .", what);
    CHECK(holds(AT("romfs/empty.bin"), ""), "%s: an empty file", what);
    CHECK(!gf_open(AT("romfs/Pack")) && !gf_open(AT("romfs/nothing")) && !gf_open(AT("romfs/System/Version.tx")), "%s: not files", what);
    size_t n;
    CHECK(!gf_load(AT("romfs/Pack/Bootup.pack"), 5, &n), "%s: larger than wanted", what);
    uint64_t size = 0;
    CHECK(gf_is_file(AT("romfs/Pack/Bootup.pack"), &size) && size == 6 && !gf_is_file(AT("romfs/Pack"), NULL), "%s: is it a file", what);
    CHECK(gf_is_dir(AT("romfs")) && gf_is_dir(AT("romfs/Pack/Actor")) && !gf_is_dir(AT("romfs/Pac")) &&
              !gf_is_dir(AT("romfs/Pack/Bootup.pack")) && !gf_is_dir(AT("aoc3")), "%s: is it a folder", what);
    char b[8] = "";
    GfFile *f = gf_open(AT("romfs/Pack/Bootup.pack"));
    CHECK(f && gf_size(f) == 6 && gf_pread(f, b, 100, 4) == 2 && !strcmp(b, "up") && gf_pread(f, b, 1, 6) == 0 && gf_pread(f, b, 1, ~0ull) == 0,
          "%s: pieces and the end", what);
    gf_close(f);
    Seen s = {0};
    CHECK(gf_list(AT("romfs"), see, &s) && s.files == 3 && s.dirs == 4 && s.bytes == 7, "%s: entries: %s", what, s.names);
    s = (Seen){.stop = 2};
    CHECK(gf_list(AT("romfs"), see, &s) && s.files + s.dirs == 2, "%s: stopped after two: %s", what, s.names);
    CHECK(!gf_list(AT("romfs/nothing"), see, &s), "%s: entries of nothing", what);
}

static void *opener(void *arg) {
    (void)arg;
    for (int i = 0; i < 20000; i++) {
        GfFile *f = gf_open("root/romfs/Pack/Bootup.pack");
        char b[7] = "";
        if (f && (gf_pread(f, b, 6, 0) != 6 || strcmp(b, "bootup"))) atomic_fetch_add(&freed, 1000);
        gf_close(f);
    }
    return NULL;
}

int main(void) {
    make_folder();
    same_everywhere(DISK, "folder");
    CHECK(!gf_mounted(DISK "/romfs"), "a folder isn't mounted");
    RomfsLayout a, b;
    char why[200] = "";
    CHECK(romfs_layout(DISK "/romfs", &a, why, sizeof why), "the folder's layout: %s", why);
    uint64_t bytes = romfs_dir_bytes(DISK "/romfs");

    CHECK(gf_mount("root", "C:\\data/root", &PACK), "mount");
    same_everywhere("root", "pack");
    same_everywhere("C:/data\\root", "pack by its absolute path");
    CHECK(gf_stamp("root/romfs") == 77 && !gf_stamp("root/exefs/main") && !gf_stamp(DISK "/romfs"), "the pack's stamp");
    CHECK(gf_mounted("root/romfs/nothing") && !gf_mounted("root/exefs/main") && !gf_mounted("root") && !gf_mounted("roo") &&
              !gf_mounted("root/romfsx") && !gf_mounted("root/romfs/../../romfs"), "what is in the pack");
    CHECK(holds(DISK "/romfs/Pack/Bootup.pack", "bootup"), "the disk's files with a pack mounted");
    GfFile *f = gf_open("root/romfs/Sound.y");
    char c;
    CHECK(f && gf_pread(f, &c, 1, 0) == -1 && !gf_load("root/romfs/Sound.y", 9, &(size_t){0}), "a file that can't be read");
    CHECK(romfs_layout("root/romfs", &b, why, sizeof why), "the pack's layout: %s", why);
    CHECK(a.size == b.size && a.nfiles == b.nfiles && a.tables_size == b.tables_size && a.tables_off == b.tables_off &&
              !memcmp(a.header, b.header, sizeof a.header) && !memcmp(a.tables, b.tables, a.tables_size), "the same image from both");
    for (int i = 0; i < a.nfiles && i < b.nfiles; i++)
        CHECK(a.files[i].start == b.files[i].start && a.files[i].size == b.files[i].size &&
                  !strcmp(a.files[i].path + strlen(DISK), b.files[i].path + strlen("root")), "file %d of the image", i);
    CHECK(romfs_dir_bytes("root/romfs") == bytes, "its bytes");
    romfs_layout_free(&a), romfs_layout_free(&b);

    // taken away: open files stay, and the pack goes with the last of them
    CHECK(gf_mount(NULL, NULL, NULL) && !freed && !gf_is_dir("root/romfs"), "taken away with a file open");
    gf_close(f);
    CHECK(freed == 1, "freed %d times", (int)freed);
    // mounted and taken away while others read
    pthread_t th[4];
    for (int i = 0; i < 4; i++) pthread_create(&th[i], NULL, opener, NULL);
    for (int i = 0; i < 300; i++) gf_mount(i & 1 ? NULL : "root", "r", i & 1 ? NULL : &PACK);
    for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
    CHECK(freed == 151, "freed %d times with others reading", (int)freed);
    remove_folder();
    printf(fails ? "game files by path: %d failed\n" : "game files by path: ok\n", fails);
    return fails != 0;
}
