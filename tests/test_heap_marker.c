// runtime/nvn/vulkan/heap_marker.h: after a lost device "Use less RAM" is left out for a few starts, never for good.
#include "nvn/vulkan/heap_marker.h"
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static int whole_starts(HeapMarker *m) {  // how many starts share the whole heap from here
    int n = 0;
    while (n < 100 && heap_marker_start(m, 0x1002, 0x1681, 7)) n++;
    return n;
}

int main(void) {
    HeapMarker m = {0};
    CHECK(whole_starts(&m) == 0);  // no file
    heap_marker_lost(&m, 0x1002, 0x1681, 7);
    CHECK(whole_starts(&m) == 1);
    heap_marker_lost(&m, 0x1002, 0x1681, 7);
    CHECK(whole_starts(&m) == 4);
    for (int i = 0; i < 5; i++) {
        heap_marker_lost(&m, 0x1002, 0x1681, 7);
        CHECK(whole_starts(&m) == 16);
    }
    // another driver, or another card: at once, and its first loss counts as the first
    heap_marker_lost(&m, 0x1002, 0x1681, 7);
    CHECK(!heap_marker_start(&m, 0x1002, 0x1681, 8));
    CHECK(!heap_marker_start(&m, 0x1002, 0x15bf, 7));
    heap_marker_lost(&m, 0x1002, 0x1681, 8);
    CHECK(m.losses == 1 && m.starts == 1 && m.driver == 8);
    // the file
    char s[128];
    HeapMarker r = {0};
    heap_marker_print(s, sizeof s, &m);
    CHECK(heap_marker_parse(s, &r) && heap_marker_same(&r, 0x1002, 0x1681, 8) && r.losses == 1 && r.starts == 1);
    CHECK(!heap_marker_parse("", &r) && !heap_marker_parse("heap 2 1 2 3 4 5", &r) && !heap_marker_parse("heap 1 1002", &r));
    CHECK(heap_marker_parse("heap 1 1002 1681 7 1 4000000000", &r) && whole_starts(&r) == 16);
    // Automatic on AMD integrated GPUs, the memory that players' logs show (shared, own)
    CHECK(heap_amd_picks(3142, 2796, 5592));    // Radeon 680M, 16 GB
    CHECK(heap_amd_picks(3142, 2875, 5750));    // 660M
    CHECK(heap_amd_picks(3142, 3616, 7233));    // 780M
    CHECK(!heap_amd_picks(3142, 5325, 10651));  // 24 GB, 8 of them for video: enough
    CHECK(!heap_amd_picks(3142, 5810, 3840));   // Steam Deck on Windows: enough
    CHECK(!heap_amd_picks(3142, 3509, 256));    // no room for the copies
    CHECK(!heap_amd_picks(3142, 0, 5592));      // not known
    printf("heap marker: ok\n");
    return 0;
}
