// The second try at a model texture that found no room in the texture pool (runtime/texture_retry.c, #1762): loaded when
// there is room, its models told, and nothing done to a texture in any other state. No game files. make test-texture-retry
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../runtime/texture_retry.c"

uint64_t rt_log_bytes;  // (rt.h's LOG: runtime/dispatch.c)
void rt_log_capped(void) {}

static _Alignas(16) uint8_t handle[0x400], user[2][0x40], arg[0x40];
static int room, loads, ended, told[2], locked;
static uint64_t at(void *p) { return (uint64_t)(uintptr_t)p; }

// The game's functions, as far as this goes
void guest_call(Cpu *c, uint64_t fn) {
    uint64_t x0 = c->x[0];
    if (fn == TEXTURE_LOAD) {
        assert(x0 == at(handle) && !locked);
        assert(c->x[1] + 0x20 == at(arg) + 0x18 && c->x[1] + 0x30 == at(arg) + 0x28);  // the pool and the texture
        loads++;
        handle[STATE] = room ? LOADED : NO_ROOM;
    } else if (fn == TEXTURE_USER_TELL) {
        assert(locked && handle[STATE] == LOADED);
        assert(x0 == at(user[0]) || x0 == at(user[1]));
        told[x0 == at(user[1])]++;
    } else if (fn == TEXTURE_LOADED) {
        assert(x0 == at(handle) && !locked);
        ended++;
    } else {
        assert((fn == GAME_LOCK || fn == GAME_UNLOCK) && x0 == at(handle) + USERS_LOCK);
        assert(locked == (fn == GAME_UNLOCK));
        locked = fn == GAME_LOCK;
    }
    for (int i = 0; i < 18; i++) c->x[i] = 0xdead;  // (a call keeps none of these)
}

static uint32_t try_again(void) {
    static Cpu c;
    c.x[0] = at(handle), c.x[1] = at(arg);
    return rt_texture_retry(&c);
}

static void link(uint64_t node, uint64_t next) { *(uint64_t *)(uintptr_t)(node + 8) = next; }

int main(void) {
    // two users, their nodes at +0x18
    const int32_t node = 0x18;
    memcpy(handle + USER_NODE, &node, 4);
    link(at(handle) + USERS, at(user[0]) + node);
    link(at(user[0]) + node, at(user[1]) + node);
    link(at(user[1]) + node, at(handle) + USERS);

    // in any other state nothing is done (4: loaded; 1: its first load still runs)
    for (int s = 0; s < 9; s++) {
        if (s == NO_ROOM) continue;
        handle[STATE] = (uint8_t)s;
        assert(try_again() == 1 && handle[STATE] == s && !loads);
    }
    // no room yet: it stays out, and no model is told
    handle[STATE] = NO_ROOM;
    assert(try_again() == 1 && loads == 1 && handle[STATE] == NO_ROOM && !ended && !told[0]);
    // room: loaded, each model told once, the handle let go
    room = 1;
    assert(try_again() == 1 && loads == 2 && handle[STATE] == LOADED && ended == 1 && told[0] == 1 && told[1] == 1 && !locked);
    // no users: an empty list is its own next
    handle[STATE] = NO_ROOM;
    link(at(handle) + USERS, at(handle) + USERS);
    assert(try_again() == 1 && handle[STATE] == LOADED && ended == 2 && told[0] == 1 && told[1] == 1);
    puts("texture retry: other states left alone, no room, room with two users and with none passed");
}
