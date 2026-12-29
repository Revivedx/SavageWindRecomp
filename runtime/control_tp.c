// (test and development only) teleport for the control endpoint (docs/CONTROL.md).
//
// pos reads a copy of Link's position (uking::act::PlayerInfo +0x88) that the game rewrites every frame, so writing
// to it does nothing. The real position is a vec3 somewhere on the game's heap. The first teleport finds it without
// ever blocking a frame and without a visible move:
//   1. a background scan lists every place holding three floats equal to Link's position (about 0.3 s);
//   2. the list is cut to the real one in a few rounds: split it into four groups, nudge the members of group g by
//      g * 0.05 (a few centimetres, undone right after) and read how far pos moved. Copies the game rewrites do not
//      move it, the real one does, so the amount names its group. Four rounds narrow 256 candidates to one;
//      The list is old by then and the game's threads keep running: a place that no longer holds Link's position is
//      dropped before each write, and the write itself only happens if the word is still the one just read;
//   3. the target is written to it and checked.
// That address is reused (re-checked before each use, found again when the game moved it). Better still, path_addr() reaches
// it straight from PlayerInfo (a pointer chain found with mem path), so even the first teleport needs no search.
//
// Far jumps (a few hundred units and more): the game pauses the world (pause reason 9) every update in which the map
// sections around Link are not loaded, and loading them is done by the world's own update, so after such a jump the
// world waited for itself for good (clock stopped, "No world loaded" from camera). The jump is the same single write,
// but the game's question "is the ground around Link still loading?" is answered "no" while the runtime holds Link at
// the target (tools/patches.py _tp_gate calls rt_tp_gate_begin / rt_tp_gate_end around the game's own function). The
// world keeps running and loads the map; the game's real answer is counted, and once the ground has been ready for
// several updates in a row the hold ends and Link falls onto it as after a short teleport.
// The camera is part of it: the game loads the map around the camera as well as around Link, and after the jump the
// orbit camera stays halfway back along the way it came (it was 2000 units from Link after a jump to Raqa Zunzo), so
// the side of the target away from it never loaded and the hold timed out into a frozen world. The hold moves the
// camera with Link (control_cell_camera_follow), keeping the way it looks.
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "control.h"
#include "control_cells.h"
#include "control_mem.h"
#include "rt.h"
#include "game_sites.h"
#include "hle.h"

uint64_t renderer_present_count(void);  // presented frames (the backend)

#define MAX_CAND CONTROL_MEM_VEC_MAX
#define NUDGE 0.05f
#define GROUPS 4
#define WAIT_FRAMES 3
#define WAIT_NS 120000000ull  // (the game updates slower than it presents; give it a whole update to overwrite copies)

enum { IDLE, SCAN, PROBE, TEST, VERIFY, HOLD, DONE, FAILED };
static const char *state_names[] = {"idle", "scanning", "probing", "testing", "verifying", "settling", "done", "failed"};
static int state = IDLE;
static float target[3], ttol = 2.0f;      // ttol: how close counts as "at the target" (smaller for a short hop)
static uint64_t cache;                    // the real position's address (0: not found yet)
static uint64_t cand[MAX_CAND];
static float orig[MAX_CAND][3];           // what each candidate held before we touched it
static size_t ncand, tried;
static bool nudged[MAX_CAND];              // whether this round wrote to it
static float p0x;                         // pos.x when the first round wrote its nudges
static uint64_t wrote_frame, wrote_ns;
static char why[200];

// ---- the hold for a far jump
#define HOLD_DIST 300.0f                    // a jump this far (x and z) or more needs the hold (600 was fine without it, 800 froze)
#define HOLD_READY_UPDATES 12               // the game's own answer "ground ready" this many updates in a row ends the hold
#define HOLD_MIN_NS 1500000000ull
#define HOLD_TIMEOUT_NS 120000000000ull
static _Atomic int hold_on;                 // the game's ground question is answered "ready" (and Link is kept at the target)
static _Atomic int ready_run;               // updates in a row in which the game itself said the ground is ready
static _Atomic uint64_t hold_updates;       // updates seen while holding
static bool want_hold;                      // this teleport is a far one
static uint64_t hold_t0;
static _Atomic uint64_t hold_cell;                  // where the hold writes Link's position (the teleport's address)
static __thread int in_gate;
static float cam_off[3];                    // the camera target's offset from Link before the jump (kept during the hold)

