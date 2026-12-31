// The game's own blood moon on request (PR #408, Matthew-Doe): the game has a "panic" blood moon it starts by itself
// when its resource memory runs low, a one-shot request bit its scene update checks every frame. Setting that bit
// leaves the timing, the cutscene and the respawn of monsters and materials to the game, exactly as a blood moon it
// started itself: nothing here simulates exhausted memory or touches the clock.
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "blood_moon.h"
#include "framepace.h"
#include "game_sites.h"
#include "hle.h"

static atomic_bool pending;
static uint64_t relief_root;

bool menu_input_captured(void);

static int64_t signed_imm(uint32_t v, unsigned bits) {
    uint32_t sign = 1u << (bits - 1);
    return (int64_t)(v ^ sign) - sign;
}

// Find the ResourceMgr singleton accessor whose predicate consumes the explicit relief bit.
// Our own 1.9.0 main: +0x156cd98 -> +0x15661c4; the predicate reads +0x174 at
// +0x15661d8, tests bit 12 at +0x15661e0, clears it at +0x1566284 and returns true.
// The scene update at +0xc3ed94 uses this predicate to request the panic blood moon.
// Validate both the test and its consuming branch instead of pinning a version's addresses.
static uint64_t find_relief_root(const uint32_t *code, size_t bytes, uint64_t base,
                                 uint64_t data, uint64_t end) {
    uint64_t found = 0;
    for (size_t i = 0; i + 4 <= bytes / 4; i++) {
        if ((code[i] & 0x9f00001f) != 0x90000008 ||
            (code[i + 1] & 0xffc003ff) != 0x91000108 || code[i + 2] != 0xf9400100 ||
            (code[i + 3] & 0xfc000000) != 0x14000000) continue;
        int64_t target = (int64_t)(4 * (i + 3)) + signed_imm(code[i + 3] & 0x3ffffff, 26) * 4;
        if (target < 0 || (uint64_t)target + 0x20 > bytes) continue;
        size_t j = (size_t)target / 4 + 5;
        if (code[j] != 0xb9417408 || code[j + 1] != 0xaa0003f4 ||
            (code[j + 2] & 0xfff8001f) != 0x37600008) continue;
        int64_t consume = (int64_t)(4 * (j + 2)) + signed_imm((code[j + 2] >> 5) & 0x3fff, 14) * 4;
        if (consume < 0 || (uint64_t)consume + 8 > bytes ||
            code[consume / 4] != 0x12137908 || code[consume / 4 + 1] != 0xb9017688) continue;
        uint32_t imm = ((code[i] >> 5) & 0x7ffff) << 2 | ((code[i] >> 29) & 3);
        uint64_t site = ((base + 4 * i) & ~0xfffull) + signed_imm(imm, 21) * 4096 +
                        ((code[i + 1] >> 10) & 0xfff);
        if (site < data || site > end || end - site < 8) continue;
        if (found && found != site) return 0;
        found = site;
    }
    return found;
}

static bool guest_pointer(uint64_t p, size_t size) {
    return p >= GUEST_LO && p < GUEST_HI && size <= GUEST_HI - p;
}

// The open world is loaded (the world manager's stage is the main field)
static bool in_field(void) {
    if (!g_site.world_mgr) return false;
    uint64_t world = *(uint64_t *)(uintptr_t)g_site.world_mgr;
    return guest_pointer(world, 0x7da) && *(uint8_t *)(uintptr_t)(world + 0x7d9) &&
           *(uint32_t *)(uintptr_t)(world + 0x6b8) == 1;
}

bool blood_moon_request(void) {
    if (framepace_title_ui() || !in_field()) return false;
    atomic_store(&pending, true);
    LOG("[blood-moon] asked for: it starts once play resumes\n");
    return true;
}

bool blood_moon_pending(void) { return atomic_load(&pending); }

