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
static bool take(Cpu *c, uint64_t fn);
void guest_call(Cpu *c, uint64_t fn) {
    if (take(c, fn)) return;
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

// The malice's three textures: its own, or the renderer's while one is missing
static uint64_t group[0x118], model[0x26], mats[0x20], file[0x16], views[4], view[9], late[9];
static uint64_t renderer[0xbb], res[8], res2[6], rmodel[14], rmat[2][0x17], rviews[2], rnames[2], rview[2][9];
static int takes, arrive;
static bool take(Cpu *c, uint64_t fn) {  // (the game's: it reads each one, and here one may arrive meanwhile)
    if (fn != 0x7e57) return false;
    assert(c->x[0] == at(renderer) && c->x[1] == at(model) && c->x[2] == at(group));
    assert(views[2] == at(rview[1]) && views[0] == at(view) && views[3] == at(view));
    if (arrive) views[2] = at(late);
    takes++;
    return true;
}
static uint32_t flags(void) { static Cpu c; return rt_malice_flags(&c, at(renderer), at(model), at(group), 0x7e57); }

static void malice(void) {
    uint8_t *g = (uint8_t *)group;
    model[MODEL_MATERIALS / 8] = at(mats);
    mats[0x10] = at(file), mats[0x10 + 0x50 / 8] = at(views);  // (the second material)
    ((uint8_t *)file)[0xa9] = 4;
    static uint64_t names[4];  // (for the log)
    for (int i = 0; i < 4; i++) names[i] = at((char *)"\x05\0Malice");
    file[7] = at(names);
    view[8] = late[8] = rview[0][8] = rview[1][8] = 1;
    for (int i = 0; i < 4; i++) views[i] = at(view);
    *(int32_t *)(g + MALICE_MATERIAL) = 1;
    *(int32_t *)(g + 0x228) = 0, *(int32_t *)(g + 0x508) = 2, *(int32_t *)(g + 0x7e8) = 3;
    const uint8_t all = 3 | 8 | 16 | 32;
    // (the renderer's own: a colour in its first material, the middle parts' relief in the second)
    renderer[RENDERER_MODEL / 8] = at(res), res[7] = at(res2), res2[5] = at(rmodel), rmodel[8] = at(rmat);
    ((uint16_t *)rmodel)[0x6c / 2] = 2;
    for (int m = 0; m < 2; m++) {
        rmat[m][6] = at(&rviews[m]), rmat[m][7] = at(&rnames[m]), ((uint8_t *)rmat[m])[0xa9] = 1, rviews[m] = at(rview[m]);
        rnames[m] = at((char *)(m ? "\x16\0GrudgeSlimeMold_L_Nrm" : "\x16\0GrudgeSlimeMold_L_Alb"));
    }
    g[MALICE_FLAGS] = all;
    assert(flags() == all);  // all there: the game takes them itself
    views[2] = 0;
    assert(flags() == (all & ~2) + MALICE_STAND_IN && takes == 1 && !views[2]);  // the renderer's, once, and the slot empty again
    assert(flags() == (all & ~2) + MALICE_STAND_IN && takes == 1);
    assert(g[MALICE_FLAGS] == (all | MALICE_STAND_IN));
    views[2] = at(view);
    assert(flags() == all && g[MALICE_FLAGS] == all && takes == 1);  // loaded: taken as at first
    g[MALICE_FLAGS] = 1 | 8 | 16 | 32, views[2] = 0;  // (taken already)
    assert(flags() == (1 | 8 | 16 | 32));
    g[MALICE_FLAGS] = 3 | 8 | 32;  // (it doesn't use that one)
    assert(flags() == (3 | 8 | 32));
    g[MALICE_FLAGS] = all, *(int32_t *)(g + 0x508) = -1;
    assert(flags() == all);
    *(int32_t *)(g + 0x508) = 2, *(int32_t *)(g + MALICE_MATERIAL) = -1;
    assert(flags() == all && takes == 1);
    *(int32_t *)(g + MALICE_MATERIAL) = 1, arrive = 1;  // its own arrives while the renderer's is being taken: it stays
    assert(flags() == (all & ~2) + MALICE_STAND_IN && takes == 2 && views[2] == at(late) && flags() == all);
    uint64_t empty[9] = {0};
    views[2] = at(empty), arrive = 0, g[MALICE_FLAGS] = all;  // (a slot with no texture in it)
    assert(flags() == (all & ~2) + MALICE_STAND_IN && takes == 3 && views[2] == at(empty));
    g[MALICE_FLAGS] = all, rview[1][8] = 0;  // the renderer's isn't there either
    assert(flags() == MALICE_SKIP && takes == 3 && g[MALICE_FLAGS] == all);
    renderer[RENDERER_MODEL / 8] = 0;
    assert(flags() == MALICE_SKIP && takes == 3);
    *(int32_t *)(g + 0x508) = 4;  // (past the material's textures)
    assert(flags() == MALICE_SKIP);
}

int main(void) {
    malice();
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
    puts("texture retry: other states left alone, no room, room with two users and with none; the malice with its own, others and no textures: passed");
}
