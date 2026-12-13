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

int main(int argc, char **argv) {
    char path[600];
    if (argc > 1) {
        GfcResult r = gfc_check(argv[1], argc > 2 ? argv[2] : "1.9.0", argc > 3 && !strcmp(argv[3], "dlc"), NULL, path, sizeof path);
        printf("result %d %s\n", r, path);
        return r != GFC_OK;
    }
    unsigned counts[3];
    CHECK(gfc_table_info("1.9.0", counts), "1.9.0 table missing or not sorted");
    CHECK(counts[0] == 5 && counts[1] == 41062 && counts[2] == 7094, "counts %u %u %u", counts[0], counts[1], counts[2]);
    CHECK(gfc_has_table("1.9.0") && !gfc_has_table("0.0.0") && !gfc_has_table(NULL), "table lookup");
    CHECK(gfc_romfs_known("1.9.0", "System/Version.txt"), "known 1.9.0 romfs file");
    CHECK(!gfc_romfs_known("1.9.0", "Event/EventInfo.sbyml") && !gfc_romfs_known("1.9.0", "my_mod.txt"),
          "unknown 1.9.0 romfs files");
    CHECK(gfc_romfs_known("0.0.0", "Event/EventInfo.sbyml") && gfc_romfs_known(NULL, "Event/EventInfo.sbyml"),
          "unknown version never filters");
    CHECK(gfc_path_hash("") == 0xCBF29CE484222325ull && gfc_path_hash("a") == 0xAF63DC4C8601EC8Cull, "FNV-1a 64");
    CHECK(gfc_check(".", "0.0.0", false, NULL, path, sizeof path) == GFC_NO_TABLE, "unknown version is checked");

    char root[64];
    snprintf(root, sizeof root, "gfc_test_%d", (int)getpid());
    mkdir(root, 0755);
    GfcResult r = gfc_check(root, "1.9.0", false, NULL, path, sizeof path);
    CHECK(r == GFC_MISSING && !strcmp(path, "exefs (5)"), "empty folder: %d %s", r, path);

    // Extra unrecognized files in romfs/ (e.g. obsolete base-game files from merged dumps, #1699) are ignored rather
    // than stopping setup, while missing and damaged game files are still reported.
    char d[200], f[300], ev[200], ef[300];
    snprintf(d, sizeof d, "%s/romfs", root), mkdir(d, 0755);
    snprintf(ev, sizeof ev, "%s/romfs/Event", root), mkdir(ev, 0755);
    snprintf(ef, sizeof ef, "%s/romfs/Event/EventInfo.sbyml", root), put(ef, "leftover 1.0.0 file");
    snprintf(f, sizeof f, "%s/romfs/my_mod.txt", root), put(f, "not the game's");
    snprintf(f, sizeof f, "%s/romfs/desktop.ini", root), put(f, "[.ShellClassInfo]");
    r = gfc_check(root, "1.9.0", false, NULL, path, sizeof path);
    CHECK(r == GFC_MISSING && !strcmp(path, "exefs (5)"), "extra files ignored: %d %s", r, path);

    // A file of the game's own path with other contents (System/Version.txt is "1.9.0" plus a line end in the game);
    // extra files earlier in sort order must not hide the damaged file.
    snprintf(d, sizeof d, "%s/romfs/System", root), mkdir(d, 0755);
    snprintf(f, sizeof f, "%s/romfs/System/Version.txt", root), put(f, "1.0.0");
    r = gfc_check(root, "1.9.0", false, NULL, path, sizeof path);
    CHECK(r == GFC_DAMAGED && !strcmp(path, "romfs/System/Version.txt"), "damaged file: %d %s", r, path);
    remove(ef), rmdir(ev);
    snprintf(ef, sizeof ef, "%s/romfs/my_mod.txt", root), remove(ef);
    snprintf(ef, sizeof ef, "%s/romfs/desktop.ini", root), remove(ef);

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
    puts("ok: table sorted and counted, romfs lookup, unknown version, missing, extra ignored, damaged");
    puts("ok: crash check disabled/absent table, copied paths, size/CRC, last eight opens, wrap, reset, unreadable, report");
    return 0;
}
