// The mouse's motion for the cameras, handed out evenly (runtime/hle/input.c input_cam_frame; tools/test_mouse_pace.c).
// A mouse reports 125 to 1000 times a second or more, each report the motion since the one before. A frame that took
// whatever had come since the last one got one report or two, or none (125 a second at 144 fps: none in one frame of
// eight), and the camera turned in uneven steps under a steady hand (discussion 1953). Here a report's motion lies
// evenly over the time since the report before it, and a frame gets the part up to one report's time ago: that far
// back it is all known. Nothing is averaged, scaled or lost: the frames' parts add up to the reports, and all of it is
// out one report's time after the last one, so the camera stops with the hand.
#pragma once
#include <stdint.h>
#include <string.h>

#define MOUSE_PACE_REPORTS 512        // (a power of 2: half a second at 1000 a second)
#define MOUSE_PACE_GAP_MAX 10000000.  // ns: a longer time between two reports is a hand that lay still, not the mouse's pace

typedef struct {
    struct { uint64_t from, to; double dx, dy; } q[MOUSE_PACE_REPORTS];  // the time a report spans, what is left of it
    unsigned head, n;
    uint64_t last;   // the last report's time
    uint64_t given;  // the motion up to here is out
    double gap;      // ns between two reports, averaged (0: not known yet)
} MousePace;

static inline void mouse_pace_reset(MousePace *p) { memset(p, 0, sizeof *p); }

// A report at time t (ns)
static inline void mouse_pace_add(MousePace *p, uint64_t t, double dx, double dy) {
    if (t < p->last) t = p->last;
    double since = p->last ? (double)(t - p->last) : MOUSE_PACE_GAP_MAX;
    if (since < MOUSE_PACE_GAP_MAX) p->gap = p->gap > 0 ? p->gap + (since - p->gap) * 0.1 : since;
    else since = p->gap;
    p->last = t;
    if (p->n == MOUSE_PACE_REPORTS) {  // (nobody took any for long: it joins the newest one)
        unsigned i = (p->head + p->n - 1) % MOUSE_PACE_REPORTS;
        p->q[i].dx += dx, p->q[i].dy += dy, p->q[i].to = t;
        return;
    }
    unsigned i = (p->head + p->n++) % MOUSE_PACE_REPORTS;
    p->q[i].from = t - (uint64_t)since, p->q[i].to = t, p->q[i].dx = dx, p->q[i].dy = dy;
}

// The motion of the frame that begins at now (ns)
static inline void mouse_pace_take(MousePace *p, uint64_t now, double *dx, double *dy) {
    *dx = *dy = 0;
    uint64_t back = (uint64_t)p->gap, upto = now > back ? now - back : 0;
    if (upto < p->given) upto = p->given;
    p->given = upto;
    while (p->n) {
        uint64_t from = p->q[p->head].from, to = p->q[p->head].to;
        if (upto < to) {
            if (upto <= from) return;
            double k = (double)(upto - from) / (double)(to - from), x = p->q[p->head].dx * k, y = p->q[p->head].dy * k;
            *dx += x, *dy += y;
            p->q[p->head].dx -= x, p->q[p->head].dy -= y, p->q[p->head].from = upto;
            return;
        }
        *dx += p->q[p->head].dx, *dy += p->q[p->head].dy;
        p->head = (p->head + 1) % MOUSE_PACE_REPORTS, p->n--;
    }
}
