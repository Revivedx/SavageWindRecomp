// Bow headshot assist (settings.h: bow_weak_point_ui, bow_weak_point_dist, bow_auto_aim, bow_arrow_homing):
//  1. Tracks active enemies' weak-point world positions via DamageMgr's per-frame life tick (tools/patches.py
//     _enemy_life_tick) calling the game's own calcWeakPointPos helper (1.9.0 0x7000b8dba0).
//  2. Optionally draws weak-point rings (and distance) via ImGui (runtime/ui/menu.mm) using the world camera's
//     view-projection captured in runtime/nvn/vulkan/exec.c.
//  3. Optionally pulls the bow reticle smoothly onto a nearby weak point (runtime/hle/input.c).
//  4. Optionally steers player arrows at launch (tools/patches.py _arrow_move_enter, 1.9.0 0x70005edb50) and guides
//     them in flight (tools/patches.py _arrow_fly_tick, 1.9.0 0x70005edcdc) straight into the locked weak point.
#include "bow_aim.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

#include "cpu.h"
#include "game_sites.h"
#include "hle.h"
#include "kernel.h"
#include "platform.h"
#include "rt.h"
#include "settings.h"

bool input_bow_aiming(void);  // runtime/hle/input.c

enum {
    MAX_WEAK_POINTS = 64,
    MAX_GUIDED_ARROWS = 16,
};

#define TARGET_TTL_NS       250000000ull   // 250 ms without a tick -> drop (dead/unloaded)
#define CAMERA_TTL_NS       250000000ull   // 250 ms without a scene draw -> stale camera
#define LOCKED_TTL_NS       350000000ull   // 350 ms grace so lock matches arrow release
#define GUIDED_TTL_NS       3500000000ull  // 3.5 s max flight guidance time
#define AIM_CONE_COS        0.96592583f    // cos(15 deg): fallback cone around aim ray
#define LOCKED_CONE_COS     0.93969262f    // cos(20 deg): generous cone when target is already locked
#define LOCK_NDC_RADIUS     0.48f          // lock radius in NDC (~24% of screen height from reticle center)
#define PULL_DEADZONE_NDC   0.008f         // small center deadzone to prevent micro-jitter
#define PULL_GAIN_X         5.5f           // proportional camera turn gain (horizontal)
#define PULL_GAIN_Y         6.5f           // proportional camera turn gain (vertical)
#define PULL_MAX_TILT       1.6f           // max stick-equivalent turn speed during auto-aim pull
#define MIN_TARGET_DIST     0.5f
#define MAX_TARGET_DIST     160.0f
#define ARROW_TICK_HZ       30.0f          // ArrowMove stores velocity in m / (1/30 s)

typedef struct {
    uint64_t actor;
    int idx;
    float pos[3];
    float radius;
    uint64_t seen_ns;
} WeakPointEntry;

typedef struct {
    uint64_t arrow;
    uint64_t target_actor;
    int target_idx;
    uint64_t launch_ns;
} GuidedArrow;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static WeakPointEntry g_pts[MAX_WEAK_POINTS];
static int g_npts;

static GuidedArrow g_guided[MAX_GUIDED_ARROWS];
static int g_nguided;
static atomic_int g_guided_count;

static uint64_t g_locked_actor;
static int g_locked_idx;
static uint64_t g_locked_ns;

static float g_cam_vp[16];
static float g_cam_focal_y;
static uint64_t g_cam_ns;

bool bow_aim_any_enabled(void) {
    return g_settings.bow_weak_point_ui || g_settings.bow_weak_point_dist ||
           g_settings.bow_auto_aim || g_settings.bow_arrow_homing;
}

static inline uint32_t f32_to_bits(float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof u);
    return u;
}

static bool guest_ptr_ok(uint64_t addr, size_t size) {
    if (!addr || addr + size < addr) return false;
    uint64_t top = HEAP_BASE + kernel_heap_size();
    if (addr >= HEAP_BASE && addr + size <= top) return true;
    if (addr >= STACK_BASE && addr + size <= STACK_BASE + STACK_SIZE) return true;
    if (addr >= GUEST_LO && addr + size <= GUEST_HI) return true;
    return false;
}

