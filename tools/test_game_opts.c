// Synthetic unit tests for runtime/game_flags.c: an option set while the game runs goes through the game's own code
// on its thread (#1652), never straight into the flag, and is asked again while the game refuses it.
#include <stdalign.h>

#include "../runtime/game_flags.c"

GameSites g_site;
static uint32_t flag[GOPT_COUNT][16];  // the flags' objects: a bool at +0xb, an s32 at +0x18
static struct { uint64_t vt, name; uint32_t rest[8]; } entries[GOPT_COUNT + 1];
static struct { uint32_t count, pad; uint64_t entries; } table;
static bool live, refuse;
static int stores;
static alignas(16) uint8_t stack[4096];
static Cpu cpu;

static const char *save_dir = "build/no-such-save";
const char *sp_session_save_dir(void) { return save_dir; }
Settings g_settings;
static int saves;
void settings_save(void) { saves++; }
Cpu *kernel_current_cpu(void) { return &cpu; }

bool ach_live_flag(uint32_t hash, uint64_t *obj, bool *s32) {
    for (int i = 0; live && i < GOPT_COUNT; i++)
        if (hash_of(i) == hash) return *obj = (uint64_t)(uintptr_t)flag[i], *s32 = k_opts[i].s32, true;
    return false;
}

// The game's opt_store: reads the row, finds the entry, sets its flag
void guest_call(Cpu *c, uint64_t addr) {
    uint64_t row = c->x[0];
    if (addr != g_site.opt_store || refuse) return;
    stores++;
    const char *name = (const char *)(uintptr_t)entries[LD32(row + 0x50)].name;
    for (int i = 0; i < GOPT_COUNT; i++)
        if (!strcmp(k_opts[i].name, name)) {
            if (LD32(row + 0x68) == 1) flag[i][6] = LD32(row + 0x58);
            else ((uint8_t *)flag[i])[0xb] = (uint8_t)(0xf0 | LD8(row + 0x54));
        }
    c->x[0] = c->x[19] = 0xdead;  // (a call leaves its own registers)
}

static int checks, fails;
static void check(bool ok, const char *name) {
    checks++;
    if (!ok) fails++, fprintf(stderr, "FAIL: %s\n", name);
}
static int raw(int id) { int v = -1; return live_get(id, &v) ? v : -1; }
// The player on the game's own Options screen: the hooks first (runtime/ui/game_options.mm), then the game's code
static void player(int id, int v, bool to_default) {
    static alignas(16) uint8_t mem[0x98];
    uint64_t row = (uint64_t)(uintptr_t)mem;
    ST32(row + 0x50, (uint32_t)entry_of(id)), ST8(row + 0x54, v != 0), ST32(row + 0x58, (uint32_t)v);
    game_opt_row(row, to_default);
    flag[id][k_opts[id].s32 ? 6 : 2] = k_opts[id].s32 ? (uint32_t)v : (uint32_t)v << 24;
}
static void game_defaults(void) {
    for (int i = 0; i < GOPT_COUNT; i++) flag[i][k_opts[i].s32 ? 6 : 2] = k_opts[i].s32 ? (uint32_t)k_opts[i].def : (uint32_t)k_opts[i].def << 24;
}

