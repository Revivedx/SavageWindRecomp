// Which loads Minimum loading screen time (runtime/loading_hold.h) holds, and for how long.
#include "loading_hold.h"
#include <stdio.h>

static int checks, fails;
static void check(bool ok, const char *what) {
    checks++;
    if (!ok) fails++, fprintf(stderr, "FAIL: %s\n", what);
}
static const uint64_t MS = 1000000ull;
static uint64_t now = 1000000000ull;

// A load at 60 a second: work ms in the steps before the last. Returns the ms from its first frame to the last step's run
static int load(LoadingHold *h, int work, bool screen, int seconds) {
    const uint64_t t0 = now;
    for (; now - t0 < work * MS; now += 16 * MS) check(!loading_hold_step(h, now, 3, screen, seconds), "only the last step waits");
    while (loading_hold_step(h, now, LOADING_LAST_STEP, screen, seconds) && now - t0 < 60000 * MS) now += 16 * MS;
    const int ms = (int)((now - t0) / MS);
    now += 16 * MS;
    return ms;
}
static bool near(int a, int b) { return a >= b && a < b + 40; }

int main(void) {
    LoadingHold h = {0};
    check(near(load(&h, 3000, true, 0), 3000), "off: as long as the load");
    check(near(load(&h, 3000, true, 10), 10000), "10 s, the load's own time in them");
    now += 5000 * MS;
    check(near(load(&h, 3000, true, 10), 10000), "the next load counts from its own start");
    check(near(load(&h, 12000, true, 10), 12000), "a longer load isn't held");
    check(near(load(&h, 3000, false, 15), 3000), "a load without the screen isn't held");
    check(near(load(&h, 3000, true, 5), 5000), "5 s");
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
