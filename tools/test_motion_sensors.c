// Motion from the controller's sensors (runtime/hle/motion.c): sensitivity and inversion on the world's axes (held
// flat and upright as a handheld), lean to turn, repeated reports, the shrine apparatus's own pose, one controller
// seen twice, Steam Input's hidden controllers, the DSU axes, holes and stalls in the stream. No game files.
// make test-gyro
#include <assert.h>
#include <stdio.h>
#include "../runtime/hle/motion.c"
uint64_t rt_log_bytes;  // (rt.h's LOG: runtime/dispatch.c)
void rt_log_capped(void) {}

Settings g_settings = {.motion_sens = 1, .motion_sens_y = 1};
static uint64_t clock_ns = 1000000000ull;
uint64_t plat_now_ns(void) { return clock_ns; }
static bool in_apparatus;
bool pc_gyro_keyboard_active(void) { return in_apparatus; }
bool settings_handheld(void) { return false; }
bool input_pad_focused(void) { return true; }
bool input_pad_sensor_only(SDL_Gamepad *p) { return motion_pad_sensor_only(p); }

static void near(double a, double b, const char *what) {
    if (fabs(a - b) > 1e-6) { fprintf(stderr, "%s: got %.9f, expected %.9f\n", what, a, b); abort(); }
}
static void turn(Mat m, double wx, double wy, double wz, double ex, double ey, double ez, const char *what) {
    double w[3] = {wx, wy, wz}, out[3];
    aim_turn(w, m, out);
    near(out[0], ex, what), near(out[1], ey, what), near(out[2], ez, what);
}
static void settings(float sens, float sens_y, int invert, bool lean) {
    g_settings.motion_sens = sens, g_settings.motion_sens_y = sens_y, g_settings.motion_invert = invert;
    g_settings.motion_lean = lean;
}

// Flat (face up) and upright (face toward the player, a handheld): left / right is the turn about gravity either way
static void world_axes(void) {
    Mat flat, upright;
    quat_mat((Quat){1, 0, 0, 0}, flat);
    quat_mat(euler_quat(0, PI / 2, 0), upright);  // (front up a quarter turn: its Y up, its Z toward the player)
    settings(1, 1, 0, false);
    turn(flat, 1, 2, 3, 1, 2, 3, "flat, unit: unchanged");
    turn(upright, 1, 2, 3, 1, -3, 2, "upright, unit: the same turn in the world");
    settings(2, .5f, 0, false);
    turn(flat, 0, 0, 1, 0, 0, 2, "flat yaw x2");
    turn(flat, 1, 0, 0, 1, 0, 0, "flat pitch x2 x0.5");
    turn(flat, 0, 1, 0, 0, 1, 0, "flat roll kept");
    turn(upright, 0, 1, 0, 0, 0, 2, "upright: its Y is the yaw, x2");  // (it had no sensitivity: #136)
    turn(upright, 1, 0, 0, 1, 0, 0, "upright pitch x2 x0.5");
    turn(upright, 0, 0, -1, 0, 1, 0, "upright lean (about its -Z, forward) kept");
    settings(1, 1, MOTION_INVERT_LR, false);
    turn(upright, 0, 1, 0, 0, 0, -1, "upright, left / right inverted");  // (did nothing: #136)
    turn(upright, 1, 0, 0, 1, 0, 0, "upright pitch not inverted by left / right");
    settings(1, 1, MOTION_INVERT_UD, false);
    turn(upright, 1, 0, 0, -1, 0, 0, "upright, up / down inverted");
    turn(upright, 0, 1, 0, 0, 0, 1, "upright yaw not inverted by up / down");  // (both flipped: #136)
    settings(1, 1, 0, true);
    turn(flat, 0, 1, 0, 0, 0, -1, "flat lean right: turns right");
    turn(upright, 0, 0, -1, 0, 0, -1, "upright lean right: turns right");
    turn(flat, 0, 0, 1, 0, 0, 1, "flat yaw still turns with lean");
    // Tilted 40 degrees (a controller as usually held): a turn about gravity stays a turn about gravity, scaled
    Mat tilted;
    quat_mat(euler_quat(0.3, 40 * PI / 180, 0), tilted);
    settings(3, 1, 0, false);
    double w[3] = {tilted[2][0], tilted[2][1], tilted[2][2]}, out[3];  // (world up in its axes: a pure yaw)
    aim_turn(w, tilted, out);
    near(out[0], 0, "tilted yaw x"), near(out[1], 0, "tilted yaw y"), near(out[2], 3, "tilted yaw x3");
    settings(1, 1, 0, false);
    printf("world axes: flat, upright, tilted; sensitivity, vertical sensitivity, each inversion, lean PASS\n");
}

