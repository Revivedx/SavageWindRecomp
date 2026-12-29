// The folder for the game files in a place the player chose (runtime/paths.c): made with its marker, only that one is
// ever deleted from, and the game code library stays in the data root.
// usage: test_game_dir (in an empty folder, or in the build folder: it makes and removes test-game-dir/)
#include "../runtime/paths.c"

#include <assert.h>
bool plat_exe_path(char *out, size_t n) { snprintf(out, n, "%s", "test"); return true; }
bool plat_remove_tree(const char *dir) { return rmdir(dir) == 0; }
unsigned char *rt_image_rgba(const char *path, int *w, int *h) { (void)path, *w = *h = 0; return NULL; }
void rt_image_free(void *p) { (void)p; }

static void put(const char *dir, const char *name) {
    char p[1200];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    FILE *f = fopen(p, "wb");
    assert(f);
    fputs("x", f);
    fclose(f);
}
static bool has(const char *dir, const char *name) {
    char p[1200];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    return exists(p);
}

int main(void) {
    char start[900], place[1024], again[1024], other[1024], p[1200];
    mkdir("test-game-dir", 0755);
    assert(chdir("test-game-dir") == 0 && getcwd(start, sizeof start));
    snprintf(g_root, sizeof g_root, "%s", start);
    mkdir("disk", 0755), mkdir("disk2", 0755), mkdir("extracted", 0755);

    // the default: extracted/ in the data root
    assert(!strcmp(rt_game_dir(), "extracted") && !strcmp(rt_game_code_dir("extracted"), "extracted"));
    assert(rt_game_path("romfs/a", p, sizeof p) && !strncmp(p, start, strlen(start)) && strstr(p, "extracted/romfs/a"));
    assert(!rt_game_place_missing("extracted"));

    // a place: its own folder in the one chosen, also when that folder itself is chosen
    snprintf(p, sizeof p, "%s" SEP "disk", start);
    assert(rt_place_dir(p, place, sizeof place) && !strcmp(base_name(place), RT_PLACE_NAME));
    assert(rt_place_dir(place, again, sizeof again) && !strcmp(place, again));
    snprintf(p, sizeof p, "%s" SEP "disk" SEP, start);
    assert(rt_place_dir(p, again, sizeof again) && !strcmp(place, again));
    assert(!rt_place_dir("disk", again, sizeof again) && !rt_place_dir("", again, sizeof again));
    assert(rt_game_place_missing(place));
    assert(!rt_remove_game_files(place));  // (not there, not ours)
    assert(rt_place_create(place) && rt_place_create(place) && !rt_game_place_missing(place));

    // in use: the game code is in extracted/, and goes with it
    rt_set_game_dir(place);
    assert(!strcmp(rt_game_dir(), place) && !strcmp(rt_game_code_dir(place), "extracted"));
    assert(rt_game_path("exefs/main", p, sizeof p) && !strncmp(p, place, strlen(place)));
    put(place, "romfs.bin"), put(place, "holiday.jpg"), put("extracted", GAMELIB_NAME), put("extracted", "romfs.bin");
    assert(!rt_remove_game_file(place, "holiday.jpg"));  // (not a name the setup makes)

    // extracted/ left behind: its game files go, the code of the folder in use stays
    assert(rt_remove_game_files("extracted"));
    assert(!has("extracted", "romfs.bin") && has("extracted", GAMELIB_NAME) && has(place, "romfs.bin"));
    // the one in use: its files and the code; what isn't ours stays, and the folder is still ours
    assert(rt_remove_game_files(place));
    assert(!has(place, "romfs.bin") && has(place, "holiday.jpg") && has(place, PLACE_MARKER) && !is_dir("extracted"));
    snprintf(p, sizeof p, "%s/holiday.jpg", place);
    remove(p);
    assert(rt_remove_game_files(place) && !is_dir(place) && rt_game_place_missing(place));

    // extracted/'s links to the place: what SWMM+ and older versions read
    char real[1200], at[1200];
    snprintf(p, sizeof p, "%s" SEP "disk2", start);
    assert(rt_place_dir(p, other, sizeof other));
    assert(rt_place_create(place) && rt_place_create(other));
    rt_set_game_dir(place);
    snprintf(p, sizeof p, "%s/exefs", place), mkdir(p, 0755), put(p, "main");
    snprintf(p, sizeof p, "%s/romfs", place), mkdir(p, 0755), put(p, "a");
    rt_game_links_update(), rt_game_links_update();
    assert(is_link("extracted/exefs") && has("extracted/exefs", "main") && has("extracted/romfs", "a") && !is_link("extracted/aoc1"));
    assert(rt_real_path("extracted/romfs", real, sizeof real) && rt_real_path(place, at, sizeof at));
    assert(!strncmp(real, at, strlen(at)));  // (a link of ours is inside the place, not inside extracted/)
    assert(!rt_player_link("extracted", false, again, sizeof again, at, sizeof at) && !rt_player_link(place, false, again, sizeof again, at, sizeof at));  // (ours)
    rt_set_game_dir("");  // (an older version's savagewind.ini: the choice is found again)
    assert(rt_game_links_place(again, sizeof again) && path_eq(again, place));
    // the disk away: they stay, and lead there again with it
    rt_set_game_dir(place);
    assert(rename("disk", "disk-away") == 0);
    rt_game_links_update();
    assert(is_link("extracted/romfs") && !rt_real_path("extracted/romfs", real, sizeof real) && rt_game_links_place(again, sizeof again) &&
           path_eq(again, place));
    assert(rename("disk-away", "disk") == 0 && has("extracted/romfs", "a"));
    // another place: they follow. A folder or a link of the player's own is never touched.
    snprintf(p, sizeof p, "%s/romfs", other), mkdir(p, 0755);
    snprintf(p, sizeof p, "%s/aoc2", other), mkdir(p, 0755);
    snprintf(p, sizeof p, "%s" SEP "mine", start), mkdir(p, 0755), assert(link_make(p, "extracted" SEP "aoc2"));
    rt_set_game_dir(other);
    rt_game_links_update();
    assert(!is_link("extracted/exefs") && is_dir("extracted/romfs") && !has("extracted/romfs", "a"));
    assert(link_target("extracted" SEP "aoc2", at, sizeof at) && !strcmp(base_name(at), "mine"));
    // that one is the player's: found, and where it leads; the DLC's only when they are what is asked for
    assert(rt_player_link("extracted", false, again, sizeof again, at, sizeof at) && !strcmp(again, "extracted/aoc2") && !strcmp(base_name(at), "mine"));
    assert(rt_player_link("extracted", true, again, sizeof again, at, sizeof at));
    snprintf(p, sizeof p, "%s" SEP "disk-link", start), assert(link_make(other, p));
    assert(rt_player_link(p, true, again, sizeof again, at, sizeof at) && !strcmp(again, p) && !strcmp(base_name(at), RT_PLACE_NAME));
    assert(link_drop(p));
    mkdir("theirs", 0755);
    snprintf(real, sizeof real, "%s" SEP "theirs", start), assert(link_make(real, "theirs" SEP "romfs"));
    assert(rt_player_link("theirs", false, again, sizeof again, at, sizeof at) && !rt_player_link("theirs", true, again, sizeof again, at, sizeof at));
    assert(link_drop("theirs" SEP "romfs") && rmdir("theirs") == 0);
    // back to extracted/: only ours go, and what they led to stays
    rt_set_game_dir("");
    rt_game_links_update();
    assert(!is_link("extracted/romfs") && is_link("extracted/aoc2"));
    snprintf(p, sizeof p, "%s/romfs", place);
    assert(has(p, "a") && is_dir(other));
    // deleting the folder in use takes them too, never through them
    rt_set_game_dir(other);
    rt_game_links_update();
    assert(is_link("extracted/romfs"));
    assert(rt_remove_game_files(other) && !is_link("extracted/romfs") && is_link("extracted/aoc2"));
    assert(link_drop("extracted" SEP "aoc2") && rmdir("mine") == 0);
    rt_set_game_dir(place);
    remove(strcat(strcpy(p, place), "/romfs/a")), remove(strcat(strcpy(p, place), "/exefs/main"));
    assert(rt_remove_game_files(place) && !is_dir(place));
    rt_set_game_dir("");
    mkdir("extracted", 0755);

    // a folder of that name that isn't ours: never taken over, nor deleted from; an empty one is fine
    snprintf(p, sizeof p, "%s" SEP "disk2", start);
    assert(rt_place_dir(p, other, sizeof other) && mkdir(other, 0755) == 0);
    put(other, "romfs.bin");
    assert(!rt_place_create(other) && !rt_remove_game_files(other) && !rt_remove_game_file(other, "romfs.bin"));
    assert(has(other, "romfs.bin") && !strcmp(rt_game_code_dir(other), other));
    snprintf(p, sizeof p, "%s/romfs.bin", other);
    remove(p);
    assert(rt_place_create(other) && rt_remove_game_files(other) && !is_dir(other));
    // the marker alone isn't enough: only a folder with our name
    snprintf(p, sizeof p, "%s" SEP "disk2", start);
    put("disk2", PLACE_MARKER);
    assert(!rt_remove_game_files(p) && !rt_place_create(p));

    rt_set_game_dir("");
    assert(!strcmp(rt_game_dir(), "extracted"));
    remove("disk2/" PLACE_MARKER), rmdir("disk"), rmdir("disk2"), rmdir("extracted");
    assert(chdir("..") == 0 && rmdir("test-game-dir") == 0);
    printf("game files' folder: ok\n");
    return 0;
}
