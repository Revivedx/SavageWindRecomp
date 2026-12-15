// readback_wait.h: which readbacks stall for the GPU (#1595) and which must (#362, #1476)
#include "../runtime/nvn/vulkan/readback_wait.h"
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c) do { if (!(c)) { printf("line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static ReadbackSeen seen[READBACK_SEEN];
static int waits(uint64_t addr, uint64_t from, uint64_t frames, int step, uint32_t texels, uint64_t fs, bool loading, int first) {
    int n = 0;
    for (uint64_t f = from; f < from + frames; f += (uint64_t)step) n += readback_wait(seen, addr, f, texels, fs, loading, first);
    return n;
}

int main(void) {
    // Exposure read every other frame in play: only its first read waits, an event or a camera turn adds none
    CHECK(waits(0x1000, 100, 200, 2, 1, 1, false, 0) == 1);
    CHECK(waits(0x2000, 100, 200, 3, 9, 1, false, 0) == 1);
    // Out of view for a while, then back: one more
    CHECK(waits(0x1000, 400, 100, 2, 1, 1, false, 0) == 1);
    // The water materials: every read, in a loading screen or not
    CHECK(waits(0x3000, 1000, 88, 1, 1, READBACK_WATER_FS, false, 0) == 88);
    CHECK(waits(0x3000, 1088, 57, 1, 1, READBACK_WATER_FS, true, 0) == 57);
    // Any tiny target while loading; a larger one only when it wasn't just read
    CHECK(waits(0x1000, 2000, 50, 1, 1, 1, true, 0) == 50);
    CHECK(waits(0x4000, 2000, 50, 1, 192 * 192, 1, true, 0) == 1);
    CHECK(waits(0x1000, 2050, 50, 1, 1, 1, false, 0) == 0);
    // A one-off (a photo) waits each time
    CHECK(waits(0x5000, 3000, 1, 1, 512 * 512, 1, false, 0) == 1 && waits(0x5000, 3100, 1, 1, 512 * 512, 1, false, 0) == 1);
    // SAVAGEWIND_VK_WAIT_TINY_READBACKS: the first n after a load, or all
    CHECK(waits(0x6000, 4000, 100, 1, 1, 1, false, 30) == 30 && waits(0x6000, 4100, 100, 1, 1, 1, false, -1) == 100);
    // More targets than the table holds: those read every frame keep their entries
    memset(seen, 0, sizeof seen);
    int n = 0;
    for (uint64_t f = 1; f <= 300; f++) {
        n += readback_wait(seen, 0x1000, f, 1, 1, false, 0) + readback_wait(seen, 0x1080, f, 1, 1, false, 0);
        readback_wait(seen, 0x100000 + f * 0x1000, f, 128 * 128, 1, false, 0);
    }
    CHECK(n == 2);
    if (!fails) printf("readback waits: ok\n");
    return fails != 0;
}