// Gyroscope readings at 250 Hz turning about SDL's Y (the yaw, held flat), each repeated `copies` times as a
// controller polled faster than its sensor sends them: the turn must not depend on the copies (#759)
static double yaw_after(int copies) {
    motion_reboot_reset();
    memset(&g, 0, sizeof g), g.q.w = g.aim_q.w = 1, g.acc[2] = -1;
    memset(&hs, 0, sizeof hs);
    hs.period = 0.004;  // (SDL's rate for the sensor, 250 Hz: what each copy was timed by)
    memset(&backend, 0, sizeof backend);
    backend.enabled = true, backend.pad_id = 7;
    SDL_Event e = {0};
    e.gsensor.which = 7;
    e.gsensor.sensor = SDL_SENSOR_ACCEL, e.gsensor.data[1] = SDL_STANDARD_GRAVITY;
    e.gsensor.timestamp = clock_ns, e.gsensor.sensor_timestamp = 1000;
    motion_sensor_event(&e);
    for (int i = 0; i <= 250; i++) {
        double t = i / 250.0;
        e.gsensor.sensor = SDL_SENSOR_GYRO;
        e.gsensor.data[0] = 0, e.gsensor.data[2] = 0, e.gsensor.data[1] = (float)(2 * sin(6 * t) + 1);
        e.gsensor.sensor_timestamp = 1000 + (uint64_t)i * 4000000;
        for (int c = 0; c <= copies; c++) {
            clock_ns += 4000000 / (copies + 1);
            e.gsensor.timestamp = clock_ns;
            motion_sensor_event(&e);
        }
        e.gsensor.sensor = SDL_SENSOR_ACCEL;  // (an accelerometer reading now and then keeps the source fresh)
        e.gsensor.timestamp = ++clock_ns, e.gsensor.sensor_timestamp += 1;
        motion_sensor_event(&e);
    }
    assert(backend.source == SRC_PAD && g.started);
    Mat m;
    quat_mat(g.q, m);
    double yaw, pitch, roll;
    euler_of(m, &yaw, &pitch, &roll);
    return yaw;
}
static void repeated_reports(void) {
    double once = yaw_after(0);
    assert(fabs(once) > 0.5);
    double eight = yaw_after(7), thirty = yaw_after(31);
    near(eight, once, "8 copies of each report");
    near(thirty, once, "32 copies of each report");
    assert(hs.repeated > 0);
    printf("repeated reports: 1, 8 and 32 copies of each give the same turn PASS\n");
}

// Gyroscope readings at 250 Hz by the PC's clock whose sensor clock runs `speed` times as fast (a controller that passes
// for a DualShock 4 over its dongle, #136): the yaw turned from 1.2 s to 3 s, once the first second has shown the clock
// is off, must be the one a right clock gives. hole: of every 100 readings, the last `hole` lost (a weak Bluetooth link).
static double yaw_turned(double speed, int hole) {
    motion_reboot_reset();
    memset(&g, 0, sizeof g), g.q.w = g.aim_q.w = 1, g.acc[2] = -1;
    memset(&hs, 0, sizeof hs), memset(&ck, 0, sizeof ck);
    hs.period = 0.004;
    memset(&backend, 0, sizeof backend);
    backend.enabled = true, backend.pad_id = 7;
    SDL_Event e = {0};
    e.gsensor.which = 7;
    e.gsensor.sensor = SDL_SENSOR_ACCEL, e.gsensor.data[1] = SDL_STANDARD_GRAVITY;
    e.gsensor.timestamp = clock_ns, e.gsensor.sensor_timestamp = 1000;
    motion_sensor_event(&e);
    double from = 0;
    for (int i = 0; i <= 750; i++) {
        double t = i / 250.0;
        e.gsensor.sensor = SDL_SENSOR_GYRO;
        e.gsensor.data[0] = 0, e.gsensor.data[2] = 0, e.gsensor.data[1] = (float)(0.6 * sin(5 * t) + 0.3);
        e.gsensor.sensor_timestamp = 1000 + (uint64_t)(i * 4000000.0 * speed);
        clock_ns += 4000000;
        if (i % 100 >= 100 - hole) continue;
        e.gsensor.timestamp = clock_ns;
        motion_sensor_event(&e);
        e.gsensor.sensor = SDL_SENSOR_ACCEL;
        e.gsensor.timestamp = ++clock_ns, e.gsensor.sensor_timestamp += 1;
        motion_sensor_event(&e);
        if (i == 300 || i == 750) {
            Mat m;
            quat_mat(g.q, m);
            double yaw, pitch, roll;
            euler_of(m, &yaw, &pitch, &roll);
            if (i == 300) from = yaw;
            else return yaw - from;
        }
    }
    return 0;
}
static void clock_speed(void) {
    double right = yaw_turned(1, 0);
    assert(fabs(right) > 0.2 && !ck.host);
    double fast = yaw_turned(4, 0);
    assert(ck.host);
    double slow = yaw_turned(0.25, 0);
    assert(ck.host);
    if (fabs(fast - right) > 0.01 || fabs(slow - right) > 0.01) {
        fprintf(stderr, "sensor clock x4: %.4f, x0.25: %.4f, right: %.4f rad\n", fast, slow, right);
        abort();
    }
    // Holes of 0.12 s every 0.4 s: a right clock stays the sensor's (it was taken for one at 0.7 times the PC's, and
    // every reading timed by the PC's made up a share of the holes); a wrong one is still caught, the same turn again
    double holes = yaw_turned(1, 30);
    if (ck.host) {
        fprintf(stderr, "a right sensor clock with holes in the stream taken for a wrong one\n");
        abort();
    }
    double fast_holes = yaw_turned(4, 30);
    assert(ck.host);
    if (fabs(fast_holes - holes) > 0.01) {
        fprintf(stderr, "with holes, sensor clock x4: %.4f, right: %.4f rad\n", fast_holes, holes);
        abort();
    }
    printf("sensor clock at 4 and 0.25 times the PC's: timed by the PC's clock, the same turn as a right one; holes in "
           "the stream don't make a right clock look wrong PASS\n");
}

