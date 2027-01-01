// Tests of the achievements core and watcher (runtime/achievements*.c) on made-up saves. Run: tools/test_achievements.sh
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32  // (MinGW: mkdir takes one argument, no mkdtemp)
#include <direct.h>
#include <windows.h>
#define MKDIR(p) _mkdir(p)
#define SLEEP_S(n) Sleep((n) * 1000)
#else
#define MKDIR(p) mkdir(p, 0755)
#define SLEEP_S(n) sleep(n)
#endif

#include "../runtime/achievements.h"

const char *g_save_dir = "save";
static bool warp;
bool test_warp_active(void) { return warp; }
void ach_live_start(void) {}  // (the game's memory: runtime/achievements_live.c)
void ach_live_stop(void) {}

static int fails;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

typedef struct { uint8_t *d; size_t n; } Buf;
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void add(Buf *b, const char *name, int32_t v) {
    b->d = realloc(b->d, b->n + 8);
    put32(b->d + b->n, name[0] == '#' ? (uint32_t)strtoul(name + 1, NULL, 16) : ach_crc32(name));
    put32(b->d + b->n + 4, (uint32_t)v);
    b->n += 8;
}
static Buf new_save(void) { Buf b = {calloc(1, 0xC), 0xC}; return b; }  // (0xC-byte header)
// A string array (the horse names): `n_slots` slots of 16 entries, 4 characters each, all under the same hash. `raw` is the bytes of
// each slot (up to 64; the rest stays NUL), `len` how many of them are given.
static void add_slots(Buf *b, uint32_t hash, int n_slots, const char *const *raw, const int *len) {
    for (int i = 0; i < n_slots; i++)
        for (int e = 0; e < 16; e++) {
            uint8_t chunk[4] = {0, 0, 0, 0};
            for (int k = 0; k < 4; k++) { int pos = e * 4 + k; if (raw[i] && pos < len[i]) chunk[k] = (uint8_t)raw[i][pos]; }
            b->d = realloc(b->d, b->n + 8);
            put32(b->d + b->n, hash);
            memcpy(b->d + b->n + 4, chunk, 4);
            b->n += 8;
        }
}
static AchSave as(const Buf *b) { AchSave s = {b->d, b->n}; return s; }
static int idx(const char *id) {
    for (int i = 0; i < g_ach_count; i++) if (!strcmp(g_ach_defs[i].id, id)) return i;
    return -1;
}
#define SLOT_A "save/save_1/0/game_data.sav"
#define SLOT_A2 "save/save_1/1/game_data.sav"  // (another slot of the same playthrough)
#define SLOT_B "save/save_2/0/game_data.sav"   // (another playthrough)
static bool is_unlocked(const char *id) { AchInfo in; ach_info(idx(id), &in); return in.unlocked; }
static void write_file(const char *path, const Buf *b) { FILE *f = fopen(path, "wb"); fwrite(b->d, 1, b->n, f); fclose(f); }

