#include <assert.h>
#include <stdio.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#include "../runtime/ui_layout.c"
#include "../runtime/nvn/cmdbuf.c"
#include "../runtime/nvn/hud_scale.h"

GameSites g_site;
const char *g_game_version = "1.9.0";
Settings g_settings = {.hud_edges = true, .hud_size = 100};
int g_opt[OPT_COUNT];
void kmutex_lock(KMutex *m) { assert(!pthread_mutex_lock(&m->pm)); }
void kmutex_unlock(KMutex *m) { assert(!pthread_mutex_unlock(&m->pm)); }
uint64_t framepace_game_frame(void) { return 0; }
uint64_t renderer_present_count(void) { return 1; }
uint32_t kernel_current_thread_handle(void) { return 1; }
uint64_t plat_now_ns(void) { return 1; }
uint64_t rt_log_bytes;  // (rt.h's LOG: runtime/dispatch.c)
void rt_log_capped(void) {}
float output_window_shape(void) { return 1; }  // (16:9: the scope's frame check stays off)
bool nvn_timeline(void) { return false; }
void rt_fatal(const char *fmt, ...) { (void)fmt; abort(); }
void guest_call(Cpu *c, uint64_t address) { (void)c; (void)address; assert(!"unexpected guest callback"); }
void nvn_sync_in_list(uint64_t guest) { (void)guest; }
NvnTexture *nvn_texture_host(uint64_t guest) { (void)guest; return NULL; }
void rt_quick_replace_ui_draw(Cpu *c, void (*native)(Cpu *)) { native(c); }
bool rt_korok_selected(Cpu *c) { (void)c; return false; }
bool rt_korok_map_label(Cpu *c, uint64_t root, bool koroks) { (void)c; (void)root; (void)koroks; return false; }
static uint64_t numbers_screen; static unsigned numbers_draws, *numbers_calls;
void inventory_durability_drawn(Cpu *c, uint64_t screen) { (void)c; numbers_screen = screen; numbers_draws = *numbers_calls; }

static bool pause_menu;
bool framepace_menu_ui(void) { return pause_menu; }
bool framepace_title_ui(void) { return false; }
static bool map_up;
bool framepace_map_ui(void) { return map_up; }
static unsigned calls;
static void native_draw(Cpu *c) { calls++; c->x[5] = 123; }

static void native_pane(Cpu *c) {
    if (rt_ui_layout_pane_draw(c, native_pane)) return;
    calls++; c->x[5] = 456;
}

static Cpu *status_part;
static void native_status_layout(Cpu *c) { (void)c; assert(rt_ui_layout_pane_draw(status_part, native_pane)); }

// A pane tree drawn as ui2d does: each pane's draw enters the gate, then draws its children (+0x20 list head, +0x28
// first link, links 8 bytes into each child, +8 in a link the next)
static void native_tree_pane(Cpu *c) {
    if (rt_ui_layout_pane_draw(c, native_tree_pane)) return;
    calls++;
    uint64_t head = c->x[0] + 0x20;
    for (uint64_t link = LD64(c->x[0] + 0x28); link && link != head; link = LD64(link + 8)) {
        Cpu child = *c; child.x[0] = link - 8;
        native_tree_pane(&child);
    }
}
static Cpu *tree_root;
static void native_tree_layout(Cpu *c) { (void)c; native_tree_pane(tree_root); }
static void tree_pane(uint64_t pane, const char *name, float x, uint64_t first_child, uint64_t next) {
    memcpy((void *)(uintptr_t)(pane + 0xb8), name, strlen(name) + 1);
    memcpy((void *)(uintptr_t)(pane + 0x7c), &x, 4);
    ST8(pane + 0x58, 1);
    ST64(pane + 0x28, first_child ? first_child + 8 : pane + 0x20);
    ST64(pane + 0x10, next);
}

static CmdRec *rec_at(uint64_t at) {
    CmdRec *r = (CmdRec *)(uintptr_t)at;
    return r->op == CMD_JUMP ? (CmdRec *)(uintptr_t)r->x[0] : r;
}

static unsigned scope_at(uint64_t at) {
    CmdRec *r = (CmdRec *)(uintptr_t)at;
    if (r->op == CMD_JUMP) r = (CmdRec *)(uintptr_t)r->x[0];
    assert(r->op == CMD_UI_SCOPE);
    return r->x[0];
}

// The scope record after r (the panes' own offsets between them left out: NVN_UI_PANE_X)
static CmdRec *next_scope(CmdRec *r) {
    do r = rec_at((uint64_t)(uintptr_t)r + r->size);
    while (r->op == CMD_UI_SCOPE && (r->x[0] & ~1ull) == NVN_UI_PANE_X);
    return r;
}

