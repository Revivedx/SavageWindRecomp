// Focused Linux and Windows tests; include motion.c to exercise the real fusion and source switching without game
// assets.
#include <assert.h>
#include <stdio.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#undef near  // (windef.h's 16-bit pointer keywords, in the way of the helper below)
#undef far
#else
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <zlib.h>
#include "../runtime/hle/motion.c"
#include "../runtime/deck_imu.h"  // (motion.c has it on Linux only; its decoder is tested on every system)

Settings g_settings;
static uint64_t clock_ns = 1000000000ull;
uint64_t plat_now_ns(void) { return clock_ns; }
bool pc_gyro_keyboard_active(void) { return false; }  // (runtime/pc_gyro_scene.c: no shrine apparatus here)
bool settings_handheld(void) { return false; }  // (runtime/settings.c: a desktop, no handheld sensors)

static void checksum(uint8_t *p, size_t n) {
    memset(p + 8, 0, 4);
    uint32_t crc = crc32(0, p, n);  // independent zlib oracle
    for (int i = 0; i < 4; i++) p[8+i] = crc >> (i*8);
}
static void u32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = v >> (i*8); }
static void f32(uint8_t *p, float f) { uint32_t v; memcpy(&v, &f, 4); u32(p, v); }
static void packet(uint8_t p[100], uint32_t type, uint32_t seq, uint64_t ts) {
    memset(p, 0, 100);
    memcpy(p, "DSUS", 4);
    p[4] = 0xe9, p[5] = 3;
    p[6] = type == 0x100001 ? 16 : 84;
    u32(p + 12, 42); u32(p + 16, type);
    p[21] = p[22] = 2; p[31] = 1;
    u32(p + 32, seq); u32(p + 68, ts); u32(p + 72, ts >> 32);
    f32(p + 80, -1); // flat DSU gravity
    checksum(p, p[6] + 16);
}
static void near(double a, double b) { assert(fabs(a-b) < 1e-6); }

static void parsing(void) {
    uint8_t p[101], req[28]; DsuPacket d;
    packet(p, 0x100002, 7, 123456);
    assert(dsu_decode(p, 100, &d));
    assert(d.sequence == 7 && d.timestamp == 123456 && d.server == 42);
    near(d.acc[0], 0); near(d.acc[1], 0); near(d.acc[2], -1);
    // Independent expected mapping, including each gyro axis and a tilted acceleration.
    f32(p+76, .25); f32(p+80, -.5); f32(p+84, .75);
    f32(p+88, 180); f32(p+92, 90); f32(p+96, -45); checksum(p, 100);
    assert(dsu_decode(p, 100, &d));
    near(d.acc[0], .25); near(d.acc[1], -.75); near(d.acc[2], -.5);
    near(d.gyro[0], PI); near(d.gyro[1], -PI/4); near(d.gyro[2], -PI/2);
    for (int n = 0; n < 100; n++) assert(!dsu_decode(p, n, &d));
    p[100] = 99; assert(dsu_decode(p, 101, &d)); // protocol permits trailing bytes
    for (int i = 0; i < 100; i++) { p[i] ^= 0x80; assert(!dsu_decode(p, 100, &d)); p[i] ^= 0x80; }
    f32(p+88, NAN); checksum(p,100); assert(!dsu_decode(p,100,&d));
    f32(p+88, INFINITY); checksum(p,100); assert(!dsu_decode(p,100,&d));
    packet(p,0x100002,1,100); p[20]=4; checksum(p,100); assert(!dsu_decode(p,100,&d));
    p[20]=0; p[6]=83; checksum(p,99); assert(!dsu_decode(p,100,&d));
    // Captured SteamDeckGyroDSU 2.1 version-reply layout (padding included in CRC, type zero).
    memset(p,0,24); memcpy(p,"DSUS",4); p[4]=0xe9; p[5]=3; p[6]=6; p[20]=0xe9; p[21]=3;
    checksum(p,24); assert(dsu_decode(p,24,&d) && d.type==0x100000);
    p[23]=1; assert(!dsu_decode(p,24,&d)); p[23]=0;
    u32(p+16,0x100000); checksum(p,22); assert(dsu_decode(p,22,&d));
    for (uint32_t type=0x100000; type<=0x100002; type++) {
        size_t n=dsu_request(req,123,type,2);
        assert(n==(type==0x100000 ? 20 : 28));
        uint32_t crc=(uint32_t)req[8] | (uint32_t)req[9]<<8 | (uint32_t)req[10]<<16 | (uint32_t)req[11]<<24;
        memset(req+8,0,4); assert(crc==crc32(0,req,n));
        assert(req[12]==123 && req[6]==n-16);
        if (type==0x100001) assert(req[20]==4 && req[27]==3);
        if (type==0x100002) assert(req[20]==1 && req[21]==2);
    }
}