// The blood moons the game starts by itself, in the log with their reason (#1762). Its scene update (1.9.0 +0xc3ed94)
// asks for one when a resource heap, Havok's or the actors' has under 5 % left, or when a model's textures have not
// fitted in the texture pool for 60 s (+0x1326ab0; runtime/texture_retry.c). It notes which in a word only its play
// reports read (WHY_*), taken and cleared here. Layouts of 1.9.0, checked by the code that writes the word.
enum {
    WHY_RESOURCES = 1, WHY_HAVOK = 2, WHY_ACTORS = 4, WHY_HEAP_S = 8, WHY_HEAP_L = 0x10, WHY_AUDIO = 0x20,
    WHY_TEXTURES = 0x40, WHY_ASKED = WHY_RESOURCES | WHY_HAVOK | WHY_ACTORS,
};
#define WHY_OWNER 0x1e465b0     // (offsets in main: the object whose +0x28 holds the word, at +8)
#define WHY_CODE 0xc3ee88       // ldr x8, [x0, #0x28]; ldr w9, [x8, #8]; orr w9, w9, #4; str w9, [x8, #8]
#define RESOURCE_MGR 0x1e967b0
static const uint32_t k_why_code[4] = {0xf9401408, 0xb9400909, 0x321e0129, 0xb9000909};

// (what isn't readable reads as 0: the figures are in a crash's report too)
bool control_mem_peek(uint64_t a, void *buf, size_t n);  // runtime/control_mem.c
static uint64_t guest_u64(uint64_t a) { uint64_t v = 0; return control_mem_peek(a, &v, 8) ? v : 0; }
static uint32_t guest_u32(uint64_t a) { uint32_t v = 0; return control_mem_peek(a, &v, 4) ? v : 0; }
static const char *guest_name(uint64_t a, char *b, size_t cap) {  // (a string pointer in guest memory)
    size_t n = 0;
    uint64_t s = guest_u64(a);
    while (n + 1 < cap && control_mem_peek(s + n, b + n, 1) && b[n]) n++;
    b[n] = 0;
    return b;
}

static atomic_bool textures_out;
bool blood_moon_textures_out(void) { return atomic_load(&textures_out); }

static uint32_t take_reason(uint64_t owner) {
    uint64_t status = guest_u64(guest_u64(owner) + 0x28);
    if (!guest_pointer(status, 12) || !(*(uint32_t *)(uintptr_t)(status + 8) & WHY_ASKED)) return 0;
    uint32_t why = __atomic_exchange_n((uint32_t *)(uintptr_t)(status + 8), 0, __ATOMIC_ACQ_REL);
    if (why & WHY_TEXTURES) atomic_store(&textures_out, true);
    return why;
}

// The resource heaps the check watches (a list of them, each with the share that must stay free), then the texture pool
// (most: how many of those left out to name)
static void resource_figures(uint64_t mgr, int most, char *b, size_t cap) {
    size_t n = 0;
    char name[64];
    b[0] = 0;
    if (!guest_pointer(mgr, 0x9c0c48)) return;
    uint64_t head = mgr + 0x9c0928, node = guest_u64(head + 8);
    int32_t off = (int32_t)guest_u32(head + 0x14);
    for (int i = 0; i < 16 && node != head && guest_pointer(node - off, 0x110); i++, node = guest_u64(node + 8)) {
        uint64_t u = node - off, heap = guest_u64(u + 0x20);
        union { uint32_t u; float f; } share = {guest_u32(u + 0x28)};
        if (!heap || share.f <= 0) continue;
        int64_t used = (int64_t)guest_u64(u + 0xa8) + (int32_t)guest_u32(u + 0xbc);
        int k = snprintf(b + n, cap - n, "%s %lld of %u MB, ", guest_name(heap + 0x28, name, sizeof name),
                         (long long)(used >> 20), guest_u32(u + 0xd0) >> 20);
        if (k < 0 || (n += (size_t)k) >= cap) return;
    }
    uint64_t tex = guest_u64(mgr + 0x9c0c40), pool = guest_pointer(tex, 0x130) ? guest_u64(tex + 0x20) : 0;
    if (!guest_pointer(pool, 0x5dc8)) return;
    uint64_t used = guest_u64(pool + 0x5db8), left = guest_u64(pool + 0x5dc0);
    head = tex + 0x118, node = guest_u64(head + 8), off = (int32_t)guest_u32(head + 0x14);
    int out = 0;
    char names[8 * 66] = "";
    size_t len = 0;
    for (int i = 0; i < 5000 && node != head && guest_pointer(node - off, 0x180); i++, node = guest_u64(node + 8)) {
        uint8_t state = 0;  // (2, 5: no room for it in the pool)
        if (!control_mem_peek(node - off + 0x19, &state, 1) || (state != 2 && state != 5) || out++ >= most) continue;
        int k = snprintf(names + len, sizeof names - len, ", %s", guest_name(node - off + 0x168, name, sizeof name));
        if (k > 0 && len + (size_t)k < sizeof names) len += (size_t)k;
    }
    snprintf(b + n, cap - n, "texture pool %llu of %llu MB, %d textures without room%s%s", (unsigned long long)(used >> 20),
             (unsigned long long)((used + left) >> 20), out, out ? ", first " : "", out ? names + 2 : "");
}