// Called by the game's ground question (tools/patches.py _tp_gate) on the game's thread.
int rt_tp_gate_begin(void) {
    if (!atomic_load_explicit(&hold_on, memory_order_relaxed) || in_gate) return 0;
    in_gate = 1;
    return 1;
}
static void hold_write(void) {  // keep Link at the target, and the fall (damage is the drop from the highest point) from building up
    uint64_t cell = atomic_load(&hold_cell);
    if (!cell) return;
    control_mem_poke(cell, target, sizeof target);
    control_cell_camera_follow(target, cam_off);
    double y = target[1];
    control_cell_set(&control_cell_player_fall_top, &y);
    control_cell_set(&control_cell_player_fall_top2, &y);
}
void rt_tp_gate_end(uint64_t x0) {  // x0: the game's answer, bit 0 set = the ground is still loading
    in_gate = 0;
    atomic_fetch_add(&hold_updates, 1);
    if (x0 & 1) atomic_store(&ready_run, 0); else atomic_fetch_add(&ready_run, 1);
    hold_write();
}
static void hold_stop(void) { atomic_store(&hold_on, 0); want_hold = false; atomic_store(&hold_cell, 0); }

static float *pinfo_pos(void) {
    uint64_t pinfo = g_site.player_info ? *(uint64_t *)(uintptr_t)g_site.player_info : 0;
    return pinfo ? (float *)(uintptr_t)(pinfo + 0x88) : NULL;
}
// Where the real position lives: the player.pos cell (control_cells.c), a pointer chain from PlayerInfo found with mem
// path and checked against pos on every use; if no chain matches (another game version) the memory search takes over.
static uint64_t path_addr(void) { return control_cell_addr(&control_cell_player_pos); }
static bool near_pos(const float *a, const float *b, float tol) {
    return fabsf(a[0] - b[0]) <= tol && fabsf(a[2] - b[2]) <= tol;  // (not y: Link falls after a teleport)
}
// goto asks for the camera to be turned once Link has arrived (the game may re-aim it during the warp)
bool control_look_start(bool use_yaw, double yaw, bool use_pitch, double pitch, int settle);  // runtime/control_input.c
static struct { bool have, use_yaw, use_pitch; double yaw, pitch; } then_look;
void control_tp_then_look(bool use_yaw, double yaw, bool use_pitch, double pitch) {
    then_look.have = true; then_look.use_yaw = use_yaw; then_look.yaw = yaw; then_look.use_pitch = use_pitch; then_look.pitch = pitch;
}
// After an arrival Link drops the last bit onto the ground; a target that is higher than the ground (a place's data is only
// as good as its height) must not hurt him, so for a few seconds the fall height follows him down instead of staying at the top.
#define LAND_NS 4000000000ull
static uint64_t land_until;
static void land_follow(const float *pp) {
    double y = pp[1];
    control_cell_set(&control_cell_player_fall_top, &y);
    control_cell_set(&control_cell_player_fall_top2, &y);
}
static bool searching;  // (for the log)
static bool search_start(const float *pp, const char *reason) {
    if (!control_mem_find_vec3_start(pp, 0.001f)) return false;
    searching = true;
    LOG("[teleport] looking for Link's position in memory (%s)\n", reason);
    return true;
}
static void finish(int st, const char *msg) {
    if (searching) LOG("[teleport] search ended after %zu rounds: %s\n", tried, msg);
    searching = false;
    if (st == DONE) land_until = plat_now_ns() + LAND_NS;
    if (st == FAILED || st == DONE) hold_stop();
    state = st;
    snprintf(why, sizeof why, "%s", msg);
    if (st == DONE && then_look.have) control_look_start(then_look.use_yaw, then_look.yaw, then_look.use_pitch, then_look.pitch, 30);
    if (st == DONE || st == FAILED) then_look.have = false;
}
static bool waited(uint64_t frame) { return frame >= wrote_frame + WAIT_FRAMES && plat_now_ns() - wrote_ns >= WAIT_NS; }
static void stamp(uint64_t frame) { wrote_frame = frame; wrote_ns = plat_now_ns(); }

static uint32_t bits(float f) { uint32_t u; memcpy(&u, &f, sizeof u); return u; }

// Does this place still hold Link's position? x against the search's first round (his own copy may still show a nudge);
// y and z against now, as he may be falling and the copy is an update or two behind.
static bool holds_link(uint64_t a, float v[3], const float *pp) {
    return control_mem_peek(a, v, 3 * sizeof(float)) && fabsf(v[0] - p0x) <= NUDGE && fabsf(v[1] - pp[1]) <= 2.0f && fabsf(v[2] - pp[2]) <= 1.0f;
}

