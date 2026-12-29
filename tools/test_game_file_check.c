// runtime/game_file_check.c: the built-in table's consistency and the check's verdicts on synthetic folders (no game
// files). With a folder argument it checks that folder as the setup does and prints the result (a real copy: OK).
#include "game_file_check.h"

#include <dirent.h>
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

static void le(unsigned char *p, int n, uint32_t v) { for (int i = 0; i < n; i++) p[i] = (unsigned char)(v >> 8 * i); }
// A made-up header for a stereo song of that size (runtime/game_file_check.c song_header); its length
static size_t song(unsigned char *b, uint32_t size) {
    enum { D = 0x48, S = D + 0x18, C = D + 0x64, SEEK = 0x140 };
    uint32_t blocks = 1, lpad, seek, data;
    for (;; blocks++) {  // (as many blocks as leave the last one a whole number of 32 bytes, 8192 at most)
        seek = (8 + blocks * 8 + 31) & ~31u, data = SEEK + seek;
        lpad = (size - data - 0x20) / 2 - (blocks - 1) * 0x2000;
        if (lpad <= 0x2000) break;
    }
    uint32_t last = lpad / 8 * 14;
    memset(b, 0, data + 0x20);
    memcpy(b, "FSTM\xFF\xFE\x40", 7), le(b + 8, 4, 0x40000), le(b + 12, 4, size), b[16] = 3;
    const uint32_t r[3][3] = {{0x4000, 0x40, 0x100}, {0x4001, SEEK, seek}, {0x4002, data, size - data}};
    for (int i = 0; i < 3; i++) {
        for (int k = 0; k < 3; k++) le(b + 0x14 + 12 * i + 4 * k, 4, r[i][k]);
        memcpy(b + r[i][1], i == 0 ? "INFO" : i == 1 ? "SEEK" : "DATA", 4), le(b + r[i][1] + 4, 4, r[i][2]);
    }
    le(b + D, 4, 0x4100), le(b + D + 4, 4, 0x18), le(b + D + 12, 4, 0xFFFFFFFF), le(b + D + 16, 4, 0x0101), le(b + D + 20, 4, 0x64);
    const uint32_t v[] = {48000, 0x3800, (blocks - 1) * 0x3800 + last, blocks, 0x2000, 0x3800, lpad, last, lpad, 4, 0x3800, 0x1F00, 0x18, 0x100, 0, 0xFFFFFFFF, 0x3000, (blocks - 1) * 0x3800 + last - 0x800};
    b[S] = 2, b[S + 1] = 1, b[S + 2] = 2;
    for (size_t i = 0; i < sizeof v / sizeof *v; i++) le(b + S + 4 + 4 * i, 4, v[i]);
    b[C] = 2;
    for (int i = 0; i < 2; i++) {
        le(b + C + 4 + 8 * i, 4, 0x4102), le(b + C + 8 + 8 * i, 4, (uint32_t)(0x14 + 8 * i));
        le(b + C + 0x14 + 8 * i, 4, 0x0300), le(b + C + 0x18 + 8 * i, 4, (uint32_t)(0x10 + 38 * i));
    }
    return data + 0x20;
}