int main(void) {
    // Unsupported versions and disabled options must not inspect version-specific guest fields.
    Cpu unsupported = {0};g_site.screen_mgr=1;g_game_version="unknown";
    assert(!ui_layout_begin(&unsupported));
    g_game_version="1.9.0";g_settings.hud_edges=false;
    assert(!ui_layout_begin(&unsupported));
    g_site.screen_mgr=0;g_settings.hud_edges=true;
    float crop[27] = {0};crop[23] = 1.8359375f;crop[24] = .440625f;crop[25] = .17777778f;
    assert(hud_capture_crop(crop, .9f, -.1f));
    assert(fabsf((.5f+crop[23]*crop[25])*800-675)<.001f);
    assert(fabsf(crop[25]-.16f)<.00001f);
    crop[22]=.3f;crop[23]=1.1f;crop[25]=.2f;crop[26]=.6f;
    float u0=.5f+crop[24]*(cosf(crop[26])*crop[22]-sinf(crop[26])*crop[23]);
    float v0=.5f+crop[25]*(sinf(crop[26])*crop[22]+cosf(crop[26])*crop[23]);
    assert(hud_capture_crop(crop,.9f,-.1f));
    float u1=.5f+crop[24]*(cosf(crop[26])*crop[22]-sinf(crop[26])*crop[23]);
    float v1=.5f+crop[25]*(sinf(crop[26])*crop[22]+cosf(crop[26])*crop[23]);
    assert(fabsf(u1-u0)<1e-6f&&fabsf(v1-(.5f+.9f*(v0-.5f)+.05f))<1e-6f);
    crop[25]=0;assert(!hud_capture_crop(crop,.9f,-.1f));
    uint64_t base = HEAP_BASE;
#ifdef _WIN32
    assert(VirtualAlloc((void *)(uintptr_t)base, 0x10000, MEM_RESERVE|MEM_COMMIT, PAGE_READWRITE) == (void *)(uintptr_t)base);
#else
    assert(mmap((void *)(uintptr_t)base, 0x10000, PROT_READ|PROT_WRITE,
                MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE, -1, 0) != MAP_FAILED);
#endif
    uint64_t manager = base + 0x100, slots = base + 0x200, screen = base + 0x1000;
    uint64_t context = base + 0x2000, wrapper = base + 0x3000, commands = base + 0x4000;
    g_site.screen_mgr = base;
    ST64(base, manager); ST32(manager+0x28, 99); ST64(manager+0x30, slots);
    ST64(slots+8*0x25, screen); ST64(context+0x20, wrapper);
    ST64(wrapper+8, 0x11); ST64(wrapper+0xb8, commands);
    Cpu c = {0}; c.x[0] = screen; c.x[1] = context;
    // Inactive layouts must return before touching an unusable render context.
    c.x[1] = 0; assert(!ui_layout_begin(&c));
    numbers_calls = &calls;
    rt_ui_layout_draw(&c, native_draw); assert(calls == 1); calls = 0;
    assert(numbers_screen == screen && numbers_draws == 1);  // (the durability numbers go on after the screen's tiles)
    ST8(screen+0x100, 1); ST8(screen+0xfe, 2); c.x[1] = context;
    for (unsigned i = 0; i < 4; i++) {
        ST8(screen+0x100, i == 0 ? 0 : 1); ST8(screen+0x102, i == 1);
        ST8(screen+0xfe, i == 2 ? 0 : 3); ST8(screen+0xff, i == 3 ? 2 : 0);
        c.x[1] = 0; assert(!ui_layout_begin(&c));
    }
    ST8(screen+0x100, 1); ST8(screen+0x102, 0); ST8(screen+0xfe, 3); ST8(screen+0xff, 0);
    c.x[1] = context;
    ST64(commands, 0x11); // the previously crashing non-NVN object is rejected without dereference
    assert(!ui_layout_begin(&c));
    Cpu init = {0}; init.x[0] = commands; hle_nvnCommandBufferInitialize(&init);
    assert(!ui_layout_begin(&c)); // initialized but not recording
    cb_of(commands)->recording = true;
    assert(!ui_layout_begin(&c)); // no initial host storage; must not call the guest allocator
    cb_of(commands)->recording = false;
    init.x[0] = commands; hle_nvnCommandBufferBeginRecording(&init);
    NvnCmdBuf *cb = cb_of(commands);
    cb->gused = cb->gsize + 16; cb->callback = 123;
    uint64_t guest_used = cb->gused;
    Cpu original = c; rt_ui_layout_draw(&c, native_draw);
    original.x[5] = 123;
    assert(!memcmp(&c, &original, sizeof c) && calls == 1 && cb->gused == guest_used);
    CmdRec *begin = (CmdRec *)(uintptr_t)(cb->start + sizeof(CmdRec));
    CmdRec *end = (CmdRec *)((char *)begin + begin->size);
    assert(begin->op == CMD_UI_SCOPE && begin->x[0] == UI_LAYOUT_HUD);
    assert(end->op == CMD_UI_SCOPE && end->x[0] == UI_LAYOUT_NONE);
    // MainScreen3D and the Master Cycle's fuel gauge (EnergyMeterDLC_00) use the same stable HUD policy as the flat HUD.
    ST64(slots+8*0x25, 0); ST64(slots+8*0x2, screen);
    uint64_t at = cb->mem + cb->used;
    rt_ui_layout_draw(&c, native_draw);
    assert(scope_at(at) == UI_LAYOUT_HUD);
    ST64(slots+8*0x2, 0); ST64(slots+8*0x6, screen);
    at = cb->mem + cb->used; rt_ui_layout_draw(&c, native_draw);
    assert(scope_at(at) == UI_LAYOUT_HUD);
    ST64(slots+8*0x6, 0); ST64(slots+8*0x2a, screen);
    for (unsigned paused = 0; paused < 2; paused++) {
        pause_menu = paused; at = cb->mem + cb->used;
        rt_ui_layout_draw(&c, native_draw);
        assert(scope_at(at) == (paused ? UI_LAYOUT_MENU : UI_LAYOUT_HUD));
    }
    // Native MiniMap endpoints, not the global pause state, choose the presentation.
    uint64_t animation = base + 0x6000, resource = base + 0x7000;
    ST64(screen+0x3640, animation); ST64(animation+0x18, resource); ST16(resource+8, 1);
    float map_frame = 0; memcpy((void *)(uintptr_t)(animation+0x20), &map_frame, 4);
    pause_menu = false; assert(ui_layout_map_mode(screen) == 1);
    at = cb->mem + cb->used; rt_ui_layout_draw(&c, native_draw); assert(scope_at(at) == UI_LAYOUT_MENU);
    map_frame = 1; memcpy((void *)(uintptr_t)(animation+0x20), &map_frame, 4);
    pause_menu = true; assert(ui_layout_map_mode(screen) == 0);
    at = cb->mem + cb->used; rt_ui_layout_draw(&c, native_draw); assert(scope_at(at) == UI_LAYOUT_HUD);
    map_frame = NAN; memcpy((void *)(uintptr_t)(animation+0x20), &map_frame, 4);
    assert(ui_layout_map_mode(screen) == -1);
    ST64(animation+0x18, GUEST_HI-4); assert(ui_layout_map_mode(screen) == -1);
    ST64(screen+0x3640, 0); assert(ui_layout_map_mode(screen) == -1);
    ST64(slots+8*0x2a, 0);
    // Quest notifications, the controls row while riding (SousaGuide_00), item cards, complete quick selectors and the resting
    // clock (Time_00) retain native geometry.
    const unsigned native_slots[] = {0xb, 0xd, 0x1c, 0x27, 0x2d};
    for (unsigned i = 0; i < sizeof native_slots / sizeof native_slots[0]; i++) {
        ST64(slots+8*native_slots[i], screen); at = cb->mem + cb->used;
        rt_ui_layout_draw(&c, native_draw); assert(scope_at(at) == UI_LAYOUT_DIALOGUE);
        ST64(slots+8*native_slots[i], 0);
    }
    // So do the shops' screens, their selection box and the windows, each a panel over the middle of the screen (#1552), but
    // not while the pause menu is up: its pages are the renderer's.
    pause_menu = false;
    const unsigned whole_slots[] = {0x4, 0x9, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x30, 0x33, 0x36, 0x39, 0x44};
    for (unsigned i = 0; i < sizeof whole_slots / sizeof whole_slots[0]; i++) {
        ST64(slots+8*whole_slots[i], screen); at = cb->mem + cb->used;
        rt_ui_layout_draw(&c, native_draw); assert(scope_at(at) == UI_LAYOUT_DIALOGUE);
        pause_menu = true; assert(!ui_layout_begin(&c)); pause_menu = false;
        ST64(slots+8*whole_slots[i], 0);
    }
    // The band drawn over the ends of the list to sell from keeps its 16:9 place in its own scope, and so does the one of
    // the list to buy from (#1551); in the shops' screens only.
    {
        uint64_t mask = base + 0xe500, mask_wrapper = base + 0xe700, list_name = base + 0xe800;
        strcpy((char *)(uintptr_t)(mask + 0xb8), "P_CaptureMask_00"); ST64(mask_wrapper + 0xb0, commands);
        strcpy((char *)(uintptr_t)list_name, "ShopBtnList20_00"); ST64(screen + 0xd0, list_name);
        Cpu mask_cpu = {0}; mask_cpu.x[0] = mask; mask_cpu.x[2] = mask_wrapper; status_part = &mask_cpu;
        ST64(slots+8*0x14, screen);
        unsigned before = calls; at = cb->mem + cb->used;
        rt_ui_layout_draw(&c, native_status_layout); assert(calls == before + 1);
        CmdRec *m = rec_at(at); assert(m->x[0] == UI_LAYOUT_DIALOGUE);
        m = next_scope(m); assert(m->op == CMD_UI_SCOPE && m->x[0] == (UI_LAYOUT_DIALOGUE | HUD_LIST_MASK));
        m = next_scope(m); assert(m->op == CMD_UI_SCOPE && m->x[0] == UI_LAYOUT_NONE);
        strcpy((char *)(uintptr_t)list_name, "ShopBtnList5_00");
        layout_kind = UI_LAYOUT_DIALOGUE; layout_screen = screen;
        at = cb->mem + cb->used; assert(rt_ui_layout_pane_draw(&mask_cpu, native_pane));
        assert(scope_at(at) == (UI_LAYOUT_DIALOGUE | HUD_LIST_MASK));
        // The row of buttons under the shopkeeper's words goes with the conversation; a price in the list, named the same, stays.
        strcpy((char *)(uintptr_t)(mask + 0xb8), "N_Align_00");
        assert(!rt_ui_layout_pane_draw(&mask_cpu, native_pane));
        *(float *)(uintptr_t)(mask + 0x70 + 7 * 4) = -300;
        at = cb->mem + cb->used; assert(rt_ui_layout_pane_draw(&mask_cpu, native_pane));
        assert(scope_at(at) == UI_LAYOUT_TALK);
        strcpy((char *)(uintptr_t)list_name, "SystemWindow_00"); assert(!rt_ui_layout_pane_draw(&mask_cpu, native_pane));
        layout_kind = UI_LAYOUT_NONE; layout_screen = 0;
        ST64(slots+8*0x14, 0); ST64(screen + 0xd0, 0);
    }
    // The counters, the notes and the like go by zones as before (no scope), and so do the pause pages as they fade out.
    const unsigned zone_slots[] = {0x5, 0x8, 0xa, 0x18, 0x19, 0x1b, 0x26, 0x28, 0x29, 0x2c, 0x2e, 0x2f, 0x53, 0x54};
    for (unsigned i = 0; i < sizeof zone_slots / sizeof zone_slots[0]; i++) {
        ST64(slots+8*zone_slots[i], screen); assert(!ui_layout_begin(&c)); ST64(slots+8*zone_slots[i], 0);
    }
    // Over the map the menus' selection box keeps its place; on the pause pages it stays the renderer's, as the map's frame does.
    {
        uint64_t screen_name = base + 0xe800;
        ST64(slots+8*0x44, screen); ST64(screen + 0xd0, screen_name);
        strcpy((char *)(uintptr_t)screen_name, "BoxCursorTV");
        pause_menu = true; assert(!ui_layout_begin(&c));
        map_up = true; at = cb->mem + cb->used; rt_ui_layout_draw(&c, native_draw);
        assert(scope_at(at) == UI_LAYOUT_DIALOGUE);
        strcpy((char *)(uintptr_t)screen_name, "AppHome_00"); assert(!ui_layout_begin(&c));
        pause_menu = map_up = false; ST64(slots+8*0x44, 0); ST64(screen + 0xd0, 0);
    }
    // A shrine's trial and name share the top's anchor, but aren't HUD: what hides the HUD leaves the monk's words there.
    {
        uint64_t screen_name = base + 0xe800;
        ST64(slots+8*0x24, screen); ST64(screen + 0xd0, screen_name);
        strcpy((char *)(uintptr_t)screen_name, "MainDungeon_00");
        at = cb->mem + cb->used; rt_ui_layout_draw(&c, native_draw);
        assert(scope_at(at) == hud_group_kind(UI_LAYOUT_NONE, 0, 1));
        ST64(slots+8*0x24, 0); ST64(screen + 0xd0, 0);
    }
    ST64(slots+8*0x4a, screen);
    at = cb->mem + cb->used; rt_ui_layout_draw(&c, native_draw);
    assert(scope_at(at) == UI_LAYOUT_TALK);
    // The quest title is a part inside MainScreen, not the separate ChallengeWin screen.
    uint64_t pane = base + 0x8000, pane_wrapper = base + 0x9000, controller = base + 0xa000;
    ST64(slots+8*0x25, screen); ST64(screen+0x3cc0, controller);
    memcpy((void *)(uintptr_t)(pane+0xb8), "Pa_QuestName_00", sizeof "Pa_QuestName_00");
    ST64(pane+0xf0, controller); ST64(pane_wrapper+0xb0, commands);
    Cpu part = {0}; part.x[0] = pane; part.x[2] = pane_wrapper;
    assert(nvn_ui_scope(commands, UI_LAYOUT_HUD));
    unsigned previous_calls = calls; Cpu expected = part; expected.x[5] = 456;
    at = cb->mem + cb->used;
    assert(rt_ui_layout_pane_draw(&part, native_pane));
    assert(calls == previous_calls+1 && !memcmp(&part, &expected, sizeof part));
    CmdRec *part_begin = (CmdRec *)(uintptr_t)at;
    if (part_begin->op == CMD_JUMP) part_begin = (CmdRec *)(uintptr_t)part_begin->x[0];
    CmdRec *part_end = (CmdRec *)((char *)part_begin+part_begin->size);
    assert(part_begin->op == CMD_UI_SCOPE && part_begin->x[0] == UI_LAYOUT_DIALOGUE);
    assert(part_end->op == CMD_UI_SCOPE && part_end->x[0] == UI_LAYOUT_NONE);
    assert(rt_ui_layout_pane_draw(&part, native_pane) && calls == previous_calls+2);
    ST64(pane+0xf0, controller+8); assert(!rt_ui_layout_pane_draw(&part, native_pane));
    ST64(pane+0xf0, controller); part.x[2] = 0; assert(!rt_ui_layout_pane_draw(&part, native_pane));
    assert(nvn_ui_scope(commands, UI_LAYOUT_NONE));
    // The champions' abilities are drawn row by row in the HUD layout, all with the hearts' anchor (#913).
    uint64_t status = base + 0xb000;
    memcpy((void *)(uintptr_t)(status+0xb8), "Pa_SinJu_02", sizeof "Pa_SinJu_02");
    Cpu status_cpu = {0}; status_cpu.x[0] = status; status_cpu.x[2] = pane_wrapper; status_part = &status_cpu;
    assert(!rt_ui_layout_pane_draw(&status_cpu, native_pane));  // (outside a HUD layout's draw)
    ST64(slots+8*0x4a, 0);
    previous_calls = calls; at = cb->mem + cb->used;
    rt_ui_layout_draw(&c, native_status_layout);
    assert(calls == previous_calls+1 && status_cpu.x[5] == 456);
    CmdRec *r = rec_at(at);
    assert(r->op == CMD_UI_SCOPE && r->x[0] == UI_LAYOUT_HUD);
    r = rec_at((uint64_t)(uintptr_t)r + r->size);
    assert(r->op == CMD_UI_SCOPE && r->x[0] == hud_group_kind(UI_LAYOUT_HUD, -1, 1));
    r = rec_at((uint64_t)(uintptr_t)r + r->size); assert(r->op == CMD_UI_SCOPE && r->x[0] == UI_LAYOUT_NONE);
    r = rec_at((uint64_t)(uintptr_t)r + r->size); assert(r->op == CMD_UI_SCOPE && r->x[0] == UI_LAYOUT_NONE);
    assert(!layout_kind);
    memcpy((void *)(uintptr_t)(status+0xb8), "Pa_SinJu_04", sizeof "Pa_SinJu_04");
    assert(!rt_ui_layout_pane_draw(&status_cpu, native_pane));
    // The quick selectors' D-pad guide is drawn as HUD with the same anchor (#903); in another native screen it stays.
    memcpy((void *)(uintptr_t)(status+0xb8), "N_MainAll_00", sizeof "N_MainAll_00");
    ST64(slots+8*0x25, 0); ST64(slots+8*0x2d, screen);
    at = cb->mem + cb->used; rt_ui_layout_draw(&c, native_status_layout);
    r = rec_at(at); assert(r->op == CMD_UI_SCOPE && r->x[0] == UI_LAYOUT_DIALOGUE);
    r = rec_at((uint64_t)(uintptr_t)r + r->size);
    assert(r->op == CMD_UI_SCOPE && r->x[0] == hud_group_kind(UI_LAYOUT_HUD, -1, 1));
    ST64(slots+8*0x2d, 0); ST64(slots+8*0x27, screen);
    at = cb->mem + cb->used; layout_kind = UI_LAYOUT_NONE;
    assert(ui_layout_begin(&c) && layout_kind == UI_LAYOUT_DIALOGUE);
    assert(!rt_ui_layout_pane_draw(&status_cpu, native_pane));
    ui_layout_end(&c, commands); layout_kind = UI_LAYOUT_NONE; layout_screen = 0;
    ST64(slots+8*0x27, 0); ST64(slots+8*0x25, screen);
    // The minimap's static in a sandstorm goes whole with the minimap, whatever its panes' size (#1839); the full map's
    // stays in its layout, and with the HUD where the game puts it nothing is marked.
    memcpy((void *)(uintptr_t)(status+0xb8), "N_Sunaarashi_00", sizeof "N_Sunaarashi_00");
    layout_kind = UI_LAYOUT_HUD; layout_is_minimap = true;
    at = cb->mem + cb->used; previous_calls = calls;
    assert(rt_ui_layout_pane_draw(&status_cpu, native_pane) && calls == previous_calls+1);
    r = rec_at(at); assert(r->op == CMD_UI_SCOPE && r->x[0] == hud_group_kind(UI_LAYOUT_HUD, 1, -1));
    r = rec_at((uint64_t)(uintptr_t)r + r->size); assert(r->op == CMD_UI_SCOPE && r->x[0] == UI_LAYOUT_NONE);
    layout_is_minimap = false; assert(!rt_ui_layout_pane_draw(&status_cpu, native_pane));
    layout_is_minimap = true;
    {
        bool edges = g_settings.hud_edges, dynamic = g_settings.dynamic_hud; int hud = g_settings.hud_size;
        g_settings.hud_edges = g_settings.dynamic_hud = false; g_settings.hud_size = 100;
        assert(!rt_ui_layout_pane_draw(&status_cpu, native_pane));
        g_settings.hud_edges = edges; g_settings.dynamic_hud = dynamic; g_settings.hud_size = hud;
    }
    layout_is_minimap = false; layout_kind = UI_LAYOUT_NONE;
    // Nested cached lists restore the executing owner, including bounded overflow.
    HudScope scope = {0};
    hud_scope_enter(&scope, UI_LAYOUT_HUD); hud_scope_enter(&scope, UI_LAYOUT_DIALOGUE);
    assert(scope.kind == UI_LAYOUT_DIALOGUE);
    hud_scope_leave(&scope); assert(scope.kind == UI_LAYOUT_HUD);
    // A part kept whole carries its layout's kind and its anchor
    hud_scope_enter(&scope, hud_group_kind(UI_LAYOUT_HUD, -1, 1));
    assert((scope.kind & HUD_KIND_MASK) == UI_LAYOUT_HUD && (scope.kind & HUD_GROUP));
    assert(hud_group_ax(scope.kind) == -1 && hud_group_ay(scope.kind) == 1);
    hud_scope_leave(&scope); assert(scope.kind == UI_LAYOUT_HUD);
    // A speech bubble's panes: only what isn't the speaker's point is their own offset (the game moves the bubble's pane to
    // the point, plus up to 20 for a near speaker, its scale 0.95). Taken whole the bubble wasn't widened at all (#1479)
    {
        uint64_t root = base + 0x9300, bubble = base + 0x9500, text = base + 0x9700;
        memset((void *)(uintptr_t)root, 0, 0x600);
        ST64(bubble + 0x18, root); ST64(text + 0x18, bubble);
        const float size[2] = {0.95f, 0.75f}, right[2] = {20, 0};
        for (int i = 0; i < 2; i++) {
            float *b = (float *)(uintptr_t)bubble, *t = (float *)(uintptr_t)text;
            b[0x30 / 4] = b[0x7c / 4] = -400 + right[i], b[0x34 / 4] = b[0x8c / 4] = 120;
            b[0x48 / 4] = size[i];
            t[0x30 / 4] = 10, t[0x34 / 4] = -8;
            t[0x7c / 4] = b[0x7c / 4] + 10 * size[i], t[0x8c / 4] = 120 - 8 * size[i];
            float x = t[0x7c / 4], y = t[0x8c / 4];
            ui_bubble_offset(text, &x, &y);
            assert(fabsf(x - (right[i] + 10 * size[i])) < 0.001f && fabsf(y + 8 * size[i]) < 0.001f);
            x = b[0x7c / 4], y = b[0x8c / 4];
            ui_bubble_offset(bubble, &x, &y);
            assert(fabsf(x - right[i]) < 0.001f && fabsf(y) < 0.001f);
        }
    }
    // MainScreen3D_00 carries HUD_MARKERS, and HUD_WORLD_3D when wide_view is active
    {
        uint64_t screen3d = base + 0x900, name3d = base + 0xa80;
        memcpy((void *)(uintptr_t)name3d, "MainScreen3D_00", 16);
        ST64(slots + 8 * 0x2, screen3d);
        ST64(screen3d + 0xd0, name3d);
        memset((void *)(uintptr_t)(screen3d + 0xfe), 0, 8);
        *(uint8_t *)(uintptr_t)(screen3d + 0xfe) = 2;
        *(uint8_t *)(uintptr_t)(screen3d + 0x100) = 1;
        g_settings.wide_view = true;
        Cpu c3d = c; c3d.x[0] = screen3d;
        at = cb->mem + cb->used; rt_ui_layout_draw(&c3d, native_draw);
        assert(scope_at(at) == (UI_LAYOUT_HUD | HUD_MARKERS | HUD_WORLD_3D));
        g_settings.wide_view = false;
        // Mirrored world: each of the root's children (a marker over the world) is drawn in a HUD_MIRROR scope with its
        // x in layout units; the panes under it are drawn in it, a hidden marker not at all. A group at the root's
        // place (one child per enemy or NPC) is no marker: each of its children is.
        uint64_t layout = base + 0xc000, root = base + 0xc100, m1 = base + 0xc300, m1_child = base + 0xc500;
        uint64_t m2 = base + 0xc700, m3 = base + 0xc900, tree_wrapper = base + 0xcb00;
        uint64_t group = base + 0xcd00, g1 = base + 0xcf00, g2 = base + 0xd100;
        ST64(screen3d + 0x30, layout); ST64(layout + 0x18, root); ST64(tree_wrapper + 0xb0, commands);
        tree_pane(root, "RootPane", 0, m1, 0);
        tree_pane(m1, "N_Marker_00", 200, m1_child, m2 + 8);
        tree_pane(m1_child, "T_Name_00", 300, 0, m1 + 0x20);
        tree_pane(m2, "N_Marker_01", -50, 0, group + 8);
        tree_pane(group, "N_Group_00", 0, g1, m3 + 8);
        tree_pane(g1, "Pa_Npc_00", 137, 0, g2 + 8);
        tree_pane(g2, "Pa_Npc_01", -40, 0, group + 0x20);
        tree_pane(m3, "N_EnemyGauge_00", 10, 0, root + 0x20);
        Cpu root_cpu = {0}; root_cpu.x[0] = root; root_cpu.x[2] = tree_wrapper; tree_root = &root_cpu;
        g_settings.mirrored_world = true; g_settings.hud_hide_enemy_bars = true;
        previous_calls = calls; at = cb->mem + cb->used;
        rt_ui_layout_draw(&c3d, native_tree_layout);
        assert(calls == previous_calls + 7);  // (the root, the markers, the one's text and the group; not the gauge)
        r = rec_at(at); assert(r->x[0] == (UI_LAYOUT_HUD | HUD_MARKERS));
        r = next_scope(r);
        assert(r->op == CMD_UI_SCOPE && r->x[0] == (UI_LAYOUT_HUD | HUD_MARKERS | HUD_MIRROR) && hud_anchor_float(r->x[1]) == 200);
        r = next_scope(r); assert(r->op == CMD_UI_SCOPE && r->x[0] == UI_LAYOUT_NONE);
        r = next_scope(r);
        assert(r->op == CMD_UI_SCOPE && r->x[0] == (UI_LAYOUT_HUD | HUD_MARKERS | HUD_MIRROR) && hud_anchor_float(r->x[1]) == -50);
        r = next_scope(r); assert(r->op == CMD_UI_SCOPE && r->x[0] == UI_LAYOUT_NONE);
        r = next_scope(r);
        assert(r->op == CMD_UI_SCOPE && r->x[0] == (UI_LAYOUT_HUD | HUD_MARKERS | HUD_MIRROR) && hud_anchor_float(r->x[1]) == 137);
        r = next_scope(r); assert(r->op == CMD_UI_SCOPE && r->x[0] == UI_LAYOUT_NONE);
        r = next_scope(r);
        assert(r->op == CMD_UI_SCOPE && r->x[0] == (UI_LAYOUT_HUD | HUD_MARKERS | HUD_MIRROR) && hud_anchor_float(r->x[1]) == -40);
        r = next_scope(r); assert(r->op == CMD_UI_SCOPE && r->x[0] == UI_LAYOUT_NONE);
        r = next_scope(r); assert(r->op == CMD_UI_SCOPE && r->x[0] == UI_LAYOUT_NONE);
        assert(!layout_mirror && !mirror_level && !mirror_inside && !mirror_entry);
        g_settings.mirrored_world = false; g_settings.hud_hide_enemy_bars = false;
        ST64(slots + 8 * 0x2, 0);
        // The marker at 200 goes to -200, its text 100 to its right stays 100 to its right: 300 -> -100. A view's x
        // translation moves in layout units, text's projected one by the 16:9 projection's m00.
        float view[12] = {1, 0, 0, 300, 0, 1, 0, 0, 0, 0, 1, -989};
        hud_mirror_view(view, hud_mirror_dx(200));
        assert(view[3] == -100);
        float text[16] = {HUD_M00, 0, 0, HUD_M00 * 300, 0, -2.7474774f, 0, 0, 0, 0, -1, 0, 0, 0, 0, 989};
        hud_mirror_matrix(text, hud_mirror_dx(200));
        assert(fabsf(text[3] / HUD_M00 + 100) < 1e-3f);
    }
    // Mirrored world on the full world map (AppMap, paused): its layout's scope carries HUD_MAP, and its markers are
    // drawn in HUD_MIRROR scopes as MainScreen3D_00's. A null container is descended even away from its parent's place
    // (it may carry the map's scroll): each icon in it is a marker of its own. The cursor is one marker with its caption;
    // the Sheikah Sensor's panel is not one.
    {
        uint64_t layout = base + 0xe300, root = base + 0xd300, icons = base + 0xd500, shrine = base + 0xd700;
        uint64_t tower = base + 0xd900, cursor = base + 0xdb00, caption = base + 0xdd00, sensor = base + 0xdf00;
        uint64_t sensor_all = base + 0xe100, tree_wrapper = base + 0xcb00;
        ST64(slots + 8 * 0x25, 0); ST64(slots + 8 * 0x2a, screen); ST64(screen + 0x3640, 0);
        ST64(screen + 0x30, layout); ST64(layout + 0x18, root);
        tree_pane(root, "RootPane", 0, icons, 0);
        tree_pane(icons, "N_Icon_00", 75, shrine, cursor + 8);
        tree_pane(shrine, "Pa_Dungeon_00", 120, 0, tower + 8);
        tree_pane(tower, "Pa_Tower_00", -310, 0, icons + 0x20);
        tree_pane(cursor, "Pa_Cursor_00", 42, caption, sensor + 8);
        tree_pane(caption, "T_Caption_00", 90, 0, cursor + 0x20);
        tree_pane(sensor, "Pa_SensorBox_00", 400, sensor_all, root + 0x20);
        tree_pane(sensor_all, "N_All_00", 400, 0, sensor + 0x20);
        Cpu root_cpu = {0}; root_cpu.x[0] = root; root_cpu.x[2] = tree_wrapper; tree_root = &root_cpu;
        pause_menu = true;
        at = cb->mem + cb->used; rt_ui_layout_draw(&c, native_tree_layout);
        assert(scope_at(at) == UI_LAYOUT_MENU);  // (Mirrored world off: as before)
        g_settings.mirrored_world = true;
        previous_calls = calls; at = cb->mem + cb->used;
        rt_ui_layout_draw(&c, native_tree_layout);
        assert(calls == previous_calls + 8);  // (every pane drawn once)
        const unsigned map = UI_LAYOUT_MENU | HUD_MAP, marker = map | HUD_MIRROR;
        r = rec_at(at); assert(r->op == CMD_UI_SCOPE && r->x[0] == map);
        const float anchors[3] = {120, -310, 42};
        for (int i = 0; i < 3; i++) {
            r = rec_at((uint64_t)(uintptr_t)r + r->size);
            assert(r->op == CMD_UI_SCOPE && r->x[0] == marker && hud_anchor_float(r->x[1]) == anchors[i]);
            r = rec_at((uint64_t)(uintptr_t)r + r->size); assert(r->op == CMD_UI_SCOPE && r->x[0] == UI_LAYOUT_NONE);
        }
        r = rec_at((uint64_t)(uintptr_t)r + r->size); assert(r->op == CMD_UI_SCOPE && r->x[0] == UI_LAYOUT_NONE);
        assert(!layout_mirror && !mirror_level && !mirror_inside && !mirror_entry);
        // The minimap (the same screen in play): the same markers, in its own HUD_MINIMAP scope (exec.c moves them about
        // the minimap's centre, not the screen's); with Mirrored world off, the HUD's scope as before
        pause_menu = false;
        previous_calls = calls; at = cb->mem + cb->used;
        rt_ui_layout_draw(&c, native_tree_layout);
        assert(calls == previous_calls + 8);
        const unsigned mini = UI_LAYOUT_HUD | HUD_MINIMAP, mini_marker = mini | HUD_MIRROR;
        r = rec_at(at); assert(r->op == CMD_UI_SCOPE && r->x[0] == mini);
        for (int i = 0; i < 3; i++) {
            r = rec_at((uint64_t)(uintptr_t)r + r->size);
            assert(r->op == CMD_UI_SCOPE && r->x[0] == mini_marker && hud_anchor_float(r->x[1]) == anchors[i]);
            r = rec_at((uint64_t)(uintptr_t)r + r->size); assert(r->op == CMD_UI_SCOPE && r->x[0] == UI_LAYOUT_NONE);
        }
        r = rec_at((uint64_t)(uintptr_t)r + r->size); assert(r->op == CMD_UI_SCOPE && r->x[0] == UI_LAYOUT_NONE);
        assert(!layout_mirror && !mirror_level && !mirror_inside && !mirror_entry);
        // An icon 40 right of a minimap centred at 500 goes 40 left of it: its view 540 -> 460
        float mini_view[12] = {1, 0, 0, 540, 0, 1, 0, 0, 0, 0, 1, -989};
        hud_mirror_view(mini_view, hud_mirror_dx(540 - 500));
        assert(mini_view[3] == 460);
        // Link's arrow with the map's cursor on it is one marker, flipped; the north mark on the minimap's rim one too,
        // turned the other way. On the full map the north mark is a pane like any other.
        for (int i = 0; i < 3; i++) {
            pause_menu = i != 1;
            tree_pane(cursor, i ? "Pa_North_00" : "N_IconPlayer_00", 0, caption, sensor + 8);
            previous_calls = calls; at = cb->mem + cb->used;
            rt_ui_layout_draw(&c, native_tree_layout);
            assert(calls == previous_calls + 8);
            r = rec_at(at);
            for (int k = 0; k < 5; k++) r = rec_at((uint64_t)(uintptr_t)r + r->size);  // (the scope, two icons and their ends)
            assert(r->op == CMD_UI_SCOPE);
            assert(r->x[0] == (i == 0 ? marker | HUD_FLIP : i == 1 ? mini_marker | HUD_TURN : marker));
            assert(hud_anchor_float(r->x[1]) == (i == 2 ? 90 : 0));
        }
        pause_menu = false;
        // The mark 60 left of the centre and 30 up, turned by a quarter: 60 right of it, turned by a quarter the other way
        float north[12] = {0, -1, 0, 440, 1, 0, 0, 30, 0, 0, 1, -989};
        hud_mirror_turn(north, 500);
        assert(north[0] == 0 && north[1] == 1 && north[3] == 560 && north[4] == -1 && north[5] == 0 && north[7] == 30);
        g_settings.mirrored_world = false;
        at = cb->mem + cb->used; rt_ui_layout_draw(&c, native_tree_layout);
        assert(scope_at(at) == UI_LAYOUT_HUD);
        ST64(screen + 0x30, 0); ST64(slots + 8 * 0x2a, 0); ST64(slots + 8 * 0x25, screen);
    }
    for (int i = 0; i < 40; i++) hud_scope_enter(&scope, UI_LAYOUT_CONTEXT);
    for (int i = 0; i < 40; i++) hud_scope_leave(&scope);
    assert(scope.kind == UI_LAYOUT_HUD);
    hud_scope_leave(&scope); assert(!scope.kind && !scope.depth && !scope.overflow);
    cb->gused = 0; cb->callback = 0;
    init.x[0] = commands; hle_nvnCommandBufferEndRecording(&init);
    init.x[0] = commands; hle_nvnCommandBufferFinalize(&init);
    assert(!ui_layout_begin(&c) && !g_command_buffers);
    cmdbuf_shadow_reset();
    assert(!g_command_buffers);
#ifdef _WIN32
    VirtualFree((void *)(uintptr_t)base, 0, MEM_RELEASE);
#else
    munmap((void *)(uintptr_t)base, 0x10000);
#endif
    puts("PASS: native eligibility, invalid/stopped NVN contexts, balanced deferred scopes, zero guest cost, CPU preservation and lifetime reset");
}
