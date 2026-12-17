// A model texture that found no room in the texture pool, loaded once there is some (#1762).
//
// The game keeps its models' textures in one pool (500 MB; runtime/kernel.c rt_game_texture_pool). A texture that finds
// no room there, with no unused one left to take it from, is left out, and every 2 seconds the game loads its archive
// again, to hand the texture to a second try (TextureHandle, 1.9.0 0x700131ed0c). That function is empty in 1.9.0 (it
// returns 1), so the texture stayed out however much room there was later, every unused texture was dropped for it, and
// after 60 seconds of it the game asked for a "panic" blood moon, which loads everything again. The game's own files
// hardly ever fill the pool; an HD texture pack's, about 8 times as big, do.
#include "hle.h"

// 1.9.0's main (the patch checks that this code is there: tools/patches.py _texture_retry)
#define TEXTURE_LOAD 0x700131ea78ull      // TextureHandle: room in the pool, the copy, and the state
#define TEXTURE_LOADED 0x700131e890ull    // ... lets go of its block and wakes whoever waits for it
#define TEXTURE_USER_TELL 0x7001329524ull // a user of the handle: its model binds the texture again
#define GAME_LOCK 0x7000eaff08ull
#define GAME_UNLOCK 0x7000eaff18ull

// TextureHandle
#define STATE 0x19         // a byte: NO_ROOM or LOADED here
#define USERS 0xa0         // the list of its users: the next one at +8, each user's node at +USER_NODE in it
#define USER_NODE 0xb4
#define USERS_LOCK 0xb8
enum { NO_ROOM = 2, LOADED = 4 };

static uint8_t state(uint64_t handle) { return *(volatile uint8_t *)(uintptr_t)(handle + STATE); }

static void call(Cpu *c, uint64_t fn, uint64_t x0) {
    c->x[0] = x0;
    guest_call(c, fn);
}

// x0: the handle; x1: the pool and the texture read from the archive. The caller looks at the handle's state after this:
// still without room, it drops an unused texture and comes back, or waits for the next 2 seconds when there is none.
uint32_t rt_texture_retry(Cpu *c) {
    uint64_t handle = c->x[0], arg = c->x[1];
    if (state(handle) != NO_ROOM) return 1;
    c->x[1] = arg - 8;  // (the first try's argument has the same pool and texture 8 bytes further on)
    call(c, TEXTURE_LOAD, handle);
    if (state(handle) != LOADED) return 1;
    // as the game's own load does: the models that draw it took the stand-in when they were made
    call(c, GAME_LOCK, handle + USERS_LOCK);
    int32_t node = *(int32_t *)(uintptr_t)(handle + USER_NODE);
    for (uint64_t u = *(uint64_t *)(uintptr_t)(handle + USERS + 8); u != handle + USERS; u = *(uint64_t *)(uintptr_t)(u + 8))
        call(c, TEXTURE_USER_TELL, u - node);
    call(c, GAME_UNLOCK, handle + USERS_LOCK);
    call(c, TEXTURE_LOADED, handle);
    static uint32_t loaded, next = 1;
    if (++loaded == next) {
        next *= 10;
        LOG("[textures] loaded on the second try, after no room in the pool: %u so far\n", loaded);
    }
    return 1;
}