// At a shrine apparatus the game gets the controller as it is held (gravity agrees), whatever the sensitivity
static void apparatus_pose(void) {
    settings(3, 1, MOTION_INVERT_UD, false);
    motion_reboot_reset();
    memset(&g, 0, sizeof g);
    g.sensors = g.started = true;
    g.q = euler_quat(0.2, 35 * PI / 180, -20 * PI / 180);
    g.aim_q = euler_quat(0.6, 105 * PI / 180, -20 * PI / 180);  // (sensitivity x3 and inverted: not the real tilt)
    Mat m;
    quat_mat(g.q, m);
    for (int i = 0; i < 3; i++) g.acc[i] = -m[2][i], g.lin[i] = 0;
    in_apparatus = true;
    update(clock_ns += 1000000);
    update(clock_ns += 20000000);
    const SixAxisState *st = &s.ring[s.head];
    for (int i = 0; i < 3; i++) near(st->acc[i], g.acc[i], "apparatus: the controller's own gravity");
    in_apparatus = false;
    update(clock_ns += 20000000);
    st = &s.ring[s.head];
    double d = 0;
    for (int i = 0; i < 3; i++) d += fabs(st->acc[i] - g.acc[i]);
    assert(d > 0.1);  // (motion aiming: the aim's pose)
    for (int i = 0; i < 3; i++) assert(fabs(st->gyro[i]) < 1e-6);  // (a change of pose, no turn made up)
    settings(1, 1, 0, false);
    printf("shrine apparatus: the controller's own pose at any sensitivity, no turn made up on the change PASS\n");
}

static void twins_found(void) {
    memset(presses, 0, sizeof presses), memset(twins, 0, sizeof twins);
    uint64_t t = 5000000000ull;
    assert(!motion_pad_pressed(1, t));
    assert(!motion_pad_pressed(2, t + 6000000));  // (the virtual pad, 6 ms later: one hit)
    assert(!motion_pads_twins(1, 2));
    assert(!motion_pad_pressed(2, t + 7000000));  // (the same press seen again: no second hit)
    assert(!motion_pad_pressed(3, t + 900000000));
    assert(!motion_pad_pressed(1, t + 1000000000));
    assert(motion_pad_pressed(2, t + 1004000000));  // (second press: twins)
    assert(motion_pads_twins(1, 2) && motion_pads_twins(2, 1));
    assert(!motion_pads_twins(1, 3) && !motion_pads_twins(2, 3));
    assert(!motion_pad_pressed(3, t + 2000000000));
    assert(!motion_pad_pressed(4, t + 2100000000));  // (100 ms apart: two players, not a twin)
    assert(!motion_pad_pressed(3, t + 3000000000ull));
    assert(!motion_pad_pressed(4, t + 3200000000ull));
    assert(!motion_pads_twins(3, 4));
    printf("twins: two presses within 50 ms pair two controllers, apart they don't PASS\n");
}

static void steam_hidden(void) {
    nhidden = 0;
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES, "0x054c/0x0ce6,0x28de/0x1205, 0x057e/0x2009");
    motion_before_sdl_init();
    assert(nhidden == 1);
    assert(hidden[0].vendor == 0x054c && hidden[0].product == 0x0ce6);
    // (Valve's and Nintendo's stay hidden: SDL's drivers for them restart the controller Steam is using, #136)
    assert(!strcmp(SDL_GetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES), "0x28de/0x1205,0x057e/0x2009"));
    printf("Steam Input: its hidden controllers opened for their sensors, Valve's and Nintendo's kept hidden PASS\n");
}

