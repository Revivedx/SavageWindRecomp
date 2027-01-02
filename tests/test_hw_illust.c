#include <assert.h>
#include <stdio.h>
#include "../runtime/nvn/hw_illust.c"

enum { PIC = 0x88 };

// A layout made up of picture sections, one per checked translation. No game data.
static uint8_t *pane(uint8_t *b, const char *name) {
    for (int i = 0; i < b[16]; i++) {
        uint8_t *p = b + 20 + i * PIC;
        if (!strcmp((char *)p + 12, name)) return p;
    }
    return NULL;
}
static void near_xy(uint8_t *parent, uint8_t *p, float x, float y) {
    assert(parent && p);
    assert(fabsf(rdf(parent + 0x2C) + rdf(p + 0x2C) - x) < 0.01f);
    assert(fabsf(rdf(parent + 0x30) + rdf(p + 0x30) - y) < 0.01f);
}

static void check_riding(int device, float x, float y, float pad_x, float pad_y) {
    uint8_t b[20 + 160 * PIC] = "FLYT\xFF\xFE\x14", copy[sizeof b];
    size_t n = k_tips[device].n;
    assert(n <= 160);
    b[16] = (uint8_t)n;
    for (size_t i = 0; i < n; i++) {
        uint8_t *p = b + 20 + i * PIC;
        const PaneEdit *e = &k_tips[device].e[i];
        memcpy(p, "pic1\x88", 5);
        strcpy((char *)p + 12, e->name);
        wrf(p + 0x2C, e->was[0]), wrf(p + 0x30, e->was[1]);
    }
    memcpy(copy, b, sizeof b);
    assert(hw_illust_layout(device, HW_LAYOUT_CONTROLS, b, sizeof b, NULL) == (int)n);
    for (int horse = 0; horse < 2; horse++) {
        uint8_t *dot = pane(b, horse ? "P_Line_89" : "P_Line_38");
        uint8_t *corner = pane(b, horse ? "P_Line_138" : "P_Line_141");
        uint8_t *stem = pane(b, horse ? "P_Line_139" : "P_Line_140");
        assert(dot && corner && stem);
        assert(fabsf(rdf(dot + 0x2C) - rdf(pane(b, "P_Line_00") + 0x2C)) < 0.01f);
        assert(corner + PIC == stem && stem + PIC == dot);
        near_xy(pane(b, horse ? "N_Line_08" : "N_Line_10"), dot, x, y);
        near_xy(pane(b, horse ? "N_CrossKey_01" : "N_CrossKey_02"),
                pane(b, horse ? "Nt_TipsLineCircle_05" : "Nt_TipsLineCircle_01"), pad_x, pad_y);
        assert(rdf(corner + 0x2C) == rdf(stem + 0x2C) && rdf(stem + 0x2C) == rdf(dot + 0x2C));
        assert(fabsf(rdf(dot + 0x30) - rdf(corner + 0x30) - 10 - rdf(stem + 0x4C)) < 0.01f);

        // Raising the map label clears the expanded d-pad panel without moving the endpoint.
        uint8_t *map = pane(b, horse ? "N_Minus_01" : "N_Minus_02");
        float offset = map ? rdf(map + 0x30) : 0;
        assert((horse ? 94 : 76) + offset - 18.5f > pad_y + 37.5f);
        uint8_t *end = pane(b, horse ? "P_Line_117" : "P_Line_162");
        assert(fabsf(offset + rdf(end + 0x30) - rdf(pane(b, "P_Line_85") + 0x30)) < 0.01f);
    }

    // An unexpected second bend must leave both pages alone.
    memcpy(pane(copy, "P_Line_141"), "pan1", 4);
    memcpy(b, copy, sizeof b);
    assert(!hw_illust_layout(device, HW_LAYOUT_CONTROLS, b, sizeof b, NULL));
    assert(!memcmp(b, copy, sizeof b));
}

int main(void) {
    check_riding(HW_DEVICE_PS5, -33.33f, 11.33f, -72, 30.67f);
    check_riding(HW_DEVICE_PS4, -33.33f, 11.33f, -72, 30.67f);
    check_riding(HW_DEVICE_DECK, -121.33f, 30, -162.73f, 40.27f);
    puts("riding controls: ok");
    return 0;
}