static void record_weak_point(uint64_t actor, int idx, const float pos[3], float radius, uint64_t now) {
    if (!isfinite(pos[0]) || !isfinite(pos[1]) || !isfinite(pos[2]) || !isfinite(radius) || radius <= 0.0f) return;

    pthread_mutex_lock(&g_lock);
    int slot = -1;
    int oldest = 0;
    uint64_t oldest_ns = UINT64_MAX;
    for (int i = 0; i < g_npts; i++) {
        if (g_pts[i].actor == actor && g_pts[i].idx == idx) {
            slot = i;
            break;
        }
        if (now - g_pts[i].seen_ns > TARGET_TTL_NS && slot < 0) slot = i;
        if (g_pts[i].seen_ns < oldest_ns) {
            oldest_ns = g_pts[i].seen_ns;
            oldest = i;
        }
    }
    if (slot < 0) {
        if (g_npts < MAX_WEAK_POINTS)
            slot = g_npts++;
        else
            slot = oldest;
    }
    g_pts[slot].actor = actor;
    g_pts[slot].idx = idx;
    memcpy(g_pts[slot].pos, pos, sizeof g_pts[slot].pos);
    g_pts[slot].radius = radius;
    g_pts[slot].seen_ns = now;
    pthread_mutex_unlock(&g_lock);
}

static void prune_expired_locked(uint64_t now) {
    int out = 0;
    for (int i = 0; i < g_npts; i++) {
        if (now - g_pts[i].seen_ns <= TARGET_TTL_NS) {
            if (out != i) g_pts[out] = g_pts[i];
            out++;
        }
    }
    g_npts = out;
}

static void prune_guided_locked(uint64_t now) {
    int out = 0;
    for (int i = 0; i < g_nguided; i++) {
        if (now - g_guided[i].launch_ns <= GUIDED_TTL_NS) {
            if (out != i) g_guided[out] = g_guided[i];
            out++;
        }
    }
    g_nguided = out;
    atomic_store_explicit(&g_guided_count, g_nguided, memory_order_relaxed);
}

static void register_guided_locked(uint64_t arrow, uint64_t target_actor, int target_idx, uint64_t now) {
    prune_guided_locked(now);
    int slot = -1;
    int oldest = 0;
    uint64_t oldest_ns = UINT64_MAX;
    for (int i = 0; i < g_nguided; i++) {
        if (g_guided[i].arrow == arrow) {
            slot = i;
            break;
        }
        if (g_guided[i].launch_ns < oldest_ns) {
            oldest_ns = g_guided[i].launch_ns;
            oldest = i;
        }
    }
    if (slot < 0) {
        if (g_nguided < MAX_GUIDED_ARROWS)
            slot = g_nguided++;
        else
            slot = oldest;
    }
    g_guided[slot].arrow = arrow;
    g_guided[slot].target_actor = target_actor;
    g_guided[slot].target_idx = target_idx;
    g_guided[slot].launch_ns = now;
    atomic_store_explicit(&g_guided_count, g_nguided, memory_order_relaxed);
}

