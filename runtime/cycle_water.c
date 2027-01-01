// Cheats > Ride the Master Cycle Zero on water (settings.h cycle_on_water).
//
// The game's cycle sinks, and vanishes once most of it is under water. Its engine pushes, steers and jumps through the
// point where each wheel touches the ground, so all it needs is a ground: right after the game has looked for that point,
// once an update (tools/patches.py _cycle_wheels), a wheel deep enough in water gets the water's surface as its ground,
// and a lift that grows with its depth. In a ford the wheels stay on the bed as in the game (FORD).
//
// The vanishing (tools/patches.py _cycle_sunk) compares how much of the cycle is under water. That answers 0 while the
// lift works; a cycle that stays under all the same (on its side, wedged) vanishes after a few seconds as in the game.
//
// Once it floats its wheels turn to lie flat, for the picture only: the model's bones get a turned matrix (tools/patches.py
// _cycle_wheel_bone), the game's own wheels stay as they are. They stand up again as soon as one is on real ground.
#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "framepace.h"
#include "game_sites.h"
#include "hle.h"
#include "rt.h"
#include "settings.h"

#define F(a) (*(float *)(uintptr_t)(a))
#define B(a) (*(uint8_t *)(uintptr_t)(a))
#define FLOAT_DEPTH 0.35f  // metres of a wheel under water where the lift holds the cycle's weight
#define FORD 0.55f         // a wheel on real ground with less water than this stays on it
#define WEIGHT 20.0f       // m/s2, the lift at FLOAT_DEPTH
#define STIFF 6.0f         // 1/s, how fast it comes back to its height, without bobbing
#define MOST 45.0f         // m/s2, the most the lift gives
#define GRIP 2.0f          // 1/s, how fast it stops sliding sideways
#define WHEEL_KG 200.0f
#define CHASSIS_KG 500.0f  // (each wheel lifts half of it)
#define DRAG 0.45f         // 1/s, and
#define DRAG_LAST 1.2f     // m/s2: with no one on the throttle, what stops it
#define GONE_S 4.0f        // under water this long, it vanishes
#define FLAT_AFTER 0.4f    // seconds with both wheels held by the water before they turn flat (not in a short ford)
#define AGAIN_AFTER 2.0f   // the same, once they have stood up: riding along the edge they would go up and down all the time.
                           // This long on real ground and it is FLAT_AFTER again
#define FLAT_S 0.5f        // how long the turn takes
#define UP_AFTER 0.1f      // seconds on real ground before they stand up again
#define UP_S 0.3f
#define REAR_BACK 0.1f     // metres the rear wheel moves back as it turns, clear of its arm

enum { CYCLE_CHASSIS = 0xbb8, CYCLE_WHEELS = 0xdd0, CYCLE_IN_WATER = 0x68f, CYCLE_SURFACE = 0x6f0, CYCLE_SUNK = 0x6f4,
       CYCLE_THROTTLE = 0xe3c };
enum { WHEEL_BODY = 0, WHEEL_DEPTH = 0x18, WHEEL_RADIUS = 0x1c, WHEEL_CONTACT = 0x20, WHEEL_AHEAD = 0x50, WHEEL_SPEED = 0x5c,
       WHEEL_AXLE = 0x68, WHEEL_ON_GROUND = 0x13d };

static _Atomic float under_s;  // seconds the cycle has been mostly under water

// The wheels' turn: whose, when it was last moved on, the seconds on water and on ground, where it goes and where it is
// (0 upright, 1 flat)
static struct { uint64_t cycle, frame; float water, ground; bool flat, stood; } turn;
static _Atomic float turned;