// In a crash's report: a model whose textures found no room can bring the game down (#1762)
static bool layout_known(void) {
    return g_site.main_data && !memcmp((const void *)(uintptr_t)(MAIN_BASE + WHY_CODE), k_why_code, sizeof k_why_code);
}
static void crash_note(void) {
    char fig[900];
    if (!layout_known()) return;
    resource_figures(guest_u64(MAIN_BASE + RESOURCE_MGR), 6, fig, sizeof fig);
    if (fig[0]) fprintf(stderr, "the game's memory: %s\n", fig);
}

static void log_reason(void) {
    static uint32_t last;
    static unsigned quiet;
    if (quiet) quiet--;
    if (!layout_known()) return;
    rt_crash_memory_note = crash_note;
    uint32_t why = take_reason(MAIN_BASE + WHY_OWNER);
    // (a heap still low asks again every frame until the moon starts; Cheats > Blood moon now has no reason of its own)
    if (!why || why == WHY_RESOURCES || (why == last && quiet)) return;
    last = why, quiet = 3600;
    char fig[600];
    resource_figures(guest_u64(MAIN_BASE + RESOURCE_MGR), 1, fig, sizeof fig);
    LOG("[blood-moon] the game asks for one by itself, low on memory:%s%s%s%s%s%s (0x%x) | %s\n",
        why & WHY_TEXTURES ? " textures that don't fit for 60 s;" : "", why & WHY_HEAP_S ? " ForResourceS;" : "",
        why & WHY_HEAP_L ? " ForResourceL;" : "", why & WHY_AUDIO ? " Audio;" : "", why & WHY_HAVOK ? " HavokMainHeap;" : "",
        why & WHY_ACTORS ? " the actors' heap;" : "", why, fig);
}

void blood_moon_frame(void) {
    log_reason();
    if (!atomic_load(&pending)) return;
    // (the Cheats tab and the console are open when it is asked for: it waits for them, and for a loading screen or a
    // cutscene, so the game's own check meets it in play)
    if (framepace_title_ui() || framepace_loading_ui() || framepace_paused() || framepace_in_event() ||
        menu_input_captured() || !in_field())
        return;
    atomic_store(&pending, false);
    if (!relief_root && g_site.main_data > MAIN_BASE && g_site.main_data < g_site.main_end)
        relief_root = find_relief_root((const uint32_t *)(uintptr_t)MAIN_BASE,
                                      g_site.main_data - MAIN_BASE, MAIN_BASE, g_site.main_data, g_site.main_end);
    if (!relief_root) { LOG("[blood-moon] the game's relief request was not found in this version\n"); return; }
    uint64_t mgr = *(uint64_t *)(uintptr_t)relief_root;
    if (!guest_pointer(mgr, 0x178)) return;
    // Bit 12 is the one-shot request, consumed by the game's next relief check. An atomic or: the game may change the
    // word's other bits meanwhile.
    __atomic_fetch_or((uint32_t *)(uintptr_t)(mgr + 0x174), 1u << 12, __ATOMIC_SEQ_CST);
    LOG("[blood-moon] handed to the game\n");
}

RT_ON_RESET(blood_moon_reset) {
    atomic_store(&pending, false);
    relief_root = 0;
}