// A handheld and an external pad both have Steam virtual controllers. Only the external
// pad's unique physical sensor may match its ids; an unrelated or identical second pad is not guessed.
static SDL_JoystickID sensor_test_pad(uint16_t vendor, uint16_t product, bool sensors) {
    SDL_VirtualJoystickSensorDesc sensor[] = {{SDL_SENSOR_GYRO, 120}, {SDL_SENSOR_ACCEL, 120}};
    SDL_VirtualJoystickDesc desc = {0};
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.vendor_id = vendor, desc.product_id = product;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT, desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1;
    desc.button_mask = (1u << SDL_GAMEPAD_BUTTON_COUNT) - 1;
    desc.name = "Motion association test";
    desc.nsensors = sensors ? 2 : 0, desc.sensors = sensors ? sensor : NULL;
    SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
    assert(id);
    return id;
}

static void steam_sensor_identity(void) {
    assert(SDL_Init(SDL_INIT_GAMEPAD));
    nhidden = 1, hidden[0].vendor = 0x2dc8, hidden[0].product = 0x6012;
    SDL_JoystickID ids[] = {
        sensor_test_pad(0x2dc8, 0x6012, false),  // external Steam virtual pad
        sensor_test_pad(0x28de, 0x12fd, false), // handheld Steam virtual pad
        sensor_test_pad(0x2dc8, 0x6012, true),  // physical external sensor
        sensor_test_pad(0x054c, 0x0ce6, true),  // unrelated sensor
        sensor_test_pad(0x2dc8, 0x6012, true),  // a second identical pad: ambiguous
    };
    SDL_Gamepad *pads[5];
    for (int i = 0; i < 5; i++) { pads[i] = SDL_OpenGamepad(ids[i]); assert(pads[i]); }
    assert(steam_sensor_match(pads[0], pads, 4) == pads[2]);
    assert(steam_sensor_match(pads[1], pads, 4) == NULL); // return to the handheld's fallback
    assert(steam_sensor_match(pads[0], pads, 2) == NULL); // disconnected external sensor
    assert(steam_sensor_match(pads[0], pads, 5) == NULL); // do not guess between identical pads
    nhidden = 0;
    assert(steam_sensor_match(pads[0], pads, 4) == NULL); // only a sensor hidden by Steam
    for (int i = 0; i < 5; i++) { SDL_CloseGamepad(pads[i]); assert(SDL_DetachVirtualJoystick(ids[i])); }
    SDL_Quit();
    printf("Steam Input sensor identity: external, handheld, disconnected and ambiguous PASS\n");
}