static void turn_wheels(uint64_t cycle, bool water, bool ground, float dt) {
    const uint64_t now = framepace_game_frame();
    float t = atomic_load(&turned);
    if (cycle != turn.cycle || (now - turn.frame > 30 && !water)) {  // (another one, or called again; afloat: a pause)
        memset(&turn, 0, sizeof turn);
        turn.cycle = cycle, t = 0;
    }
    turn.frame = now;
    if (ground) turn.ground += dt, turn.water = 0;
    else {
        turn.ground = 0;
        if (water) turn.water += dt;
    }
    if (turn.flat && turn.ground >= UP_AFTER) turn.flat = false, turn.stood = true;
    if (turn.ground >= AGAIN_AFTER) turn.stood = false;
    if (turn.water >= (turn.stood ? AGAIN_AFTER : FLAT_AFTER)) turn.flat = true;
    atomic_store(&turned, turn.flat ? fminf(t + dt / FLAT_S, 1) : fmaxf(t - dt / UP_S, 0));
}

static float getf(const Cpu *c, int i) { float f; memcpy(&f, &c->v[i], 4); return f; }
static void body_vec(Cpu *c, uint64_t what, uint64_t body, float o[3]) {
    c->x[0] = body;
    guest_call(c, what);
    for (int i = 0; i < 3; i++) o[i] = getf(c, i);
}
static void push(Cpu *c, uint64_t body, const float dv[3], float kg, const float at[3]) {
    const uint64_t s = c->sp;
    c->sp -= 0x20;
    for (int i = 0; i < 3; i++) F(c->sp + (uint64_t)i * 4) = dv[i] * kg, F(c->sp + 0x10 + (uint64_t)i * 4) = at[i];
    c->x[0] = body, c->x[1] = c->sp, c->x[2] = c->sp + 0x10;
    guest_call(c, g_site.body_impulse);
    c->sp = s;
}

// cycle: its actor
void rt_cycle_wheels(Cpu *c, uint64_t cycle) {
    if (__builtin_expect(!g_settings.cycle_on_water, 1)) return;
    const float dt = framepace_frame_ratio() / 30;
    if (!B(cycle + CYCLE_IN_WATER)) {
        atomic_store(&under_s, 0);
        bool ground = false;
        for (uint64_t i = 0; i < 2; i++) ground |= B(LD64(cycle + CYCLE_WHEELS + 8 * i) + WHEEL_ON_GROUND) != 0;
        turn_wheels(cycle, false, ground, dt);
        return;
    }
    if (F(cycle + CYCLE_SUNK) > 0.63f) atomic_store(&under_s, atomic_load(&under_s) + dt);
    else atomic_store(&under_s, 0);

    const Cpu keep = *c;
    c->sp = (c->sp - 0x200) & ~15ull;
    const float top = F(cycle + CYCLE_SURFACE);
    const bool idle = F(cycle + CYCLE_THROTTLE) <= 0;
    const uint64_t chassis = LD64(cycle + CYCLE_CHASSIS);
    int held = 0;
    bool ground = false;
    for (uint64_t i = 0; i < 2; i++) {
        const uint64_t w = LD64(cycle + CYCLE_WHEELS + 8 * i), body = LD64(w + WHEEL_BODY);
        float p[3], v[3];
        body_vec(c, g_site.body_position, body, p);
        body_vec(c, g_site.body_velocity, body, v);
        const float low = p[1] - F(w + WHEEL_RADIUS), under = top - low;
        if (under <= 0 || (B(w + WHEEL_ON_GROUND) && under < FORD)) {
            ground |= B(w + WHEEL_ON_GROUND) != 0;
            continue;
        }
        float ax = F(w + WHEEL_AXLE), az = F(w + WHEEL_AXLE + 0x20);
        const float l = sqrtf(ax * ax + az * az);
        if (l < 0.3f) continue;  // (it lies on its side)
        ax /= l, az /= l;
        const float fx = -az, fz = ax, ahead = v[0] * fx + v[2] * fz, side = v[0] * ax + v[2] * az;
        held++;
        // to its side, up, ahead, and the point
        const float m[12] = {ax, 0, fx, p[0], 0, 1, 0, low, az, 0, fz, p[2]};
        memcpy((void *)(uintptr_t)(w + WHEEL_CONTACT), m, sizeof m);
        F(w + WHEEL_AHEAD) = fx, F(w + WHEEL_AHEAD + 4) = 0, F(w + WHEEL_AHEAD + 8) = fz;
        F(w + WHEEL_SPEED) = ahead * fx, F(w + WHEEL_SPEED + 4) = 0, F(w + WHEEL_SPEED + 8) = ahead * fz;
        F(w + WHEEL_DEPTH) = under;  // (what its spray and ripples go by)
        B(w + WHEEL_ON_GROUND) = 1;

        float lift = WEIGHT * fminf(under / FLOAT_DEPTH, 1) + STIFF * STIFF * (under - FLOAT_DEPTH) - 2 * STIFF * v[1];
        lift = fminf(fmaxf(lift, 0), MOST);
        float d[3] = {-side * fminf(GRIP * dt, 1) * ax, lift * dt, -side * fminf(GRIP * dt, 1) * az};
        if (idle) {
            const float stop = fminf(fabsf(ahead), (DRAG * fabsf(ahead) + DRAG_LAST) * dt) * (ahead < 0 ? 1.f : -1.f);
            d[0] += stop * fx, d[2] += stop * fz;
        }
        push(c, body, d, WHEEL_KG, p);
        push(c, chassis, d, CHASSIS_KG, p);
    }
    cpu_put_back(c, &keep);
    turn_wheels(cycle, held == 2, ground, dt);
}

