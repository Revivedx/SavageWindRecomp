// runtime/auto_quality.h: the level a PC gets, from recorded and made-up numbers.
#include "auto_quality.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failed;
static const char *const names[AQ_LEVELS] = {"Potato", "Original + Dynamic", "Original", "High", "Savage"};
static const char *const moves[] = {"stays", "down", "processor step", "up"};

static void first(const char *what, AqPc pc, int want) {
    int got = aq_first(&pc);
    printf("%-46s %s%s\n", what, names[got], got == want ? "" : "   <-- WRONG");
    failed += got != want;
}
static AqChoice run(const char *what, int level, const AqWindow *w, int n, float target, int top, bool full, AqMove move, int want) {
    AqChoice c = aq_correct(level, w, n, target, top, full);
    bool ok = c.move == move && c.level == want;
    printf("%-46s %s: %s, %s (%s)%s\n", what, names[level], moves[c.move], names[c.level], c.why, ok ? "" : "   <-- WRONG");
    failed += !ok;
    return c;
}
#define W(...) ((const AqWindow[]){__VA_ARGS__}), (int)(sizeof((const AqWindow[]){__VA_ARGS__}) / sizeof(AqWindow))

// The button on a PC that gives real[i] fps on level i at a place, one place after the other: what it chooses, and how
// many levels it had to measure.
static int press(const float real[][AQ_LEVELS], int places, int home, uint32_t skip, float target, int *measured) {
    int at = home, top = AQ_SAVAGE;
    *measured = 0;
    for (int p = 0; p < places; p++, top = at) {
        float fps[AQ_LEVELS] = {0};
        for (;;) {
            AqNext n = aq_next(fps, at, home, top, skip, target);
            if (!n.measure) { at = n.level; break; }
            if (fps[n.level] > 0 || n.level > top) { printf("measures %d again or over the top   <-- WRONG\n", n.level); failed++; return at; }
            fps[n.level] = real[p][n.level], ++*measured;
        }
    }
    return at;
}
static void button(const char *what, const float real[][AQ_LEVELS], int places, int home, uint32_t skip, float target, int want, int runs) {
    int n, got = press(real, places, home, skip, target, &n);
    bool ok = got == want && n == runs;
    printf("%-46s %s: %s after %d%s\n", what, names[home], names[got], n, ok ? "" : "   <-- WRONG");
    failed += !ok;
}
#define P(...) ((const float[][AQ_LEVELS]){__VA_ARGS__}), (int)(sizeof((const float[][AQ_LEVELS]){__VA_ARGS__}) / sizeof(float[AQ_LEVELS]))

