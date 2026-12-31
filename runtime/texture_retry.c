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

// The malice (GrudgeRenderer, 1.9.0 0x70012526e8). Before it draws an actor's malice for the first time it takes up to three
// textures from the material Mt_Grudge_Base, the relief of its large, middle and small parts, without a look at whether they
// are there: with no room for them in the pool the game crashed (a read at 0x1c, #1762). The rest of the game skips a texture
// that isn't there. Here the malice takes, in their place, the relief of the renderer's own material, which is loaded at boot
// and never in that pool; its colours come from that material as always. Once its own have loaded (rt_texture_retry) it takes
// those. Without the renderer's either, it isn't drawn until then.
#define MALICE_FLAGS 0x8b0      // 1 | 2: its textures are to be taken; 8, 16, 32: which of the three
#define MALICE_STAND_IN 0x40    // (ours, a bit the game leaves alone) it has the renderer's for now
#define MALICE_MATERIAL 0x8b8   // the material's index in the model, or -1
#define MODEL_MATERIALS 0x128   // the model's materials, 0x80 bytes each: the file's part at +0, its textures at +0x50
#define RENDERER_MODEL 0x5d0    // its own: +0x38, +0x28 the model in the file (its materials at +0x40, 0xb8 bytes each, +0x6c how many)
// a material of the file: its textures at +0x30, their names at +0x38 (two bytes of length first), +0xa9 how many
static uint64_t rd64(uint64_t a) { return *(volatile uint64_t *)(uintptr_t)a; }
static bool texture_there(uint64_t view) { return view && rd64(view + 0x40); }

static uint64_t malice_stand_in(uint64_t renderer, int part) {
    static const char *const end[3] = {"_LL_Nrm", "_L_Nrm", "_M_Nrm"};
    uint64_t p = rd64(renderer + RENDERER_MODEL);
    if (!p || !(p = rd64(p + 0x38)) || !(p = rd64(p + 0x28))) return 0;
    uint64_t mat = rd64(p + 0x40);
    for (int m = *(uint16_t *)(uintptr_t)(p + 0x6c); m > 0; m--, mat += 0xb8)
        for (int i = 0; i < *(uint8_t *)(uintptr_t)(mat + 0xa9); i++) {
            const char *name = (const char *)(uintptr_t)rd64(rd64(mat + 0x38) + 8 * (uint64_t)i) + 2;
            size_t n = strlen(name), k = strlen(end[part]);
            uint64_t view = rd64(rd64(mat + 0x30) + 8 * (uint64_t)i);
            if (n > k && !strcmp(name + n - k, end[part]) && texture_there(view)) return view;
        }
    return 0;
}

// The flags its drawing goes on with (without 2: nothing to take), or MALICE_SKIP: not drawn this frame.
// take: the renderer's function that takes the textures (x0 the renderer, x1 the model, x2 the malice)
#define MALICE_SKIP 0x100
// (which malice: the name of the first of its textures; the first few times)
static void malice_say(uint64_t material, uint32_t k, const char *what) {
    static int said;
    uint64_t names = rd64(rd64(material) + 0x38), name = names ? rd64(names + 8 * (uint64_t)k) : 0;
    if (said++ < 24) LOG("[textures] the malice of %s %s\n", name ? (const char *)(uintptr_t)(name + 2) : "?", what);
}

uint32_t rt_malice_flags(Cpu *c, uint64_t renderer, uint64_t model, uint64_t malice, uint64_t take) {
    static const uint32_t slot[3] = {0x228, 0x508, 0x7e8};  // each one's index in the material, or -1
    uint8_t *flags = (uint8_t *)(uintptr_t)(malice + MALICE_FLAGS);
    int32_t mat = *(int32_t *)(uintptr_t)(malice + MALICE_MATERIAL);
    if ((*flags & 3) != 3 || mat < 0 || !model) return *flags;
    uint64_t material = rd64(model + MODEL_MATERIALS) + 0x80ull * (uint32_t)mat, textures = rd64(material + 0x50);
    int n = *(uint8_t *)(uintptr_t)(rd64(material) + 0xa9), missing = 0, one = 0;
    uint64_t *at[3], had[3], put[3];
    for (int i = 0; i < 3; i++) {
        int32_t k = *(int32_t *)(uintptr_t)(malice + slot[i]);
        if (!(*flags & 8u << i) || k < 0) continue;
        if (k >= n) return MALICE_SKIP;
        uint64_t *where = (uint64_t *)(uintptr_t)(textures + 8 * (uint64_t)k), view = rd64((uint64_t)(uintptr_t)where);
        one = k;
        if (!texture_there(view)) at[missing] = where, had[missing] = view, put[missing++] = (uint64_t)i;
    }
    if (!missing) {
        if (*flags & MALICE_STAND_IN) malice_say(material, one, "has its own textures now");
        *flags &= (uint8_t)~MALICE_STAND_IN;
        return *flags;
    }
    if (!(*flags & MALICE_STAND_IN)) {
        for (int i = 0; i < missing; i++) if (!(put[i] = malice_stand_in(renderer, (int)put[i]))) return MALICE_SKIP;
        // in the material only while they are taken (its own may arrive meanwhile, on the thread that loads them)
        for (int i = 0; i < missing; i++) {
            uint64_t was = had[i];
            if (!__atomic_compare_exchange_n(at[i], &was, put[i], false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) put[i] = 0;
        }
        c->x[1] = model, c->x[2] = malice;
        call(c, take, renderer);
        for (int i = 0; i < missing; i++) {
            uint64_t ours = put[i];
            if (ours) __atomic_compare_exchange_n(at[i], &ours, had[i], false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        }
        *flags |= MALICE_STAND_IN;
        malice_say(material, one, "isn't loaded: it has the renderer's own textures until it is");
    }
    return *flags & ~2u;
}