int main(void) {
    entries[0].name = (uint64_t)(uintptr_t)"BalloonTextOnOff";
    for (int i = 0; i < GOPT_COUNT; i++) entries[GOPT_COUNT - i].name = (uint64_t)(uintptr_t)k_opts[i].name;
    table.count = GOPT_COUNT + 1, table.entries = (uint64_t)(uintptr_t)entries;
    g_site.opt_table = (uint64_t)(uintptr_t)&table, g_site.opt_store = 0x7000001000ull;
    cpu.sp = (uint64_t)(uintptr_t)(stack + sizeof stack), cpu.x[19] = 19;

    game_opt_tick();
    live = true;
    for (int i = 0; i < GOPT_COUNT; i++) flag[i][k_opts[i].s32 ? 6 : 2] = k_opts[i].s32 ? 2 : 0x01000000;
    game_opt_tick();
    check(raw(GOPT_MOTION_AIM) == 1 && stores == 0, "nothing left over from before the game");

    refuse = true;  // (a save being loaded)
    game_opt_set(GOPT_MOTION_AIM, 0);
    check(raw(GOPT_MOTION_AIM) == 1, "the flag isn't written from another thread");
    check(game_opt_get(GOPT_MOTION_AIM) == 0, "the menu shows the value asked for");
    game_opt_tick();
    check(raw(GOPT_MOTION_AIM) == 1 && game_opt_get(GOPT_MOTION_AIM) == 0, "refused: still asked for");
    refuse = false;
    game_opt_tick();
    check(raw(GOPT_MOTION_AIM) == 0 && stores == 1, "set by the game's code");
    check(cpu.x[19] == 19 && cpu.sp == (uint64_t)(uintptr_t)(stack + sizeof stack), "the thread's registers put back");
    game_opt_tick();
    check(stores == 1, "set once");

    game_opt_set(GOPT_CAMERA_SPEED, 9);
    game_opt_set(GOPT_HUD_PRO, 0);
    game_opt_tick();
    check(raw(GOPT_CAMERA_SPEED) == 4 && raw(GOPT_HUD_PRO) == 0, "a level (clamped) and another switch");
    for (int i = 0; i < GOPT_COUNT; i++) game_opt_set(i, k_opts[i].lo);
    game_opt_tick();
    bool all = true;
    for (int i = 0; i < GOPT_COUNT; i++) all = all && raw(i) == k_opts[i].lo;
    check(all, "every option");

    game_opt_set(GOPT_MOTION_AIM, 1);
    g_settings.game_options_first = 0;  // (as with an option.sav, which has it)
    game_opt_reset();
    game_opt_tick();
    check(raw(GOPT_MOTION_AIM) == 0, "a reboot forgets what wasn't set yet");

    // Before the first game: no option.sav, so the settings hold the values until the game has made it (#1848)
    enum { FILE_N = 3 };
    const int kept[FILE_N] = {GOPT_INVERT_X, GOPT_CAMERA_SPEED, GOPT_MOTION_AIM}, value[FILE_N] = {1, 4, 0};
    save_dir = "build/test-game-opts";
    remove("build/test-game-opts/save_0/option.sav");
    g_settings.game_options_first = 0, live = false, stores = 0, saves = 0;
    game_opt_reset();
    check(game_opt_get(GOPT_INVERT_X) == 0 && game_opt_get(GOPT_CAMERA_SPEED) == 2 && game_opt_get(GOPT_MOTION_AIM) == 1, "the game's defaults");
    for (int i = 0; i < FILE_N; i++) game_opt_set(kept[i], value[i]);
    for (int i = 0; i < FILE_N; i++) check(game_opt_get(kept[i]) == value[i], "shown as set before the first game");
    check(game_opt_get(GOPT_INVERT_Y) == 0 && saves == FILE_N, "the others as they were, each change saved once");
    game_opt_set(GOPT_INVERT_X, 1);
    check(saves == FILE_N, "the same value isn't saved again");
    for (int f = 0; f < 40; f++) game_opt_tick();
    check(stores == 0, "the game isn't up yet");
    live = true;
    game_defaults();
    for (int f = 0; f < 200; f++) game_opt_tick();
    all = stores == FILE_N;
    for (int i = 0; i < FILE_N; i++) all = all && raw(kept[i]) == value[i];
    check(all && raw(GOPT_INVERT_Y) == 0, "the game gets them, once");
    check(g_settings.game_options_first != 0, "kept while there is no option.sav");
    // The game sets its defaults once more while it starts (#1848: they were lost with it)
    game_defaults();
    for (int f = 0; f < 40; f++) game_opt_tick();
    all = true;
    for (int i = 0; i < FILE_N; i++) all = all && raw(kept[i]) == value[i];
    check(all, "given again after the game's defaults");
    // The player's own changes there stay, a default too
    player(GOPT_CAMERA_SPEED, 1, false), player(GOPT_MOTION_AIM, 1, true);
    for (int f = 0; f < 40; f++) game_opt_tick();
    check(raw(GOPT_CAMERA_SPEED) == 1 && raw(GOPT_MOTION_AIM) == 1 && raw(GOPT_INVERT_X) == 1, "the game's own Options screen wins");
    // ... and with its option.sav, made of those defaults, in between two looks
    game_defaults();
    FILE *f = fopen("build/test-game-opts/save_0/option.sav", "wb");
    check(f != NULL, "option.sav made");
    if (f) {
        uint32_t head[3] = {0x4730, 0xffffffffu, 1};
        fwrite(head, 4, 3, f);
        for (int i = 0; i < GOPT_COUNT; i++) { uint32_t pair[2] = {hash_of(i), (uint32_t)k_opts[i].def}; fwrite(pair, 4, 2, f); }
        fclose(f);
    }
    for (int k = 0; k < 200; k++) game_opt_tick();
    check(!g_settings.game_options_first, "out of the settings once option.sav has them");
    live = false;
    check(game_opt_get(GOPT_INVERT_X) == 1 && game_opt_get(GOPT_CAMERA_SPEED) == 1 && game_opt_get(GOPT_MOTION_AIM) == 1,
          "option.sav has them, and what was set in the game");
    // A save brought in before the first game: its own options stay
    first_set(GOPT_CAMERA_SPEED, 0);
    live = true, stores = 0;
    game_opt_reset();
    for (int k = 0; k < 40; k++) game_opt_tick();
    check(!g_settings.game_options_first && stores == 0 && raw(GOPT_CAMERA_SPEED) == 1, "a save's own options win");

    printf("%d checks, %d failures\n", checks, fails);
    return fails != 0;
}
