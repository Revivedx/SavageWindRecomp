// Gameplay > "Autosave after an achievement" (#1275): an achievement unlocked while playing asks the game for one of
// its own autosaves, so the achievement and its reward are in the save at once. Not in combat (the battle music on):
// the request waits until the fight is over. The game decides as for its own autosaves (the save manager's request:
// not in an event, not in its places without saving, not with its AutoSaveOnOff switch off); a request it didn't act
// on is asked again a little later, a few times. A save the game wrote on its own after the unlock does as well.
#include <stdatomic.h>

#include "achievements.h"
#include "benchmark.h"
#include "game_sites.h"
#include "hle.h"
#include "platform.h"
#include "settings.h"

bool rt_in_combat(void);  // free_sprint.c: the battle music is on

#define SETTLE_NS 3000000000ull   // after the unlock: its reward given first (achievements_rewards.c)
#define RETRY_NS 15000000000ull   // a request the game didn't act on: again after this
#define MAX_TRIES 8

static _Atomic uint64_t want_ns;  // when an unlock asked for a save (0: none)
static _Atomic uint64_t saved_ns; // the last save write
static uint64_t last_try_ns;      // (the game thread's)
static int tries;

RT_ON_RESET(ach_autosave_reset) {
    atomic_store(&want_ns, 0);
    last_try_ns = 0, tries = 0;
}

void ach_autosave_wanted(void) {
    if (!g_settings.autosave_achievements) return;
    atomic_store(&want_ns, plat_now_ns());
    LOG("[achievements] autosave asked for (an achievement unlocked)\n");
}

void ach_autosave_note_write(void) { atomic_store(&saved_ns, plat_now_ns()); }

// The game thread, once a frame in play (rt_item_tick)
void rt_ach_autosave_tick(Cpu *c) {
    uint64_t w = atomic_load_explicit(&want_ns, memory_order_relaxed);
    if (!w) return;
    uint64_t now = plat_now_ns();
    if (!g_settings.autosave_achievements || !g_site.autosave_request || !g_site.save_mgr) {
        atomic_store(&want_ns, 0);
        return;
    }
    if (atomic_load(&saved_ns) > w + 1000000000ull) {  // (a save since the unlock, the game's own or asked for: done)
        LOG("[achievements] autosave written\n");
        atomic_store(&want_ns, 0), tries = 0;
        return;
    }
    if (now - w < SETTLE_NS || rt_in_combat() || bench_active()) return;
    if (tries && now - last_try_ns < RETRY_NS) return;
    if (tries >= MAX_TRIES) {
        LOG("[achievements] autosave: the game didn't save after %d requests (an event or a place without saving)\n", tries);
        atomic_store(&want_ns, 0), tries = 0;
        return;
    }
    uint64_t mgr = LD64(g_site.save_mgr);
    if (!mgr) return;
    Cpu keep = *c;
    c->x[0] = mgr, c->x[1] = 0, c->x[2] = 1;
    guest_call(c, g_site.autosave_request);
    cpu_put_back(c, &keep);
    tries++, last_try_ns = now;
    LOG("[achievements] autosave requested (%d)\n", tries);
}
