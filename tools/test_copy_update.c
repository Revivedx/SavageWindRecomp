// runtime/copy_update.c on small made-up folders: whatever was in the copy, it ends as a fresh copy would, only what is
// wrong is copied, the player's folder is never written, and a run stopped anywhere leaves no copy that passes for whole.
//   make test-copy-update
#include "copy_update.h"
#include "gamefs.h"
#include "platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#endif

#define ROOT "build/copy_update_test"
#define GAME ROOT "/game"
#define COPY ROOT "/copy"
static int g_fail;
#define CHECK(c, ...) do { if (!(c)) { printf("FAILED line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); g_fail++; } } while (0)

static void folders(const char *p) {
    char b[600];
    snprintf(b, sizeof b, "%s", p);
    for (char *s = b; (s = strchr(s, '/')); s++) { *s = 0; mkdir(b, 0755); *s = '/'; }
}
static void put(const char *p, const char *text) {
    folders(p);
    remove(p);  // (never through a hard link)
    FILE *f = fopen(p, "wb");
    if (!f || fwrite(text, 1, strlen(text), f) != strlen(text) || fclose(f)) printf("can't write %s\n", p), exit(1);
}
static const char *get(const char *p) {
    static char b[8][256];
    static int at;
    char *t = b[at = (at + 1) % 8];
    FILE *f = fopen(p, "rb");
    if (!f) return "(none)";
    t[fread(t, 1, 255, f)] = 0;
    fclose(f);
    return t;
}
static bool there(const char *p) { struct stat st; return !stat(p, &st); }

// a tree's files, to compare or to delete
typedef struct { char rel[200][120]; int n; } List;
static void note(void *ctx, const char *rel, uint64_t size) { (void)size; List *l = ctx; snprintf(l->rel[l->n++], 120, "%s", rel); }
static void clear(const char *dir) {
    List l = {0};
    char p[600];
    if (!there(dir)) return;
    romfs_list(dir, NULL, NULL, note, &l, NULL);
    for (int i = 0; i < l.n; i++) {
        snprintf(p, sizeof p, "%s/%s", dir, l.rel[i]);
        remove(p);
        for (char *s; (s = strrchr(p, '/')) && strlen(p) > strlen(dir);) { *s = 0; if (rmdir(p)) break; }
    }
    rmdir(dir);
}

// The game's own files and what is in them: the table of checksums stands for this
static const struct { const char *rel, *text; } OWN[] = {
    {"exefs/main", "main 1.9.0"}, {"exefs/sdk", "sdk"},
    {"romfs/Pack/A.pack", "pack A"}, {"romfs/Pack/B.pack", "pack B"}, {"romfs/System/Version.txt", "1.9.0"},
    {"romfs/Movie/M.webm", "movie"}, {"romfs/Z.bin", ""},
    {"aoc1/Pack/D.pack", "dlc D"}, {"aoc1/Map/E.bin", "dlc E"}, {"aoc2/System/Version.txt", "3.0"},
};
enum { NOWN = sizeof OWN / sizeof *OWN, GAME_ONLY = 7 };
static bool known(void *ctx, const char *rel) { (void)ctx; return !strncmp(rel, "romfs/", 6) || !strncmp(rel, "aoc1/", 5); }
static int g_changing, g_checks;
static bool g_in_use;  // (the game is running: what is built can't go)
static bool changing(void *ctx) { (void)ctx; g_changing++; return !g_in_use; }
static bool check(void *ctx, CopyUpdate *u) {
    (void)ctx;
    bool ok = true;
    g_checks++;
    CHECK(there(COPY "/exefs/main"), "the check needs a whole copy");
    for (int i = 0; i < NOWN; i++) {
        char p[600];
        snprintf(p, sizeof p, COPY "/%s", OWN[i].rel);
        if (!known(NULL, OWN[i].rel) || !there(p) || !strcmp(get(p), OWN[i].text)) continue;
        bool movie = strstr(OWN[i].rel, "Movie/");  // (one that differs is no reason to stop)
        ok &= movie;
        copy_update_wrong(u, OWN[i].rel, movie);
    }
    return ok;
}
static bool leave_out(void *ctx, const char *rel) { (void)ctx; return !strcmp(rel, "old/left.bin"); }
static int g_stop_at, g_steps;
static bool g_break;  // (the player's B.pack goes away once the copying has begun)
static void progress(uint64_t done, uint64_t total) {
    CHECK(done <= total, "progress %d of %d", (int)done, (int)total);
    if (g_break) g_break = false, remove(GAME "/romfs/Pack/B.pack");
    if (g_stop_at && ++g_steps == g_stop_at) _exit(9);
}
typedef struct { const char *dir; bool some; } Left;
static bool left_each(void *ctx, const char *name, bool is_dir, uint64_t size) {
    (void)size;
    Left *l = ctx, in;
    char p[600];
    snprintf(p, sizeof p, "%s/%s", l->dir, name);
    in = (Left){p, !strncmp(name, ".sw-part", 8)};
    if (is_dir) gf_list(p, left_each, &in);
    l->some |= in.some;
    return true;
}
static bool leftovers(const char *dir) {  // a new file that never got its name
    Left l = {dir, false};
    gf_list(dir, left_each, &l);
    return l.some;
}

