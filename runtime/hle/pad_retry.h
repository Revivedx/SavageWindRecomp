// A controller that connects but can't be opened (input.c). SDL reads a Joy-Con's calibration as it opens it, over
// Bluetooth, and when the answers don't come in time it marks the controller as broken: it is still announced, but no
// later try opens it until SDL's controllers start again. That happens as the other Joy-Con joins and the two become
// one controller: the single one is gone by then, so nothing was left to play with.
// SDL's controllers are started again only while no other one is open (it closes them all), a few times.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define PAD_RETRY_MAX 3
#define PAD_RETRY_NS 2000000000ull  // (the first wait, then twice as long each time)
typedef struct {
    uint64_t at;  // when to start them again; 0: every controller has opened
    int tries;
} PadRetry;

static inline void pad_retry_failed(PadRetry *r, uint64_t now) {
    if (!r->at && r->tries < PAD_RETRY_MAX) r->at = now + (PAD_RETRY_NS << r->tries);
}
// (at stays: the one that failed is still broken, and is tried again once this one is gone)
static inline void pad_retry_opened(PadRetry *r) { r->tries = 0; }
// npads: the controllers open now. True: start them again.
static inline bool pad_retry_due(PadRetry *r, uint64_t now, int npads) {
    if (!r->at || npads || now < r->at) return false;
    r->at = 0;
    r->tries++;
    return true;
}