// A wheel's matrix as its bone is about to get it (three rows of four; wheel 0 the front one): what the bone gets. The
// turn goes about the wheel's own way ahead, so its spin goes on, about an axle that now points up.
uint64_t rt_cycle_wheel_bone(uint64_t cycle, int wheel, uint64_t matrix, uint64_t chassis) {
    static float out[2][12];
    float t = atomic_load_explicit(&turned, memory_order_relaxed);
    if (__builtin_expect(t <= 0, 1)) return matrix;
    if (!g_settings.cycle_on_water) { atomic_store(&turned, 0); return matrix; }
    if (cycle != turn.cycle) return matrix;
    const float *m = (const float *)(uintptr_t)matrix, *b = (const float *)(uintptr_t)chassis;
    // ahead: the axle (its first column) x the chassis's up (its second)
    float f[3] = {m[4] * b[9] - m[8] * b[5], m[8] * b[1] - m[0] * b[9], m[0] * b[5] - m[4] * b[1]};
    const float l = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    if (!(l > 0.3f)) return matrix;
    for (int i = 0; i < 3; i++) f[i] /= l;
    t = t * t * (3 - 2 * t);
    const float s = sinf(t * 1.5707963f), k = cosf(t * 1.5707963f), back = wheel ? REAR_BACK * t : 0;
    float *o = out[wheel];
    for (int j = 0; j < 3; j++) {
        const float x = m[j], y = m[4 + j], z = m[8 + j], d = (f[0] * x + f[1] * y + f[2] * z) * (1 - k);
        o[j] = x * k + (f[1] * z - f[2] * y) * s + f[0] * d;
        o[4 + j] = y * k + (f[2] * x - f[0] * z) * s + f[1] * d;
        o[8 + j] = z * k + (f[0] * y - f[1] * x) * s + f[2] * d;
    }
    for (int i = 0; i < 3; i++) o[4 * i + 3] = m[4 * i + 3] - f[i] * back;
    return (uint64_t)(uintptr_t)o;
}

// The part of it under water, 0 to 1, as the game is about to compare it with the most it stands
float rt_cycle_sunk(float part) {
    return g_settings.cycle_on_water && atomic_load(&under_s) < GONE_S ? 0 : part;
}

RT_ON_RESET(cycle_water_reset) { atomic_store(&under_s, 0), atomic_store(&turned, 0); }