// A controller whose reports stop for a while (a DualSense on a weak Bluetooth link), through SDL as the window loop
// takes it: its events, then motion_poll. SDL still holds its last reading. The source goes when the half second is up
// and stays gone until a new reading comes (it came straight back on the stale one, went again half a second later,
// and the motion started over twice each time); the sensors are re-armed only after 1.2 s without a reading, and
// not as they are turned on.
static SDL_Joystick *stall_joy;
static uint64_t stall_ts;
static int stall_drops, stall_returns;
static void stall_step(bool reading) {
    if (reading) {
        float gyro[3] = {0, 0.3f, 0}, acc[3] = {0, SDL_STANDARD_GRAVITY, 0};
        gyro[1] += (float)(stall_ts % 7) * 0.01f;  // (a hand's tremor: every reading its own)
        stall_ts += 4000000;
        assert(SDL_SendJoystickVirtualSensorData(stall_joy, SDL_SENSOR_GYRO, stall_ts, gyro, 3));
        assert(SDL_SendJoystickVirtualSensorData(stall_joy, SDL_SENSOR_ACCEL, stall_ts, acc, 3));
    }
    clock_ns += 4000000;
    int before = backend.source;
    SDL_Event e;
    while (SDL_PollEvent(&e))
        if (e.type == SDL_EVENT_GAMEPAD_SENSOR_UPDATE) e.gsensor.timestamp = clock_ns, motion_sensor_event(&e);
    motion_poll();
    if (before == SRC_PAD && backend.source != SRC_PAD) stall_drops++;
    if (before != SRC_PAD && backend.source == SRC_PAD) stall_returns++;
}
static void stalled_stream(void) {
    putenv("SAVAGEWIND_DSU=off");
    assert(SDL_Init(SDL_INIT_GAMEPAD));
    SDL_JoystickID id = sensor_test_pad(0x054c, 0x0ce6, true);
    SDL_Gamepad *pad = SDL_OpenGamepad(id);
    assert(pad);
    stall_joy = SDL_GetGamepadJoystick(pad);
    motion_reboot_reset();
    memset(&g, 0, sizeof g), g.q.w = g.aim_q.w = 1, g.acc[2] = -1;
    memset(&hs, 0, sizeof hs), memset(&ck, 0, sizeof ck), memset(&backend, 0, sizeof backend);
    nhidden = 0;
    motion_pads(pad, &pad, 1);
    assert(backend.enabled && backend.pad == pad && backend.pad_why == PAD_IN_USE);
    stall_step(false);  // (a window loop turn before its first reading: no re-arm yet)
    assert(backend.rearm_count == 0);
    for (int i = 0; i < 250; i++) stall_step(true);  // (1 s of readings)
    assert(backend.source == SRC_PAD && backend.rearm_count == 0 && !stall_drops);
    stall_returns = 0;
    for (int i = 0; i < 250; i++) stall_step(false);  // (1 s without)
    if (stall_drops != 1 || stall_returns || backend.source != SRC_NONE) {
        fprintf(stderr, "stalled stream: the source went %d times, came back %d times on SDL's last reading\n",
                stall_drops, stall_returns);
        abort();
    }
    assert(backend.rearm_count == 0);  // (silent 1 s: not yet)
    for (int i = 0; i < 75; i++) stall_step(false);  // (1.3 s)
    assert(backend.rearm_count == 1 && backend.enabled);
    for (int i = 0; i < 100; i++) stall_step(true);  // (the readings again)
    assert(backend.source == SRC_PAD && backend.rearm_count == 0 && stall_returns == 1);
    SDL_CloseGamepad(pad);
    assert(SDL_DetachVirtualJoystick(id));
    SDL_Quit();
    printf("stalled stream: the source goes once and comes back with the next reading, not SDL's last one; re-armed "
           "after 1.2 s without a reading PASS\n");
}

static void dsu_axes(void) {
    snprintf(g_settings.motion_dsu_axes, sizeof g_settings.motion_dsu_axes, "pitch roll -yaw");
    dsu_axes_parse();
    assert(dsu_axis[0] == 0 && dsu_axis[1] == 2 && dsu_axis[2] == 1);
    assert(dsu_sign[0] == 1 && dsu_sign[1] == 1 && dsu_sign[2] == -1);
    snprintf(g_settings.motion_dsu_axes, sizeof g_settings.motion_dsu_axes, "pitch pitch roll");
    dsu_axes_parse();  // (refused: kept)
    assert(dsu_axis[1] == 2 && dsu_sign[2] == -1);
    g_settings.motion_dsu_axes[0] = 0;
    printf("DSU axes: a server's order and signs set right, a wrong setting refused PASS\n");
}

// An accelerometer at another scale (a Switch Pro Controller over USB read 2.05 G lying still, #1365): gravity still
// levels the tilt and the gyroscope's bias is still learnt, so a biased gyroscope doesn't tilt it over minutes
static void scaled_accel(void) {
    select_motion(SRC_PAD);
    settings(1, 1, 0, false);
    double acc[3] = {0, 0, -2.05}, gyro[3] = {0.03, 0, 0};  // flat, still; 1.7 degrees/s of bias about its X
    for (int i = 0; i < 200 * 20; i++) {
        sensor_accel(acc);
        fuse_gyro(gyro, 0.005);
    }
    Mat m;
    quat_mat(g.q, m);
    double tilt = acos(m[2][2] > 1 ? 1 : m[2][2]) * 180 / PI;
    if (tilt > 2) { fprintf(stderr, "scaled accelerometer: tilted %.1f degrees after 20 s\n", tilt); abort(); }
    near(g.acc[2], -1, "scaled accelerometer: taken as 1 G");
    if (fabs(g.bias[0] - 0.03) > 0.005) { fprintf(stderr, "scaled accelerometer: bias %.4f, expected 0.03\n", g.bias[0]); abort(); }
    select_motion(SRC_NONE);
    printf("accelerometer at 2.05 G: taken as 1 G, the tilt levelled, the bias learnt PASS\n");
}

