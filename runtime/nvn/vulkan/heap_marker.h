// "Use less RAM" picked by Automatic (sparse_heap = auto) on a card where the whole heap works too: a lost graphics
// device is remembered, and the next start shares the whole heap instead (device.c). It passes by itself: one start
// after the first loss, 4 after the second, 16 after any more, and at once with another driver or card. Starts are
// counted, not good runs: a card that does no better with the whole heap isn't kept there.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef struct { uint32_t vendor, device, driver, losses, starts; } HeapMarker;

static inline bool heap_marker_parse(const char *s, HeapMarker *m) {
    return sscanf(s, "heap 1 %x %x %x %u %u", &m->vendor, &m->device, &m->driver, &m->losses, &m->starts) == 5;
}
static inline int heap_marker_print(char *s, size_t n, const HeapMarker *m) {
    return snprintf(s, n, "heap 1 %x %x %x %u %u\n", m->vendor, m->device, m->driver, m->losses, m->starts);
}
static inline bool heap_marker_same(const HeapMarker *m, uint32_t vendor, uint32_t device, uint32_t driver) {
    return m->vendor == vendor && m->device == device && m->driver == driver;
}
// A start on this card and driver, m as read: true = the whole heap this time (one start fewer left in m).
static inline bool heap_marker_start(HeapMarker *m, uint32_t vendor, uint32_t device, uint32_t driver) {
    if (!heap_marker_same(m, vendor, device, driver) || !m->starts) return false;
    if (m->starts > 16) m->starts = 16;  // (a damaged file)
    m->starts--;
    return true;
}
// The device was lost with the mode on; m as read, or zeros.
static inline void heap_marker_lost(HeapMarker *m, uint32_t vendor, uint32_t device, uint32_t driver) {
    uint32_t losses = heap_marker_same(m, vendor, device, driver) ? m->losses : 0;
    if (losses < 3) losses++;
    *m = (HeapMarker){vendor, device, driver, losses, losses == 1 ? 1 : losses == 2 ? 4 : 16};
}