static const char *const NAMES[] = {"exefs", "romfs", "aoc1", "aoc2"};
static int g_keep;  // (bits: these parts are behind a link of the player's)
static bool update(int dlc, CopyUpdateResult *r) {
    CopyPart parts[] = {{"exefs", GAME "/exefs", NULL, NULL, false}, {"romfs", GAME "/romfs", leave_out, NULL, false},
                        {"aoc1", dlc ? GAME "/aoc1" : NULL, NULL, NULL, false}, {"aoc2", dlc ? GAME "/aoc2" : NULL, NULL, NULL, false}};
    for (int i = 0; i < 4; i++) parts[i].keep = g_keep >> i & 1;
    CopyUpdateJob job = {COPY, parts, 4, "exefs/main", changing, known, check, progress, NULL};
    g_changing = g_checks = 0;
    return copy_update(&job, r);
}
static void game(void) {
    clear(GAME);
    for (int i = 0; i < NOWN; i++) { char p[600]; snprintf(p, sizeof p, GAME "/%s", OWN[i].rel); put(p, OWN[i].text); }
    put(GAME "/romfs/old/left.bin", "the update dropped it");
}
static void fresh(const char *to, int dlc, bool linked) {
    clear(to);
    folders(COPY "/x"), mkdir(to, 0755);
    for (int k = 0; k < (dlc ? 4 : 2); k++) {
        char a[600], b[600];
        snprintf(a, sizeof a, GAME "/%s", NAMES[k]), snprintf(b, sizeof b, "%s/%s", to, NAMES[k]);
        CHECK(romfs_copy_tree_but(a, b, k == 1 ? leave_out : NULL, NULL, NULL), "copying %s", a);
    }
    List l = {0};
    if (!linked) {  // (as from another disk: files of its own)
        romfs_list(to, NULL, NULL, note, &l, NULL);
        for (int i = 0; i < l.n; i++) { char p[600], t[256]; snprintf(p, sizeof p, "%s/%s", to, l.rel[i]); snprintf(t, sizeof t, "%s", get(p)); put(p, t); }
    }
}
// The copy against a fresh one, and the player's folder as it was
static void as_fresh(const char *what, int dlc) {
    List a = {0}, b = {0};
    fresh(ROOT "/fresh", dlc, false);
    romfs_list(COPY, NULL, NULL, note, &a, NULL), romfs_list(ROOT "/fresh", NULL, NULL, note, &b, NULL);
    CHECK(a.n == b.n, "%s: %d files, a fresh copy has %d", what, a.n, b.n);
    for (int i = 0; i < b.n; i++) {
        char p[600], q[600];
        snprintf(p, sizeof p, COPY "/%s", b.rel[i]), snprintf(q, sizeof q, ROOT "/fresh/%s", b.rel[i]);
        CHECK(!strcmp(get(p), get(q)) && there(p), "%s: %s is \"%s\"", what, b.rel[i], get(p));
    }
    CHECK(dlc || (!there(COPY "/aoc1") && !there(COPY "/aoc2")), "%s: the DLC's folders are still there", what);
}
static void game_kept(const char *what) {
    for (int i = 0; i < NOWN; i++) {
        char p[600];
        snprintf(p, sizeof p, GAME "/%s", OWN[i].rel);
        CHECK(!strcmp(get(p), OWN[i].text), "%s: the player's own %s was written: \"%s\"", what, OWN[i].rel, get(p));
    }
}
// What is wrong with the copy in the stopping test
static void spoil(void) {
    fresh(COPY, 1, false);
    put(COPY "/romfs/Pack/A.pack", "wrong!"), put(COPY "/romfs/Pack/B.pack", "cut");
    put(COPY "/romfs/Mod/extra.bin", "x"), remove(COPY "/aoc1/Map/E.bin");
}