// A fast level turn: the controller swings around the player's wrists, so the accelerometer reads the swing with gravity
// and still about 1 G (0.6 G sideways, 1.17 G in all). The tilt must stay level (#1646: it went some 7 degrees off)
static void fast_turn(void) {
    select_motion(SRC_PAD);
    settings(1, 1, 0, false);
    double flat[3] = {0, 0, -1}, swung[3] = {0, 0.6, -1}, still[3] = {0, 0, 0}, yaw[3] = {0, 0, 6.5};
    for (int i = 0; i < 200; i++) { sensor_accel(flat); fuse_gyro(still, 0.005); }
    double worst = 0;
    for (int i = 0; i < 200; i++) {
        yaw[2] = i / 50 % 2 ? -6.5 : 6.5;  // (side to side: the swing stays on the same side)
        sensor_accel(swung);
        fuse_gyro(yaw, 0.005);
        Mat m;
        quat_mat(g.q, m);
        worst = fmax(worst, acos(m[2][2] > 1 ? 1 : m[2][2]) * 180 / PI);
    }
    if (worst > 1) { fprintf(stderr, "fast turn: tilted %.1f degrees\n", worst); abort(); }
    select_motion(SRC_NONE);
    printf("fast level turn: the tilt stays level PASS\n");
}

// The controller on the table (a bias of 1.5 degrees/s), then steady hands following something at 2 degrees a second for
// ten seconds, then holding still: the aim follows all of it and stays there. (The turn was learnt as the bias: the aim
// made a quarter of it and then went back, #1646.) A bias that changes is still learnt on the table.
static void slow_turn(void) {
    select_motion(SRC_PAD);
    settings(1, 1, 0, false);
    double flat[3] = {0, 0, -1}, b = 1.5 * PI / 180, at[3] = {0};
    sensor_accel(flat);
    for (int i = 0; i < 25 * 250; i++) {
        double t = i * 0.004, shake = t > 5 ? 0.01 : 0;
        double w[3] = {shake * sin(t * 9), shake * sin(t * 7 + 1), b + shake * sin(t * 8) + (t > 5 && t <= 15 ? 2 * PI / 180 : 0)};
        sensor_accel(flat);
        fuse_gyro(w, 0.004);
        Mat m;
        quat_mat(g.aim_q, m);
        if (i == 5 * 250 || i == 15 * 250 || i == 25 * 250 - 1) at[i / (10 * 250)] = atan2(-m[0][1], m[1][1]) * 180 / PI;
    }
    if (fabs(at[1] - at[0] - 20) > 1.5 || fabs(at[2] - at[1]) > 1.5) {
        fprintf(stderr, "slow turn: %.1f of 20 degrees, then %.1f by itself\n", at[1] - at[0], at[2] - at[1]);
        abort();
    }
    double moved[3] = {0, 0, 4 * PI / 180};
    for (int i = 0; i < 4 * 250; i++) fuse_gyro(moved, 0.004);
    near(round((g.bias[2] - moved[2]) * 1e3), 0, "a new bias on the table");
    select_motion(SRC_NONE);
    printf("a slow steady turn: followed, not taken for the gyroscope's bias PASS\n");
}

// Two minutes of aiming about, then the controller held level: with any sensitivity and inversion the aim ends near
// level too, and a turn up takes it straight up (down when inverted). With twice the sensitivity it had ended on its
// side, and up went sideways (#1646)
static void aim_after_turns(float sens, float sens_y, int invert, bool lean) {
    select_motion(SRC_PAD);
    settings(sens, sens_y, invert, lean);
    Mat a, b;
    quat_mat((Quat){1, 0, 0, 0}, a);
    double still[3] = {0, 0, -1}, w[3];
    sensor_accel(still);
    for (int i = 1; i <= 120 * 250; i++) {
        double t = i * 0.004, part = fmin(1, fmin(t, 120 - t));
        euler_mat(part * (0.8 * sin(t * 0.4) + 0.4 * sin(t * 1.1 + 1)) + t / 60, part * (0.35 * sin(t * 0.7 + 2) + 0.2 * sin(t * 1.9)),
                  part * (0.3 * sin(t * 0.5 + 1) + 0.15 * sin(t * 1.3 + 2)), b);
        pose_turn(a, b, w);
        for (int k = 0; k < 3; k++) w[k] /= 0.004;
        double acc[3] = {-b[2][0], -b[2][1], -b[2][2]};
        sensor_accel(acc);
        fuse_gyro(w, 0.004);
        memcpy(a, b, sizeof a);
        if (sens == 1 && sens_y == 1 && !invert && !lean)
            near(fabs(g.q.w * g.aim_q.w + g.q.x * g.aim_q.x + g.q.y * g.aim_q.y + g.q.z * g.aim_q.z), 1, "unit: the controller's own pose");
    }
    double quiet[3] = {0, 0, 0}, up[3] = {1, 0, 0};
    for (int i = 0; i < 500; i++) fuse_gyro(quiet, 0.004);  // (held still for two seconds)
    quat_mat(g.aim_q, a);
    for (int i = 0; i < 25; i++) fuse_gyro(up, 0.004);
    quat_mat(g.aim_q, b);
    double side = atan2(a[0][1] * b[1][1] - a[1][1] * b[0][1], a[0][1] * b[0][1] + a[1][1] * b[1][1]) * 180 / PI;
    double rise = (asin(b[2][1]) - asin(a[2][1])) * 180 / PI * (invert & MOTION_INVERT_UD ? -1 : 1), roll = asin(a[2][0]) * 180 / PI;
    double high = asin(a[2][1]) * 180 / PI;
    if (fabs(roll) > 15 || fabs(high) > 10 || rise < 4 || fabs(side) > rise * 0.15) {
        fprintf(stderr, "aim after turns (%.1f x %.1f, inverted %d, lean %d): leans %.1f degrees, %.1f up; up took it %.1f up and %.1f sideways\n",
                sens, sens_y, invert, lean, roll, high, rise, side);
        abort();
    }
    select_motion(SRC_NONE);
}

