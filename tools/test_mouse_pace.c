// The mouse camera's motion over the frames (runtime/mouse_pace.h): even under a steady hand, exact in total, out at once
#include <assert.h>
#include <math.h>
#include <stdio.h>

#include "mouse_pace.h"

#define MS 1000000ull

// A steady hand, 1 count a millisecond, on a mouse of hz reports a second, for `frames` frames at fps. The spread of the
// frames' motion over its mean; raw: as it was, each frame all that had come
static double uneven(double hz, double fps, int frames, double *raw_uneven, double *most_back) {
    static MousePace p;
    mouse_pace_reset(&p);
    double report = 1e9 / hz, next = 1e9 + report * 0.37, each = 1000 / hz, came = 0, out = 0, sum[2] = {0}, sq[2] = {0};
    int n = 0;
    *most_back = 0;
    for (int i = 1; i <= frames; i++) {
        double t = 1e9 + i * 1e9 / fps, raw = 0, x, y;
        for (; next <= t; next += report) mouse_pace_add(&p, (uint64_t)next, each, -each), raw += each;
        mouse_pace_take(&p, (uint64_t)t, &x, &y);
        assert(x >= 0 && fabs(x + y) < 1e-9);
        came += raw, out += x;
        *most_back = fmax(*most_back, came - out);
        if (i <= frames / 10) continue;  // (the mouse's pace is found in the first reports)
        n++;
        sum[0] += raw, sq[0] += raw * raw, sum[1] += x, sq[1] += x * x;
    }
    double x, y;
    mouse_pace_take(&p, (uint64_t)next + 20 * MS, &x, &y);
    assert(fabs(out + x - came) < 1e-6 && !p.n);
    double u[2];
    for (int k = 0; k < 2; k++) u[k] = sqrt(fmax(0, sq[k] / n - sum[k] / n * (sum[k] / n))) / (sum[k] / n);
    *raw_uneven = u[0];
    return u[1];
}

int main(void) {
    static const double hz[] = {125, 500, 1000}, fps[] = {30, 60, 144, 240};
    for (int a = 0; a < 3; a++)
        for (int b = 0; b < 4; b++) {
            double raw, back, now = uneven(hz[a], fps[b], 5000, &raw, &back);
            printf("%4.0f reports a second at %3.0f fps: uneven %5.1f %% -> %4.2f %%, at most %.2f ms back\n", hz[a], fps[b],
                   raw * 100, now * 100, back);
            assert(now < 0.01 && now <= raw + 1e-9 && back <= 1000 / hz[a] + 0.01);
        }

    // A flick and a stop: the first frame after its first report has part of it; all is out one report after the last
    MousePace p;
    double x, y, sum = 0;
    mouse_pace_reset(&p);
    for (int i = 0; i < 50; i++) mouse_pace_add(&p, (1000 + 8 * i) * MS, 1, 0), mouse_pace_take(&p, (1000 + 8 * i) * MS, &x, &y), sum += x;
    mouse_pace_take(&p, 1400 * MS, &x, &y), sum += x;
    assert(fabs(sum - 50) < 1e-9);
    mouse_pace_take(&p, 1900 * MS, &x, &y);
    assert(x == 0 && y == 0);                                                        // (it lies still)
    mouse_pace_add(&p, 2000 * MS, 100, 40), mouse_pace_take(&p, 2002 * MS, &x, &y);  // after half a second still
    assert(fabs(x - 25) < 1 && fabs(y - 10) < 1);                                    // (a quarter of it, 2 ms in)
    double x2, y2;
    mouse_pace_take(&p, 2008 * MS + 1000, &x2, &y2);
    assert(fabs(x + x2 - 100) < 1e-9 && fabs(y + y2 - 40) < 1e-9);
    mouse_pace_take(&p, 2010 * MS, &x, &y);
    assert(x == 0 && y == 0);

    // Reports at one time, late or out of order, a clock that stands still, a queue nobody empties: nothing lost
    mouse_pace_reset(&p);
    mouse_pace_take(&p, 5 * MS, &x, &y);
    assert(x == 0 && y == 0);
    mouse_pace_add(&p, 50 * MS, 1, 2), mouse_pace_add(&p, 50 * MS, 3, 4), mouse_pace_add(&p, 40 * MS, 5, 6);
    mouse_pace_take(&p, 70 * MS, &x, &y);
    assert(x == 9 && y == 12);
    mouse_pace_add(&p, 60 * MS, 7, 8), mouse_pace_take(&p, 90 * MS, &x, &y);
    assert(x == 7 && y == 8);
    for (int i = 0; i < 5000; i++) mouse_pace_add(&p, (100 + i) * MS, 1, 1);
    mouse_pace_take(&p, 6000 * MS, &x, &y);
    assert(fabs(x - 5000) < 1e-6 && fabs(y - 5000) < 1e-6);
    puts("mouse pace: ok");
    return 0;
}
