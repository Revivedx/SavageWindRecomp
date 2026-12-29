// The teleport's search for Link's position (runtime/control_tp.c) against a made-up memory: it finds the real place
// among copies, and never writes to a place that stopped holding the position after the scan, not even when the word
// changes between the check and the write. No game files or renderer. make test-teleport-search
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "../runtime/hle.h"
#undef RT_ON_RESET
#define RT_ON_RESET(fn) static void fn(void)
#include "../runtime/control_tp.c"

#define PLACES 90
#define REAL 71
GameSites g_site;
uint64_t rt_log_bytes;  // (rt.h's LOG: runtime/dispatch.c)
void rt_log_capped(void) {}
static uint64_t now_ns;
uint64_t plat_now_ns(void) { return now_ns; }
uint64_t renderer_present_count(void) { return 0; }
void control_register(const ControlCmd *c, int n) { (void)c, (void)n; }
void control_fail(ControlReply *r, const char *f, ...) { (void)r, (void)f; }
void control_field_int(ControlReply *r, const char *k, int64_t v) { (void)r, (void)k, (void)v; }
void control_field_num(ControlReply *r, const char *k, double v) { (void)r, (void)k, (void)v; }
void control_field_str(ControlReply *r, const char *k, const char *v) { (void)r, (void)k, (void)v; }
bool control_look_start(bool a, double b, bool c, double d, int e) { (void)a, (void)b, (void)c, (void)d, (void)e; return true; }
const ControlCell control_cell_player_pos, control_cell_camera_target, control_cell_player_fall_top, control_cell_player_fall_top2;
uint64_t control_cell_addr(const ControlCell *c) { (void)c; return 0; }  // (no direct route: the search has to do it)
bool control_cell_get(const ControlCell *c, double *v) { (void)c, (void)v; return false; }
bool control_cell_set(const ControlCell *c, const double *v) { (void)c, (void)v; return false; }
bool control_cell_camera_follow(const float a[3], const float o[3]) { (void)a, (void)o; return false; }

static float place[PLACES][3];
static uint8_t player[0x100];
static uint64_t player_ptr;
static int steal = -1;  // a place the game takes for something else right before the next write to it (then -1)
static const uint32_t other[3] = {0x72, 0x3ffffaf0, 0x72};  // what the game keeps there then: halves of pointers
static int index_of(uint64_t a) { return (int)((a - (uint64_t)(uintptr_t)place) / sizeof place[0]); }
static void take(int i) { memcpy(place[i], other, sizeof other); }
static void writing(uint64_t a) { if (index_of(a) == steal) take(steal), steal = -1; }
bool control_mem_peek(uint64_t a, void *b, size_t n) { memcpy(b, (void *)(uintptr_t)a, n); return true; }
bool control_mem_poke(uint64_t a, const void *b, size_t n) { writing(a); memcpy((void *)(uintptr_t)a, b, n); return true; }
bool control_mem_swap(uint64_t a, uint32_t old, uint32_t now) {
    writing(a);
    uint32_t *w = (uint32_t *)(uintptr_t)a;
    if (*w != old) return false;
    *w = now;
    return true;
}
static int scan;
bool control_mem_find_vec3_start(const float v[3], float tol) { (void)v, (void)tol; scan = 1; return true; }
int control_mem_find_vec3_poll(uint64_t *out, size_t max, size_t *n) {
    if (!scan) return 0;
    scan = 0;
    assert(max >= PLACES);
    for (int i = 0; i < PLACES; i++) out[i] = (uint64_t)(uintptr_t)place[i];
    *n = PLACES;
    return 2;
}

// One teleport. stale: the game has reused every place but the real one and a few copies once the scan has read them.
static void run(bool stale, int stolen) {
    const float from[3] = {3436.7f, 236.4f, 2100.2f}, to[3] = {3440.0f, 237.0f, 2102.0f};
    control_tp_reset();
    for (int i = 0; i < PLACES; i++) memcpy(place[i], from, sizeof from);
    float *copy = (float *)(void *)(player + 0x88);
    memcpy(copy, from, sizeof from);
    player_ptr = (uint64_t)(uintptr_t)player;
    g_site.player_info = (uint64_t)(uintptr_t)&player_ptr;
    char err[200] = "";
    assert(tp_begin(to, 0, err, sizeof err) && state == SCAN);
    if (stale) for (int i = 0; i < PLACES; i++) if (i != REAL && i % 9) take(i);
    steal = stolen;
    for (uint64_t frame = 1; frame < 200 && state != DONE && state != FAILED; frame++) {
        now_ns += 16666667;
        control_tp_frame(frame);
        if (frame % 2) {  // the game's update: the copies follow the real place
            memcpy(copy, place[REAL], sizeof from);
            for (int i = 9; i < PLACES; i += 9) if (i != stolen) memcpy(place[i], place[REAL], sizeof from);
        }
    }
    assert(state == DONE && cache == (uint64_t)(uintptr_t)place[REAL] && !memcmp(place[REAL], to, sizeof to));
    for (int i = 0; i < PLACES; i++) if ((stale && i != REAL && i % 9) || (i == stolen && steal < 0)) assert(!memcmp(place[i], other, sizeof other));
}

int main(void) {
    run(false, -1);
    run(true, -1);
    for (int i = 0; i < PLACES; i++) if (i != REAL) run(false, i), run(true, i);
    puts("teleport search: PASS");
    return 0;
}