// A DualSense at a shrine apparatus (#1685), as SDL's events at 250 Hz: `seconds` of it turning by w (rad/s, Switch
// axes), `hand` adding the unsteadiness of the hands holding it, while the sticks are where they are. real: its true pose.
static Quat real;
static float stick_lx, stick_rx;
static bool play_gyro_driven;  // the game got the sensors' pose at the end
static void play(double seconds, double wx, double wy, double wz, bool hand) {
    static uint64_t sensor_ts = 1000;
    static int tick;
    for (int i = 0, n = (int)(seconds * 250 + 0.5); i < n; i++, tick++) {
        double shake = hand ? 0.03 : 0, w[3] = {wx + shake * sin(tick * 0.15), wy + shake * sin(tick * 0.11), wz};
        real = qnorm(qmul(real, rotation_step(w, 0.004)));
        Mat m;
        quat_mat(real, m);
        clock_ns += 4000000, sensor_ts += 4000000;
        SDL_Event e = {0};
        e.gsensor.which = 7, e.gsensor.timestamp = clock_ns, e.gsensor.sensor_timestamp = sensor_ts;
        e.gsensor.sensor = SDL_SENSOR_ACCEL;  // (SDL's axes: X right, Y up, Z toward the player)
        e.gsensor.data[0] = (float)(m[2][0] * SDL_STANDARD_GRAVITY), e.gsensor.data[1] = (float)(m[2][2] * SDL_STANDARD_GRAVITY);
        e.gsensor.data[2] = (float)(-m[2][1] * SDL_STANDARD_GRAVITY);
        motion_sensor_event(&e);
        e.gsensor.sensor = SDL_SENSOR_GYRO;
        e.gsensor.data[0] = (float)w[0], e.gsensor.data[1] = (float)w[2], e.gsensor.data[2] = (float)-w[1];
        motion_sensor_event(&e);
        if (tick % 4 == 0) motion_dualstick(stick_lx, 0, stick_rx, 0, 0.016, false);
        update(clock_ns);
    }
    // the sensors' pose reached the game: gravity as the real controller has it
    Mat m;
    quat_mat(real, m);
    double d = 0;
    for (int i = 0; i < 3; i++) d += fabs(s.ring[s.head].acc[i] + m[2][i]);
    play_gyro_driven = s.src > 0 && d < 0.1;
}
static void play_start(void) {
    motion_reboot_reset();
    select_motion(SRC_NONE);
    memset(&g, 0, sizeof g), g.q.w = g.aim_q.w = 1, g.acc[2] = -1;
    memset(&hs, 0, sizeof hs), memset(&ck, 0, sizeof ck);
    memset(&backend, 0, sizeof backend);
    backend.enabled = true, backend.pad_id = 7;
    real = (Quat){1, 0, 0, 0};
    stick_lx = stick_rx = 0;
    in_apparatus = true;
    play(0.5, 0, 0, 0, true);
}
static void sticks_and_sensors(void) {
    settings(1, 1, 0, false);
    g_settings.shrine_stick_sens = 1;
    // In the hands: the sticks, however far and long, leave it to the gyroscope
    play_start();
    play(2, 0.2, 0, 0, true);
    assert(play_gyro_driven);
    for (int k = 0; k < 6; k++) {
        stick_lx = k % 2 ? 1 : -1, stick_rx = k % 3 ? 0.6f : 0;
        play(0.7, 0, 0.3, 0, true);
        assert(play_gyro_driven);
    }
    play(3, 0, 0, 0, true);  // (held steady, a stick held)
    assert(play_gyro_driven);
    stick_lx = stick_rx = 0;
    play(1, -0.4, 0, 0, true);
    assert(play_gyro_driven);
    // The mouse takes over when it is used, and keeps its pose
    motion_gizmo_arcball((float)cos(0.3), (float)sin(0.3), 0, 0);
    play(2, 0, 0, 0, true);
    assert(s.src == 0 && virtual_posed());
    motion_mouse(50, 50);  // (without the tilt key the mouse moves nothing)
    // ... until the controller is tilted
    play(0.8, 0, 0.6, 0, true);
    assert(play_gyro_driven && !virtual_posed());
    // ... or its stick pushed
    motion_gizmo_arcball((float)cos(0.3), (float)sin(0.3), 0, 0);
    play(1, 0, 0, 0, true);
    assert(s.src == 0);
    stick_lx = 1;
    play(0.2, 0, 0, 0, true);
    assert(play_gyro_driven);
    // ... but not while the mouse is at it
    stick_lx = 0;
    for (int k = 0; k < 20; k++) {
        motion_gizmo_arcball((float)cos(0.02), (float)sin(0.02), 0, 0);
        play(0.1, 0, k % 2 ? 1 : -1, 0, true);
        assert(s.src == 0);
    }
    // The gyro keys the same
    play_start();
    motion_keyboard(1, 0, 0, false);
    play(1, 0, 0.5, 0, true);
    assert(s.src == 0);
    motion_keyboard(0, 0, 0, false);
    play(1.5, 0, -0.5, 0, true);
    assert(play_gyro_driven);
    // Lying still (a handheld on its dock): the sticks turn it, and go on from any position; picked up, the gyroscope again
    play_start();
    play(2, 0, 0, 0, false);
    stick_lx = 0.4f;
    play(0.5, 0, 0, 0, false);
    assert(play_gyro_driven);
    stick_lx = 1;
    play(0.5, 0, 0, 0, false);
    assert(s.src == 0);
    stick_lx = 0.2f;
    double roll = virtual_roll();
    play(0.5, 0, 0, 0, false);
    assert(s.src == 0 && virtual_roll() > roll + 0.1);
    stick_lx = 0;
    play(60, 0, 0, 0, false);
    assert(s.src == 0);
    play(1, 0.5, 0, 0, true);
    assert(play_gyro_driven);
    in_apparatus = false;
    select_motion(SRC_NONE);
    printf("shrine apparatus: the sticks leave it to a gyroscope in the hands, the mouse and keys take over while used, the "
           "sticks with the controller lying still PASS\n");
}