// from -> to, each word only if it is still from's; all three or none.
static bool swap_pos(uint64_t a, const float from[3], const float to[3]) {
    for (int i = 0; i < 3; i++)
        if (!control_mem_swap(a + 4 * (uint64_t)i, bits(from[i]), bits(to[i]))) {
            while (i-- > 0) control_mem_swap(a + 4 * (uint64_t)i, bits(to[i]), bits(from[i]));
            return false;
        }
    return true;
}

static void restore_round(void) {  // undo this round's nudges (each member that still holds what we wrote)
    size_t sz = (ncand + GROUPS - 1) / GROUPS;
    for (size_t i = sz; i < ncand; i++) {
        float v[3], n = (float)(i / sz) * NUDGE;
        for (int k = 0; nudged[i] && k < 4; k++) {  // (again if the game wrote it in between)
            if (!control_mem_peek(cand[i], v, sizeof v) || fabsf(v[0] - (orig[i][0] + n)) >= NUDGE / 2 || fabsf(v[2] - orig[i][2]) > 1.0f) break;
            if (control_mem_swap(cand[i], bits(v[0]), bits(orig[i][0]))) break;
        }
    }
}

// One round: group 0 is the control, group g gets x + g * NUDGE.
static void start_round(uint64_t frame, bool first) {
    const float *pp = pinfo_pos();
    if (!pp) { finish(FAILED, "World unloaded"); return; }
    if (first) p0x = pp[0];  // (later rounds keep it: the game's copy has not yet shown the undone nudge, so reading it now would be off)
    size_t keep = 0;
    for (size_t i = 0; i < ncand; i++) if (holds_link(cand[i], orig[keep], pp)) cand[keep++] = cand[i];
    ncand = keep;
    if (ncand == 0) { finish(FAILED, "Position not found"); return; }
    if (ncand == 1) {  // the last one: write the target and see
        bool put = false;
        for (int k = 0; k < 4 && !put && holds_link(cand[0], orig[0], pp); k++) put = swap_pos(cand[0], orig[0], target);
        if (!put) { finish(FAILED, "Position not writable"); return; }
        stamp(frame); state = TEST; tried++;
        return;
    }
    size_t sz = (ncand + GROUPS - 1) / GROUPS;
    for (size_t i = 0; i < ncand; i++) {
        nudged[i] = false;
        for (int k = 0; i >= sz && k < 4 && !nudged[i] && holds_link(cand[i], orig[i], pp); k++)
            nudged[i] = control_mem_swap(cand[i], bits(orig[i][0]), bits(orig[i][0] + (float)(i / sz) * NUDGE));
    }
    tried++; stamp(frame); state = PROBE;
}

void control_tp_frame(uint64_t frame) {
    extern bool control_tp_poll_ui(uint64_t frame);
    control_tp_poll_ui(frame);
    const float *pp = pinfo_pos();
    if (land_until) {
        if (pp && plat_now_ns() < land_until && state != HOLD) land_follow(pp);
        else if (state != HOLD) land_until = 0;
    }
    if (state == SCAN) {
        size_t n = 0;
        int st = control_mem_find_vec3_poll(cand, MAX_CAND, &n);
        if (st == 1) return;
        if (st == 0) { finish(FAILED, "Position search failed to start"); return; }
        if (!pp) { finish(FAILED, "World unloaded"); return; }
        size_t keep = 0;
        for (size_t i = 0; i < n; i++) if ((uintptr_t)cand[i] != (uintptr_t)pp) cand[keep++] = cand[i];  // (the game's own copy)
        ncand = keep;
        start_round(frame, true);
        return;
    }
    if (state == HOLD) {
        if (!pp) { finish(FAILED, "World unloaded"); return; }
        hold_write();
        uint64_t now = plat_now_ns();
        if (atomic_load(&ready_run) >= HOLD_READY_UPDATES && now - hold_t0 >= HOLD_MIN_NS) { finish(DONE, "Arrived"); return; }
        if (now - hold_t0 >= HOLD_TIMEOUT_NS) {
            char m[200];
            snprintf(m, sizeof m, "The ground around the target did not load in %d s (%llu updates, ground ready %d in a row)", (int)(HOLD_TIMEOUT_NS / 1000000000ull), (unsigned long long)atomic_load(&hold_updates), atomic_load(&ready_run));
            finish(FAILED, m);
        }
        return;
    }
    if (state != PROBE && state != TEST && state != VERIFY) return;
    if (!waited(frame)) return;
    if (!pp) { finish(FAILED, "World unloaded"); return; }
    if (state == PROBE) {
        float d = pp[0] - p0x;
        long g = lroundf(d / NUDGE);
        bool clean = fabsf(d - (float)g * NUDGE) < NUDGE / 2.5f;
        size_t sz = (ncand + GROUPS - 1) / GROUPS;
        restore_round();
        if (!clean || g < 0 || g >= GROUPS || (size_t)g * sz >= ncand) {
            char m[200]; snprintf(m, sizeof m, "his position changed while searching (stand still, no stick, not riding) and the search was unclear (moved %.4f with %zu candidates); try again", d, ncand);
            finish(FAILED, m); return;
        }
        size_t from = (size_t)g * sz, to = from + sz < ncand ? from + sz : ncand;
        memmove(cand, cand + from, (to - from) * sizeof *cand);
        ncand = to - from;
        start_round(frame, false);
        return;
    }
    if (near_pos(pp, target, ttol)) {
        if (state == TEST) cache = cand[0];
        if (want_hold) { atomic_store(&hold_cell, cache); hold_t0 = plat_now_ns(); state = HOLD; why[0] = 0; return; }
        finish(DONE, "Arrived");
        return;
    }
    // the address is not the real position (TEST), or went stale (VERIFY): put it back
    swap_pos(state == TEST ? cand[0] : cache, target, orig[0]);
    if (state == TEST) { finish(FAILED, "Position verification failed"); return; }
    cache = 0;
    if (!search_start(pp, "he did not move with the known address")) { finish(FAILED, "Position search failed to start"); return; }
    state = SCAN; why[0] = 0;
}

