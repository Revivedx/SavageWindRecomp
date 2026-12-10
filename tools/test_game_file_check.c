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
    CHECK(gfc_path_hash("") == 0xCBF29CE484222325ull && gfc_path_hash("a") == 0xAF63DC4C8601EC8Cull, "FNV-1a 64");
    CHECK(gfc_check(".", "0.0.0", false, NULL, path, sizeof path) == GFC_NO_TABLE, "unknown version is checked");

    char root[64];
    snprintf(root, sizeof root, "gfc_test_%d", (int)getpid());
    mkdir(root, 0755);
    GfcResult r = gfc_check(root, "1.9.0", false, NULL, path, sizeof path);
    CHECK(r == GFC_MISSING && !strcmp(path, "exefs (5)"), "empty folder: %d %s", r, path);

    char d[200], f[300];
    snprintf(d, sizeof d, "%s/romfs", root), mkdir(d, 0755);
    snprintf(f, sizeof f, "%s/romfs/my_mod.txt", root), put(f, "not the game's");
    snprintf(f, sizeof f, "%s/romfs/desktop.ini", root), put(f, "[.ShellClassInfo]");
    r = gfc_check(root, "1.9.0", false, NULL, path, sizeof path);
    CHECK(r == GFC_EXTRA && !strcmp(path, "romfs/my_mod.txt"), "extra file: %d %s", r, path);
    snprintf(f, sizeof f, "%s/romfs/my_mod.txt", root), remove(f);
    snprintf(f, sizeof f, "%s/romfs/desktop.ini", root), remove(f);

    // A file of the game's own path with other contents (System/Version.txt is "1.9.0" plus a line end in the game)
    snprintf(d, sizeof d, "%s/romfs/System", root), mkdir(d, 0755);
    snprintf(f, sizeof f, "%s/romfs/System/Version.txt", root), put(f, "1.0.0");
    r = gfc_check(root, "1.9.0", false, NULL, path, sizeof path);
    CHECK(r == GFC_DAMAGED && !strcmp(path, "romfs/System/Version.txt"), "damaged file: %d %s", r, path);
    remove(f), rmdir(d);
    snprintf(d, sizeof d, "%s/romfs", root), rmdir(d);
    rmdir(root);

    if (fails) return 1;
    puts("ok: table sorted and counted, unknown version, missing, extra (system files left alone), damaged");
    return 0;
}