static void freshness(void) {
    DsuClient c={.fd=-1,.slot=0,.server=42}; DsuPacket d; uint8_t p[100];
    packet(p,0x100002,UINT32_MAX,100); assert(dsu_decode(p,100,&d));
    assert(dsu_accept(&c,&d,clock_ns));
    assert(!dsu_accept(&c,&d,clock_ns+1)); // duplicate must not keep motion alive
    d.sequence=0; d.timestamp++; assert(dsu_accept(&c,&d,clock_ns+2)); // wrap
    d.sequence=UINT32_MAX; d.timestamp++; assert(!dsu_accept(&c,&d,clock_ns+3));
    d.sequence=1; d.timestamp=c.timestamp; assert(!dsu_accept(&c,&d,clock_ns+4));
    dsu_expire(&c,clock_ns+2+DSU_TIMEOUT_NS-1); assert(c.fresh);
    dsu_expire(&c,clock_ns+2+DSU_TIMEOUT_NS); assert(!c.fresh && c.slot==-1);
    c.slot=0; d.sequence=1; d.timestamp=1; assert(dsu_accept(&c,&d,clock_ns+DSU_RETRY_NS));
    d.slot=1; assert(!dsu_accept(&c,&d,clock_ns));
    d.slot=0; d.mac[0]=1; assert(!dsu_accept(&c,&d,clock_ns));
}

// The test's own end of the connection, a UDP socket on the loopback: Winsock's or POSIX's (from #860).
#ifdef _WIN32
static intptr_t peer_open(void) {
    WSADATA wsa;
    assert(!WSAStartup(MAKEWORD(2, 2), &wsa));
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    assert(s != INVALID_SOCKET);
    DWORD ms = 1000;  // (blocking with a timeout: a reply that never comes fails the test)
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&ms, sizeof ms);
    return (intptr_t)s;
}
static void peer_close(intptr_t fd) { closesocket((SOCKET)fd); }
static long peer_recv(intptr_t fd, uint8_t *p, size_t n, struct sockaddr_in *from, socklen_t *len) {
    return recvfrom((SOCKET)fd, (char *)p, (int)n, 0, (struct sockaddr *)from, len);
}
static long peer_send(intptr_t fd, const uint8_t *p, size_t n, const struct sockaddr_in *to, socklen_t len) {
    return sendto((SOCKET)fd, (const char *)p, (int)n, 0, (const struct sockaddr *)to, len);
}
static void set_env(const char *name, const char *value) { _putenv_s(name, value); }
#else
static intptr_t peer_open(void) {
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    assert(fd >= 0);
    return fd;
}
static void peer_close(intptr_t fd) { close((int)fd); }
static long peer_recv(intptr_t fd, uint8_t *p, size_t n, struct sockaddr_in *from, socklen_t *len) {
    return recvfrom((int)fd, p, n, 0, (struct sockaddr *)from, len);
}
static long peer_send(intptr_t fd, const uint8_t *p, size_t n, const struct sockaddr_in *to, socklen_t len) {
    return sendto((int)fd, p, n, 0, (const struct sockaddr *)to, len);
}
static void set_env(const char *name, const char *value) { setenv(name, value, 1); }
#endif