static bool number(const char *s, float *v) {
    char *end;
    double d = strtod(s, &end);
    if (end == s || *end || !isfinite(d) || fabs(d) > 1e7) return false;
    *v = (float)d;
    return true;
}

static void status_fields(ControlReply *r) {
    control_field_str(r, "state", state_names[state]);
    if (why[0]) control_field_str(r, "message", why);
    if (cache) { char s[32]; snprintf(s, sizeof s, "0x%llx", (unsigned long long)cache); control_field_str(r, "address", s); }
    if (state == PROBE || state == TEST) { control_field_int(r, "candidates", (int64_t)ncand); control_field_int(r, "rounds", (int64_t)tried); }
    if (state == HOLD) { control_field_int(r, "updates", (int64_t)atomic_load(&hold_updates)); control_field_int(r, "ground_ready_run", atomic_load(&ready_run)); }
    const float *pp = pinfo_pos();
    if (pp) { control_field_num(r, "x", pp[0]); control_field_num(r, "y", pp[1]); control_field_num(r, "z", pp[2]); }
}

static _Atomic int ui_req_pending;
static float ui_req_pos[3];

static bool tp_begin(const float t[3], uint64_t frame, char *err, size_t nerr) {
    const float *pp = pinfo_pos();
    if (!pp) { snprintf(err, nerr, "No world loaded"); return false; }
    if (state == SCAN || state == PROBE || state == TEST || state == VERIFY || state == HOLD) {
        snprintf(err, nerr, "Teleport in progress");
        return false;
    }
    memcpy(target, t, sizeof target);
    then_look.have = false;   // (a plain teleport turns nothing; goto sets this after it starts one)
    float d = hypotf(t[0] - pp[0], t[2] - pp[2]);
    if (d < 0.05f && fabsf(t[1] - pp[1]) < 0.05f) {
        snprintf(err, nerr, "Already at that position");
        return false;
    }
    ttol = fmaxf(0.01f, fminf(2.0f, 0.25f * fmaxf(d, 0.2f)));  // (a copy that did not move is d away; the real one is at the target)
    why[0] = 0; tried = 0;
    want_hold = d >= HOLD_DIST || fabsf(t[1] - pp[1]) >= 4.0f * HOLD_DIST;
    if (want_hold) {
        double ct[3];
        if (control_cell_get(&control_cell_camera_target, ct)) for (int i = 0; i < 3; i++) cam_off[i] = (float)ct[i] - pp[i];
        else cam_off[0] = 0.0f, cam_off[1] = 1.5f, cam_off[2] = 0.0f;
        atomic_store(&ready_run, 0); atomic_store(&hold_updates, 0); atomic_store(&hold_on, 1);
    }  // (before the write: the next update must not see the far position first)
    float at[3];
    uint64_t pa = path_addr();
    if (pa) cache = pa;  // (the direct route: no search)
    if (cache && control_mem_peek(cache, at, sizeof at) && near_pos(at, pp, 1.0f)) {
        memcpy(orig[0], at, sizeof at);
        if (control_mem_poke(cache, target, sizeof target)) {
            if (want_hold) atomic_store(&hold_cell, cache);
            stamp(frame); state = VERIFY;
            return true;
        }
    }
    cache = 0;
    if (!search_start(pp, "no known address")) {
        hold_stop();
        snprintf(err, nerr, "Position search busy");
        return false;
    }
    state = SCAN;
    return true;
}