// Called from DamageMgr's per-frame life tick (tools/patches.py _enemy_life_tick).
// x0 = DamageMgr*, x1 = int32_t *life.
void rt_bow_aim_track_enemy(Cpu *c, uint64_t calc_fn) {
    if (!bow_aim_any_enabled()) return;
    if (!input_bow_aiming() && atomic_load_explicit(&g_guided_count, memory_order_relaxed) == 0) return;

    static _Thread_local bool in_track;
    if (in_track) return;

    uint64_t dmg_mgr = c->x[0];
    uint64_t life_ptr = c->x[1];
    if (!guest_ptr_ok(dmg_mgr, 0x20) || !guest_ptr_ok(life_ptr, 4)) return;
    int32_t life = *(const int32_t *)(uintptr_t)life_ptr;
    if (life <= 0) return;

    uint64_t actor = *(const uint64_t *)(uintptr_t)(dmg_mgr + 0x18);
    if (!guest_ptr_ok(actor, 0x578)) return;
    uint64_t gparam = *(const uint64_t *)(uintptr_t)(actor + 0x570);
    if (!guest_ptr_ok(gparam, 0xe0)) return;
    uint64_t enemy_param = *(const uint64_t *)(uintptr_t)(gparam + 0xd8);
    if (!guest_ptr_ok(enemy_param, 0x900)) return;

    // WeakPoint1: calcArea +0x780, area +0x7c8; WeakPoint2: calcArea +0x878, area +0x8c0.
    static const uint32_t calc_area_off[2] = {0x780, 0x878};
    static const uint32_t area_off[2] = {0x7c8, 0x8c0};

    uint64_t now = plat_now_ns();
    in_track = true;
    for (int idx = 0; idx < 2; idx++) {
        float calc_area = *(const float *)(uintptr_t)(enemy_param + calc_area_off[idx]);
        float area = *(const float *)(uintptr_t)(enemy_param + area_off[idx]);
        if (!(calc_area > 0.0f) || !(area > 0.0f)) continue;

        static _Thread_local Cpu keep;
        memcpy(&keep, c, sizeof keep);
        uint64_t scratch = (c->sp - 0x100) & ~15ull;
        if (!guest_ptr_ok(scratch, 0x40)) {
            memcpy(c, &keep, sizeof keep);
            break;
        }
        c->sp = scratch - 0x40;
        c->x[0] = dmg_mgr;
        c->x[1] = scratch;         // out bone world position
        c->x[2] = scratch + 0x10;  // out rotated WeakPointCalcOffset
        c->x[3] = scratch + 0x20;  // out rotated WeakPointOffset
        c->x[4] = enemy_param;
        c->x[5] = (uint64_t)idx;
        guest_call(c, calc_fn);
        int ok = (int)(c->x[0] & 1);
        memcpy(c, &keep, sizeof keep);

        if (ok) {
            const float *bone = (const float *)(uintptr_t)scratch;
            const float *off = (const float *)(uintptr_t)(scratch + 0x20);
            float wp[3] = {bone[0] + off[0], bone[1] + off[1], bone[2] + off[2]};
            record_weak_point(actor, idx, wp, area, now);
        }
    }
    in_track = false;
}

