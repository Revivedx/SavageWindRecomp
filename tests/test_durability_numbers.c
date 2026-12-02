#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#include "../runtime/durability_numbers.c"

GameSites g_site;
const char *g_game_version = "1.9.0";
Settings g_settings = {.item_durability_pct = true};

static uint64_t g_frame = 1;
static uint64_t g_now_ns = 1000000000ull;
uint64_t renderer_present_count(void) { return g_frame; }
uint64_t plat_now_ns(void) { return g_now_ns; }
float output_ui_extra_y(void) { return 0.f; }

static uint64_t g_pouch_items[8];
static uint64_t g_quick_cell;
static const uint64_t FN_POUCH_COUNT = 0x7000100000ull;
static const uint64_t FN_POUCH_ITEM = 0x7000100010ull;
static const uint64_t FN_QUICK_CELL = 0x7000100020ull;

void guest_call(Cpu *c, uint64_t address) {
    if (address == FN_POUCH_COUNT) {
        c->x[0] = 7;
        return;
    }
    if (address == FN_POUCH_ITEM) {
        c->x[0] = c->x[2] < 7 ? g_pouch_items[c->x[2]] : 0;
        return;
    }
    if (address == FN_QUICK_CELL) {
        c->x[0] = g_quick_cell;
        return;
    }
    assert(!"unexpected guest callback");
}

static void init_pane(uint64_t pane, const char *name, float cx, float cy, float w, float h, uint8_t alpha) {
    memset((void *)(uintptr_t)pane, 0, 0x100);
    ST8(pane + 0x58, 1);
    ST8(pane + 0x5a, alpha);
    *(float *)(uintptr_t)(pane + 0x50) = w;
    *(float *)(uintptr_t)(pane + 0x54) = h;
    *(float *)(uintptr_t)(pane + 0x70) = 1.f;
    *(float *)(uintptr_t)(pane + 0x84) = 1.f;
    *(float *)(uintptr_t)(pane + 0x7c) = cx;
    *(float *)(uintptr_t)(pane + 0x8c) = cy;
    snprintf((char *)(uintptr_t)(pane + 0xb8), 24, "%s", name);
    ST64(pane + 0x20, pane + 0x20);
    ST64(pane + 0x28, pane + 0x20);
}

static void link_child(uint64_t parent, uint64_t child) {
    uint64_t head = parent + 0x20;
    uint64_t tail = LD64(head + 8);
    ST64(child + 8, head);
    ST64(child + 16, tail);
    ST64(tail, child + 8);
    ST64(head + 8, child + 8);
}

static void set_screen_state(uint64_t screen, uint8_t s_fe, uint8_t s_ff, uint8_t s_100, uint8_t s_102) {
    ST8(screen + 0xfe, s_fe);
    ST8(screen + 0xff, s_ff);
    ST8(screen + 0x100, s_100);
    ST8(screen + 0x102, s_102);
}

static void draw_pouch_frame(uint64_t pouch, uint64_t btn0, uint64_t btn1) {
    Cpu c = {0};
    c.x[0] = pouch;
    rt_durability_numbers_ui_draw(&c);
    c.x[0] = btn0;
    rt_durability_pane_draw(&c);
    c.x[0] = btn1;
    rt_durability_pane_draw(&c);
}

