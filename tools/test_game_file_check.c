// runtime/game_file_check.c: the built-in table's consistency and the check's verdicts on synthetic folders (no game
// files). With a folder argument it checks that folder as the setup does and prints the result (a real copy: OK).
#include "game_file_check.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <direct.h>
#define mkdir(p, m) _mkdir(p)
#endif

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static void put(const char *path, const char *text) {
    FILE *f = fopen(path, "wb");
    if (f) fputs(text, f), fclose(f);
}

#define MOD_A "Event/EventInfo.product.sbyml"
#define MOD_B "Pack/AocMainField.pack"
static char all[400];
static void each(void *ctx, GfcResult r, const char *path) {
    (*(int *)ctx)++;
    size_t n = strlen(all);
    snprintf(all + n, sizeof all - n, "%d %s;", r, path);
}

int main(int argc, char **argv) {
    char path[600];
    if (argc > 1) {
        GfcResult r = gfc_check(argv[1], argc > 2 ? argv[2] : "1.9.0", argc > 3 && !strcmp(argv[3], "dlc"), NULL, path, sizeof path, NULL, NULL);
        printf("result %d %s\n", r, path);
        return r != GFC_OK;
    }
    unsigned counts[3];
    CHECK(gfc_table_info("1.9.0", counts), "1.9.0 table missing or not sorted");
    CHECK(counts[0] == 5 && counts[1] == 41062 && counts[2] == 7094, "counts %u %u %u", counts[0], counts[1], counts[2]);
    CHECK(gfc_path_hash("") == 0xCBF29CE484222325ull && gfc_path_hash("a") == 0xAF63DC4C8601EC8Cull, "FNV-1a 64");
    CHECK(gfc_check(".", "0.0.0", false, NULL, path, sizeof path, NULL, NULL) == GFC_NO_TABLE, "unknown version is checked");

    char root[64];
    snprintf(root, sizeof root, "gfc_test_%d", (int)getpid());
    mkdir(root, 0755);
    GfcResult r = gfc_check(root, "1.9.0", false, NULL, path, sizeof path, NULL, NULL);
    CHECK(r == GFC_MISSING && !strcmp(path, "exefs (4)"), "empty folder: %d %s", r, path);

    char d[200], f[300];
    snprintf(d, sizeof d, "%s/romfs", root), mkdir(d, 0755);
    // Names the game doesn't know (#1847): what its base version had and the update dropped, a mod's own; and those it does,
    // its files, the DLC's and those inside a pack
    static const char *const unused[] = {"Event/EventInfo.sbyml", "Map/MainField/DebugDemoArea.smubin", "Acd_1/control.nacp",
                                         "System/font/nvn_font/nvn_font.ntx", "my_mod.txt", "Version.txt"};
    static const char *const used[] = {"Event/EventInfo.product.sbyml", "System/Version.txt", "System/AocVersion.txt", "Pack/AocMainField.pack"};
    for (int i = 0; i < 6; i++) CHECK(gfc_unused("1.9.0", unused[i]) && !gfc_unused("0.0.0", unused[i]), "%s is read", unused[i]);
    for (int i = 0; i < 4; i++) CHECK(!gfc_unused("1.9.0", used[i]), "%s isn't read", used[i]);
    snprintf(d, sizeof d, "%s/romfs/Acd_1", root), mkdir(d, 0755);
    snprintf(f, sizeof f, "%s/control.nacp", d), put(f, "dropped by the update");
    r = gfc_check(root, "1.9.0", false, NULL, path, sizeof path, NULL, NULL);
    CHECK(r == GFC_MISSING && !strcmp(path, "exefs (4)"), "a file the game doesn't read: %d %s", r, path);
    snprintf(d, sizeof d, "%s/romfs", root);
    r = gfc_check_sizes(d, "1.9.0", path, sizeof path, NULL, NULL);
    CHECK(r == GFC_MISSING && !strcmp(path, "romfs (41062)"), "the same by size: %d %s", r, path);
    remove(f), snprintf(f, sizeof f, "%s/romfs/Acd_1", root), rmdir(f);

    // Two that it could read, as a mod's would be: a file of a pack, and one of the DLC's
    snprintf(f, sizeof f, "%s/romfs/Pack", root), mkdir(f, 0755);
    snprintf(f, sizeof f, "%s/romfs/Event", root), mkdir(f, 0755);
    snprintf(f, sizeof f, "%s/romfs/" MOD_B, root), put(f, "not the game's");
    static const char *const left[] = {"desktop.ini", "Thumbs.db", ".DS_Store", ".directory", ".listing", "._Pack"};
    for (int i = 0; i < 6; i++) snprintf(f, sizeof f, "%s/romfs/%s", root, left[i]), put(f, "left over");
    CHECK(!gfc_left_over("desktop.ini.txt") && !gfc_left_over("listing") && !gfc_left_over(".hidden") && !gfc_left_over(""), "exact names");
    r = gfc_check(root, "1.9.0", false, NULL, path, sizeof path, NULL, NULL);
    CHECK(r == GFC_EXTRA && !strcmp(path, "romfs/" MOD_B), "extra file: %d %s", r, path);
    // Every extra file, not only the first
    snprintf(f, sizeof f, "%s/romfs/" MOD_A, root), put(f, "not the game's");
    int found = 0;
    r = gfc_check(root, "1.9.0", false, NULL, path, sizeof path, each, &found);
    CHECK(r == GFC_EXTRA && found == 2 && !strcmp(path, "romfs/" MOD_A), "two extra files: %d %d %s", r, found, path);
    CHECK(!strcmp(all, "4 romfs/" MOD_A ";4 romfs/" MOD_B ";"), "extra files: %s", all);
    // The same from names and sizes, of a folder with another name's path
    *all = 0, found = 0;
    r = gfc_check_sizes(d, "1.9.0", path, sizeof path, each, &found);
    CHECK(r == GFC_EXTRA && !strcmp(all, "4 romfs/" MOD_A ";4 romfs/" MOD_B ";"), "extra files by size: %d %s", r, all);
    remove(f);
    // The ExeFS's files in romfs/ as well are left alone, at its root only (#1767)
    static const char *const exe[] = {"main", "main.npdm", "rtld", "sdk", "subsdk0"};
    for (int i = 0; i < 5; i++) snprintf(f, sizeof f, "%s/romfs/%s", root, exe[i]), put(f, "code");
    *all = 0, found = 0;
    r = gfc_check(root, "1.9.0", false, NULL, path, sizeof path, each, &found);
    CHECK(r == GFC_EXTRA && !strcmp(all, "4 romfs/" MOD_B ";"), "ExeFS files in romfs: %d %s", r, all);
    *all = 0, found = 0;
    r = gfc_check_sizes(d, "1.9.0", path, sizeof path, each, &found);
    CHECK(r == GFC_EXTRA && !strcmp(all, "4 romfs/" MOD_B ";"), "ExeFS files by size: %d %s", r, all);
    for (int i = 0; i < 5; i++) snprintf(f, sizeof f, "%s/romfs/%s", root, exe[i]), remove(f);
    snprintf(f, sizeof f, "%s/romfs/" MOD_B, root), remove(f);
    snprintf(f, sizeof f, "%s/romfs/Pack", root), rmdir(f);
    snprintf(f, sizeof f, "%s/romfs/Event", root), rmdir(f);
    for (int i = 0; i < 6; i++) snprintf(f, sizeof f, "%s/romfs/%s", root, left[i]), remove(f);

    // main.npdm (#1847): one that isn't the game's is no reason to stop, whatever is in it; the ExeFS's others are
    snprintf(d, sizeof d, "%s/exefs", root), mkdir(d, 0755);
    unsigned char meta[0x100] = "META";
    const GfcNpdm *known = gfc_npdm_known("1.9.0");
    GfcNpdm got;
    CHECK(known && !gfc_npdm_known("0.0.0") && !gfc_npdm_known(NULL), "known values");
    meta[0xE] = 44, meta[0x1E] = 0x10, meta[0x70] = 0x80, memcpy(meta + 0x80, "ACI0", 4);
    for (int i = 0; i < 8; i++) meta[0x90 + i] = (unsigned char)(known->program >> 8 * i);
    CHECK(gfc_npdm_read(meta, sizeof meta, &got) && gfc_npdm_same(&got, known), "made-up main.npdm read");
    CHECK(!gfc_npdm_read(meta, 0x97, &got) && !gfc_npdm_read(meta, 0x7F, &got) && !gfc_npdm_read("", 0, &got), "cut short");
    static const struct { const char *what; int at, to; size_t n; } npdm[] = {
        {"right values", 0xFF, 1, 0x100}, {"another priority", 0xE, 1, 0x100}, {"another stack", 0x1D, 1, 0x100},
        {"another program", 0x90, 1, 0x100}, {"not an NPDM", 0, 0, 0x100}, {"values past the end", 0x73, 0xFF, 0x100},
        {"cut short", 0xFF, 0, 0x90}, {"empty", 0xFF, 0, 0}, {"the game's size, other bytes", 0xFF, 1, 1604},
    };
    snprintf(f, sizeof f, "%s/exefs/main.npdm", root);
    for (size_t i = 0; i < sizeof npdm / sizeof *npdm; i++) {
        unsigned char b[1604] = {0};
        memcpy(b, meta, sizeof meta), b[npdm[i].at] = (unsigned char)npdm[i].to;
        FILE *o = fopen(f, "wb");
        if (o) fwrite(b, 1, npdm[i].n, o), fclose(o);
        *all = 0, found = 0;
        r = gfc_check(root, "1.9.0", false, NULL, path, sizeof path, each, &found);
        CHECK(r == GFC_MISSING && !found && !strcmp(path, "exefs (3)"), "main.npdm, %s: %d %s %s", npdm[i].what, r, path, all);
    }
    char other[300];
    snprintf(other, sizeof other, "%s/exefs/rtld", root), put(other, "not the game's");  // (not used: any will do, or none)
    r = gfc_check(root, "1.9.0", false, NULL, path, sizeof path, NULL, NULL);
    CHECK(r == GFC_MISSING && !strcmp(path, "exefs (3)"), "another rtld: %d %s", r, path);
    remove(other);
    static const char *const strict[] = {"main", "sdk", "subsdk0"};
    for (int i = 0; i < 3; i++) {
        snprintf(other, sizeof other, "%s/exefs/%s", root, strict[i]), put(other, "not the game's");
        r = gfc_check(root, "1.9.0", false, NULL, path, sizeof path, NULL, NULL);
        CHECK(r == GFC_DAMAGED && !strncmp(path, "exefs/", 6) && !strcmp(path + 6, strict[i]), "another %s: %d %s", strict[i], r, path);
        remove(other);
    }
    remove(f), rmdir(d);

    // A file of the game's own path with other contents (System/Version.txt is "1.9.0" plus a line end in the game)
    snprintf(d, sizeof d, "%s/romfs/System", root), mkdir(d, 0755);
    snprintf(f, sizeof f, "%s/romfs/System/Version.txt", root), put(f, "1.0.0");
    r = gfc_check(root, "1.9.0", false, NULL, path, sizeof path, NULL, NULL);
    CHECK(r == GFC_DAMAGED && !strcmp(path, "romfs/System/Version.txt"), "damaged file: %d %s", r, path);
    char rd[200];
    snprintf(rd, sizeof rd, "%s/romfs", root);
    r = gfc_check_sizes(rd, "1.9.0", path, sizeof path, NULL, NULL);
    CHECK(r == GFC_MISSING && !strcmp(path, "romfs (41061)"), "right size, other contents: %d %s", r, path);
    put(f, "1.0");
    r = gfc_check_sizes(rd, "1.9.0", path, sizeof path, NULL, NULL);
    CHECK(r == GFC_DAMAGED && !strcmp(path, "romfs/System/Version.txt"), "file of another size: %d %s", r, path);
    remove(f);
    r = gfc_check_sizes(rd, "1.9.0", path, sizeof path, NULL, NULL);
    CHECK(r == GFC_MISSING && !strcmp(path, "romfs (41062)"), "missing by name: %d %s", r, path);
    put(f, "1.0.0");

    gfc_recent_init(NULL);
    gfc_recent_open(f, "romfs/System/Version.txt");
    CHECK(gfc_recent_check(path, sizeof path) == GFC_NO_TABLE && !*path, "disabled crash check");
    gfc_recent_init("0.0.0");
    gfc_recent_open(f, "romfs/System/Version.txt");
    CHECK(gfc_recent_check(path, sizeof path) == GFC_NO_TABLE && !*path, "absent crash table");
    gfc_recent_report();  // (must stay silent)

    gfc_recent_init("1.9.0");
    char host_copy[300], rel_copy[100];
    strcpy(host_copy, f), strcpy(rel_copy, "romfs/System/Version.txt");
    gfc_recent_open(host_copy, rel_copy);
    memset(host_copy, 'x', sizeof host_copy), memset(rel_copy, 'x', sizeof rel_copy);
    CHECK(gfc_recent_check(path, sizeof path) == GFC_DAMAGED && !strcmp(path, "romfs/System/Version.txt"),
          "crash check owns its paths: %s", path);
    // Both line endings, with made-up contents: the table's matching size must still fail its CRC.
    put(f, "0.0.0\n");
    CHECK(gfc_recent_check(path, sizeof path) == GFC_DAMAGED, "CRC with LF");
    put(f, "0.0.0\r\n");
    CHECK(gfc_recent_check(path, sizeof path) == GFC_DAMAGED, "CRC with CRLF");
    for (int i = 0; i < 7; i++) gfc_recent_open(f, "romfs/synthetic.txt");
    CHECK(gfc_recent_check(path, sizeof path) == GFC_DAMAGED, "eighth most recent is retained");
    gfc_recent_open(f, "romfs/synthetic.txt");
    CHECK(gfc_recent_check(path, sizeof path) == GFC_OK && !*path, "ninth most recent is evicted");
    for (int i = 0; i < 25; i++) gfc_recent_open(f, "romfs/synthetic.txt");
    gfc_recent_open(f, "romfs/System/Version.txt");
    CHECK(gfc_recent_check(path, sizeof path) == GFC_DAMAGED, "ring wraps repeatedly");
    char tiny[4];
    CHECK(gfc_recent_check(tiny, sizeof tiny) == GFC_DAMAGED && !strcmp(tiny, "rom"), "bounded result path");
    CHECK(gfc_recent_check(NULL, 0) == GFC_DAMAGED, "optional result path");
    gfc_recent_init("1.9.0");
    CHECK(gfc_recent_check(path, sizeof path) == GFC_OK && !*path, "new boot clears paths");
    gfc_recent_open("missing-synthetic-file", "romfs/System/Version.txt");
    CHECK(gfc_recent_check(path, sizeof path) == GFC_OK && !*path, "unreadable file is skipped");

    char log_path[200], note[1024] = "";
    snprintf(log_path, sizeof log_path, "%s/crash.log", root);
    FILE *capture = fopen(log_path, "w+b");
    int saved = dup(STDERR_FILENO);
    CHECK(capture && saved >= 0, "capture crash report");
    if (capture && saved >= 0) {
        fflush(stderr);
        int redirected = dup2(fileno(capture), STDERR_FILENO);
        CHECK(redirected >= 0, "redirect crash report");
        if (redirected >= 0) {
            gfc_recent_init("0.0.0");
            gfc_recent_open(f, "romfs/System/Version.txt");
            gfc_recent_report();
            struct stat st;
            bool silent = !fstat(fileno(capture), &st) && !st.st_size;
            gfc_recent_init("1.9.0");
            gfc_recent_open(f, "romfs/System/Version.txt");
            gfc_recent_report();
            rewind(capture);
            fread(note, 1, sizeof note - 1, capture);
            dup2(saved, STDERR_FILENO);
            CHECK(silent, "absent table report must be silent");
            CHECK(strstr(note, "FATAL: A game file is damaged: romfs/System/Version.txt") &&
                  strstr(note, "then choose Set up game files.") && !strstr(note, root),
                  "report names relative file and launcher fix: %s", note);
        }
    }
    if (saved >= 0) close(saved);
    if (capture) fclose(capture);
    remove(log_path);
    gfc_recent_init(NULL);
    remove(f), rmdir(d);
    snprintf(d, sizeof d, "%s/romfs", root), rmdir(d);
    rmdir(root);

    if (fails) return 1;
    puts("ok: table sorted and counted, unknown version, missing, extra (the system's and those the game doesn't read left alone), damaged");
    puts("ok: crash check disabled/absent table, copied paths, size/CRC, last eight opens, wrap, reset, unreadable, report");
    return 0;
}