int main(void) {
    char tmpl[512];
    const char *tmp = getenv("TMPDIR") ? getenv("TMPDIR") : getenv("TEMP") ? getenv("TEMP") : "/tmp";
    snprintf(tmpl, sizeof tmpl, "%s/achtest%d", tmp, (int)getpid());
    MKDIR(tmpl);
    CHECK(chdir(tmpl) == 0);

    // crc32 (the standard check value) and ids that are unique
    CHECK(ach_crc32("123456789") == 0xCBF43926u);
    for (int i = 0; i < g_ach_count; i++)
        for (int j = i + 1; j < g_ach_count; j++) CHECK(strcmp(g_ach_defs[i].id, g_ach_defs[j].id));

    // evaluation
    ach_state_load("achievements.txt");
    ach_set_active("./save//save_1/0/game_data.sav");  // (the game opened it; paths are compared normalized)
    Buf b = new_save();
    add(&b, "IsGet_PlayerStole2", 1);
    for (int i = 0; i < 4; i++) { char n[40]; snprintf(n, sizeof n, "Clear_Dungeon%03d", i); add(&b, n, 1); }
    add(&b, "Clear_Dungeon010", 0);  // present but not done
    add(&b, "MaxHartValue", 84);
    add(&b, "Clear_RemainsWater", 1); add(&b, "Clear_RemainsFire", 1); add(&b, "Clear_RemainsWind", 1);
    add(&b, "#8a94e07a", -5);
    AchSave s = as(&b);
    CHECK(ach_save_ok(&s));
    int fresh = ach_update(SLOT_A, &s, 1000);
    CHECK(is_unlocked("paraglider") && is_unlocked("shrine_1") && is_unlocked("shrine_4") && is_unlocked("hearts_20") &&
          is_unlocked("beast_ruta") && is_unlocked("beast_rudania") && is_unlocked("beast_medoh"));
    CHECK(!is_unlocked("shrine_25") && !is_unlocked("hearts_30") && !is_unlocked("beast_naboris") && !is_unlocked("beast_all") &&
          !is_unlocked("korok_100") && !is_unlocked("master_sword"));
    CHECK(fresh == 7 && ach_unlocked_total() == 7);
    AchInfo in;
    ach_info(idx("shrine_25"), &in);
    CHECK(in.cur == 4 && in.target == 25);
    ach_info(idx("hearts_30"), &in);
    CHECK(in.cur == 21 && in.target == 30);  // (in hearts: 84 quarters)
    ach_info(idx("beast_all"), &in);
    CHECK(in.cur == 3 && in.target == 4);
    ach_info(idx("korok_100"), &in);
    CHECK(in.cur == 0);  // (negative value)
    // the Korok counter under its main name, and under the alternative one
    Buf kb = new_save();
    add(&kb, "#8a94e07a", 120);
    AchSave ks = as(&kb);
    uint32_t kc, kt;
    CHECK(ach_eval(&g_ach_defs[idx("korok_100")], &ks, &kc, &kt) && kc == 100 && kt == 100);
    CHECK(!ach_eval(&g_ach_defs[idx("korok_450")], &ks, &kc, &kt) && kc == 120 && kt == 450);
    Buf kb2 = new_save();
    add(&kb2, "#8a94e07a", 450);
    AchSave ks2 = as(&kb2);
    CHECK(ach_eval(&g_ach_defs[idx("korok_450")], &ks2, &kc, &kt) && !ach_eval(&g_ach_defs[idx("korok_900")], &ks2, &kc, &kt));
    CHECK(ach_crc32("HiddenKorok_Number") == 0x8a94e07au);  // (the counter's name: the hash found on real saves)
    // the shrines: the main game's 120 (Clear_Dungeon000..119); the DLC's (120..136) don't count
    Buf sb = new_save();
    for (int i = 1; i <= 136; i++) { char n[40]; snprintf(n, sizeof n, "Clear_Dungeon%03d", i); add(&sb, n, 1); }
    AchSave ss = as(&sb);
    CHECK(!ach_eval(&g_ach_defs[idx("shrine_120")], &ss, &kc, &kt) && kc == 119 && kt == 120);
    add(&sb, "Clear_Dungeon000", 1);
    ss = as(&sb);
    CHECK(ach_eval(&g_ach_defs[idx("shrine_120")], &ss, &kc, &kt) && kc == 120 && kt == 120);

    // the long-list kinds: counting dishes, adding up kills
    {
        Buf nb = new_save();
        for (int i = 1; i <= 12; i++) { char n[48]; snprintf(n, sizeof n, "IsGet_Item_Cook_A_%02d", i); add(&nb, n, 1); }  // (A_06 isn't a dish: 11 of the 12 count)
        add(&nb, "Defeated_Enemy_Guardian_A_Num", 6);
        add(&nb, "Defeated_Enemy_Guardian_B_Num", 5);
        add(&nb, "MapTower_07", 1);
        AchSave ns = as(&nb);
        uint32_t c2, t2;
        CHECK(ach_eval(&g_ach_defs[idx("cook_10")], &ns, &c2, &t2) && c2 == 10 && t2 == 10);
        CHECK(!ach_eval(&g_ach_defs[idx("cook_50")], &ns, &c2, &t2) && c2 == 11 && t2 == 50);
        CHECK(ach_eval(&g_ach_defs[idx("guardians_10")], &ns, &c2, &t2) && c2 == 10);  // (6 + 5, capped at the goal)
        CHECK(ach_eval(&g_ach_defs[idx("first_enemy")], &ns, &c2, &t2));
        CHECK(!ach_eval(&g_ach_defs[idx("map_towers")], &ns, &c2, &t2) && c2 == 1 && t2 == 15);
        CHECK(!ach_eval(&g_ach_defs[idx("dex_creatures")], &ns, &c2, &t2) && t2 == (uint32_t)g_ach_defs[idx("dex_creatures")].n_list);
    }

    // gear, collections and horses
    {
        uint32_t c3, t3;
        // the six ancient parts: five of them are not enough
        Buf ab = new_save();
        for (int i = 26; i <= 30; i++) { char n[40]; snprintf(n, sizeof n, "IsGet_Item_Enemy_%d", i); add(&ab, n, 1); }
        add(&ab, "IsGet_Item_Enemy_31", 0);  // (the Giant Ancient Core: in the save, not found yet)
        AchSave as1 = as(&ab);
        CHECK(!ach_eval(&g_ach_defs[idx("ancient_parts")], &as1, &c3, &t3) && c3 == 5 && t3 == 6);
        Buf ab2 = new_save();  // (a flag appears once in a save: build the one with all six)
        for (int i = 26; i <= 31; i++) { char n[40]; snprintf(n, sizeof n, "IsGet_Item_Enemy_%d", i); add(&ab2, n, 1); }
        AchSave as2 = as(&ab2);
        CHECK(ach_eval(&g_ach_defs[idx("ancient_parts")], &as2, &c3, &t3) && c3 == 6);
        free(ab2.d);
        // the Dark Set needs the three pieces; the shield is one flag; the old memories need sword and shield
        Buf gb = new_save();
        add(&gb, "IsGet_Armor_160_Head", 1); add(&gb, "IsGet_Armor_160_Upper", 1); add(&gb, "IsGet_Armor_160_Lower", 0);
        add(&gb, "IsGet_Weapon_Sword_070", 1);
        AchSave gs = as(&gb);
        CHECK(!ach_eval(&g_ach_defs[idx("dark_armor")], &gs, &c3, &t3) && c3 == 2 && t3 == 3);
        CHECK(!ach_eval(&g_ach_defs[idx("hylian_shield")], &gs, &c3, &t3));
        CHECK(!ach_eval(&g_ach_defs[idx("old_memories")], &gs, &c3, &t3) && c3 == 1 && t3 == 2);
        Buf gb2 = new_save();
        add(&gb2, "IsGet_Armor_160_Head", 1); add(&gb2, "IsGet_Armor_160_Upper", 1); add(&gb2, "IsGet_Armor_160_Lower", 1);
        add(&gb2, "IsGet_Weapon_Shield_030", 1); add(&gb2, "IsGet_Weapon_Sword_070", 1);
        AchSave gs2 = as(&gb2);
        CHECK(ach_eval(&g_ach_defs[idx("dark_armor")], &gs2, &c3, &t3) &&
              ach_eval(&g_ach_defs[idx("hylian_shield")], &gs2, &c3, &t3) && ach_eval(&g_ach_defs[idx("old_memories")], &gs2, &c3, &t3));
        free(gb2.d);

        // horses: 6 slots of 64 characters under crc32 0x7b74e117
        const uint32_t H = 0x7b74e117u;
        const char *none[6] = {0};
        const int nolen[6] = {0};
        Buf hb = new_save();
        add_slots(&hb, H, 6, none, nolen);
        AchSave hs = as(&hb);
        CHECK(!ach_eval(&g_ach_defs[idx("horse_registered")], &hs, &c3, &t3) && c3 == 0);  // (no horse: every slot empty)
        CHECK(!ach_eval(&g_ach_defs[idx("horse_iwata")], &hs, &c3, &t3));
        char slots[16][ACH_STR_MAX];
        CHECK(ach_save_strings(&hs, H, 16, slots, 16) == 6 && !slots[0][0]);
        free(hb.d);

        const char *one[6] = {"Epona", 0, 0, 0, 0, 0};
        const int onelen[6] = {5, 0, 0, 0, 0, 0};
        hb = new_save();
        add_slots(&hb, H, 6, one, onelen);
        hs = as(&hb);
        CHECK(ach_eval(&g_ach_defs[idx("horse_registered")], &hs, &c3, &t3));
        CHECK(!ach_eval(&g_ach_defs[idx("horse_iwata")], &hs, &c3, &t3));  // (a horse with another name)
        CHECK(ach_save_strings(&hs, H, 16, slots, 16) == 6 && !strcmp(slots[0], "Epona") && !slots[1][0]);
        free(hb.d);

        // the legend's name in any slot, in any case, with blanks around it and with left-over characters after the NUL
        const char *many[6] = {"Epona", "Roach", "  sAtoRu iwAta ", 0, 0, 0};
        const int manylen[6] = {5, 5, 15, 0, 0, 0};
        hb = new_save();
        add_slots(&hb, H, 6, many, manylen);
        hs = as(&hb);
        CHECK(ach_eval(&g_ach_defs[idx("horse_iwata")], &hs, &c3, &t3) && ach_eval(&g_ach_defs[idx("horse_registered")], &hs, &c3, &t3));
        free(hb.d);
        const char *stale[6] = {"Satoru Iwata\0ZZZZZ", 0, 0, 0, 0, 0};
        const int stalelen[6] = {18, 0, 0, 0, 0, 0};
        hb = new_save();
        add_slots(&hb, H, 6, stale, stalelen);
        hs = as(&hb);
        CHECK(ach_eval(&g_ach_defs[idx("horse_iwata")], &hs, &c3, &t3));
        CHECK(ach_save_strings(&hs, H, 16, slots, 16) == 6 && !strcmp(slots[0], "Satoru Iwata"));
        free(hb.d);
        const char *first[6] = {" satoru ", 0, 0, 0, 0, 0};  // (his first name alone is enough)
        const int firstlen[6] = {8, 0, 0, 0, 0, 0};
        hb = new_save();
        add_slots(&hb, H, 6, first, firstlen);
        hs = as(&hb);
        CHECK(ach_eval(&g_ach_defs[idx("horse_iwata")], &hs, &c3, &t3));
        free(hb.d);
        const char *close[6] = {"Satoru Iwat", "Satoru Iwata Jr", "Satorus", "Iwata", 0, 0};  // (not the name)
        const int closelen[6] = {11, 15, 7, 5, 0, 0};
        hb = new_save();
        add_slots(&hb, H, 6, close, closelen);
        hs = as(&hb);
        CHECK(!ach_eval(&g_ach_defs[idx("horse_iwata")], &hs, &c3, &t3) && ach_eval(&g_ach_defs[idx("horse_registered")], &hs, &c3, &t3));
        free(hb.d);
        // ASCII stored as UTF-16LE is read as well
        const char *wide[6] = {"S\0a\0t\0o\0r\0u\0 \0I\0w\0a\0t\0a\0", 0, 0, 0, 0, 0};
        const int widelen[6] = {24, 0, 0, 0, 0, 0};
        hb = new_save();
        add_slots(&hb, H, 6, wide, widelen);
        hs = as(&hb);
        CHECK(ach_eval(&g_ach_defs[idx("horse_iwata")], &hs, &c3, &t3));
        free(hb.d);
        // a save that has no horse entries at all: nothing, and no crash
        Buf nb2 = new_save();
        add(&nb2, "IsGet_PlayerStole2", 1);
        AchSave ns2 = as(&nb2);
        CHECK(!ach_eval(&g_ach_defs[idx("horse_registered")], &ns2, &c3, &t3) && ach_save_strings(&ns2, H, 16, slots, 16) == 0);
        free(nb2.d); free(ab.d); free(gb.d);
    }

    // toasts come out once, oldest first
    CHECK(ach_toast_pending() == 7);
    int t, n = 0;
    while (ach_toast_take(&t)) n++;
    CHECK(n == 7 && ach_toast_pending() == 0);
    // the popup style "None": an unlock and its reward without a notice, the others with theirs
    for (int i = 0; i < g_ach_count; i++) {
        CHECK(!ach_toast_kept(i) && !ach_toast_kept(ACH_TOAST_REWARD + i));
        CHECK(ach_toast_kept(ACH_TOAST_WAITING + i) && ach_toast_kept(ACH_TOAST_CHEST + i));
    }
    CHECK(ach_toast_kept(ACH_TOAST_REPORT));
    CHECK(ach_update(SLOT_A, &s, 2000) == 0);  // nothing new the second time

    // the rest of the beasts
    add(&b, "Clear_RemainsElectric", 1);
    s = as(&b);
    CHECK(ach_update(SLOT_A, &s, 3000) == 2 && is_unlocked("beast_naboris") && is_unlocked("beast_all"));

    // another slot written by the game (an autosave): announced against the save being played, so what that one had
    // isn't announced again; each save has its own
    Buf old = new_save();
    add(&old, "IsGet_PlayerStole2", 1);
    AchSave os = as(&old);
    ach_set_active(SLOT_A2);  // (opened to write)
    CHECK(ach_unlocked_total() == 9 && ach_toast_pending() == 2);  // (still the one being played: A2 isn't read yet)
    CHECK(ach_update(SLOT_A2, &os, 3500) == 0 && ach_unlocked_total() == 1 && ach_toast_pending() == 2);
    ach_game_loaded(SLOT_A);  // (loaded: its own again, nothing announced)
    CHECK(ach_unlocked_total() == 9 && ach_toast_pending() == 2);

    // a new game: its first save meets nothing; what it earns is announced again; each save keeps its own
    Buf empty = new_save();
    add(&empty, "SomethingElse", 1);
    AchSave es = as(&empty);
    ach_set_active(SLOT_A2);
    CHECK(ach_update(SLOT_A2, &es, 4000) == 0 && !is_unlocked("paraglider") && ach_unlocked_total() == 0);
    ach_set_active(SLOT_A2);
    CHECK(ach_update(SLOT_A2, &os, 4100) == 1 && is_unlocked("paraglider") && ach_unlocked_total() == 1);
    ach_game_loaded(SLOT_A);
    CHECK(ach_unlocked_total() == 9);
    ach_game_loaded(SLOT_A2);
    CHECK(ach_unlocked_total() == 1);

    // a save the game doesn't touch (another profile): its own, no notice; shown once loaded
    CHECK(ach_update(SLOT_B, &s, 4500) == 0);
    CHECK(ach_unlocked_total() == 1);  // (still the one being played)
    ach_game_loaded(SLOT_B);
    CHECK(ach_unlocked_total() == 9 && is_unlocked("beast_all"));
    while (ach_toast_take(&t)) {}

    // persisted per save; unknown ids kept; times kept; before the game opens a save, the newest one is shown
    FILE *f = fopen("achievements.txt", "a");
    fputs("future_one\t77\n", f);
    fclose(f);
    ach_state_load("achievements.txt");
    CHECK(ach_unlocked_total() == 9);  // (save_2's: written last)
    ach_game_loaded(SLOT_A2);
    CHECK(ach_unlocked_total() == 1);
    ach_game_loaded(SLOT_B);
    CHECK(ach_unlocked_total() == 9 && is_unlocked("beast_all"));
    ach_info(idx("paraglider"), &in);
    CHECK(in.at == 4500);
    // back in the game after a restart: the same save again announces nothing
    CHECK(ach_update(SLOT_B, &s, 4600) == 0 && ach_toast_pending() == 0);
    // more progress: only the new one is announced (the save has what it had, and 30 hearts)
    Buf more = new_save();
    add(&more, "MaxHartValue", 120);  // (first: the value the save gives)
    more.d = realloc(more.d, more.n + b.n - 0xC);
    memcpy(more.d + more.n, b.d + 0xC, b.n - 0xC);
    more.n += b.n - 0xC;
    s = as(&more);
    CHECK(ach_update(SLOT_B, &s, 5000) == 1 && is_unlocked("hearts_30") && is_unlocked("beast_all") && ach_unlocked_total() == 10);
    f = fopen("achievements.txt", "r");
    char all[8192] = {0};
    CHECK(fread(all, 1, sizeof all - 1, f) > 0);
    fclose(f);
    CHECK(strstr(all, "@\tsave/save_2/0/game_data.sav") && strstr(all, "@\tsave/save_1/0/game_data.sav") &&
          strstr(all, "future_one\t77") && strstr(all, "hearts_30\t5000"));
    // a deleted save: forgotten, in the file too
    ach_game_gone(SLOT_A2);
    ach_game_loaded(SLOT_A2);
    CHECK(ach_unlocked_total() == 0);
    f = fopen("achievements.txt", "r");
    memset(all, 0, sizeof all);
    CHECK(fread(all, 1, sizeof all - 1, f) > 0);
    fclose(f);
    CHECK(!strstr(all, "@\tsave/save_1/1/game_data.sav") && strstr(all, "@\tsave/save_1/0/game_data.sav"));
    {
        char key[512];
        ach_game_key("./save//save_1/0/game_data.sav", key, sizeof key);
        CHECK(!strcmp(key, "save/save_1"));
        ach_game_key("save/game_data.sav", key, sizeof key);
        CHECK(!strcmp(key, "save"));
    }

    // blocked: progress, no unlocks
    unlink("achievements.txt");
    ach_state_load("achievements.txt");
    ach_set_active(SLOT_A);
    ach_set_blocked(true);
    s = as(&more);
    CHECK(ach_update(SLOT_A, &s, 90000) == 0 && ach_unlocked_total() == 0);
    ach_info(idx("hearts_30"), &in);
    CHECK(in.cur == 30 && !in.unlocked);
    ach_set_blocked(false);

    // a flag by its hash ("#<hex crc32>"), for one whose name isn't known
    {
        Buf h = new_save();
        add(&h, "SomeUnknownCounter", 2);
        AchSave hs = as(&h);
        char name[16];
        snprintf(name, sizeof name, "#%08x", ach_crc32("SomeUnknownCounter"));
        uint32_t v = 0;
        CHECK(ach_save_get_named(&hs, name, &v) && v == 2);
        CHECK(!ach_save_get_named(&hs, "#00000001", &v));
        free(h.d);
    }

    // leaving the Shrine of Resurrection: the cutscene Demo103_0 has played
    {
        Buf before = new_save(), after = new_save();
        add(&before, "IsPlayed_Demo103_0", 0);
        add(&after, "IsPlayed_Demo103_0", 1);
        AchSave sb = as(&before), sa = as(&after);
        uint32_t c, t;
        int i = idx("leave_shrine");
        CHECK(i >= 0 && !ach_eval(&g_ach_defs[i], &sb, &c, &t) && ach_eval(&g_ach_defs[i], &sa, &c, &t));
        free(before.d); free(after.d);
    }

    // the unlock sound: some audio, not clipping, ends in silence, and a short buffer is never overrun
    {
        int16_t *pcm = malloc(48000 * sizeof *pcm);
        size_t n = ach_synth_jingle(pcm, 48000, 48000);
        int peak = 0;
        for (size_t k = 0; k < n; k++) peak = abs(pcm[k]) > peak ? abs(pcm[k]) : peak;
        CHECK(n > 20000 && n < 48000 && peak > 3000 && peak < 32767 && pcm[n - 1] == 0);
        CHECK(ach_synth_jingle(pcm, 1000, 48000) <= 1000);
        free(pcm);
    }

    // as a player goes: the 100% save loaded, a new game in another slot, its autosave in a third, then each loaded
    // again: each shows its own, and only what a save the game writes adds is announced
    {
#define SLOT_N0 "nsave/save_7/0/game_data.sav"
#define SLOT_N1 "nsave/save_7/1/game_data.sav"
#define SLOT_N2 "nsave/save_7/2/game_data.sav"
#define SLOT_N3 "nsave/save_7/3/game_data.sav"
        const time_t T0 = 1700000000;
        AchSave full = as(&b);
        Buf fresh_buf = new_save();
        add(&fresh_buf, "MaxHartValue", 12);  // (a real new game: three hearts)
        AchSave ng = as(&fresh_buf);
        while (ach_toast_take(&t)) {}
        ach_game_loaded(SLOT_N0);
        CHECK(ach_wants_reread(SLOT_N0) && !ach_wants_reread(SLOT_N0));  // (read again even unchanged, once)
        CHECK(ach_update_at(SLOT_N0, &full, 6000, T0 + 100) == 0 && ach_unlocked_total() == 9 && ach_toast_pending() == 0);
        ach_set_active(SLOT_N1);  // New Game: its first save
        CHECK(ach_update_at(SLOT_N1, &ng, 6001, T0 + 200) == 0 && ach_unlocked_total() == 0);
        ach_set_active(SLOT_N2);  // ... and an autosave with the paraglider
        CHECK(ach_update_at(SLOT_N2, &os, 6002, T0 + 300) == 1 && is_unlocked("paraglider") && ach_unlocked_total() == 1);
        CHECK(ach_toast_take(&t) && t == idx("paraglider"));
        ach_game_loaded(SLOT_N0);  // the 100% save loaded again: its own, no notices
        CHECK(ach_unlocked_total() == 9 && ach_wants_reread(SLOT_N0));
        CHECK(ach_update_at(SLOT_N0, &full, 6003, T0 + 100) == 0 && ach_toast_pending() == 0);
        ach_game_loaded(SLOT_N2);  // and the new game's: only its own
        CHECK(ach_unlocked_total() == 1 && is_unlocked("paraglider") && !is_unlocked("beast_ruta"));
        // a 100% save copied in from elsewhere (an old file time): counts as it is, nothing announced; shown once loaded
        CHECK(ach_update_at(SLOT_N3, &full, 6004, T0 + 50) == 0 && ach_unlocked_total() == 1);
        ach_game_loaded(SLOT_N3);
        CHECK(is_unlocked("beast_ruta") && ach_unlocked_total() == 9);
        // a save written over the one being played with another playthrough's (the new game saved into the 100%'s slot):
        // what it no longer meets goes
        ach_set_active(SLOT_N3);
        CHECK(ach_update_at(SLOT_N3, &os, 6005, T0 + 400) == 0 && ach_unlocked_total() == 1 && !is_unlocked("beast_ruta"));
        // the new game saved into a slot that held an old save with the same achievement: announced all the same (what
        // counts is what the save being played had)
#define SLOT_N4 "nsave/save_7/4/game_data.sav"
        CHECK(ach_update_at(SLOT_N4, &full, 6006, T0 + 60) == 0);  // (an old 100% save in slot 4)
        ach_game_loaded(SLOT_N1);
        CHECK(ach_wants_reread(SLOT_N1) && ach_update_at(SLOT_N1, &ng, 6007, T0 + 200) == 0 && ach_unlocked_total() == 0);
        ach_set_active(SLOT_N4);
        CHECK(ach_update_at(SLOT_N4, &os, 6008, T0 + 500) == 1 && is_unlocked("paraglider") && ach_unlocked_total() == 1);
        CHECK(ach_toast_take(&t) && t == idx("paraglider"));
        // after a restart each save keeps its own
        ach_state_load("achievements.txt");
        ach_game_loaded(SLOT_N1);
        CHECK(ach_unlocked_total() == 0);
        ach_game_loaded(SLOT_N0);
        CHECK(ach_unlocked_total() == 9);
        free(fresh_buf.d);
    }

    // live: the game's flags from its memory. The first look is quiet; then what becomes met is announced at once, for
    // the save being played, and the save written after it doesn't announce it again. A load and a new game (flags
    // going back) are quiet for a while, then news is announced again.
    {
#define SLOT_L "lsave/save_4/0/game_data.sav"
        unlink("achievements.txt");
        ach_state_load("achievements.txt");
        while (ach_toast_take(&t)) {}
        Buf l0 = new_save(), l1 = new_save(), lz = new_save();
        add(&l0, "IsGet_PlayerStole2", 1);
        add(&l1, "IsGet_PlayerStole2", 1);
        add(&l1, "MaxHartValue", 80);
        add(&lz, "MaxHartValue", 12);
        AchSave a0 = as(&l0), a1 = as(&l1), az = as(&lz);
        ach_game_loaded(SLOT_L);
        CHECK(ach_wants_reread(SLOT_L) && ach_update(SLOT_L, &a0, 8000) == 0);
        CHECK(ach_live_update(&a0, 8000) == 0);                                   // (first look, and a load: quiet)
        CHECK(ach_live_update(&a1, 8020) == 1 && is_unlocked("hearts_20"));      // 20 hearts: at once
        CHECK(ach_toast_take(&t) && t == idx("hearts_20"));
        CHECK(ach_live_update(&a1, 8021) == 0);                                   // (the same: nothing)
        {   // the progress shown follows the game too, before any save: 3 of the 135 dishes
            Buf lc = new_save();
            add(&lc, "IsGet_PlayerStole2", 1), add(&lc, "MaxHartValue", 80);
            add(&lc, "IsGet_Item_Cook_A_01", 1), add(&lc, "IsGet_Item_Cook_A_02", 1), add(&lc, "IsGet_Item_Cook_B_01", 1);
            AchSave ac = as(&lc);
            ach_live_update(&ac, 8022);
            ach_info(idx("cook_10"), &in);
            CHECK(in.cur == 3 && in.target == 10 && !in.unlocked);
            ach_live_update(&a1, 8023);  // (as it was)
            free(lc.d);
        }
        ach_set_active(SLOT_L);
        CHECK(ach_update(SLOT_L, &a1, 8030) == 0 && ach_toast_pending() == 0);    // the save after it: not again
        CHECK(ach_live_update(&az, 8040) == 0);                                   // a new game: flags go back, quiet
        CHECK(ach_live_update(&a0, 8041) == 0);                                   // (still settling)
        CHECK(ach_live_update(&a1, 8060) == 1 && ach_toast_take(&t) && t == idx("hearts_20"));  // played up to it again
        ach_game_loaded(SLOT_L);
        CHECK(ach_live_update(&az, 8070) == 0 && ach_live_update(&a1, 8072) == 0);  // (a load: quiet)
        free(l0.d), free(l1.d), free(lz.d);
        unlink("achievements.txt");
        ach_state_load("achievements.txt");
    }

    // Master Mode: a save is one in slot 6 or 7, or when its caption (caption.sav next to it) has AoC_HardMode_Enabled.
    // Calamity Ganon beaten while playing in it unlocks "master_mode" for every save, a new normal game's too,
    // announced once and kept after a restart. A Master Mode save loaded with it already beaten doesn't count, nor
    // does beating it in normal mode.
    {
#define SLOT_H6 "hsave/save_3/6/game_data.sav"
#define SLOT_H2 "hsave/save_3/2/game_data.sav"
#define SLOT_H0 "hsave/save_3/0/game_data.sav"
#define SLOT_H1 "hsave/save_3/1/game_data.sav"
        MKDIR("hsave"), MKDIR("hsave/save_3"), MKDIR("hsave/save_3/0"), MKDIR("hsave/save_3/1"), MKDIR("hsave/save_3/2"),
            MKDIR("hsave/save_3/6");
        Buf hard = new_save(), normal = new_save();
        add(&hard, "AoC_HardMode_Enabled", 1);
        add(&normal, "AoC_HardMode_Enabled", 0);
        write_file("hsave/save_3/6/caption.sav", &hard), write_file("hsave/save_3/2/caption.sav", &hard);
        write_file("hsave/save_3/0/caption.sav", &normal), write_file("hsave/save_3/1/caption.sav", &normal);
        Buf beat = new_save();
        add(&beat, "Defeated_Enemy_GanonBeast_Num", 1);
        AchSave bs = as(&beat);
        Buf ng2 = new_save();
        add(&ng2, "MaxHartValue", 12);
        AchSave ns2 = as(&ng2);
        bool found;
        // a Master Mode save made elsewhere, Ganon beaten: loaded, then saved over while playing it
        while (ach_toast_take(&t)) {}
        ach_game_loaded(SLOT_H6);
        CHECK(ach_wants_reread(SLOT_H6) && ach_update(SLOT_H6, &bs, 7000) == 0 && !is_unlocked("master_mode"));
        ach_set_active(SLOT_H6);
        ach_update(SLOT_H6, &bs, 7001);
        CHECK(!is_unlocked("master_mode"));
        {   // ... and Ganon beaten once more in it, while playing: that counts
            Buf again = new_save();
            add(&again, "Defeated_Enemy_GanonBeast_Num", 2);
            AchSave as2 = as(&again);
            while (ach_toast_take(&t)) {}
            ach_set_active(SLOT_H6);
            ach_update(SLOT_H6, &as2, 7001);
            CHECK(is_unlocked("master_mode") && ach_toast_take(&t) && t == idx("master_mode"));
            free(again.d);
            ach_state_load("achievements.txt");  // (the rest of the test from scratch: no saves, nothing kept)
            unlink("achievements.txt");
            ach_state_load("achievements.txt");
        }
        // beaten in normal mode, while playing
        ach_game_loaded(SLOT_H1);
        CHECK(ach_wants_reread(SLOT_H1) && ach_update(SLOT_H1, &ns2, 7002) == 0);
        ach_set_active(SLOT_H0);
        ach_update(SLOT_H0, &bs, 7003);
        CHECK(is_unlocked("ganon") && !is_unlocked("master_mode"));
        // beaten while playing in Master Mode: a Master Mode game without it, then its save with it
        ach_game_loaded(SLOT_H2);
        CHECK(ach_wants_reread(SLOT_H2) && ach_update(SLOT_H2, &ns2, 7004) == 0);
        while (ach_toast_take(&t)) {}
        ach_set_active(SLOT_H2);
        ach_update(SLOT_H2, &bs, 7005);
        found = false;
        while (ach_toast_take(&t)) found |= t == idx("master_mode");
        CHECK(found && is_unlocked("master_mode"));
        // Master Mode's one red Bokoblin: another Master Mode save with it beaten, the same way; not in normal mode
        {
            int red = idx("master_red_bokoblin");
            Buf rb = new_save();
            add(&rb, "Defeated_Enemy_GanonBeast_Num", 1), add(&rb, "Defeated_Enemy_Bokoblin_Junior_Num", 1);
            AchSave rs = as(&rb);
            CHECK(red >= 0 && g_ach_defs[red].bonus && !is_unlocked("master_red_bokoblin"));
            int before = ach_unlocked_total();
            ach_set_active(SLOT_H0);
            ach_update(SLOT_H0, &rs, 7005);
            CHECK(!is_unlocked("master_red_bokoblin"));
            ach_game_loaded(SLOT_H2);
            ach_set_active(SLOT_H2);
            ach_update(SLOT_H2, &bs, 7005);
            while (ach_toast_take(&t)) {}
            ach_set_active(SLOT_H2);
            ach_update(SLOT_H2, &rs, 7005);
            found = false;
            while (ach_toast_take(&t)) found |= t == red;
            CHECK(found && is_unlocked("master_red_bokoblin") && ach_unlocked_total() == before);
            free(rb.d);
        }
        // then a new normal game: still unlocked, not announced again; and after a restart
        ach_set_active(SLOT_H1);
        CHECK(ach_update(SLOT_H1, &ns2, 7006) == 0 && is_unlocked("master_mode") && !is_unlocked("ganon"));
        ach_state_load("achievements.txt");
        ach_game_loaded(SLOT_H1);
        CHECK(is_unlocked("master_mode") && ach_unlocked_total() == 1);
        // the slot doesn't make it Master Mode, its caption does (real Master Mode saves were in slots 1, 6 and 7)
#define SLOT_H7 "hsave/save_3/7/game_data.sav"
        unlink("achievements.txt");
        ach_state_load("achievements.txt");
        MKDIR("hsave/save_3/7");
        write_file("hsave/save_3/7/caption.sav", &normal);
        ach_game_loaded(SLOT_H7);
        CHECK(ach_wants_reread(SLOT_H7) && ach_update(SLOT_H7, &ns2, 7010) == 0);
        ach_set_active(SLOT_H7);
        ach_update(SLOT_H7, &bs, 7011);
        CHECK(is_unlocked("ganon") && !is_unlocked("master_mode"));
        write_file("hsave/save_3/7/caption.sav", &hard);
        // live, from the game's memory, before any save: Ganon beaten in a normal game gives nothing; in a Master Mode
        // one it unlocks as it happens. (Loads are quiet for a while by the clock: these looks come after that.)
        {
            unlink("achievements.txt");
            ach_state_load("achievements.txt");
            while (ach_toast_take(&t)) {}
            Buf zero = new_save();
            add(&zero, "Defeated_Enemy_GanonBeast_Num", 0);
            AchSave zs = as(&zero);
            time_t T = time(NULL) + 100;
            ach_game_loaded(SLOT_H0);
            ach_live_update(&zs, T), ach_live_update(&zs, T + 20);
            ach_live_update(&bs, T + 21);
            CHECK(is_unlocked("ganon") && !is_unlocked("master_mode"));
            while (ach_toast_take(&t)) {}
            ach_game_loaded(SLOT_H7);
            ach_live_update(&zs, T + 30), ach_live_update(&zs, T + 50);
            CHECK(!is_unlocked("master_mode"));
            ach_live_update(&bs, T + 51);
            found = false;
            while (ach_toast_take(&t)) found |= t == idx("master_mode");
            CHECK(found && is_unlocked("master_mode"));
            // a save after it doesn't announce it again
            ach_set_active(SLOT_H7);
            ach_update(SLOT_H7, &bs, T + 60);
            found = false;
            while (ach_toast_take(&t)) found |= t == idx("master_mode");
            CHECK(!found && is_unlocked("master_mode"));
            free(zero.d);
        }
        // a new game with no save yet (SWMMPlus#34): what its flags announced goes in its first save, not announced again
        {
            unlink("achievements.txt");
            ach_state_load("achievements.txt");
            Buf zero = new_save();
            add(&zero, "MaxHartValue", 12);
            AchSave zs = as(&zero);
            time_t T = time(NULL) + 200;
            ach_live_update(&zs, T), ach_live_update(&zs, T + 20);
            while (ach_toast_take(&t)) {}
            CHECK(ach_live_update(&os, T + 21) == 1 && ach_toast_take(&t) && t == idx("paraglider"));
            CHECK(ach_update_played("hsave/save_8/1/game_data.sav", &os, T + 30, T + 30) == 0);
            CHECK(is_unlocked("paraglider") && ach_toast_pending() == 0);
            ach_game_gone("hsave/save_8/1/game_data.sav");  // the save being played, deleted: there is none before again
            CHECK(ach_update_played("hsave/save_8/1/game_data.sav", &os, T + 40, T + 40) == 0);
            CHECK(is_unlocked("paraglider") && ach_toast_pending() == 0);
            ach_update_played("hsave/save_8/1/game_data.sav", &zs, T + 50, T + 50);  // replaced by another playthrough's
            CHECK(!is_unlocked("paraglider") && ach_toast_pending() == 0);
            free(zero.d);
        }
        // Ganon's end: his count goes up in the same look as the game resets other flags (a flag going back makes the
        // look quiet). Once they settle - or when the game then loads the save it wrote - both Ganon achievements are
        // news. A death (flags back, then as they were) announces nothing.
        {
            Buf pre = new_save(), end = new_save();
            add(&pre, "IsGet_PlayerStole2", 1), add(&pre, "MaxHartValue", 80), add(&pre, "Defeated_Enemy_GanonBeast_Num", 0);
            add(&end, "IsGet_PlayerStole2", 1), add(&end, "MaxHartValue", 12), add(&end, "Defeated_Enemy_GanonBeast_Num", 1);
            AchSave ps = as(&pre), es = as(&end);
            for (int reload = 0; reload < 2; reload++) {
                unlink("achievements.txt");
                ach_state_load("achievements.txt");
                while (ach_toast_take(&t)) {}
                time_t T = time(NULL) + 200;
                ach_game_loaded(SLOT_H2);
                ach_live_update(&ps, T), ach_live_update(&ps, T + 20);  // (the first look, settled)
                CHECK(ach_toast_pending() == 0);
                ach_live_update(&es, T + 21);                            // Ganon falls, hearts go back: quiet
                ach_live_update(&es, T + 25);
                CHECK(ach_toast_pending() == 0 && !is_unlocked("ganon"));
                if (reload) ach_game_loaded(SLOT_H2);                    // the game loads the save it wrote
                else ach_live_update(&es, T + 40);                       // settled
                bool g = false, m = false;
                while (ach_toast_take(&t)) g |= t == idx("ganon"), m |= t == idx("master_mode");
                CHECK(g && m && is_unlocked("ganon") && is_unlocked("master_mode"));
            }
            // what happened in the game: Ganon's count reached memory inside a quiet (a load's), the game wrote the save
            // (read at once, as played) and loaded it back at once: both are announced, once
            unlink("achievements.txt");
            ach_state_load("achievements.txt");
            while (ach_toast_take(&t)) {}
            {
                time_t T = time(NULL) + 250;
                Buf b0 = new_save(), b1 = new_save();
                add(&b0, "MaxHartValue", 80), add(&b0, "Defeated_Enemy_GanonBeast_Num", 0);
                add(&b1, "MaxHartValue", 12), add(&b1, "Defeated_Enemy_GanonBeast_Num", 1);
                AchSave s0 = as(&b0), s1 = as(&b1);
                ach_game_loaded(SLOT_H2);
                CHECK(ach_wants_reread(SLOT_H2) && ach_update(SLOT_H2, &s0, T) == 0);
                ach_live_update(&s0, T), ach_live_update(&s0, T + 20);
                ach_live_update(&s1, T + 21);                    // the count, with hearts going back: quiet
                CHECK(ach_toast_pending() == 0);
                ach_set_active(SLOT_H2);
                ach_update_played(SLOT_H2, &s1, T + 22, T + 22);  // the game wrote it
                bool g = false, m = false;
                while (ach_toast_take(&t)) g |= t == idx("ganon"), m |= t == idx("master_mode");
                CHECK(g && m);
                ach_game_loaded(SLOT_H2);                        // ... and loads it back: not again
                CHECK(ach_toast_pending() == 0);
                CHECK(ach_wants_reread(SLOT_H2) && ach_update(SLOT_H2, &s1, T + 23) == 0 && ach_toast_pending() == 0);
                ach_live_update(&s1, T + 40);
                CHECK(ach_toast_pending() == 0 && is_unlocked("ganon") && is_unlocked("master_mode"));
                free(b0.d), free(b1.d);
            }
            // a death: hearts back, then as they were; nothing new
            unlink("achievements.txt");
            ach_state_load("achievements.txt");
            while (ach_toast_take(&t)) {}
            time_t T = time(NULL) + 300;
            ach_game_loaded(SLOT_H0);
            ach_live_update(&ps, T), ach_live_update(&ps, T + 20);
            Buf dead = new_save();
            add(&dead, "IsGet_PlayerStole2", 1), add(&dead, "MaxHartValue", 12), add(&dead, "Defeated_Enemy_GanonBeast_Num", 0);
            AchSave ds = as(&dead);
            ach_live_update(&ds, T + 21), ach_live_update(&ps, T + 23), ach_live_update(&ps, T + 40);
            CHECK(ach_toast_pending() == 0 && !is_unlocked("master_mode"));
            free(pre.d), free(end.d), free(dead.d);
        }
        free(hard.d), free(normal.d), free(beat.d), free(ng2.d);
    }

    // a sound bank (.bars) made up here: one sound "Yaha", 14 DSP-ADPCM samples with zero coefficients and scale 1, so
    // each sample is its 4-bit value; a big-endian AMTA (as in the game's voice banks); a cut-off copy gives nothing
    {
        uint8_t bk[0x200] = {0};
        memcpy(bk, "BARS", 4), bk[8] = 0xFF, bk[9] = 0xFE, put32(bk + 0xC, 1);
        put32(bk + 0x14, 0x1C), put32(bk + 0x18, 0x48);  // (AMTA, FWAV)
        uint8_t *am = bk + 0x1C;
        memcpy(am, "AMTA", 4), am[4] = 0xFE, am[5] = 0xFF, am[0x1B] = 0x1C;  // (big-endian: STRG 0x1C on)
        memcpy(am + 0x1C, "STRG", 4), am[0x23] = 5, memcpy(am + 0x24, "Yaha", 5);
        uint8_t *fw = bk + 0x48, *info = fw + 0x40, *ci = info + 0x28, *data = info + 0x60;
        memcpy(fw, "FWAV", 4), fw[4] = 0xFF, fw[5] = 0xFE, fw[0x10] = 2;
        fw[0x14] = 0x00, fw[0x15] = 0x70, put32(fw + 0x18, 0x40);  // INFO
        fw[0x20] = 0x01, fw[0x21] = 0x70, put32(fw + 0x24, 0xA0);  // DATA
        memcpy(info, "INFO", 4), info[8] = 2, put32(info + 0xC, 32000), put32(info + 0x14, 14), put32(info + 0x1C, 1);
        put32(info + 0x24, 0x0C), put32(ci + 0xC, 0x10);  // (channel info 0x0C past the table; coefficients 0x10 past it)
        static const uint8_t frame[8] = {0x00, 0x12, 0x34, 0x56, 0x7F, 0x8E, 0xCB, 0xA9};
        memcpy(data, "DATA", 4), memcpy(data + 8, frame, 8);
        static const int16_t want[14] = {1, 2, 3, 4, 5, 6, 7, -1, -8, -2, -4, -5, -6, -7};
        int rate = 0;
        size_t count = 0;
        int16_t *pcm = ach_bars_sound(bk, sizeof bk, "Yaha", &rate, &count);
        CHECK(pcm && rate == 32000 && count == 14 && !memcmp(pcm, want, sizeof want));
        free(pcm);
        CHECK(!ach_bars_sound(bk, sizeof bk, "Yah", &rate, &count));                    // (whole names only)
        CHECK(!ach_bars_sound(bk, (size_t)(data + 12 - bk), "Yaha", &rate, &count));  // (samples cut off)
        CHECK(!ach_bars_sound(bk, 0x10, "Yaha", &rate, &count));
    }

    // a save in hash order (ach_save_sort, the live image): every lookup as on the save in file order
    {
        Buf m = new_save();
        static const char *const names[] = {"Zeta", "Alpha", "Mid", "Alpha", "Beta", "Zeta", "Omega"};
        for (int i = 0; i < 7; i++) add(&m, names[i], 100 + i);  // (Alpha and Zeta twice: the first one counts)
        static const char *const horse[] = {"Epona", "Storm"};
        static const int hlen[] = {5, 5};
        add_slots(&m, ach_crc32("HorseName"), 2, horse, hlen);
        for (int i = 0; i < 300; i++) { char n[32]; snprintf(n, sizeof n, "Flag_%d", (i * 7919) % 300); add(&m, n, i); }
        add(&m, "AfterHorse", 7);
        AchSave raw = as(&m), srt;
        uint8_t *own = ach_save_sort(&raw, &srt);
        CHECK(own && srt.sorted && srt.size == raw.size);
        for (size_t o = 0xC; o + 8 <= raw.size; o += 8) {  // (each hash present, and one hash past each)
            uint32_t h = (uint32_t)raw.data[o] | (uint32_t)raw.data[o + 1] << 8 | (uint32_t)raw.data[o + 2] << 16 |
                         (uint32_t)raw.data[o + 3] << 24;
            for (uint32_t k = h; k <= h + 1 && k >= h; k++) {
                uint32_t v1 = 0xdead, v2 = 0xbeef;
                bool g1 = ach_save_get(&raw, k, &v1), g2 = ach_save_get(&srt, k, &v2);
                CHECK(g1 == g2 && (!g1 || v1 == v2));
            }
        }
        uint32_t v;
        CHECK(ach_save_get_named(&srt, "Alpha", &v) && v == 101 && ach_save_get_named(&srt, "Zeta", &v) && v == 100);
        CHECK(!ach_save_get_named(&srt, "Missing", &v));
        char s1[16][ACH_STR_MAX], s2[16][ACH_STR_MAX];
        int n1 = ach_save_strings(&raw, ach_crc32("HorseName"), 16, s1, 16);
        int n2 = ach_save_strings(&srt, ach_crc32("HorseName"), 16, s2, 16);
        CHECK(n1 == 2 && n2 == 2 && !strcmp(s2[0], "Epona") && !strcmp(s2[1], "Storm"));
        free(own), free(m.d);
        // the table on the test's save: the same progress either way
        AchSave braw = as(&b), bs;
        uint8_t *bown = ach_save_sort(&braw, &bs);
        CHECK(bown != NULL);
        for (int i = 0; i < g_ach_count; i++) {
            uint32_t c1, t1, c2, t2;
            bool m1 = ach_eval(&g_ach_defs[i], &braw, &c1, &t1), m2 = ach_eval(&g_ach_defs[i], &bs, &c2, &t2);
            CHECK(m1 == m2 && c1 == c2 && t1 == t2);
        }
        free(bown);
    }

    // the bonus one (ACH_FLAG_NONE): Ganon beaten with no Divine Beast freed. It stays when one is freed later, isn't
    // decided from memory, and counts neither for "all" nor in the totals
    {
#define SLOT_NB0 "bsave/save_7/0/game_data.sav"
#define SLOT_NB1 "bsave/save_7/1/game_data.sav"
#define SLOT_NB2 "bsave/save_8/0/game_data.sav"
        int nb = idx("ganon_no_beasts"), all = idx("all");
        CHECK(nb >= 0 && g_ach_defs[nb].bonus && ach_total() == g_ach_count - 3);
        Buf st[5];  // before Ganon; beaten with none freed; one freed after; beaten with one freed; a new game
        static const int ganon[5] = {0, 1, 1, 1, 0}, ruta[5] = {0, 0, 1, 1, 0};
        AchSave sv[5];
        for (int i = 0; i < 5; i++) {
            st[i] = new_save();
            add(&st[i], "Defeated_Enemy_GanonBeast_Num", ganon[i]);
            add(&st[i], "Clear_RemainsWater", ruta[i]);
            add(&st[i], "Clear_RemainsFire", 0), add(&st[i], "Clear_RemainsElectric", 0), add(&st[i], "Clear_RemainsWind", 0);
            sv[i] = as(&st[i]);
            uint32_t c1, t1;
            CHECK(ach_eval(&g_ach_defs[nb], &sv[i], &c1, &t1) == (i == 1) && t1 == 1);
        }
        unlink("achievements.txt");
        ach_state_load("achievements.txt");
        while (ach_toast_take(&t)) {}
        ach_game_loaded(SLOT_NB0);
        CHECK(ach_wants_reread(SLOT_NB0) && ach_update(SLOT_NB0, &sv[0], 8000) == 0);
        // in memory it looks met (what the end's reset shows a player who freed one): not from there
        time_t T = time(NULL) + 1000;
        ach_live_update(&sv[0], T), ach_live_update(&sv[0], T + 20), ach_live_update(&sv[1], T + 21);
        CHECK(is_unlocked("ganon") && !is_unlocked("ganon_no_beasts"));
        while (ach_toast_take(&t)) {}
        CHECK(ach_update_played(SLOT_NB0, &sv[1], 8001, 8001) == 1 && is_unlocked("ganon_no_beasts"));
        CHECK(ach_toast_take(&t) && t == nb && !ach_toast_take(&t));
        CHECK(ach_unlocked_total() == 2);  // (Ganon's and the first enemy's; the bonus one isn't counted)
        ach_info(all, &in);
        CHECK(in.cur == 2 && in.target == (uint32_t)g_ach_count - 4);
        // a Divine Beast freed afterwards, saved in another slot and over this one: kept, with its time, not announced
        CHECK(ach_update_played(SLOT_NB1, &sv[2], 8002, 8002) == 1 && is_unlocked("ganon_no_beasts") && is_unlocked("beast_ruta"));
        CHECK(ach_toast_take(&t) && t == idx("beast_ruta") && !ach_toast_take(&t));
        ach_info(nb, &in);
        CHECK(in.at == 8001);
        CHECK(ach_update_played(SLOT_NB0, &sv[2], 8003, 8003) == 0 && is_unlocked("ganon_no_beasts"));
        // cheats pause unlocks, not what the playthrough has
        ach_set_blocked(true);
        CHECK(ach_update_played(SLOT_NB1, &sv[2], 8004, 8004) == 0 && is_unlocked("ganon_no_beasts"));
        ach_set_blocked(false);
        // after a restart, and the save loaded again
        ach_state_load("achievements.txt");
        ach_game_loaded(SLOT_NB1);
        CHECK(ach_wants_reread(SLOT_NB1) && ach_update(SLOT_NB1, &sv[2], 8005) == 0 && is_unlocked("ganon_no_beasts"));
        // another playthrough, which had freed one: not its; nor a new game's, written over the slot that had it
        ach_game_loaded(SLOT_NB2);
        CHECK(ach_wants_reread(SLOT_NB2) && ach_update(SLOT_NB2, &sv[3], 8006) == 0 && !is_unlocked("ganon_no_beasts"));
        CHECK(ach_update_played(SLOT_NB1, &sv[4], 8007, 8007) == 0 && !is_unlocked("ganon_no_beasts"));
        while (ach_toast_take(&t)) {}
        for (int i = 0; i < 5; i++) free(st[i].d);
        unlink("achievements.txt");
        ach_state_load("achievements.txt");
    }
    // "all" needs every other one and not the bonus one
    {
#define SLOT_ALL "nsave/save_9/0/game_data.sav"
        FILE *f = fopen("achievements.txt", "wb");
        fprintf(f, "@\t%s\t9000\n", SLOT_ALL);
        for (int i = 0; i < g_ach_count; i++)
            if (g_ach_defs[i].kind != ACH_META && !g_ach_defs[i].bonus) fprintf(f, "%s\t100\n", g_ach_defs[i].id);
        fclose(f);
        ach_state_load("achievements.txt");
        CHECK(ach_unlocked_total() == ach_total() - 1);
        Buf e = new_save();
        add(&e, "Defeated_Enemy_GanonBeast_Num", 0);
        AchSave es2 = as(&e);
        ach_game_loaded(SLOT_ALL);
        time_t T = time(NULL) + 2000;
        while (ach_toast_take(&t)) {}
        ach_live_update(&es2, T), ach_live_update(&es2, T + 20);
        CHECK(is_unlocked("all") && !is_unlocked("ganon_no_beasts") && ach_unlocked_total() == ach_total());
        while (ach_toast_take(&t)) {}
        free(e.d);
        unlink("achievements.txt");
        ach_state_load("achievements.txt");
    }

    // too small / not a save
    AchSave tiny = {(const uint8_t *)"abc", 3};
    CHECK(!ach_save_ok(&tiny) && ach_update(SLOT_A, &tiny, 1) == 0);

    // disabled toggle: clears pending toasts and suppresses tracking/unlocks until re-enabled
    {
#define SLOT_OFF "osave/save_5/0/game_data.sav"
        unlink("achievements.txt");
        ach_state_load("achievements.txt");
        while (ach_toast_take(&t)) {}
        ach_toast_push(0);
        CHECK(ach_toast_pending() == 1);
        ach_set_enabled(false);
        CHECK(!ach_enabled() && ach_toast_pending() == 0);
        ach_toast_push(0);
        CHECK(ach_toast_pending() == 0);
        Buf off0 = new_save(), off1 = new_save();
        add(&off0, "IsGet_PlayerStole2", 0);
        add(&off1, "IsGet_PlayerStole2", 1);
        add(&off1, "MaxHartValue", 80);
        AchSave s_off0 = as(&off0), s_off1 = as(&off1);
        ach_game_loaded(SLOT_OFF);
        CHECK(ach_update_at(SLOT_OFF, &s_off1, 9000, 9000) == 0);
        CHECK(ach_update_played(SLOT_OFF, &s_off1, 9001, 9001) == 0);
        CHECK(ach_live_update(&s_off0, 9002) == 0 && ach_live_update(&s_off1, 9020) == 0);
        CHECK(ach_toast_pending() == 0 && !is_unlocked("paraglider") && !is_unlocked("hearts_20"));
        ach_set_enabled(true);
        CHECK(ach_enabled());
        ach_game_loaded(SLOT_OFF);
        CHECK(ach_wants_reread(SLOT_OFF) && ach_update(SLOT_OFF, &s_off0, 9030) == 0);
        CHECK(ach_live_update(&s_off0, 9030) == 0);
        CHECK(ach_live_update(&s_off1, 9050) == 2 && is_unlocked("paraglider") && is_unlocked("hearts_20"));
        CHECK(ach_toast_pending() == 2);
        while (ach_toast_take(&t)) {}
        free(off0.d), free(off1.d);
        unlink("achievements.txt");
        ach_state_load("achievements.txt");
    }

    // watcher: a save appears under the save folder, then gets another slot
    unlink("achievements.txt");
    CHECK(MKDIR("save") == 0 && MKDIR("save/save_1") == 0 && MKDIR("save/save_1/0") == 0);
    write_file("save/save_1/0/game_data.sav", &b);
    ach_start();
    SLEEP_S(5);  // (first look, second look, read)
    CHECK(ach_unlocked_total() >= 9 && is_unlocked("shrine_4"));
    unlink("save/save_1/0/game_data.sav");  // (the save deleted: its achievements go)
    SLEEP_S(3);
    ach_stop();
    CHECK(ach_unlocked_total() == 0);
    f = fopen("achievements.txt", "r");
    CHECK(f != NULL);
    if (f) fclose(f);

    free(b.d); free(empty.d); free(more.d); free(old.d);
    printf(fails ? "%d FAILED\n" : "all achievement tests passed\n", fails);
    return fails ? 1 : 0;
}