int main(void) {
    uint64_t base = HEAP_BASE;
#ifdef _WIN32
    assert(VirtualAlloc((void *)(uintptr_t)base, 0x80000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) ==
           (void *)(uintptr_t)base);
#else
    assert(mmap((void *)(uintptr_t)base, 0x80000, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) != MAP_FAILED);
#endif
    uint64_t pause_state = base + 0x100;
    uint64_t mgr_slot = base + 0x200;
    uint64_t mgr = base + 0x300;
    uint64_t screens = base + 0x400;
    uint64_t pouch = base + 0x1000;
    uint64_t pouch_data = base + 0x10000;
    uint64_t modal34 = base + 0x55000;
    uint64_t modal39 = base + 0x56000;
    uint64_t modal3b = base + 0x57000;
    uint64_t card0b = base + 0x58000;
    uint64_t selector = base + 0x59000;
    uint64_t sel_wrapper = base + 0x5d000;
    uint64_t sel_layout = base + 0x5d100;
    uint64_t sel_root = base + 0x5d200;
    uint64_t sel_cut = base + 0x5d300;
    uint64_t sel_icon = base + 0x5d400;
    uint64_t sel_cell = base + 0x5d500;
    uint64_t sel_cell_p = base + 0x5d600;

    uint64_t m39_wrapper = base + 0x5d800, m39_layout = base + 0x5d900, m39_root = base + 0x5da00;
    uint64_t m39_cap = base + 0x5db00, m39_box = base + 0x5dc00, m39_hidden = base + 0x5dd00, m39_htext = base + 0x5de00;
    uint64_t m3b_wrapper = base + 0x60000, m3b_layout = base + 0x60100, m3b_root = base + 0x60200, m3b_box = base + 0x60300;

    uint64_t btn0 = base + 0x5e000, icon0 = base + 0x5e200;
    uint64_t btn1 = base + 0x5e400, icon1 = base + 0x5e600;
    uint64_t item0 = base + 0x5f000, item1 = base + 0x5f200;

    g_site.pause_state = pause_state;
    g_site.screen_mgr = mgr_slot;
    g_site.pouch_page_count = FN_POUCH_COUNT;
    g_site.pouch_page_item = FN_POUCH_ITEM;
    g_site.quick_cell = FN_QUICK_CELL;

    ST64(mgr_slot, mgr);
    ST32(mgr + 0x28, 0x40);
    ST64(mgr + 0x30, screens);
    ST64(screens + 8 * 0x2e, pouch);
    ST64(screens + 8 * 0x34, modal34);
    ST64(screens + 8 * 0x39, modal39);
    ST64(screens + 8 * 0x3b, modal3b);
    ST64(screens + 8 * 0x0b, card0b);
    ST64(screens + 8 * 0x2d, selector);

    ST64(pouch, DURA_POUCH_VTABLE);
    set_screen_state(pouch, 2, 0, 1, 0);
    ST64(pouch + 0x3628, pouch_data);
    ST32(pouch + 0x365c, 0);
    ST32(pouch + 0x3a48, 0);
    ST32(pouch_data + 0x44498, 5);

    ST32(item0 + 0x18, 0);
    ST32(item0 + 0x20, 2200);
    ST32(item1 + 0x18, 0);
    ST32(item1 + 0x20, 1300);
    g_pouch_items[0] = item0;
    g_pouch_items[6] = item1;

    init_pane(btn0, "Pa_Btn_00", -476.f, 97.f, 80.f, 80.f, 255);
    init_pane(icon0, "Pa_Icon_00", -476.f, 97.f, 76.8f, 82.f, 255);
    link_child(btn0, icon0);
    init_pane(btn1, "Pa_Btn_05", -378.f, -1.f, 80.f, 80.f, 255);
    init_pane(icon1, "Pa_Icon_00", -378.f, -1.f, 76.8f, 82.f, 255);
    link_child(btn1, icon1);

    // SystemWindow (0x39) layout tree: P_Capture_00 scrim + W_Base_03 menu box + hidden branch.
    ST64(modal39 + 0x30, m39_wrapper);
    ST64(m39_wrapper + 0x18, m39_root);
    init_pane(m39_root, "RootPane", 0.f, 0.f, 1280.f, 720.f, 255);
    init_pane(m39_cap, "P_Capture_00", 0.f, 0.f, 1280.f, 720.f, 255);
    init_pane(m39_box, "W_Base_03", -280.f, 0.f, 270.f, 220.f, 255);
    init_pane(m39_hidden, "N_InOut_01", 0.f, 0.f, 30.f, 40.f, 0);
    init_pane(m39_htext, "T_Text_00", 0.f, 30.f, 480.f, 100.f, 255);
    link_child(m39_hidden, m39_htext);
    link_child(m39_root, m39_cap);
    link_child(m39_root, m39_box);
    link_child(m39_root, m39_hidden);

    // Recipe popup (0x3b) layout tree: W_Base_03 without scrim.
    ST64(modal3b + 0x30, m3b_wrapper);
    ST64(m3b_wrapper + 0x18, m3b_root);
    init_pane(m3b_root, "RootPane", 0.f, 0.f, 1280.f, 720.f, 255);
    init_pane(m3b_box, "W_Base_03", -280.f, -19.f, 380.f, 500.f, 255);
    link_child(m3b_root, m3b_box);

    durability_numbers_reset();

    // 1. Normal pouch grid draws both durability numbers unoccluded and undimmed.
    ST32(pause_state, 2);
    draw_pouch_frame(pouch, btn0, btn1);
    DurabilitySnapshot snap;
    assert(durability_numbers_read(&snap));
    assert(snap.kind == DURA_KIND_POUCH && snap.count == 2);
    assert(snap.occlude_count == 0 && snap.text_alpha == 255);
    assert(snap.cells[0].points == 2200 && snap.cells[1].points == 1300);

    // 2. Item action menu (0x39) opens: outer cells stay published, W_Base_03 occlusion rect is recorded
    // (hidden N_InOut_01 is ignored), and text_alpha is dimmed to match P_Capture_00.
    uint8_t phases[] = {1, 2, 3};
    for (size_t i = 0; i < sizeof phases; i++) {
        g_frame++;
        set_screen_state(modal39, phases[i], 0, 1, 0);
        draw_pouch_frame(pouch, btn0, btn1);
        assert(durability_numbers_read(&snap));
        assert(snap.count == 2);
        assert(snap.occlude_count == 1);
        assert(fabsf(snap.occlude[0][0] - (-415.f)) < 0.1f && fabsf(snap.occlude[0][2] - (-145.f)) < 0.1f);
        assert(snap.text_alpha == 140);
    }

    // 3. When 0x39 stops drawing (+0xff=2), occlusions and dim clear immediately on the next frame.
    g_frame++;
    set_screen_state(modal39, 1, 2, 1, 0);
    draw_pouch_frame(pouch, btn0, btn1);
    assert(durability_numbers_read(&snap) && snap.count == 2);
    assert(snap.occlude_count == 0 && snap.text_alpha == 255);

    // 4. Recipe popup (0x3b) records its W_Base_03 occlusion rect without scrim dimming.
    g_frame++;
    set_screen_state(modal3b, 2, 0, 1, 0);
    draw_pouch_frame(pouch, btn0, btn1);
    assert(durability_numbers_read(&snap) && snap.count == 2);
    assert(snap.occlude_count == 1 && snap.text_alpha == 255);
    assert(fabsf(snap.occlude[0][0] - (-470.f)) < 0.1f && fabsf(snap.occlude[0][2] - (-90.f)) < 0.1f);
    set_screen_state(modal3b, 0, 0, 0, 0);

    // 5. Full-screen modal (e.g. 0x34 OptionWindow) hides all pouch numbers.
    g_frame++;
    set_screen_state(modal34, 2, 0, 1, 0);
    draw_pouch_frame(pouch, btn0, btn1);
    assert(!durability_numbers_read(&snap));
    set_screen_state(modal34, 0, 0, 0, 0);

    // 6. Pouch closing (+0xfe=3) clears g_page_points so trailing pane draws do not leak numbers.
    g_frame++;
    draw_pouch_frame(pouch, btn0, btn1);
    assert(durability_numbers_read(&snap) && snap.count == 2);
    g_frame++;
    set_screen_state(pouch, 3, 0, 1, 0);
    draw_pouch_frame(pouch, btn0, btn1);
    assert(!durability_numbers_read(&snap));

    // 7. Quick selector resolves Pa_IconNow_00 via cell + 0x08 when cell + 0x10 is null (real MainShortCut_00
    // layout, including an unequip -1 slot at index 0), as well as when cell + 0x10 is populated, and hides
    // numbers while its item card (0x0b) is opening, open, or closing.
    set_screen_state(pouch, 0, 0, 0, 0);
    ST32(pause_state, 4);
    ST64(selector, DURA_SELECTOR_VTABLE);
    ST64(selector + 0x37a8, base + 0x5d700);
    ST32(selector + 0x3880, 1);
    ST32(selector + 0x3884, (uint32_t)-1);
    ST32(selector + 0x3888, 0);
    ST64(selector + 0x37c8, item0);
    ST8(selector + 0x38e4, 0);
    ST64(selector + 0x30, sel_wrapper);
    ST64(sel_wrapper + 0x18, sel_root);
    init_pane(sel_root, "RootPane", 0.f, 0.f, 1280.f, 720.f, 255);
    init_pane(sel_cut, "N_Cut_00", 0.f, 98.f, 632.f, 148.f, 255);
    link_child(sel_root, sel_cut);
    init_pane(sel_icon, "Pa_IconNow_00", 0.f, 96.f, 76.8f, 82.f, 255);
    ST64(sel_cell, 0);
    ST64(sel_cell + 0x08, sel_layout);
    ST64(sel_cell + 0x10, 0);
    ST64(sel_layout + 0x18, sel_icon);
    g_quick_cell = sel_cell;

    g_frame++;
    set_screen_state(card0b, 0, 0, 0, 0);
    Cpu sc = {0};
    sc.x[0] = selector;
    rt_durability_numbers_ui_draw(&sc);
    assert(durability_numbers_read(&snap) && snap.kind == DURA_KIND_SELECTOR && snap.count == 1);
    assert(snap.cells[0].points == 2200);

    // Also keep the AnimButton (cell + 0x10) fallback working when cell + 0x08 is null.
    ST64(sel_cell + 0x08, 0);
    ST64(sel_cell + 0x10, sel_cell_p);
    ST64(sel_cell_p + 0x18, sel_layout);
    ST64(sel_cell_p + 0x20, sel_layout);
    g_frame++;
    rt_durability_numbers_ui_draw(&sc);
    assert(durability_numbers_read(&snap) && snap.kind == DURA_KIND_SELECTOR && snap.count == 1);

    g_frame++;
    set_screen_state(card0b, 1, 0, 1, 0);
    rt_durability_numbers_ui_draw(&sc);
    assert(!durability_numbers_read(&snap));

    // 8. Live quick selector: uncalculated matrices at ui_draw resolve via Pane::Draw (N_Cut_00 + Pa_IconNow_00)
    // and another screen drawing on the same frame does not wipe the selector snapshot.
    set_screen_state(card0b, 0, 0, 0, 0);
    g_frame++;
    *(float *)(uintptr_t)(sel_cut + 0x70) = 0.f;
    *(float *)(uintptr_t)(sel_cut + 0x84) = 0.f;
    *(float *)(uintptr_t)(sel_icon + 0x70) = 0.f;
    *(float *)(uintptr_t)(sel_icon + 0x84) = 0.f;
    rt_durability_numbers_ui_draw(&sc);
    assert(!durability_numbers_read(&snap));
    init_pane(sel_cut, "N_Cut_00", 0.f, 2.f, 632.f, 148.f, 255);
    init_pane(sel_icon, "Pa_IconNow_00", 120.f, 2.f, 76.8f, 82.f, 255);
    link_child(sel_cut, sel_icon);
    Cpu pc = {0};
    pc.x[0] = sel_cut;
    rt_durability_pane_draw(&pc);
    pc.x[0] = sel_icon;
    rt_durability_pane_draw(&pc);
    uint64_t hud_screen = base + 0x38000;
    ST64(hud_screen, 0x7001111111ull);
    Cpu hc = {0};
    hc.x[0] = hud_screen;
    rt_durability_numbers_ui_draw(&hc);
    assert(durability_numbers_read(&snap));
    assert(snap.kind == DURA_KIND_SELECTOR && snap.count == 1 && snap.cells[0].points == 2200);
    assert(fabsf(snap.cells[0].x0 - 81.6f) < 0.2f && fabsf(snap.cells[0].x1 - 158.4f) < 0.2f);
    assert(fabsf(snap.clip[0] - (-316.f)) < 0.2f && fabsf(snap.clip[2] - 316.f) < 0.2f);

    // 9. When another screen draws first on the next frame, selector repopulates on its draw, and closing (pause_state=0) clears at once.
    g_frame++;
    rt_durability_numbers_ui_draw(&hc);
    assert(!durability_numbers_read(&snap));
    init_pane(sel_icon, "Pa_IconNow_00", 200.f, 2.f, 76.8f, 82.f, 255);
    rt_durability_numbers_ui_draw(&sc);
    pc.x[0] = sel_cut;
    rt_durability_pane_draw(&pc);
    pc.x[0] = sel_icon;
    rt_durability_pane_draw(&pc);
    assert(durability_numbers_read(&snap));
    assert(snap.kind == DURA_KIND_SELECTOR && snap.count == 1);
    assert(fabsf(snap.cells[0].x0 - 161.6f) < 0.2f);
    g_frame++;
    ST32(pause_state, 0);
    rt_durability_numbers_ui_draw(&hc);
    assert(!durability_numbers_read(&snap));

    puts("PASS: popup occlusion, scrim dim, modal gating, closing clear, and selector icon/pane gating");
    return 0;
}