// Called from ArrowMove::enter (tools/patches.py _arrow_move_enter, 1.9.0 0x70005edb50):
// Unified entry for every flying arrow (normal, elemental, bomb, ancient, multi-shot, special bows).
void rt_bow_aim_arrow_enter(Cpu *c) {
    if (!g_settings.bow_arrow_homing) return;

    uint64_t move = c->x[19];
    if (!guest_ptr_ok(move, 0x150)) return;
    // IsShootByPlayer: never alter enemy arrows.
    if (!*(const uint8_t *)(uintptr_t)(move + 0x14a)) return;

    uint64_t arrow = *(const uint64_t *)(uintptr_t)(move + 8);
    if (!guest_ptr_ok(arrow, 0x3d0)) return;

    float start[3] = {
        *(const float *)(uintptr_t)(arrow + 0x3a4),
        *(const float *)(uintptr_t)(arrow + 0x3b4),
        *(const float *)(uintptr_t)(arrow + 0x3c4),
    };
    if (!isfinite(start[0]) || !isfinite(start[1]) || !isfinite(start[2])) return;

    float orig[3] = {
        *(const float *)(uintptr_t)(move + 0xe4),
        *(const float *)(uintptr_t)(move + 0xe8),
        *(const float *)(uintptr_t)(move + 0xec),
    };
    float olen = sqrtf(orig[0] * orig[0] + orig[1] * orig[1] + orig[2] * orig[2]);
    if (!(olen > 1e-4f)) return;
    orig[0] /= olen;
    orig[1] /= olen;
    orig[2] /= olen;

    uint64_t now = plat_now_ns();
    uint64_t best_actor = 0;
    int best_idx = 0;
    float best_pos[3] = {0, 0, 0};
    float best_cos = AIM_CONE_COS;
    bool found = false;

    pthread_mutex_lock(&g_lock);
    prune_expired_locked(now);

    // Prefer the weak point most recently locked near the reticle if still valid.
    if (g_locked_actor && (now - g_locked_ns <= LOCKED_TTL_NS)) {
        for (int i = 0; i < g_npts; i++) {
            if (g_pts[i].actor == g_locked_actor && g_pts[i].idx == g_locked_idx) {
                float dx = g_pts[i].pos[0] - start[0];
                float dy = g_pts[i].pos[1] - start[1];
                float dz = g_pts[i].pos[2] - start[2];
                float dist = sqrtf(dx * dx + dy * dy + dz * dz);
                if (dist >= MIN_TARGET_DIST && dist <= MAX_TARGET_DIST) {
                    float cos_ang = (dx * orig[0] + dy * orig[1] + dz * orig[2]) / dist;
                    if (cos_ang >= LOCKED_CONE_COS) {
                        best_actor = g_pts[i].actor;
                        best_idx = g_pts[i].idx;
                        memcpy(best_pos, g_pts[i].pos, sizeof best_pos);
                        found = true;
                    }
                }
                break;
            }
        }
    }

    if (!found) {
        for (int i = 0; i < g_npts; i++) {
            float dx = g_pts[i].pos[0] - start[0];
            float dy = g_pts[i].pos[1] - start[1];
            float dz = g_pts[i].pos[2] - start[2];
            float dist = sqrtf(dx * dx + dy * dy + dz * dz);
            if (dist < MIN_TARGET_DIST || dist > MAX_TARGET_DIST) continue;
            float cos_ang = (dx * orig[0] + dy * orig[1] + dz * orig[2]) / dist;
            if (cos_ang > best_cos) {
                best_cos = cos_ang;
                best_actor = g_pts[i].actor;
                best_idx = g_pts[i].idx;
                memcpy(best_pos, g_pts[i].pos, sizeof best_pos);
                found = true;
            }
        }
    }

    if (found) register_guided_locked(arrow, best_actor, best_idx, now);
    pthread_mutex_unlock(&g_lock);

    if (!found) return;

    float dx = best_pos[0] - start[0];
    float dy = best_pos[1] - start[1];
    float dz = best_pos[2] - start[2];
    float dist = sqrtf(dx * dx + dy * dy + dz * dz);
    if (!(dist > 1e-4f)) return;

    *(float *)(uintptr_t)(move + 0xe4) = dx / dist;
    *(float *)(uintptr_t)(move + 0xe8) = dy / dist;
    *(float *)(uintptr_t)(move + 0xec) = dz / dist;
    *(float *)(uintptr_t)(move + 0xf0) = best_pos[0];
    *(float *)(uintptr_t)(move + 0xf4) = best_pos[1];
    *(float *)(uintptr_t)(move + 0xf8) = best_pos[2];
}