static int sample_count;
static void count_sample(const DsuPacket *p, uint32_t gen, void *u) { (void)p; (void)gen; (void)u; sample_count++; }
static void network(void) {
    intptr_t fd=peer_open();
    struct sockaddr_in addr={.sin_family=AF_INET,.sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    assert(!bind(fd,(struct sockaddr *)&addr,sizeof addr));
    socklen_t len=sizeof addr; assert(!getsockname(fd,(struct sockaddr *)&addr,&len));
    char endpoint[64]; snprintf(endpoint,sizeof endpoint,"127.0.0.1:%u",ntohs(addr.sin_port));
    DsuClient c; assert(dsu_init(&c,endpoint,123));
    dsu_poll(&c,clock_ns,count_sample,NULL);
    uint8_t p[100], r[128]; struct sockaddr_in client; len=sizeof client;
    assert(peer_recv(fd,r,sizeof r,&client,&len)==20); assert(r[16]==0);
    assert(peer_recv(fd,r,sizeof r,NULL,NULL)==28); assert(r[16]==1);
    packet(p,0x100001,0,0); assert(peer_send(fd,p,32,&client,len)==32);
    dsu_poll(&c,clock_ns+1,count_sample,NULL); assert(c.slot==0);
    assert(peer_recv(fd,r,sizeof r,NULL,NULL)==28); assert(r[16]==2 && r[20]==1 && r[21]==0);
    packet(p,0x100002,10,1000); assert(peer_send(fd,p,100,&client,len)==100);
    dsu_poll(&c,clock_ns+2,count_sample,NULL); assert(c.fresh && sample_count==1);
    // Restart with new server ID; discovery resets the counter/timestamp epoch.
    packet(p,0x100001,0,0); u32(p+12,99); checksum(p,32);
    peer_send(fd,p,32,&client,len); dsu_poll(&c,clock_ns+3,count_sample,NULL);
    assert(c.server==99 && !c.fresh);
    packet(p,0x100002,1,1); u32(p+12,99); checksum(p,100);
    peer_send(fd,p,100,&client,len); dsu_poll(&c,clock_ns+4,count_sample,NULL);
    assert(c.fresh && sample_count==2);
    dsu_poll(&c,clock_ns+DSU_TIMEOUT_NS+5,count_sample,NULL); assert(!c.fresh && c.slot==-1);
    // Same-ID restart / late server availability recovers via periodic discovery.
    packet(p,0x100001,0,0); u32(p+12,99); checksum(p,32);
    peer_send(fd,p,32,&client,len); dsu_poll(&c,clock_ns+DSU_RETRY_NS,count_sample,NULL);
    packet(p,0x100002,0,0); u32(p+12,99); checksum(p,100);
    peer_send(fd,p,100,&client,len); dsu_poll(&c,clock_ns+DSU_RETRY_NS+1,count_sample,NULL);
    assert(c.fresh && sample_count==3);
    dsu_close(&c); peer_close(fd);
    assert(!dsu_init(&c,"localhost:26760",1)); assert(!dsu_init(&c,"127.0.0.1:0",1));
}

static void selection(void) {
    set_env("SAVAGEWIND_DSU","off");
    backend.enabled=true;
    SDL_Event e={0}; e.gsensor.sensor=SDL_SENSOR_ACCEL; e.gsensor.sensor_timestamp=100;
    e.gsensor.data[1]=SDL_STANDARD_GRAVITY;
    motion_sensor_event(&e); assert(!g.sensors);
    e.gsensor.sensor=SDL_SENSOR_GYRO; e.gsensor.data[1]=0;
    motion_sensor_event(&e); assert(backend.source==1 && g.started);
    near(g.acc[2],-1);
    // Keep upstream's native recovery for controllers with a frozen device clock.
    hs.period = .004;
    clock_ns += 4000000;
    e.gsensor.timestamp = clock_ns;
    e.gsensor.data[0] = .2f;
    motion_sensor_event(&e);
    assert(backend.source == 1 && hs.stalled && hs.fused);
    e.gsensor.data[0] = 0;
    // Invalid SDL data must not refresh the native source.
    uint64_t received = backend.gyro_time;
    clock_ns++;
    e.gsensor.timestamp++;
    e.gsensor.data[0] = NAN;
    motion_sensor_event(&e);
    assert(backend.gyro_time == received);
    e.gsensor.data[0] = 0;
    e.gsensor.timestamp = 0;
    DsuPacket d={.acc={0,0,-1},.gyro={1,2,3},.timestamp=100};
    dsu_sample(&d,1,NULL); assert(backend.source==1); // SDL priority
    clock_ns+=DSU_TIMEOUT_NS; motion_poll(); assert(!g.sensors && backend.source==0);
    dsu_sample(&d,1,NULL); assert(backend.source==2 && g.started);
    g.bias[0]=1; dsu_sample(&d,2,NULL); near(g.bias[0],0); // device epoch resets calibration
    clock_ns++;
    e.gsensor.sensor=SDL_SENSOR_ACCEL; e.gsensor.sensor_timestamp=200; e.gsensor.data[1]=SDL_STANDARD_GRAVITY;
    motion_sensor_event(&e); assert(backend.source==2); // cannot mix DSU gyro with SDL accel
    e.gsensor.sensor=SDL_SENSOR_GYRO; e.gsensor.data[1]=0;
    motion_sensor_event(&e); assert(backend.source==1);
    // Source changes must not synthesize angular velocity in the game-facing states.
    g_settings.motion_sens=1;
    update(clock_ns); select_motion(2); g.started=true; g.q=g.aim_q=euler_quat(1,.4,.3);
    update(clock_ns+20000000);
    for(int i=0;i<3;i++) near(s.ring[s.head].gyro[i],0);
    static char fake;  // (a controller being closed: never read again)
    backend.pad = (SDL_Gamepad *)&fake;
    motion_pad_removed(backend.pad);
    assert(!backend.enabled && !backend.pad);
}
// SDL's sensor fusion (the device's own sensor, no data rate) gives way to a DSU server that answers; a controller's
// own sensors (with a rate) don't, and without DSU the fused sensor is still used (from #860).
static void unrated(void) {
    backend.enabled=true; backend.unrated=true; backend.dsu.fresh=false;
    select_motion(SRC_NONE);
    clock_ns+=4*DSU_TIMEOUT_NS;
    SDL_Event e={0}; e.gsensor.sensor=SDL_SENSOR_ACCEL; e.gsensor.timestamp=clock_ns; e.gsensor.data[1]=SDL_STANDARD_GRAVITY;
    motion_sensor_event(&e);
    e.gsensor.sensor=SDL_SENSOR_GYRO; e.gsensor.data[1]=0; e.gsensor.timestamp=clock_ns+1;
    motion_sensor_event(&e); assert(backend.source==SRC_PAD);
    DsuPacket d={.acc={0,0,-1},.timestamp=1000};
    dsu_sample(&d,7,NULL); assert(backend.source==SRC_PAD);  // no DSU server answering: the fused sensor
    backend.dsu.fresh=true;
    dsu_sample(&d,7,NULL); assert(backend.source==SRC_DSU && g.started);
    e.gsensor.timestamp=clock_ns+2; motion_sensor_event(&e);
    assert(backend.source==SRC_DSU);  // SDL doesn't take it back while DSU answers
    assert(native_fresh(clock_ns) && !native_first(clock_ns));  // (motion_poll: DSU before the fresh fused sensor)
    backend.unrated=false;  // a controller with its own sensors
    e.gsensor.sensor=SDL_SENSOR_ACCEL; e.gsensor.timestamp=clock_ns+3; e.gsensor.data[1]=SDL_STANDARD_GRAVITY;
    motion_sensor_event(&e);
    e.gsensor.sensor=SDL_SENSOR_GYRO; e.gsensor.data[1]=0; e.gsensor.timestamp=clock_ns+4;
    motion_sensor_event(&e); assert(backend.source==SRC_PAD);
    backend.dsu.fresh=false;
    static char fake;
    backend.unrated=true; backend.pad=(SDL_Gamepad *)&fake;
    motion_pad_removed(backend.pad); assert(!backend.unrated && backend.source==SRC_NONE);
}
// Exercise the game-facing path from initially overhead and vertical poses, including
// crossing both poles. At unit sensitivity the output must preserve the physical
// rotation, with no frozen axes or synthetic yaw/roll half-turns. (Sensitivity and
// inversion act on the world's axes since #136: tools/test_motion_sensors.c.)
static void overhead(void) {
    const double poses[] = {0, 79, 89.9, 90, 90.1, 120, 179, 180, -90, -120};
    const int ticks[] = {1, 4, 16};
    for (unsigned rate = 0; rate < sizeof ticks / sizeof ticks[0]; rate++)
    for (unsigned p = 0; p < sizeof poses / sizeof poses[0]; p++)
    for (int axis = 0; axis < 3; axis++)
    for (int inverted = 0; inverted < 1; inverted++) {
        motion_reboot_reset();
        g_settings.motion_sens = inverted ? .5 : 1;
        g_settings.motion_invert = inverted ? MOTION_INVERT_UD | MOTION_INVERT_LR : 0;
        memset(&g, 0, sizeof g);
        g.sensors = g.started = true;
        g.q = g.aim_q = euler_quat(.3, poses[p] * PI / 180, .2);
        backend.source = 2;
        clock_ns += 1000000000;
        update(clock_ns);
        update(clock_ns += SAMPLE_NS);
        for (int i = 0; i < 3; i++) assert(fabs(s.ring[s.head].gyro[i]) < 1e-6);
        g.gyro_ts = clock_ns - ticks[rate] * SAMPLE_NS;
        Mat initial;
        memcpy(initial, s.m, sizeof initial);
        for (int j = 1; j <= 200; j++) {
            // 20 degrees/s about one controller axis, through the singularity.
            double raw[3] = {0};
            raw[axis] = 20 * PI / 180;
            sensor_gyro(raw, clock_ns);
            // q and -q encode the same orientation.
            if (j & 1) g.aim_q = (Quat){-g.aim_q.w, -g.aim_q.x, -g.aim_q.y, -g.aim_q.z};
            update(clock_ns += ticks[rate] * SAMPLE_NS);
            const SixAxisState *st = &s.ring[s.head];
            double scale = axis == 1 ? 1 : inverted ? -.5 : 1;
            for (int i = 0; i < 3; i++) {
                assert(isfinite(st->gyro[i]));
                assert(fabs(st->gyro[i] - (i == axis ? scale * 20 / 360 : 0)) < 1e-5);
            }
            // Independent Rodrigues matrix for a single local-axis rotation.
            double a = j * ticks[rate] * .1 * PI / 180 * scale;
            int u = (axis + 1) % 3, v = (axis + 2) % 3;
            double r[3][3] = {{1,0,0},{0,1,0},{0,0,1}};
            r[u][u] = r[v][v] = cos(a); r[u][v] = -sin(a); r[v][u] = sin(a);
            for (int row = 0; row < 3; row++) for (int col = 0; col < 3; col++) {
                double expected = 0;
                for (int k = 0; k < 3; k++) expected += initial[row][k] * r[k][col];
                assert(fabs(st->dir[col][row] - expected) < 2e-5);
            }
        }
        update(clock_ns += SAMPLE_NS);
        for (int i = 0; i < 3; i++) assert(fabs(s.ring[s.head].gyro[i]) < 1e-6);
    }
    puts("Overhead/vertical poses, pole crossings, all axes, polling rates, quaternion signs, sensitivity/inversion and rest passed");
}
// Replay identical timestamped 250 Hz sensor input with different game polling
// schedules. No wall clock, GPU, display refresh rate or running game is involved.
static void fps_independence(void) {
    const int rates[] = {250, 20, 30, 60, 120, 200, 1000, 0};
    for (int config = 0; config < 3; config++) {
        Mat reference;
        for (unsigned rate = 0; rate < sizeof rates / sizeof rates[0]; rate++) {
            motion_reboot_reset();
            memset(&g, 0, sizeof g);
            g.q = g.aim_q = euler_quat(0, 120 * PI / 180, 0);
            g.sensors = g.started = true;
            g_settings.motion_sens = config == 0 ? 1 : config == 1 ? .5 : 2;
            g_settings.motion_invert = config == 2 ? MOTION_INVERT_UD | MOTION_INVERT_LR : 0;
            uint64_t start = clock_ns += 1000000000;
            update(clock_ns);
            g.gyro_ts = start;
            uint64_t next = start;
            unsigned poll = 0;
            for (int j = 1; j <= 4000; j++) {
                clock_ns = start + j * 1000000ull;
                // Alternating axes make frame-wise sensitivity scaling differ
                // from processing each sensor increment (rotations don't commute).
                if (j % 4 == 0) {
                    double sample = j / 4;
                    double raw[3] = {1.3 * sin(sample * .053), .8 * cos(sample * .071), 1.1 * cos(sample * .037)};
                    sensor_gyro(raw, clock_ns);
                }
                if (clock_ns >= next) {
                    update(clock_ns);
                    poll++;
                    next = rates[rate] ? start + poll * 1000000000ull / rates[rate]
                                      : clock_ns + (poll % 5 == 0 ? 180000000 : 17000000);
                }
            }
            update(clock_ns);
            if (!rate) memcpy(reference, s.m, sizeof reference);
            else {
                double error = 0;
                for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++)
                    error = fmax(error, fabs(s.m[r][c] - reference[r][c]));
                if (error > 2e-5) fprintf(stderr, "FPS dependence: config %d rate %d matrix error %.8f\n", config, rates[rate], error);
                assert(error < 2e-5);
            }
        }
    }
    puts("Identical 250 Hz motion at 20/30/60/120/200/250/1000 FPS and stalls: identical final orientation passed");
}
// The Steam Deck's state report (runtime/deck_imu.c) against SDL's HIDAPI Steam Deck axes and motion_sensor_event's
// SDL -> Switch mapping, written out independently here.
static void deck_report(void) {
    const short acc[3] = {-1126, 1366, 16586}, gyro[3] = {1638, -820, 300};  // (as read from a Deck lying flat, then turned)
    uint8_t p[64] = {1, 0, 9, 64};
    u32(p + 4, 77);
    for (int i = 0; i < 3; i++) {
        p[24 + 2*i] = acc[i] & 0xff, p[25 + 2*i] = (uint16_t)acc[i] >> 8;
        p[30 + 2*i] = gyro[i] & 0xff, p[31 + 2*i] = (uint16_t)gyro[i] >> 8;
    }
    DsuPacket d;
    uint32_t num;
    assert(deck_imu_decode(p, 64, &d, &num) && num == 77);
    const double G = 9.80665, rad = 2000.0 / 32768 * PI / 180;
    double sa[3] = {acc[0] / 32768.0 * 2 * G, acc[2] / 32768.0 * 2 * G, -acc[1] / 32768.0 * 2 * G};
    double sg[3] = {gyro[0] * rad, gyro[2] * rad, -gyro[1] * rad};
    double ea[3] = {-sa[0] / G, sa[2] / G, -sa[1] / G}, eg[3] = {sg[0], -sg[2], sg[1]};
    for (int i = 0; i < 3; i++) assert(fabs(d.acc[i] - ea[i]) < 1e-9 && fabs(d.gyro[i] - eg[i]) < 1e-9);
    assert(d.acc[2] < -0.95);  // flat: gravity down the Switch's Z
    p[2] = 1; assert(!deck_imu_decode(p, 64, &d, &num));  // another report type
    p[2] = 9; assert(!deck_imu_decode(p, 35, &d, &num));
    memset(p + 24, 0, 6); assert(!deck_imu_decode(p, 64, &d, &num));  // no motion in it
    const char *deck_pids[] = {"1205", "12F0", "12FA", "12FB", "12FC", "12FD", "12FE", "12FF"};
    for (size_t i = 0; i < sizeof deck_pids / sizeof *deck_pids; i++) {
        char line[64];
        snprintf(line, sizeof line, "HID_ID=0003:000028DE:0000%s\n", deck_pids[i]);
        assert(deck_imu_hid_id_match(line));
        snprintf(line, sizeof line, "HID_ID=0006:000028DE:0000%s", deck_pids[i]);
        assert(deck_imu_hid_id_match(line));
    }
    assert(!deck_imu_hid_id_match("HID_ID=0003:000028DE:000012F9\n"));
    assert(!deck_imu_hid_id_match("HID_ID=0003:000028DE:00001302\n"));
    assert(!deck_imu_hid_id_match("HID_ID=0003:00000B05:00001B4C\n"));
    assert(!deck_imu_hid_id_match("HID_ID=0003:000028DE:000012FD0\n"));
    puts("Steam Deck state report: axes and scale as SDL's driver passed");
}
int main(void) {
#ifdef _WIN32
    _set_error_mode(_OUT_TO_STDERR);  // (a failed assert prints and exits instead of opening a dialog)
#endif
    parsing(); freshness(); network(); selection(); unrated(); overhead(); fps_independence(); deck_report(); puts("DSU tests passed"); }
