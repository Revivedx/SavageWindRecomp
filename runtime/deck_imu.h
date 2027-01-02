// The Steam Deck's own motion sensors, read from its controller's HID node (Linux). No SDL, threads or blocking reads;
// one short feature request (a USB control transfer) when Steam has turned the sensors off.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "dsu.h"

#define DECK_IMU_PERIOD_NS 4000000ull  // one state report every 4 ms (250 Hz)

typedef struct {
    int fd;
    bool fresh, have_num, failed;
    bool writable;      // the HID node is open for writing: the motion sensors can be switched back on
    bool keep;          // switch them back on when Steam turns them off (SAVAGEWIND_DECK_IMU_KEEP=0: don't)
    bool ask_failed;    // (the log: a failed request is said once)
    uint32_t num;       // the last report's packet number
    uint32_t asks;      // requests sent to switch the motion sensors back on
    uint64_t received;  // host time of the last report
    uint64_t retry;     // next time to look for the device
    uint64_t ask_next;  // the earliest host time for the next request
} DeckImu;

// One 64-byte state report -> fusion axes (as DsuPacket: gravity in G, rad/s), its packet number in *num.
bool deck_imu_decode(const uint8_t *p, size_t n, DsuPacket *out, uint32_t *num);
// A state report with the motion sensors off: zeros where the accelerometer and gyroscope go.
bool deck_imu_report_still(const uint8_t *p, size_t n);
// Matches a uevent HID_ID= line for the Steam Deck or InputPlumber's virtual Deck (deck-uhid) pads.
bool deck_imu_hid_id_match(const char *line);
void deck_imu_init(DeckImu *d);
void deck_imu_close(DeckImu *d);
// Reads the queued reports and hands each to sample (timestamp: microseconds from the packet numbers).
void deck_imu_poll(DeckImu *d, uint64_t now, DsuSampleFn sample, void *user);