int main(int argc, char **argv) {
    char path[600];
    if (argc == 3 && !strcmp(argv[1], "songs")) {  // a folder of the player's own songs: each header makes sense, and it says which not
        DIR *dir = opendir(argv[2]);
        unsigned good = 0, bad = 0;
        static unsigned char b[GFC_HEAD];
        for (struct dirent *e; dir && (e = readdir(dir));) {
            size_t n = strlen(e->d_name);
            if (n < 6 || strcmp(e->d_name + n - 6, ".bfstm")) continue;
            snprintf(path, sizeof path, "%s/%s", argv[2], e->d_name);
            FILE *s = fopen(path, "rb");
            if (!s) continue;
            n = fread(b, 1, sizeof b, s), fseek(s, 0, SEEK_END);
            snprintf(path, sizeof path, "romfs/Sound/Resource/Stream/%s", e->d_name);
            if (gfc_media(path, b, n, (uint64_t)ftell(s))) good++;
            else bad++, printf("%s\n", e->d_name);
            fclose(s);
        }
        printf("%u good, %u not\n", good, bad);
        return !good;
    }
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

    // A video or a streamed song of the right size with other contents (#1937) is told and is no reason to stop: what does stop
    // is the result, whatever its place in the list. Of another size, or not one of those, it stops
    static const char *const media[] = {"romfs/Movie/Demo138_0.webm", "romfs/Sound/Resource/Stream/BGM_RemainsElec_B0.bfstm"};
    static const char *const not_media[] = {"romfs/Movie/a/Demo138_0.webm", "romfs/Movie/Demo138_0.webm.bak", "romfs/Movie/.webm", "romfs/Movie/x.bfstm",
        "romfs/Sound/Resource/BGM.bfstm", "aoc1/Movie/Demo138_0.webm", "Movie/Demo138_0.webm", "romfs/Voice/USes/Stream_Demo138_0/Demo138_0_Text001.bfstm"};
    static unsigned char head[GFC_HEAD];
    const uint32_t len = 3003328;
    size_t hn = song(head, len);
    for (int i = 0; i < 2; i++) CHECK(gfc_media(media[i], head, sizeof head, len), "%s isn't one", media[i]);
    for (size_t i = 0; i < sizeof not_media / sizeof *not_media; i++) CHECK(!gfc_media(not_media[i], head, sizeof head, len), "%s is one", not_media[i]);
    // A song's header has to make sense; a video's needn't. The sound itself (after hn) isn't looked at
    CHECK(gfc_media(media[0], "", 0, 0) && !gfc_media(media[1], head, 0, len) && !gfc_media(media[1], head, sizeof head, len + 1), "a header cut short");
    memset(head + hn, 0xA5, sizeof head - hn);
    CHECK(gfc_media(media[1], head, sizeof head, len), "other sound");
    // Every byte that says a size, a place or a kind, with each of its bits turned: taken only with the rate, the loop, the
    // decoder's values and the empty bytes (0x38 to 0x3F, 0xD0 to 0x13F)
    unsigned taken = 0;
    for (size_t i = 0; i < 0x148; i++)
        for (int bit = 0; bit < 8; bit++) {
            head[i] ^= (unsigned char)(1 << bit);
            bool ok = gfc_media(media[1], head, sizeof head, len), loose = (i >= 0x38 && i < 0x40) || (i >= 0x64 && i < 0x68) || i >= 0xD0;
            if (i >= 0x140) loose = false;
            if (ok) taken++;
            CHECK(!ok || loose, "taken with bit %d of 0x%x turned", bit, (unsigned)i);
            CHECK(ok || i < 0xD0 || i >= 0x140, "refused with bit %d of 0x%x turned", bit, (unsigned)i);
            head[i] ^= (unsigned char)(1 << bit);
        }
    CHECK(taken > 0x70 * 8, "%u taken", taken);
    CHECK(gfc_media(media[1], head, sizeof head, len), "the header as it was");
    static const char *const dirs[] = {"Movie", "Sound", "Sound/Resource", "Sound/Resource/Stream"};
    for (int i = 0; i < 4; i++) snprintf(d, sizeof d, "%s/romfs/%s", root, dirs[i]), mkdir(d, 0755);
    char one[300], want[400];
    for (int i = 0; i < 2; i++) {
        unsigned at;
        uint32_t size = 0;
        CHECK(gfc_entry("1.9.0", 1, media[i] + 6, &at, &size) && size, "%s isn't the game's", media[i]);
        snprintf(one, sizeof one, "%s/%s", root, media[i]);
        FILE *o = fopen(one, "wb");
        if (o) fwrite(head, 1, i ? hn : 0, o), fseek(o, (long)size - 1, SEEK_SET), fputc(0, o), fclose(o);
    }
    snprintf(want, sizeof want, "%d %s;%d %s;%d romfs/System/Version.txt;", GFC_DIFFERENT, media[0], GFC_DIFFERENT, media[1], GFC_DAMAGED);
    *all = 0, found = 0;
    r = gfc_check(root, "1.9.0", false, NULL, path, sizeof path, each, &found);
    CHECK(r == GFC_DAMAGED && !strcmp(path, "romfs/System/Version.txt") && !strcmp(all, want), "beside a damaged file: %d %s %s", r, path, all);
    remove(f);
    snprintf(want, sizeof want, "%d %s;%d %s;", GFC_DIFFERENT, media[0], GFC_DIFFERENT, media[1]);
    *all = 0, found = 0;
    r = gfc_check(root, "1.9.0", false, NULL, path, sizeof path, each, &found);
    CHECK(r == GFC_MISSING && !strcmp(path, "exefs (4)") && !strcmp(all, want), "alone: %d %s %s", r, path, all);  // (the rest of the game isn't there)
    r = gfc_check_sizes(rd, "1.9.0", path, sizeof path, NULL, NULL);
    CHECK(r == GFC_MISSING && !strcmp(path, "romfs (41060)"), "by size: %d %s", r, path);
    FILE *o = fopen(one, "r+b");
    if (o) fseek(o, 0x4C, SEEK_SET), fputs("junk", o), fclose(o);
    r = gfc_check(root, "1.9.0", false, NULL, path, sizeof path, NULL, NULL);
    CHECK(r == GFC_DAMAGED && !strcmp(path, media[1]), "a song whose header makes no sense: %d %s", r, path);
    o = fopen(one, "ab");
    if (o) fputc(0, o), fclose(o);
    r = gfc_check(root, "1.9.0", false, NULL, path, sizeof path, NULL, NULL);
    CHECK(r == GFC_DAMAGED && !strcmp(path, media[1]), "a song of another size: %d %s", r, path);
    for (int i = 0; i < 2; i++) snprintf(one, sizeof one, "%s/%s", root, media[i]), remove(one);
    for (int i = 3; i >= 0; i--) snprintf(d, sizeof d, "%s/romfs/%s", root, dirs[i]), rmdir(d);
    snprintf(d, sizeof d, "%s/romfs/System", root);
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
