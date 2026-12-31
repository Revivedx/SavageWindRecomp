// The game's event flows (BFEVFL files) in memory. runtime/event_flow.c sees every flow the game loads, before it turns
// the file's offsets into addresses; these read one once it has. An event's `next` says which event follows it, so a
// changed `next` skips or reorders part of a cutscene without touching the files.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "hle.h"

void fast_travel_frame(void);                                 // once a presented frame (Gameplay > Skip fast travel animation)
void event_waits_skipped(void);                                // the game's thread: Skip cutscenes skips the scene that plays
void quick_replace_flow(uint64_t file, const char *name);     // runtime/quick_replace.c: the chests' flows

static inline bool flow_range(uint64_t at, uint64_t size) {
    return at >= GUEST_LO && at < GUEST_HI && size <= GUEST_HI - at;
}
static inline uint64_t flow_chart_of(uint64_t file) {
    if (!flow_range(file, 0x40) || LD32(file) != 0x56454642) return 0;  // BFEV
    const uint64_t list = LD64(file + 0x28), chart = flow_range(list, 8) ? LD64(list) : 0;
    return flow_range(chart, 0x48) && LD32(chart) == 0x4c465645 ? chart : 0;  // EVFL
}
static inline bool flow_string(uint64_t s, const char *want) {  // (a length, then the text)
    const size_t n = strlen(want);
    return flow_range(s, 2 + n) && LD16(s) == n && !memcmp((const void *)(uintptr_t)(s + 2), want, n);
}
enum { FLOW_ACTION = 0, FLOW_JOIN = 3, FLOW_SUB = 4 };
static inline uint64_t flow_event(uint64_t chart, int i) {
    const uint64_t events = LD64(chart + 0x30) + 0x28ull * (unsigned)i;
    return i >= 0 && i < LD16(chart + 0x16) && flow_range(events, 0x28) ? events : 0;
}
static inline int flow_next(uint64_t chart, int i) {
    const uint64_t e = flow_event(chart, i);
    return e && (LD8(e + 8) == FLOW_ACTION || LD8(e + 8) == FLOW_JOIN || LD8(e + 8) == FLOW_SUB) ? LD16(e + 0xa) : -1;
}
static inline bool flow_is_action(uint64_t chart, int i, const char *name) {
    const uint64_t e = flow_event(chart, i);
    if (!e || LD8(e + 8) != FLOW_ACTION || LD16(e + 0xc) >= LD16(chart + 0x10)) return false;
    const uint64_t actor = LD64(chart + 0x28) + 0x38ull * LD16(e + 0xc);
    if (!flow_range(actor, 0x38)) return false;
    const uint64_t action = LD64(actor + 0x18) + 8ull * LD16(e + 0xe);
    return flow_range(action, 8) && flow_string(LD64(action), name);
}
static inline bool flow_is_sub(uint64_t chart, int i, const char *flow, const char *entry) {
    const uint64_t e = flow_event(chart, i);
    return e && LD8(e + 8) == FLOW_SUB && flow_string(LD64(e + 0x18), flow) && flow_string(LD64(e + 0x20), entry);
}
// The only such event of the flow, -1 for none or more than one (a mod's own flow: the selector comes first, as before)
static inline int flow_find(uint64_t chart, const char *action, const char *flow, const char *entry) {
    int found = -1;
    for (int i = 0; chart && i < LD16(chart + 0x16); i++)
        if (action ? flow_is_action(chart, i, action) : flow_is_sub(chart, i, flow, entry)) {
            if (found >= 0) return -1;
            found = i;
        }
    return found;
}
static inline int flow_before(uint64_t chart, int i) {
    int found = -1;
    for (int k = 0; chart && i >= 0 && k < LD16(chart + 0x16); k++)
        if (flow_next(chart, k) == i) {
            if (found >= 0) return -1;
            found = k;
        }
    return found;
}
// The address of the whole number `want` or `other` that the event's parameters hold, 0 for none or more than one
static inline uint64_t flow_int(uint64_t chart, int i, int want, int other) {
    const uint64_t e = flow_event(chart, i), params = e ? LD64(e + 0x10) : 0;
    uint64_t found = 0;
    if (!flow_range(params, 0x10)) return 0;
    for (int k = 0, n = LD16(params + 2); k < n && flow_range(params + 0x10 + 8 * k, 8); k++) {
        const uint64_t item = LD64(params + 0x10 + 8 * k);
        if (!flow_range(item, 0x18) || LD8(item) != 2) continue;
        const int v = (int32_t)LD32(item + 0x10);
        if (found || (v != want && v != other)) return 0;
        found = item + 0x10;
    }
    return found;
}
// The address of the text (a length, then the characters) that one of the event's parameters holds, 0 for none
static inline uint64_t flow_param(uint64_t chart, int i, const char *value) {
    const uint64_t e = flow_event(chart, i), params = e ? LD64(e + 0x10) : 0;
    if (!flow_range(params, 0x10)) return 0;
    for (int k = 0, n = LD16(params + 2); k < n && flow_range(params + 0x10 + 8 * k, 8); k++) {
        const uint64_t item = LD64(params + 0x10 + 8 * k);
        if (flow_range(item, 0x18) && LD8(item) == 5 && flow_string(LD64(item + 0x10), value)) return item + 0x10;
    }
    return 0;
}