// Called every flight tick from ArrowMove::calc (tools/patches.py _arrow_fly_tick, 1.9.0 0x70005edcdc):
// x19 = ArrowMove*, [x19+8] = Arrow*, [x19+0x110..0x118] = velocity (m / 30Hz frame).
void rt_bow_aim_guide_arrow(Cpu *c, uint64_t set_vel_fn) {
    if (!g_settings.bow_arrow_homing) return;
    if (atomic_load_explicit(&g_guided_count, memory_order_relaxed) == 0) return;

    static _Thread_local bool in_guide;
    if (in_guide) return;

    uint64_t move = c->x[19];
    if (!guest_ptr_ok(move, 0x120)) return;
    uint64_t arrow = *(const uint64_t *)(uintptr_t)(move + 8);
    if (!guest_ptr_ok(arrow, 0x3d0)) return;

    uint64_t now = plat_now_ns();
    float target_pos[3] = {0, 0, 0};
    uint64_t launch_ns = now;
    bool has_target = false;
    int guided_slot = -1;

    pthread_mutex_lock(&g_lock);
    prune_guided_locked(now);
    prune_expired_locked(now);
    for (int i = 0; i < g_nguided; i++) {
        if (g_guided[i].arrow == arrow) {
            guided_slot = i;
            launch_ns = g_guided[i].launch_ns;
            for (int j = 0; j < g_npts; j++) {
                if (g_pts[j].actor == g_guided[i].target_actor && g_pts[j].idx == g_guided[i].target_idx) {
                    memcpy(target_pos, g_pts[j].pos, sizeof target_pos);
                    has_target = true;
                    break;
                }
            }
            if (!has_target) {
                g_guided[i] = g_guided[--g_nguided];
                atomic_store_explicit(&g_guided_count, g_nguided, memory_order_relaxed);
            }
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (guided_slot < 0 || !has_target) return;

    float pos[3] = {
        *(const float *)(uintptr_t)(arrow + 0x3a4),
        *(const float *)(uintptr_t)(arrow + 0x3b4),
        *(const float *)(uintptr_t)(arrow + 0x3c4),
    };
    float vel[3] = {
        *(const float *)(uintptr_t)(move + 0x110),
        *(const float *)(uintptr_t)(move + 0x114),
        *(const float *)(uintptr_t)(move + 0x118),
    };
    if (!isfinite(pos[0]) || !isfinite(vel[0])) return;

    float spd = sqrtf(vel[0] * vel[0] + vel[1] * vel[1] + vel[2] * vel[2]);
    // On frame 1 (state == -1), ArrowMove has not written +0x110 yet; fall back to scalar speed at +0xb4.
    if (spd < 0.05f) {
        float s_b4 = *(const float *)(uintptr_t)(move + 0xb4);
        if (isfinite(s_b4) && s_b4 >= 0.05f)
            spd = s_b4;
        else
            return;
    }

    float dx = target_pos[0] - pos[0];
    float dy = target_pos[1] - pos[1];
    float dz = target_pos[2] - pos[2];
    float dist = sqrtf(dx * dx + dy * dy + dz * dz);

    uint64_t age_ns = now - launch_ns;
    float vel_len = sqrtf(vel[0] * vel[0] + vel[1] * vel[1] + vel[2] * vel[2]);
    float dot = vel_len > 0.05f ? (dx * vel[0] + dy * vel[1] + dz * vel[2]) : 1.0f;
    if (dist < 0.05f || dist > MAX_TARGET_DIST + 20.0f || (age_ns > 120000000ull && dot < 0.0f)) {
        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < g_nguided; i++) {
            if (g_guided[i].arrow == arrow) {
                g_guided[i] = g_guided[--g_nguided];
                atomic_store_explicit(&g_guided_count, g_nguided, memory_order_relaxed);
                break;
            }
        }
        pthread_mutex_unlock(&g_lock);
        return;
    }

    float dir[3] = {dx / dist, dy / dist, dz / dist};
    float new_vel[3] = {dir[0] * spd, dir[1] * spd, dir[2] * spd};
    *(float *)(uintptr_t)(move + 0xe4) = dir[0];
    *(float *)(uintptr_t)(move + 0xe8) = dir[1];
    *(float *)(uintptr_t)(move + 0xec) = dir[2];
    *(float *)(uintptr_t)(move + 0xf0) = target_pos[0];
    *(float *)(uintptr_t)(move + 0xf4) = target_pos[1];
    *(float *)(uintptr_t)(move + 0xf8) = target_pos[2];
    *(float *)(uintptr_t)(move + 0x110) = new_vel[0];
    *(float *)(uintptr_t)(move + 0x114) = new_vel[1];
    *(float *)(uintptr_t)(move + 0x118) = new_vel[2];

    uint64_t rb = *(const uint64_t *)(uintptr_t)(arrow + 0x190);
    if (!guest_ptr_ok(rb, 0x10)) return;

    in_guide = true;
    static _Thread_local Cpu keep;
    memcpy(&keep, c, sizeof keep);
    uint64_t scratch = (c->sp - 0x80) & ~15ull;
    if (guest_ptr_ok(scratch, 0x10)) {
        float vel_mps[3] = {
            new_vel[0] * ARROW_TICK_HZ,
            new_vel[1] * ARROW_TICK_HZ,
            new_vel[2] * ARROW_TICK_HZ,
        };
        memcpy((void *)(uintptr_t)scratch, vel_mps, sizeof vel_mps);
        c->sp = scratch - 0x40;
        c->x[0] = rb;
        c->x[1] = scratch;
        c->v[0] = f32_to_bits(1e-6f);
        guest_call(c, set_vel_fn);
    }
    memcpy(c, &keep, sizeof keep);
    in_guide = false;
}

void bow_aim_set_camera(const float vp[16], float focal_y) {
    if (!bow_aim_any_enabled() || !input_bow_aiming()) return;
    uint64_t now = plat_now_ns();
    pthread_mutex_lock(&g_lock);
    memcpy(g_cam_vp, vp, sizeof g_cam_vp);
    g_cam_focal_y = focal_y;
    g_cam_ns = now;
    pthread_mutex_unlock(&g_lock);
}

bool bow_aim_overlay_needed(void) {
    if ((!g_settings.bow_weak_point_ui && !g_settings.bow_weak_point_dist) || !input_bow_aiming()) return false;
    uint64_t now = plat_now_ns();
    pthread_mutex_lock(&g_lock);
    prune_expired_locked(now);
    bool needed = g_npts > 0 && g_cam_ns != 0 && (now - g_cam_ns <= CAMERA_TTL_NS);
    pthread_mutex_unlock(&g_lock);
    return needed;
}

int bow_aim_overlay_markers(float screen_w, float screen_h, BowAimMarker out[BOW_AIM_MAX_MARKERS]) {
    if ((!g_settings.bow_weak_point_ui && !g_settings.bow_weak_point_dist) || !input_bow_aiming() ||
        screen_w <= 0.0f || screen_h <= 0.0f)
        return 0;

    uint64_t now = plat_now_ns();
    float vp[16];
    float focal_y;
    WeakPointEntry pts[MAX_WEAK_POINTS];
    int npts;

    pthread_mutex_lock(&g_lock);
    prune_expired_locked(now);
    if (g_npts == 0 || g_cam_ns == 0 || (now - g_cam_ns > CAMERA_TTL_NS)) {
        g_locked_actor = 0;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    memcpy(vp, g_cam_vp, sizeof vp);
    focal_y = fabsf(g_cam_focal_y);
    npts = g_npts;
    memcpy(pts, g_pts, (size_t)npts * sizeof pts[0]);
    pthread_mutex_unlock(&g_lock);

    float cx_screen = screen_w * 0.5f;
    float cy_screen = screen_h * 0.5f;
    float lock_px = screen_h * (LOCK_NDC_RADIUS * 0.5f);
    int count = 0;
    int best_idx = -1;
    int best_pt = -1;
    float best_d2 = lock_px * lock_px;

    for (int i = 0; i < npts && count < BOW_AIM_MAX_MARKERS; i++) {
        const float *p = pts[i].pos;
        float clip_x = vp[0] * p[0] + vp[1] * p[1] + vp[2] * p[2] + vp[3];
        float clip_y = vp[4] * p[0] + vp[5] * p[1] + vp[6] * p[2] + vp[7];
        float clip_w = vp[12] * p[0] + vp[13] * p[1] + vp[14] * p[2] + vp[15];
        if (clip_w <= 0.5f || clip_w > MAX_TARGET_DIST) continue;

        float ndc_x = clip_x / clip_w;
        float ndc_y = clip_y / clip_w;
        if (ndc_x < -1.1f || ndc_x > 1.1f || ndc_y < -1.1f || ndc_y > 1.1f) continue;

        float sx = (ndc_x * 0.5f + 0.5f) * screen_w;
        float sy = (0.5f - ndc_y * 0.5f) * screen_h;
        float sr = (pts[i].radius / clip_w) * focal_y * (screen_h * 0.5f);
        if (sr < 6.0f) sr = 6.0f;
        if (sr > screen_h * 0.12f) sr = screen_h * 0.12f;

        out[count].x = sx;
        out[count].y = sy;
        out[count].radius = sr;
        out[count].dist = clip_w;
        out[count].locked = false;

        float ddx = sx - cx_screen;
        float ddy = sy - cy_screen;
        float d2 = ddx * ddx + ddy * ddy;
        if (d2 < best_d2) {
            best_d2 = d2;
            best_idx = count;
            best_pt = i;
        }
        count++;
    }

    pthread_mutex_lock(&g_lock);
    if (best_idx >= 0) {
        out[best_idx].locked = true;
        g_locked_actor = pts[best_pt].actor;
        g_locked_idx = pts[best_pt].idx;
        g_locked_ns = now;
    } else {
        g_locked_actor = 0;
    }
    pthread_mutex_unlock(&g_lock);

    return count;
}

// Compute camera pull directly from cached weak points + camera VP so Auto-aim works even when Show weak points is off.
bool bow_aim_camera_pull(float *out_vx, float *out_vy) {
    if (!g_settings.bow_auto_aim || !input_bow_aiming()) return false;

    uint64_t now = plat_now_ns();
    float vp[16];
    WeakPointEntry pts[MAX_WEAK_POINTS];
    int npts;

    pthread_mutex_lock(&g_lock);
    prune_expired_locked(now);
    if (g_npts == 0 || g_cam_ns == 0 || (now - g_cam_ns > CAMERA_TTL_NS)) {
        pthread_mutex_unlock(&g_lock);
        return false;
    }
    memcpy(vp, g_cam_vp, sizeof vp);
    npts = g_npts;
    memcpy(pts, g_pts, (size_t)npts * sizeof pts[0]);
    pthread_mutex_unlock(&g_lock);

    int best_pt = -1;
    float best_ndc_x = 0.0f, best_ndc_y = 0.0f;
    float best_r2 = LOCK_NDC_RADIUS * LOCK_NDC_RADIUS;

    for (int i = 0; i < npts; i++) {
        const float *p = pts[i].pos;
        // Aim at the top edge of the weak-point sphere: arrows only drop downward, maximizing headshot margin.
        float ay = p[1] + pts[i].radius;
        float clip_x = vp[0] * p[0] + vp[1] * ay + vp[2] * p[2] + vp[3];
        float clip_y = vp[4] * p[0] + vp[5] * ay + vp[6] * p[2] + vp[7];
        float clip_w = vp[12] * p[0] + vp[13] * ay + vp[14] * p[2] + vp[15];
        if (clip_w <= 0.5f || clip_w > MAX_TARGET_DIST) continue;
        float nx = clip_x / clip_w;
        float ny = clip_y / clip_w;
        float r2 = nx * nx + ny * ny;
        if (r2 < best_r2) {
            best_r2 = r2;
            best_pt = i;
            best_ndc_x = nx;
            best_ndc_y = ny;
        }
    }

    if (best_pt < 0) return false;

    pthread_mutex_lock(&g_lock);
    g_locked_actor = pts[best_pt].actor;
    g_locked_idx = pts[best_pt].idx;
    g_locked_ns = now;
    pthread_mutex_unlock(&g_lock);

    float vx = fabsf(best_ndc_x) > PULL_DEADZONE_NDC ? best_ndc_x * PULL_GAIN_X : 0.0f;
    float vy = fabsf(best_ndc_y) > PULL_DEADZONE_NDC ? best_ndc_y * PULL_GAIN_Y : 0.0f;
    if (vx > PULL_MAX_TILT) vx = PULL_MAX_TILT;
    if (vx < -PULL_MAX_TILT) vx = -PULL_MAX_TILT;
    if (vy > PULL_MAX_TILT) vy = PULL_MAX_TILT;
    if (vy < -PULL_MAX_TILT) vy = -PULL_MAX_TILT;

    if (vx == 0.0f && vy == 0.0f) return false;
    *out_vx = vx;
    *out_vy = vy;
    return true;
}

RT_ON_RESET(bow_aim_reset) {
    pthread_mutex_lock(&g_lock);
    g_npts = 0;
    g_nguided = 0;
    atomic_store_explicit(&g_guided_count, 0, memory_order_relaxed);
    g_locked_actor = 0;
    g_cam_ns = 0;
    pthread_mutex_unlock(&g_lock);
}