int main(void) {
    first("RTX 3060 12 GB, 1920x1200, 32 GB", (AqPc){true, 12113, 32600, 1200}, AQ_ORIGINAL);
    first("RTX 3060 12 GB, 4K", (AqPc){true, 12113, 32600, 2160}, AQ_ORIGINAL_DYNAMIC);
    first("a 6 GB card (reports 5.9)", (AqPc){true, 5980, 16200, 1080}, AQ_ORIGINAL);
    first("GTX 1650 4 GB", (AqPc){true, 4000, 16200, 1080}, AQ_ORIGINAL_DYNAMIC);
    first("Radeon 680M", (AqPc){false, 5887, 15600, 1200}, AQ_ORIGINAL_DYNAMIC);
    first("Iris Xe, 8 GB of RAM", (AqPc){false, 3947, 7900, 1080}, AQ_POTATO);
    first("a good card, 8 GB of RAM", (AqPc){true, 8000, 8100, 1080}, AQ_POTATO);

    // measured on an RTX 3060, Kakariko, windows of 20 s
    run("RTX 3060 1920x1200, limit 60", AQ_ORIGINAL, W({60, 6.41f, 4.61f, 1}, {60, 6.38f, 5.28f, 1}, {60, 6.39f, 4.7f, 1}), 60, AQ_HIGH, false, AQ_UP, AQ_HIGH);
    run("RTX 3060, no limit, 240 Hz", AQ_ORIGINAL, W({149.8f, 4.49f, 4.38f, 1}, {147, 4.54f, 4.85f, 1}), 240, AQ_HIGH, false, AQ_UP, AQ_HIGH);
    run("RTX 3060, then on High", AQ_HIGH, W({60, 6.74f, 4.65f, 1}, {60, 6.72f, 4.6f, 1}, {60, 6.75f, 4.6f, 1}), 60, AQ_HIGH, false, AQ_STAY, AQ_HIGH);
    run("RTX 3060, the button on High, limit lifted", AQ_HIGH, W({144.8f, 5.85f, 4.43f, 1}), 60, AQ_SAVAGE, false, AQ_UP, AQ_SAVAGE);
    run("RTX 3060, a texture pack", AQ_ORIGINAL, W({60, 6.41f, 4.61f, 1}), 60, AQ_HIGH, true, AQ_STAY, AQ_ORIGINAL);
    run("RTX 3060 at 5120x2880, High", AQ_HIGH, W({53.7f, 18.5f, 4.81f, 1}, {53.4f, 18.59f, 4.8f, 1}, {53.4f, 18.61f, 4.77f, 1}), 60, AQ_HIGH, false, AQ_DOWN, AQ_ORIGINAL);
    run("... then on Original", AQ_ORIGINAL, W({60, 12.41f, 4.62f, 1}, {60, 12.41f, 4.78f, 1}, {60, 12.42f, 4.67f, 1}), 60, AQ_HIGH, false, AQ_STAY, AQ_ORIGINAL);
    run("RTX 3060 at 7680x4320, Original", AQ_ORIGINAL, W({42, 23.64f, 4.73f, 1}, {42, 23.65f, 4.73f, 1}, {41.9f, 23.72f, 4.77f, 1}), 60, AQ_HIGH, false, AQ_DOWN, AQ_ORIGINAL_DYNAMIC);
    // made up (the third figure: a third or so under the frame's time)
    run("slow graphics card", AQ_ORIGINAL, W({41, 24, 14.8f, 1}, {44, 22.5f, 13.8f, 1}, {40, 24.8f, 15.2f, 1}), 60, AQ_HIGH, false, AQ_DOWN, AQ_ORIGINAL_DYNAMIC);
    run("slower still, Dynamic at its smallest", AQ_ORIGINAL_DYNAMIC, W({33, 30, 18.4f, 0.33f}, {35, 28, 17.3f, 0.33f}), 60, AQ_HIGH, false, AQ_DOWN, AQ_POTATO);
    run("nothing lighter", AQ_POTATO, W({25, 39, 24.2f, 0.67f}), 60, AQ_HIGH, false, AQ_STAY, AQ_POTATO);
    run("slow processor", AQ_ORIGINAL, W({45, 9, 13.3f, 1}, {48, 8, 12.6f, 1}, {43, 9, 14.1f, 1}), 60, AQ_HIGH, false, AQ_DOWN_CPU, AQ_ORIGINAL);
    run("processor short in a town, card busy outside", AQ_ORIGINAL, W({50, 5, 12.1f, 1}, {60, 17.5f, 10.6f, 1}), 60, AQ_HIGH, false, AQ_DOWN_CPU, AQ_ORIGINAL);
    run("laptop that gets hot: fast, then slow", AQ_ORIGINAL, W({60, 7, 5.5f, 1}, {58, 14, 9.1f, 1}, {49, 19.8f, 12.4f, 1}), 60, AQ_HIGH, false, AQ_DOWN, AQ_ORIGINAL_DYNAMIC);
    run("the same, warm but holding", AQ_ORIGINAL, W({60, 7, 5.5f, 1}, {60, 9, 6.1f, 1}, {60, 11, 7.3f, 1}), 60, AQ_HIGH, false, AQ_STAY, AQ_ORIGINAL);
    run("Dynamic holds 60 with fewer pixels", AQ_ORIGINAL_DYNAMIC, W({60, 8, 7.3f, 0.67f}), 60, AQ_HIGH, false, AQ_STAY, AQ_ORIGINAL_DYNAMIC);
    run("Dynamic never needed", AQ_ORIGINAL_DYNAMIC, W({60, 6, 5.5f, 1}, {60, 7, 5.5f, 1}), 60, AQ_HIGH, false, AQ_UP, AQ_ORIGINAL);
    run("processor just enough", AQ_ORIGINAL, W({60, 5, 8.5f, 1}), 60, AQ_HIGH, false, AQ_STAY, AQ_ORIGINAL);
    run("processor's time not known", AQ_ORIGINAL, W({60, 5, 0, 1}), 60, AQ_HIGH, false, AQ_STAY, AQ_ORIGINAL);
    run("limit of 30", AQ_ORIGINAL, W({30, 12, 9.7f, 1}), 30, AQ_HIGH, false, AQ_UP, AQ_HIGH);
    run("no numbers", AQ_ORIGINAL, W({0, 0, 0, 1}), 60, AQ_HIGH, false, AQ_STAY, AQ_ORIGINAL);

    // the button (made up, but for the first: the four presets in Kakariko, RTX 3060 at 1920x1200)
    button("button: RTX 3060, Kakariko", P({192, 199, 199, 184, 127}), AQ_ORIGINAL, 0, 60, AQ_SAVAGE, 3);
    button("button: ... and a forest where Savage is slow", P({200, 200, 190, 150, 62}, {192, 199, 199, 184, 127}), AQ_ORIGINAL, 0, 60, AQ_HIGH, 4);
    button("button: ... only the second place is slow", P({192, 199, 199, 184, 127}, {200, 200, 190, 150, 62}), AQ_ORIGINAL, 0, 60, AQ_HIGH, 5);
    button("button: already on Savage, 62 fps are enough", P({200, 200, 190, 150, 62}), AQ_SAVAGE, 0, 60, AQ_SAVAGE, 1);
    button("button: High at 58 fps stays", P({90, 80, 70, 58, 40}), AQ_HIGH, 0, 60, AQ_HIGH, 1);
    button("button: Original at 70: no room for High", P({90, 80, 70, 58, 40}), AQ_ORIGINAL, 0, 60, AQ_ORIGINAL, 1);
    button("button: slow graphics card", P({75, 61, 40, 28, 15}), AQ_ORIGINAL, 0, 60, AQ_ORIGINAL_DYNAMIC, 2);
    button("button: from Savage all the way", P({75, 50, 40, 28, 15}), AQ_SAVAGE, 0, 60, AQ_POTATO, 5);
    button("button: slow processor: the picture stays", P({45, 45, 44, 38, 30}), AQ_ORIGINAL, 0, 60, AQ_ORIGINAL, 3);
    button("button: slow processor, on High", P({45, 45, 44, 38, 30}), AQ_HIGH, 0, 60, AQ_ORIGINAL, 4);
    button("button: slow in all", P({30, 24, 15, 10, 6}), AQ_ORIGINAL, 0, 60, AQ_POTATO, 3);
    button("button: with DLSS, no Original + Dynamic", P({75, 40, 40, 28, 15}), AQ_ORIGINAL, 1u << AQ_ORIGINAL_DYNAMIC, 60, AQ_POTATO, 2);
    button("button: from Potato, over the one skipped", P({200, 150, 150, 100, 50}), AQ_POTATO, 1u << AQ_ORIGINAL_DYNAMIC, 60, AQ_HIGH, 4);
    button("button: limit of 30", P({90, 80, 50, 38, 20}), AQ_ORIGINAL, 0, 30, AQ_HIGH, 3);
    button("button: a 144 Hz screen still aims at 60", P({160, 150, 100, 80, 60}), AQ_ORIGINAL, 0, 144, AQ_HIGH, 3);
    // any PC where a lighter level is never slower: what it picks holds, unless nothing does; and going up asks for room
    unsigned seed = 7;
    for (int i = 0; i < 200000; i++) {
        float real[2][AQ_LEVELS];
        for (int p = 0; p < 2; p++) {
            float f = 5 + (seed = seed * 1103515245u + 12345u) / 65536 % 80;
            for (int l = AQ_SAVAGE; l >= 0; l--) real[p][l] = f, f *= 1 + (seed = seed * 1103515245u + 12345u) / 65536 % 60 / 100.0f;
        }
        int home = i % AQ_LEVELS, n, got = press(real, 2, home, 0, 60, &n);
        float slow = real[0][got] < real[1][got] ? real[0][got] : real[1][got], least = real[0][0] < real[1][0] ? real[0][0] : real[1][0];
        if (got > home && slow < 60 * AQ_ROOM) { printf("up without room at %d\n", i); return 1; }
        if (slow < 54 && least >= 54 / 0.95f) { printf("too slow at %d: %.0f, %.0f was there\n", i, slow, least); return 1; }
    }

    // No PC goes up and then comes straight back down: a level it moves up to fits by the table's own costs. And a move is one level.
    for (int lv = 0; lv < AQ_LEVELS; lv++)
        for (float g = 0.5f; g < 40; g += 0.25f)
            for (float b = g; b < 60; b += 0.5f) {
                float fps = 1000 / b > 60 ? 60 : 1000 / b;
                AqWindow w = {fps, g, b / AQ_FRAME_OF_CPU, 1};
                AqChoice c = aq_correct(lv, &w, 1, 60, AQ_SAVAGE, false);
                if (abs(c.level - lv) > 1) { printf("a jump at %d %.2f %.1f\n", lv, g, b); return 1; }
                if (c.move != AQ_UP) continue;
                float g2 = g * aq_cost_gpu[c.level] / aq_cost_gpu[lv], b2 = b * aq_cost_cpu[c.level] / aq_cost_cpu[lv];
                if (b2 < g2) b2 = g2;
                AqWindow w2 = {1000 / b2 > 60 ? 60 : 1000 / b2, g2, b2 / AQ_FRAME_OF_CPU, 1};
                AqMove m = aq_correct(c.level, &w2, 1, 60, c.level, false).move;
                if (m != AQ_STAY) { printf("up, then %s at %d %.2f %.1f\n", moves[m], lv, g, b); return 1; }
            }
    printf(failed ? "auto quality: %d wrong\n" : "auto quality: ok\n", failed);
    return failed != 0;
}