static void stop_now(uint64_t done, uint64_t total) { (void)done, (void)total; _exit(9); }

int main(int argc, char **argv) {
    CopyUpdateResult r;
    if (argc > 1 && !strcmp(argv[1], "copy")) return romfs_copy_file(GAME "/romfs/Pack/A.pack", COPY "/romfs/Pack/A.pack", 6, &(uint64_t){0}, 6, stop_now) ? 0 : 1;
    if (argc > 1) { g_stop_at = atoi(argv[1]); return update(1, &r) ? 0 : 1; }
    clear(ROOT "/fresh"), clear(COPY), game();

    fresh(COPY, 1, false);
    CHECK(update(1, &r) && r.checked && !r.copied && !r.deleted && r.files == NOWN && !g_changing && g_checks == 1, "nothing changed: %u copied", r.copied);
    as_fresh("nothing changed", 1);

    put(COPY "/romfs/Pack/A.pack", "wrong!");  // (the same size)
    CHECK(update(1, &r) && !r.checked && r.copied == 2 && g_changing == 1, "a wrong file: %u copied", r.copied);  // (it and exefs/main)
    as_fresh("a wrong file", 1);
    put(COPY "/exefs/sdk", "SDK"), put(COPY "/aoc2/System/Version.txt", "3.1");  // (no checksum: against the player's)
    CHECK(update(1, &r) && !r.checked && r.copied == 3, "files the table doesn't have: %u copied", r.copied);
    as_fresh("files the table doesn't have", 1);

    remove(COPY "/romfs/Pack/B.pack"), put(COPY "/romfs/Z.bin", "longer"), put(COPY "/romfs/Mod/New/x.bin", "x"), put(COPY "/romfs/old/left.bin", "y");
    CHECK(update(1, &r) && r.checked && r.copied == 3 && r.deleted == 2 && g_changing == 1, "missing, another size, not the game's: %u copied, %u deleted", r.copied, r.deleted);
    as_fresh("missing, another size, not the game's", 1);
    CHECK(!there(COPY "/romfs/Mod") && !there(COPY "/romfs/old"), "the folders left empty are gone");

    // a video that isn't the known one, in the player's folder too: no reason to copy it each time
    put(GAME "/romfs/Movie/M.webm", "other"), put(COPY "/romfs/Movie/M.webm", "other");
    CHECK(update(1, &r) && r.checked && !r.copied, "a video that differs in both: %u copied", r.copied);
    put(COPY "/romfs/Movie/M.webm", "third");
    CHECK(update(1, &r) && !r.checked && r.copied == 2, "a video that differs from the player's: %u copied", r.copied);
    as_fresh("a video", 1);
    game();
    // the player's own file is damaged: copied all the same, and never said to be checked
    put(GAME "/romfs/Pack/A.pack", "wrong?"), fresh(COPY, 1, false);
    CHECK(update(1, &r) && !r.checked && g_changing == 1, "the player's file is damaged");
    game();

    fresh(COPY, 0, false);
    CHECK(update(1, &r) && r.checked && r.copied == 4, "the DLC added: %u copied", r.copied);
    as_fresh("the DLC added", 1);
    CHECK(update(0, &r) && r.checked && r.deleted == 3 && g_changing == 1, "the DLC taken away: %u deleted", r.deleted);
    as_fresh("the DLC taken away", 0);

    // hard links to the player's files, and one to a file of theirs that isn't this one
    fresh(COPY, 1, true);
    CHECK(update(1, &r) && r.checked && !r.copied, "hard links: %u copied", r.copied);
    put(ROOT "/fresh/theirs", "mine!!"), remove(COPY "/romfs/Pack/A.pack"), remove(COPY "/romfs/Z.bin");
#ifdef _WIN32
    CHECK(CreateHardLinkA(COPY "/romfs/Pack/A.pack", ROOT "/fresh/theirs", NULL), "a hard link");
#else
    CHECK(!link(ROOT "/fresh/theirs", COPY "/romfs/Pack/A.pack"), "a hard link");
#endif
    CHECK(update(1, &r) && !strcmp(get(ROOT "/fresh/theirs"), "mine!!"), "a file linked to the copy was written: %s", get(ROOT "/fresh/theirs"));
    as_fresh("hard links", 1), game_kept("hard links");

    // a whole new copy over an older one of hard links: ours is replaced, the player's files stay
    fresh(COPY, 1, true);
    put(ROOT "/theirs/A.pack", "THEIRS");
    remove(COPY "/romfs/Pack/A.pack");
#ifdef _WIN32
    CHECK(CreateHardLinkA(COPY "/romfs/Pack/A.pack", ROOT "/theirs/A.pack", NULL), "a hard link");
#else
    CHECK(!link(ROOT "/theirs/A.pack", COPY "/romfs/Pack/A.pack"), "a hard link");
#endif
    CHECK(romfs_copy_tree_but(GAME "/romfs", COPY "/romfs", leave_out, NULL, NULL) && !*romfs_copy_held(), "a copy over hard links");
    CHECK(!strcmp(get(COPY "/romfs/Pack/A.pack"), "pack A") && !strcmp(get(ROOT "/theirs/A.pack"), "THEIRS"), "ours \"%s\", theirs \"%s\"",
          get(COPY "/romfs/Pack/A.pack"), get(ROOT "/theirs/A.pack"));
    CHECK(!leftovers(COPY), "a temporary file left");
    as_fresh("a copy over hard links", 1), game_kept("a copy over hard links");
    // a file that can't be read to its end: the older one stays
    uint64_t done = 0;
    CHECK(!romfs_copy_file(GAME "/romfs/none.bin", COPY "/romfs/Pack/A.pack", 6, &done, 6, NULL) && !strcmp(get(COPY "/romfs/Pack/A.pack"), "pack A") &&
          !leftovers(COPY), "a copy that failed changed the file there");
    clear(ROOT "/theirs");

#ifdef _WIN32
    // copied byte by byte, as to another disk (a file can't have more than 1024 names there), and stopped half-way: the older
    // one and the player's stay, and the next copy takes its place
    fresh(COPY, 1, true);
    int names = 0;
    char cmd[700], name[600];
    for (; names < 1100; names++) {
        snprintf(name, sizeof name, ROOT "/names/%d", names);
        folders(name);
        if (!CreateHardLinkA(name, GAME "/romfs/Pack/A.pack", NULL)) break;
    }
    CHECK(names < 1100, "%d names of one file", names);
    snprintf(cmd, sizeof cmd, "\"%s\" copy", argv[0]);
    CHECK(system(cmd) == 9 && leftovers(COPY) && !strcmp(get(COPY "/romfs/Pack/A.pack"), "pack A"), "stopped in the middle of a file");
    game_kept("stopped in the middle of a file");
    CHECK(romfs_copy_tree_but(GAME "/romfs", COPY "/romfs", leave_out, NULL, NULL) && !leftovers(COPY), "a copy byte by byte");
    FILE *own = fopen(COPY "/romfs/Pack/A.pack", "r+b");  // (a file of its own now)
    if (own) fputs("P", own), fclose(own);
    CHECK(!strcmp(get(COPY "/romfs/Pack/A.pack"), "Pack A"), "still the player's file under another name");
    game_kept("a copy byte by byte");
    while (names--) snprintf(name, sizeof name, ROOT "/names/%d", names), remove(name);
    rmdir(ROOT "/names");
    fresh(COPY, 1, true);

    // the same while a program has a file of it open
    char at[600];
    CHECK(!gf_held(COPY, at, sizeof at), "%s isn't open", at);
    FILE *held = fopen(COPY "/romfs/Pack/A.pack", "rb");
    CHECK(held && gf_held(COPY, at, sizeof at) && !strcmp(at, COPY "/romfs/Pack/A.pack"), "the open file isn't found");
    // (it is the player's own there: the new name is for the same file, and Windows allows that)
    CHECK(romfs_copy_tree_but(GAME "/romfs", COPY "/romfs", leave_out, NULL, NULL) && !leftovers(COPY), "a copy over the same file, in use");
    game_kept("a copy over the same file, in use");
    if (held) fclose(held);
    put(ROOT "/theirs/A.pack", "THEIRS"), remove(COPY "/romfs/Pack/A.pack");
    CHECK(CreateHardLinkA(COPY "/romfs/Pack/A.pack", ROOT "/theirs/A.pack", NULL), "a hard link");
    held = fopen(COPY "/romfs/Pack/A.pack", "rb");
    CHECK(!romfs_copy_tree(GAME "/romfs", COPY "/romfs", NULL) && !strcmp(romfs_copy_held(), COPY "/romfs/Pack/A.pack"), "a copy over a file in use: \"%s\"", romfs_copy_held());
    CHECK(!strcmp(get(COPY "/romfs/Pack/A.pack"), "THEIRS") && !strcmp(get(ROOT "/theirs/A.pack"), "THEIRS") && !leftovers(COPY), "the file in use was changed");
    game_kept("a file in use");
    if (held) fclose(held);
    clear(ROOT "/theirs");
    // and the update in place: the file in use stays, and it says which
    fresh(COPY, 1, false), put(COPY "/romfs/Pack/A.pack", "wrong!");
    held = fopen(COPY "/romfs/Pack/A.pack", "rb");
    CHECK(!update(1, &r) && !strcmp(r.held, COPY "/romfs/Pack/A.pack") && !strcmp(get(COPY "/romfs/Pack/A.pack"), "wrong!") && there(COPY "/exefs/main"),
          "an update with a file in use: \"%s\"", r.held);
    game_kept("an update with a file in use");
    if (held) fclose(held);
    CHECK(update(1, &r) && !*r.held, "and once it is closed");
    held = fopen(COPY "/romfs/Pack/B.pack", "rb");
    CHECK(update(1, &r) && r.checked && !r.copied, "a file in use, and nothing to change");
    if (held) fclose(held);
    as_fresh("no longer in use", 1), game_kept("no longer in use");
    // a write-protected one isn't "in use": a fresh copy is tried
    fresh(COPY, 1, false), put(COPY "/romfs/Pack/A.pack", "wrong!");
    SetFileAttributesA(COPY "/romfs/Pack/A.pack", FILE_ATTRIBUTE_READONLY);
    CHECK(!update(1, &r) && !*r.held && !strcmp(get(COPY "/romfs/Pack/A.pack"), "wrong!"), "a write-protected file: \"%s\"", r.held);
    SetFileAttributesA(COPY "/romfs/Pack/A.pack", FILE_ATTRIBUTE_NORMAL);
#endif

    // a link to a folder in the copy: refused, and nothing on its other side changes
    fresh(COPY, 1, false);
    put(ROOT "/theirs/A.pack", "not this"), put(ROOT "/theirs/more.bin", "nor this");
    clear(COPY "/romfs/Pack");
#ifdef _WIN32
    CHECK(!system("cmd /c mklink /J build\\copy_update_test\\copy\\romfs\\Pack build\\copy_update_test\\theirs >nul"), "a junction");
#else
    CHECK(!symlink("../../theirs", COPY "/romfs/Pack"), "a symlink");
#endif
    CHECK(there(COPY "/romfs/Pack/more.bin"), "the link works");
    CHECK(!update(1, &r) && !g_changing && !r.deleted && !r.copied, "a link in the copy isn't refused");
    CHECK(!strcmp(get(ROOT "/theirs/A.pack"), "not this") && !strcmp(get(ROOT "/theirs/more.bin"), "nor this"), "written through a link");
    g_keep = 2;  // (that part is the player's own link: looked at, never written; the files there aren't these)
    CHECK(!update(1, &r) && r.kept && !r.deleted && !r.copied && !g_changing && !strcmp(get(ROOT "/theirs/A.pack"), "not this"), "a link behind a link");
    put(ROOT "/theirs/A.pack", "pack A"), put(ROOT "/theirs/B.pack", "pack B"), remove(ROOT "/theirs/more.bin");
    CHECK(update(1, &r) && r.checked && !r.copied && !r.deleted, "a link behind a link, nothing to change");
    g_keep = 0;
#ifdef _WIN32
    RemoveDirectoryA(COPY "/romfs/Pack");
#else
    unlink(COPY "/romfs/Pack");
#endif
    clear(ROOT "/theirs");

    // behind a link of the player's: right as it is, or not touched at all
    fresh(COPY, 1, false);
    g_keep = 15;
    CHECK(update(1, &r) && r.checked && !r.copied && !r.deleted && !r.kept && !g_changing, "behind a link, nothing to change");
    const struct { const char *rel, *text; } wrong[] = {{"romfs/Pack/A.pack", "wrong!"}, {"romfs/Pack/B.pack", "cut"}, {"romfs/Mod/x.bin", "x"},
        {"exefs/sdk", "SDK"}, {"exefs/main", "main 1.8.0"}, {"aoc2/System/Version.txt", "3.1"}, {"aoc1/Pack/D.pack", NULL}};
    for (size_t i = 0; i < sizeof wrong / sizeof *wrong; i++) {
        char p[600];
        snprintf(p, sizeof p, COPY "/%s", wrong[i].rel);
        if (wrong[i].text) put(p, wrong[i].text); else remove(p);
        List a = {0}, b = {0};
        romfs_list(COPY, NULL, NULL, note, &a, NULL);
        CHECK(!update(1, &r) && r.kept && !r.copied && !r.deleted && !g_changing, "behind a link, %s: not refused", wrong[i].rel);
        romfs_list(COPY, NULL, NULL, note, &b, NULL);
        CHECK(a.n == b.n && !memcmp(&a, &b, sizeof a) && !strcmp(get(p), wrong[i].text ? wrong[i].text : "(none)"), "behind a link, %s: changed", wrong[i].rel);
        fresh(COPY, 1, false);
    }
    CHECK(!update(0, &r) && r.kept && there(COPY "/aoc1/Pack/D.pack"), "behind a link: the DLC was taken away");
    // only the romfs behind one: the DLC is ours and is put right, but not what needs exefs/main away when that is theirs
    g_keep = 2;
    put(COPY "/aoc1/Pack/D.pack", "wrong");
    CHECK(update(1, &r) && !r.kept && r.copied == 2, "the romfs behind a link, the DLC wrong: %u copied", r.copied);
    as_fresh("the romfs behind a link", 1);
    g_keep = 1;
    put(COPY "/aoc1/Pack/D.pack", "wrong");
    CHECK(!update(1, &r) && r.kept && there(COPY "/exefs/main") && !strcmp(get(COPY "/aoc1/Pack/D.pack"), "wrong"), "exefs/main behind a link was deleted");
    g_keep = 0;
    game_kept("behind a link");

    // stopped at each file: no copy that passes for whole, and the next run finishes it
    int stops = 0;
    for (int at = 1; at < 40; at++) {
        char cmd[700];
        spoil();
        snprintf(cmd, sizeof cmd, "\"%s\" %d", argv[0], at);
        int got = system(cmd);
#ifndef _WIN32
        got = got >> 8;
#endif
        if (got == 0) break;
        CHECK(got == 9, "stopped at %d: %d", at, got);
        stops++;
        bool whole = there(COPY "/exefs/main") && strcmp(get(COPY "/exefs/main"), "main 1.9.0") == 0;
        // (main is back between the two rounds, when every size is right; what is built from the copy is gone by then)
        if (whole) CHECK(there(COPY "/aoc1/Map/E.bin") && !there(COPY "/romfs/Mod") && strcmp(get(COPY "/romfs/Pack/B.pack"), "cut"), "stopped at %d: passes for whole", at);
        CHECK(update(1, &r), "going on after a stop at %d", at);
        if (!r.checked) CHECK(update(1, &r) && r.checked, "and once more");
        as_fresh("after a stop", 1), game_kept("after a stop");
    }
    CHECK(stops >= 4, "stopped %d times only", stops);

    // what is built from the copy can't be taken away: nothing is touched
    spoil();
    g_in_use = true;
    CHECK(!update(1, &r) && !r.copied && !r.deleted && there(COPY "/exefs/main") && !strcmp(get(COPY "/romfs/Pack/B.pack"), "cut"), "changed under what is built from it");
    g_in_use = false;

    // a file that can't be copied: said so, and the folder doesn't pass for whole
    spoil();
    g_break = true;
    CHECK(!update(1, &r) && !g_break && g_changing == 1 && !there(COPY "/exefs/main"), "a file that can't be copied");
    game();
    CHECK(update(1, &r), "and the run after it");
    as_fresh("after a failure", 1);

    clear(COPY), clear(ROOT "/fresh"), clear(GAME), rmdir(ROOT);
    printf("%s: %d stops tried\n", g_fail ? "FAILED" : "ok", stops);
    return g_fail != 0;
}