bool control_tp_poll_ui(uint64_t frame) {
    if (!atomic_load_explicit(&ui_req_pending, memory_order_acquire)) return false;
    if (state == SCAN || state == PROBE || state == TEST || state == VERIFY || state == HOLD) return false;
    float t[3];
    memcpy(t, ui_req_pos, sizeof t);
    atomic_store_explicit(&ui_req_pending, 0, memory_order_release);
    char err[200] = "";
    if (!tp_begin(t, frame, err, sizeof err)) finish(FAILED, err);
    return true;
}

bool control_tp_link_pos(float pos[3]) {
    const float *pp = pinfo_pos();
    if (!pp) return false;
    memcpy(pos, pp, 3 * sizeof(float));
    return true;
}

bool control_tp_request(float x, float y, float z) {
    if (atomic_load_explicit(&ui_req_pending, memory_order_acquire)) return false;
    if (state == SCAN || state == PROBE || state == TEST || state == VERIFY || state == HOLD) return false;
    ui_req_pos[0] = x; ui_req_pos[1] = y; ui_req_pos[2] = z;
    atomic_store_explicit(&ui_req_pending, 1, memory_order_release);
    return true;
}

int control_tp_status(char *buf, size_t n) {
    if (atomic_load_explicit(&ui_req_pending, memory_order_acquire) ||
        state == SCAN || state == PROBE || state == TEST || state == VERIFY || state == HOLD) {
        if (buf && n) snprintf(buf, n, "%s", state == HOLD ? "Loading ground at destination..." : "Teleporting...");
        return 1;
    }
    if (state == DONE) {
        if (buf && n) snprintf(buf, n, "%s", why[0] ? why : "Arrived");
        return 2;
    }
    if (state == FAILED) {
        if (buf && n) snprintf(buf, n, "%s", why[0] ? why : "Teleport failed");
        return 3;
    }
    if (buf && n) buf[0] = 0;
    return 0;
}

// teleport <x> <y> <z> | teleport status | teleport forget
static void cmd_teleport(int argc, char **argv, ControlReply *r) {
    uint64_t frame = renderer_present_count();
    if (argc == 2 && !strcmp(argv[1], "status")) { status_fields(r); return; }
    if (argc == 2 && !strcmp(argv[1], "forget")) { cache = 0; searching = false; hold_stop(); state = IDLE; why[0] = 0; control_field_str(r, "state", "idle"); return; }
    float t[3];
    if (argc != 4 || !number(argv[1], &t[0]) || !number(argv[2], &t[1]) || !number(argv[3], &t[2])) {
        control_fail(r, "Usage: teleport <x> <y> <z> | status | forget");
        return;
    }
    char err[200] = "";
    if (!tp_begin(t, frame, err, sizeof err)) { control_fail(r, "%s", err); return; }
    status_fields(r);
}

// The same command for another command (goto) to run.
void control_tp_run(int argc, char **argv, ControlReply *r) { cmd_teleport(argc, argv, r); }

void control_tp_init(void) {
    static const ControlCmd cmds[] = {
        {"teleport", "<x> <y> <z> | status | forget",
         "Move to a position; status shows progress", cmd_teleport},
    };
    control_register(cmds, (int)(sizeof cmds / sizeof *cmds));
}

// A reboot (the start screen; the benchmark's cancel takes Link back and can end in one) leaves the game's memory to a
// new game: the position's address found here, the candidates, and a teleport's hold (with its address, written by the
// game's own ground question on every update) belonged to the old one. Kept, the next teleport (the benchmark's first
// route) wrote Link's position into whatever the new game had put there, and it crashed reading -1 (#1330).
RT_ON_RESET(control_tp_reset) {
    hold_stop();
    atomic_store(&ready_run, 0);
    atomic_store(&hold_updates, 0);
    atomic_store_explicit(&ui_req_pending, 0, memory_order_release);
    cache = 0;
    ncand = tried = 0;
    searching = false;
    state = IDLE;
    why[0] = 0;
    then_look.have = false;
    land_until = 0;
}
