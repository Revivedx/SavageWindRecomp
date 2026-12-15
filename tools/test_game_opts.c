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

const char *sp_session_save_dir(void) { return "build/no-such-save"; }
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

int main(void) {
    entries[0].name = (uint64_t)(uintptr_t)"BalloonTextOnOff";
    for (int i = 0; i < GOPT_COUNT; i++) entries[GOPT_COUNT - i].name = (uint64_t)(uintptr_t)k_opts[i].name;
    table.count = GOPT_COUNT + 1, table.entries = (uint64_t)(uintptr_t)entries;
    g_site.opt_table = (uint64_t)(uintptr_t)&table, g_site.opt_store = 0x7000001000ull;
    cpu.sp = (uint64_t)(uintptr_t)(stack + sizeof stack), cpu.x[19] = 19;

    game_opt_set(GOPT_MOTION_AIM, 0);  // (before a game: option.sav only)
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
    game_opt_reset();
    game_opt_tick();
    check(raw(GOPT_MOTION_AIM) == 0, "a reboot forgets what wasn't set yet");

    printf("%d checks, %d failures\n", checks, fails);
    return fails != 0;
}
