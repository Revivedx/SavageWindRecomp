// In Gaming mode Steam Input takes the Deck's controller and hands the game a virtual gamepad without motion sensors
// (#136), so SDL sees no gyroscope. The controller (28de:1205, interface 2) still sends its state report to every reader
// of its hidraw node, 250 times a second, motion included; Steam keeps reading it too. Report layout and scale cross-
// checked with SDL's HIDAPI Steam Deck driver (zlib) and kmicki/SteamDeckGyroDSU (MIT); an independent implementation.
#include "deck_imu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __linux__
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/ioctl.h>
#include <unistd.h>
#if __has_include(<linux/hidraw.h>)
#include <linux/hidraw.h>
#endif
#ifndef HIDIOCSFEATURE
#define HIDIOCSFEATURE(len) _IOC(_IOC_WRITE | _IOC_READ, 'H', 0x06, len)
#endif
#endif

static int16_t le16s(const uint8_t *p) { return (int16_t)(p[0] | (uint16_t)p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

bool deck_imu_decode(const uint8_t *p, size_t n, DsuPacket *out, uint32_t *num) {
    // Header: report 1, type 9 (the Deck's state), 64 bytes. Then the packet number, buttons and pads; the accelerometer
    // at 24 and the gyroscope at 30 (x, y, z, signed 16-bit: 2 G and 2000 degrees per second at full scale).
    if (n < 36 || p[0] != 1 || p[2] != 9 || p[3] != 64) return false;
    double a[3], w[3];
    for (int i = 0; i < 3; i++) a[i] = le16s(p + 24 + 2 * i) / 16384.0, w[i] = le16s(p + 30 + 2 * i);
    if (a[0] * a[0] + a[1] * a[1] + a[2] * a[2] < 0.01) return false;  // (no motion in the report)
    // SDL's axes are (x, z, -y), then motion_sensor_event's SDL -> Switch mapping: gravity (-x, -y, -z), turn (x, y, z).
    // Flat on a table the Deck reads +1 G on z: (0, 0, -1), as at rest elsewhere.
    const double rad = 2000.0 / 32768 * 3.14159265358979323846 / 180;
    DsuPacket v = {.type = 0x100002, .connected = true};
    for (int i = 0; i < 3; i++) v.acc[i] = -a[i], v.gyro[i] = w[i] * rad;
    *out = v;
    *num = le32(p + 4);
    return true;
}

bool deck_imu_report_still(const uint8_t *p, size_t n) {
    if (n < 36 || p[0] != 1 || p[2] != 9 || p[3] != 64) return false;
    for (int i = 24; i < 36; i++)
        if (p[i]) return false;
    return true;
}

bool deck_imu_hid_id_match(const char *line) {
    // USB (0003) or virtual (0006), Valve vendor (28DE), followed by a 4-hex-digit product ID.
    if (strncmp(line, "HID_ID=0003:000028DE:0000", 25) && strncmp(line, "HID_ID=0006:000028DE:0000", 25))
        return false;
    const char *pid = line + 25;
    // Steam Deck (1205) and InputPlumber's deck-uhid virtual Deck pads: generic (12F0), MSI Claw (12FA),
    // Legion Go 2 (12FB), Zotac Zone (12FC), ROG Ally / ROG Xbox Ally (12FD), Legion Go (12FE), Legion Go S (12FF).
    static const char *const pids[] = {"1205", "12F0", "12FA", "12FB", "12FC", "12FD", "12FE", "12FF"};
    for (size_t i = 0; i < sizeof pids / sizeof *pids; i++) {
        if (!strncmp(pid, pids[i], 4) && (pid[4] == '\0' || pid[4] == '\n' || pid[4] == '\r'))
            return true;
    }
    return false;
}

void deck_imu_init(DeckImu *d) {
    memset(d, 0, sizeof *d);
    d->fd = -1;
    const char *keep = getenv("SAVAGEWIND_DECK_IMU_KEEP");
    d->keep = !keep || atoi(keep);
}

void deck_imu_close(DeckImu *d) {
#ifdef __linux__
    if (d->fd >= 0) close(d->fd);
#endif
    d->fd = -1;
    d->fresh = d->have_num = false;
}

#ifdef __linux__
// The hidraw node of the controller's interface 2 (the one with the state reports), or -1. Also a virtual Deck
// controller (InputPlumber's deck-uhid target on other handhelds - Legion Go, Legion Go S / 2, ROG Ally, MSI Claw,
// Zotac Zone - under Steam Input, #136: made through uhid, so no USB interface): the same state reports
// (deck_imu_decode checks them).
static int open_deck(char *name, size_t size, bool *writable) {
    DIR *dir = opendir("/sys/class/hidraw");
    if (!dir) return -1;
    int fd = -1;
    for (struct dirent *e; fd < 0 && (e = readdir(dir));) {
        if (strncmp(e->d_name, "hidraw", 6)) continue;
        char path[512], link[PATH_MAX], line[256];
        snprintf(path, sizeof path, "/sys/class/hidraw/%s/device/uevent", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        bool deck = false;
        while (fgets(line, sizeof line, f))
            deck |= deck_imu_hid_id_match(line);
        fclose(f);
        snprintf(path, sizeof path, "/sys/class/hidraw/%s/device", e->d_name);
        if (!deck || !realpath(path, link)) continue;  // (the link itself is relative: "../../../0003:28DE:1205.0005")
        char *dev = strrchr(link, '/');  // ".../3-3:1.2/0003:28DE:1205.0005": the interface before it
        bool uhid = strstr(link, "/uhid/") != NULL;  // (".../virtual/misc/uhid/0003:28DE:12FE.0007")
        if (!uhid && (!dev || dev - link < 4 || memcmp(dev - 4, ":1.2", 4))) continue;
        snprintf(path, sizeof path, "/dev/%s", e->d_name);
        // (for writing too: the request that switches the motion sensors back on, ask_motion)
        fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        *writable = fd >= 0;
        if (fd < 0) fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) snprintf(name, size, "%s", path);
        else fprintf(stderr, "[motion] Steam Deck: cannot open %s: %s\n", path, strerror(errno));
    }
    closedir(dir);
    return fd;
}

// Steam turns the Deck's motion sensors off (setting 48, the IMU mode, to 0) while the Steam Input layout in use binds
// nothing to the gyroscope - its default "Gamepad" layout - and on again for its own menus: the state reports keep
// coming, with zeros where the motion goes, so the game lost its motion a few seconds after it started. The Switch's
// sensors are always on, so the game asks for them again: raw accelerometer and gyroscope (0x18, what Steam sets for
// itself) in one ID_SET_SETTINGS_VALUES feature report, as SDL's HIDAPI Steam Deck driver sends its settings; nothing
// else is changed. Asked on the first report without motion, well inside DSU_TIMEOUT_NS, so the source never drops
// (and the fusion keeps its bias); at most every 250 ms, as Steam's next layout switch turns them off again.
// SAVAGEWIND_DECK_IMU_KEEP=0: leave them as Steam sets them.
static void ask_motion(DeckImu *d, uint64_t now) {
    if (!d->keep || !d->writable || now < d->ask_next) return;
    d->ask_next = now + 250000000ull;
    uint8_t b[65] = {0 /* report id */, 0x87 /* ID_SET_SETTINGS_VALUES */, 3 /* one setting */,
                     48 /* SETTING_IMU_MODE */, 0x18 /* SEND_RAW_ACCEL | SEND_RAW_GYRO */, 0};
    if (ioctl(d->fd, HIDIOCSFEATURE(sizeof b), b) < 0) {
        if (!d->ask_failed)
            fprintf(stderr, "[motion] Steam Deck: the motion sensors are off and switching them on failed (%s)\n",
                    strerror(errno));
        d->ask_failed = true;
        return;
    }
    d->asks++;
    if (!(d->asks & (d->asks - 1)))  // (the 1st, 2nd, 4th, 8th...: Steam turns them off at every layout switch)
        fprintf(stderr, "[motion] Steam Deck: Steam Input's layout turned the motion sensors off; switched back on "
                "(%u time%s; SAVAGEWIND_DECK_IMU_KEEP=0: leave them off)\n", d->asks, d->asks == 1 ? "" : "s");
}
#endif

void deck_imu_poll(DeckImu *d, uint64_t now, DsuSampleFn sample, void *user) {
#ifdef __linux__
    if (d->fd < 0) {
        if (d->retry && now < d->retry) return;
        d->retry = now + 2 * DSU_RETRY_NS;
        char name[64];
        d->fd = open_deck(name, sizeof name, &d->writable);
        if (d->fd < 0) {
            if (!d->failed) fprintf(stderr, "[motion] Steam Deck: no controller HID node to read its gyroscope from\n");
            d->failed = true;
            return;
        }
        d->failed = false;
        fprintf(stderr, "[motion] Steam Deck: gyroscope and accelerometer read from %s (Steam Input's gamepad has none)%s\n",
                name, d->writable ? "" : "; read only: when Steam turns them off they stay off");
    }
    if (d->fresh && now - d->received >= DSU_TIMEOUT_NS) d->fresh = d->have_num = false;
    // Bounded work: a frame's worth of reports and some (8 a frame at 30 fps).
    for (int i = 0; i < 256; i++) {
        uint8_t p[64];
        ssize_t n = read(d->fd, p, sizeof p);
        if (n < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                fprintf(stderr, "[motion] Steam Deck: reading the controller failed (%s); trying again\n", strerror(errno));
                deck_imu_close(d);
            }
            break;
        }
        DsuPacket v;
        uint32_t num;
        if (!deck_imu_decode(p, n, &v, &num)) {
            if (deck_imu_report_still(p, (size_t)n)) ask_motion(d, now);
            continue;
        }
        if (d->have_num && num == d->num) continue;
        d->num = num, d->have_num = true;
        d->received = now, d->fresh = true;
        // The packet numbers count 4 ms steps: the sensor's own clock, steady however late the frame reads them (a
        // step back, after 198 days of packets, is a gap the fusion skips).
        v.timestamp = (uint64_t)num * (DECK_IMU_PERIOD_NS / 1000);
        if (sample) sample(&v, 0, user);
    }
#else
    (void)d; (void)now; (void)sample; (void)user;
#endif
}