// A steady level turn (1 rad/s for 3 seconds) read once a frame: what the game adds up from the newest sample's speed is
// the turn made at any frame rate, no frame finds the controller standing still, and the sample numbers never go back.
// Above 200 fps some frames found no new sample and the game's aim all but stopped (#1856)
static void every_frame(void) {
    static const int rates[] = {30, 60, 120, 144, 240, 300, 360};
    for (int k = 0; k < (int)(sizeof rates / sizeof rates[0]); k++) {
        motion_reboot_reset();
        memset(&g, 0, sizeof g), g.q.w = g.aim_q.w = 1, g.acc[2] = -1;
        g.sensors = g.started = true;
        double turned = 0, dt = 1.0 / rates[k];
        int64_t number = 0;
        int still = 0;
        for (int i = 0; i < rates[k] * 3; i++) {
            clock_ns += (uint64_t)(1e9 * dt);
            g.aim_q = euler_quat(i * dt, 0, 0);
            update(clock_ns), deliver(clock_ns);
            const SixAxisState *st = &s.out[s.out_head];
            assert(st->sampling_number >= number);
            if (i > rates[k] / 2 && (st->sampling_number == number || st->gyro[2] < 0.05f)) still++;
            number = st->sampling_number;
            turned += st->gyro[2] * 2 * PI * dt;
        }
        if (still || fabs(turned - 3) > 0.15) {
            fprintf(stderr, "%d fps: turned %.3f of 3 rad, %d frames standing still\n", rates[k], turned, still);
            abort();
        }
    }
    printf("a steady turn read at 30 to 360 fps: the same turn, new in every frame PASS\n");
}

int main(void) {
    world_axes();
    repeated_reports();
    clock_speed();
    apparatus_pose();
    twins_found();
    steam_sensor_identity();
    stalled_stream();
    steam_hidden();
    dsu_axes();
    scaled_accel();
    fast_turn();
    slow_turn();
    for (int k = 0; k < 16; k++) aim_after_turns(k & 1 ? 2 : 1, k & 2 ? 1.5f : 1, k & 4 ? MOTION_INVERT_LR | MOTION_INVERT_UD : 0, k & 8);
    settings(1, 1, 0, false);
    printf("two minutes of aiming at any sensitivity: the aim ends near level, up is up PASS\n");
    every_frame();
    sticks_and_sensors();
    return 0;
}
