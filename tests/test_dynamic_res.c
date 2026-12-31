// runtime/nvn/dynamic_res.h: the Dynamic mode's decisions from made-up frame times, seen through the last second's
// rate as in the game (perfmon.c). make test-dynamic-res
#include "nvn/dynamic_res.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    double fixed, pixels, upscale;  // the graphics card's time: always, for the pixels at full size, and to scale the picture up (ms)
    double cpu;            // the processor's time a frame (ms)
    double remake;         // the frame that makes the targets again after a change of size takes this much longer (ms)
    double noise;          // each frame's time wanders by this share, and each second's by as much again
} Place;

typedef struct { DynRes d; double t, ms[1024], at[1024], drift; double slow, slow_at, slow_s; double cap; int n, last, wait, steps, soft; unsigned seed; bool log; double way, turn[2], turn_at[2]; } Sim;
static Sim sim(unsigned seed) { return (Sim){.d = DYN_RES_START, .seed = seed}; }
static double rnd(Sim *s) {  // -1 to 1
    s->seed ^= s->seed << 13, s->seed ^= s->seed >> 17, s->seed ^= s->seed << 5;
    return s->seed / 2147483647.5 - 1;
}

static const double *g_rates;  // (or NULL) the frame rates measured at each size, instead of the place's times
static double frame_ms(const Place *p, int step) {
    if (g_rates) return 1000 / g_rates[step];
    double f = k_dyn_res_factors[step], gpu = p->fixed + p->pixels / (f * f) + (step ? p->upscale : 0);
    return gpu > p->cpu ? gpu : p->cpu;
}
// On the move: the place gets heavier and lighter by up to `way`, from one turning point to the next 3 to 10 s later
static double on_the_way(Sim *s) {
    if (s->way <= 0) return 1;
    if (s->t >= s->turn_at[1]) {
        s->turn[0] = s->turn_at[1] > 0 ? s->turn[1] : 1, s->turn_at[0] = s->t;
        s->turn[1] = 1 + rnd(s) * s->way, s->turn_at[1] = s->t + 6.5 + 3.5 * rnd(s);
    }
    return s->turn[0] + (s->turn[1] - s->turn[0]) * (s->t - s->turn_at[0]) / (s->turn_at[1] - s->turn_at[0]);
}
// FSR 4 (vulkan/fsr_api.cpp size_ready): two sizes are ready. A third takes the place of the one used longest ago, but each
// place changes its size twice at most (CTX_DYNAMIC, its first one counted) until a loading screen
static struct { bool on; int size[2], changes[2], cur; } g_two;
static bool two_ready(double ratio) {
    const double f = k_dyn_res_factors[g_two.size[g_two.cur]] / ratio;
    for (int i = 0; i < 2; i++)
        if (g_two.size[i] >= 0 && fabs(k_dyn_res_factors[g_two.size[i]] - f) < .01) return true;
    return g_two.changes[!g_two.cur] < 2;
}
static void two_drawn(int step) {
    if (g_two.size[g_two.cur] == step) return;
    g_two.cur = !g_two.cur;
    if (g_two.size[g_two.cur] != step) g_two.size[g_two.cur] = step, g_two.changes[g_two.cur]++;
}
static void two_start(int now, int other, int changes) {
    g_two.on = true, g_two.cur = 0;
    g_two.size[0] = now, g_two.size[1] = other, g_two.changes[0] = g_two.changes[1] = changes;
}

// Plays there for some seconds. Between slow_at and slow_s later every frame takes slow times as long
static void play(Sim *s, Place p, double target, double seconds) {
    double end = s->t + seconds, second = -1;
    while (s->t < end) {
        if (floor(s->t) != second) second = floor(s->t), s->drift = rnd(s) * p.noise;
        double ms = frame_ms(&p, s->d.step) * (1 + s->drift + rnd(s) * p.noise) * on_the_way(s);
        if (s->d.step != s->last) s->last = s->d.step, s->wait = 3, s->steps++;
        else if (s->wait > 0 && !--s->wait) ms += p.remake;
        if (s->slow > 0 && s->t >= s->slow_at && s->t < s->slow_at + s->slow_s) ms *= s->slow;
        if (ms < 1000 / (s->cap ? s->cap : target)) ms = 1000 / (s->cap ? s->cap : target);  // (cap: a frame rate limit over the target)
        s->t += ms / 1000, s->soft += s->d.step > 0;
        s->ms[s->n % 1024] = ms, s->at[s->n++ % 1024] = s->t;
        double sum = 0;
        int k = 0;
        for (int i = 1; i <= 1023 && i <= s->n && s->t - s->at[(s->n - i) % 1024] <= 1; i++) sum += s->ms[(s->n - i) % 1024], k++;
        float fps = (float)(k * 1000 / sum);
        const char *why = dyn_res_frame(&s->d, fps, fps, target, DYN_RES_STEPS - 1, g_two.on ? two_ready : 0);
        if (g_two.on) two_drawn(s->d.step);
        if (why && s->log) printf("  %6.2f s %5.1f fps %.1fx %s\n", s->t, fps, k_dyn_res_factors[s->d.step], why);
    }
}
static int failed;
static void check(const char *what, bool ok, const Sim *s) {
    printf("%-72s %.1fx, floor %d%s\n", what, k_dyn_res_factors[s->d.step], s->d.floor, ok ? "" : "   <-- WRONG");
    failed += !ok;
}

int main(int argc, char **argv) {
    (void)argv;
    const bool log = argc > 1;
    // Measured at 8K on an RTX 3060: 42 fps at full size, then 46, 54 and 60; the frame that makes the targets again +38 ms
    const Place big = {6.5, 17.3, 4.4, 5, 38, 0}, town = {4, 3, 1, 22, 38, 0};

    Sim s = sim(1);
    s.log = log, play(&s, big, 60, 12);
    check("the card is the limit, a real gain", s.d.step >= 2 && s.d.floor != 0, &s);

    bool ok = true;
    for (double l = 0; l <= 250; l += 5) {
        s = sim(1);
        Place p = big;
        p.remake = l, play(&s, p, 60, 12), ok &= s.d.step >= 1 && s.d.floor != 0;
    }
    check("the same with one long frame, 0 to 250 ms, at each change of size", ok, &s);
    ok = true;
    for (double len = .1; len < 3.5; len *= 1.5)
        for (double at = 0; at < 8; at += .05)
            for (double x = 1.5; x < 4; x += 1) {
                s = sim(1), s.slow = x, s.slow_at = at, s.slow_s = len;
                play(&s, big, 60, 20), ok &= s.d.step >= 1 && s.d.floor != 0;
            }
    check("... and a stretch of slow frames, 0.1 to 3 s, at any moment", ok, &s);

    // the line for the log (dyn_res_verdict): the size and the reason, once it stays there
    const char *said = 0;
    s = sim(1);  // (at the target it still tries the sharper size, less and less often)
    for (int i = 0; i < 120 && !said; i++) play(&s, big, 60, 1), said = dyn_res_verdict(&s.d, 1000 / frame_ms(&big, s.d.step), 60, DYN_RES_STEPS - 1);
    check("the log says within two minutes that it settled at a smaller size", said && s.d.step > 0, &s);
    s = sim(1), play(&s, town, 60, 30), said = dyn_res_verdict(&s.d, 1000 / frame_ms(&town, 0), 60, DYN_RES_STEPS - 1);
    check("the log says that the processor is the limit", said && strstr(said, "processor"), &s);
    check("... and the same just short of the target (226 fps of 240)", dyn_res_verdict(&s.d, 56.5f, 60, DYN_RES_STEPS - 1) == said, &s);
    said = dyn_res_verdict(&s.d, 59.4f, 60, DYN_RES_STEPS - 1);
    check("... but not at the target", said && !strcmp(said, "fast enough"), &s);
    s = sim(1), play(&s, (Place){4, 4, 1, 5, 0, 0}, 60, 30), said = dyn_res_verdict(&s.d, 60, 60, DYN_RES_STEPS - 1);
    check("the log says that full size is fast enough", said && !strcmp(said, "fast enough") && !s.d.step, &s);
    s = sim(1), play(&s, big, 60, 2);
    check("the log says nothing while it is looking", !dyn_res_verdict(&s.d, 45, 60, DYN_RES_STEPS - 1), &s);

    s = sim(1);
    s.log = log, play(&s, town, 60, 60);
    check("the processor is the limit: whole picture", s.d.step == 0 && s.d.floor == 0, &s);
    check("... after two tries of a second or so", s.steps == 4 && s.soft < 60 * 3, &s);

    // The verdict is for the place: kept across a loading screen soon after, looked for again minutes later
    dyn_res_new_place(&s.d), play(&s, big, 60, 30);
    check("out of the village after a minute: still whole", s.d.step == 0 && s.d.floor == 0, &s);
    play(&s, town, 60, 300), dyn_res_new_place(&s.d), play(&s, big, 60, 12);
    check("... after five more: the card is the limit there, and it is seen", s.d.step >= 1 && s.d.floor != 0, &s);
    s = sim(1);
    int most = 0;
    for (int m = 0; m < 120; m++) {  // (two hours limited by the processor, a loading screen a minute)
        int before = s.steps;
        play(&s, town, 60, 60), dyn_res_new_place(&s.d);
        if (s.steps - before > most) most = s.steps - before;
    }
    check("two hours of villages: a try every five minutes at most", s.steps <= 4 * 24 && most <= 4, &s);
    check("... under 1 % of the time softer", s.soft < s.n / 100, &s);
    s = sim(5);
    Place noisy = town;
    noisy.noise = .05;
    int smaller = 0;
    for (int m = 0; m < 600; m++) play(&s, noisy, 60, 60), dyn_res_new_place(&s.d), smaller += s.d.step > 1;
    check("ten hours of them with noise: it doesn't get softer and softer", smaller < 60, &s);

    // a fast screen: 117 fps, 126 a step smaller, 7 %; 60 frames are half of the second the rate covers
    s = sim(1);
    s.log = log, play(&s, (Place){7.1, 1.45, 0, 5, 0, 0}, 240, 4);
    check("a small gain at a high rate", s.d.rate[1] > s.d.rate[0] * 1.06f && s.d.step >= 1 && s.d.doubt != 1, &s);

    s = sim(1);
    play(&s, (Place){6, 6, 2, 5, 38, .02}, 60, 60);
    check("at the target: never touched", s.steps == 0, &s);

    // A steady place where one size is a little too slow and the next holds the target: it went to and fro every second
    // (178 changes in 5 minutes). Out of it, after a long stay, the picture gets sharp again.
    // (steady: 63 fps at 1.7x without the limit, 54 at 1.5x)
    const Place field = {5, 7, 3, 5, 38, 0}, steady = {3, 25, 4.2, 5, 38, 0};
    int was, changes = 0;
    double left, longest = 0;
    for (unsigned seed = 1; seed <= 60; seed++) {
        Place p = seed % 2 ? big : steady, f = field;
        p.noise = f.noise = seed % 3 * .02;
        s = sim(seed * 7919), play(&s, p, 60, 30);
        was = s.steps, play(&s, p, 60, 300 + seed);
        if (s.steps - was > changes) changes = s.steps - was;
        left = s.t;
        while (s.d.step > 0 && s.t < left + 200) play(&s, f, 60, .1);
        if (s.t - left > longest) longest = s.t - left;
    }
    printf("  at most %d changes of size in 5 minutes; whole picture at most %.0f s after leaving\n", changes, longest);
    check("a steady place: at most 6 changes of size a minute", changes <= 30, &s);
    check("... out of it: the whole picture within a minute", longest < 60, &s);
    s = sim(1);
    play(&s, big, 60, 330), dyn_res_new_place(&s.d), left = s.t;
    while (s.d.step > 0 && s.t < left + 200) play(&s, field, 60, .1);
    check("... behind a loading screen: within a few seconds", s.d.step == 0 && s.t - left < 8, &s);
    s = sim(1);  // (a screen faster than the target: the rate itself says that the place is a lighter one)
    play(&s, big, 60, 330), left = s.t;
    s.cap = 144;
    while (s.d.step > 0 && s.t < left + 200) play(&s, field, 60, .1);
    check("... with no limit at the target: within a few seconds too", s.d.step == 0 && s.t - left < 8, &s);
    was = s.steps, play(&s, big, 60, 300);
    check("... and back in the heavy place: no to and fro there either", s.steps - was <= 26 && s.d.step > 0, &s);

    // On the move. An Iris Xe at 2880x1800 on a 120 Hz screen (#589): 36 fps at full size, 47 at 1.5x, 61 at 2.4x. The same
    // route ended at 1.5x, 1.3x and full size in three runs: no gain was seen where the road got heavier meanwhile
    const Place rito = {9.7, 18, 3.6, 8, 60, .02};
    Place street = town;
    street.noise = .02;
    for (int w = 10; w <= 40; w += 10) {
        int large = 0, whole = 0, soft = 0;
        for (unsigned seed = 1; seed <= 1000; seed++) {
            s = sim(seed * 7919), s.way = w / 100., play(&s, rito, 120, 60), large += s.d.step <= 2, whole += s.d.step <= 1;
            s = sim(seed * 7919), s.way = w / 100., play(&s, street, 120, 60), soft += s.d.step > 0;
        }
        ok = whole <= 2 && large <= 75 && soft <= 50;
        printf("a road %2d %% heavier and lighter: of 1000, card at 1.3x or more %d, at 1.5x or more %d; processor made softer %d%s\n", w, whole, large, soft, ok ? "" : "   <-- WRONG");
        failed += !ok;
    }
    s = sim(1), s.way = .2, play(&s, street, 120, 60), ok = s.d.step == 0, play(&s, rito, 120, 480);
    check("from a village on foot, no loading screen: seen within eight minutes", ok && s.d.step >= 3, &s);
    s = sim(1), was = 0, play(&s, street, 120, 7200);
    check("... two hours in the village: 1 % of the time softer at most", s.soft < s.n / 100 && s.steps < 100, &s);

    // The same with uneven frames: a gain that was only noise left it softer until the next loading screen
    double softer = 0, held_at = 0;
    street.noise = .05;
    for (unsigned seed = 1; seed <= 40; seed++) s = sim(seed * 7919), s.way = .3, play(&s, street, 120, 7200), softer += 100. * s.soft / s.n / 40;
    ok = softer < 5;
    printf("two hours in the village, frames uneven by 5 %%: %.1f %% of the time softer%s\n", softer, ok ? "" : "   <-- WRONG");
    failed += !ok;
    // ... and a card at its limit keeps what it has gained: 36 fps at full size, 61 at 2.4x
    softer = 0;
    for (unsigned seed = 1; seed <= 100; seed++) s = sim(seed * 7919), s.way = .2, play(&s, rito, 120, 1200), softer += s.d.step >= 4;
    ok = softer >= 90;
    printf("twenty minutes with the card as the limit: of 100, at 2.0x or smaller %.0f%s\n", softer, ok ? "" : "   <-- WRONG");
    failed += !ok;

    // The same with two sizes only (FSR 4): once the one after it isn't ready, no search ended in a verdict, and a gain that
    // was only noise was never asked again
    for (int uneven_by = 2; uneven_by <= 5; uneven_by += 3) {
        double whole_after = 0, held = 0;
        street.noise = uneven_by * .01;
        for (unsigned seed = 1; seed <= 200; seed++) {
            s = sim(seed * 7919), s.d.step = 1, s.way = .2, two_start(1, 0, 2);
            while (s.d.step > 0 && s.t < 900) play(&s, street, 120, .5);
            if (s.t > whole_after) whole_after = s.t;
            s = sim(seed * 7919), s.d.step = 1, s.way = .2, two_start(1, 0, 2), play(&s, rito, 120, 1200), held += 100. * s.soft / s.n / 200;
        }
        ok = whole_after < 300 && held > 85;
        printf("two sizes, frames uneven by %d %%: whole picture in the village after %.0f s at most; card as the limit: smaller %.0f %% of the time%s\n",
               uneven_by, whole_after, held, ok ? "" : "   <-- WRONG");
        failed += !ok;
    }
    softer = held_at = 0;
    for (unsigned seed = 1; seed <= 40; seed++) {  // (two hours from the start, a loading screen every ten minutes)
        for (int card = 0; card < 2; card++) {
            s = sim(seed * 7919), s.way = .3;
            for (int m = 0; m < 12; m++) two_start(s.d.step, -1, 0), g_two.changes[0] = 1, play(&s, card ? rito : street, 120, 600), dyn_res_new_place(&s.d);
            *(card ? &held_at : &softer) += 100. * s.soft / s.n / 40;
        }
    }
    ok = softer < 11 && held_at > 90;
    printf("... two hours, frames uneven by 5 %%: softer in the village %.1f %% of the time, with the card as the limit %.1f %%%s\n", softer, held_at, ok ? "" : "   <-- WRONG");
    failed += !ok;
    g_two.on = false;

    // One size that gains next to nothing before two that gain: an RTX 3060 at 8K near Rito, measured
    static const double uneven[DYN_RES_STEPS] = {44.7, 65, 83, 99, 121, 126.5, 140, 153};
    int early = 0;
    g_rates = uneven;
    for (unsigned seed = 1; seed <= 1000; seed++) s = sim(seed * 7919), s.way = .1, play(&s, rito, 240, 60), early += s.d.step < 6;
    g_rates = 0;
    ok = early <= 30;
    printf("121 fps at 2.0x, 126 at 2.4x, 140 at 2.7x: of 1000, stopped before 2.7x %d%s\n", early, ok ? "" : "   <-- WRONG");
    failed += !ok;

    // a card that holds 60 at 1.3x and 43 at full size: a new try of full size is one dip, not two
    const Place even = {2, 21, 1, 8, 60, .02};
    s = sim(1), s.way = .1, play(&s, even, 60, 600);
    check("a target of 60 held at 1.3x: ten minutes on the move, few tries of full size", s.steps <= 40 && s.soft > s.n * .9, &s);

    // a cutscene in the middle of a measurement: taken back, no verdict
    s = sim(1);
    while (s.d.probe < 0) play(&s, town, 60, .01);
    dyn_res_interrupt(&s.d);
    check("interrupted: back to the step before, nothing decided", s.d.step == 0 && s.d.probe < 0 && s.d.floor < 0, &s);

    // Noise. A rule on 5 % can't be right every time once the rate itself wanders that much from one second to the next.
    static const struct { float noise; int cpu, card; } N[] = {{.02f, 0, 0}, {.03f, 10, 0}, {.05f, 200, 0}};  // (most wrong in 1000)
    for (int i = 0; i < 3; i++) {
        int cpu = 0, card = 0;
        for (unsigned seed = 1; seed <= 1000; seed++) {
            Place a = town, c = big;
            a.noise = c.noise = N[i].noise;
            s = sim(seed * 7919), play(&s, a, 60, 20), cpu += s.d.step != 0;
            s = sim(seed * 7919), play(&s, c, 60, 20), card += s.d.floor == 0;
        }
        ok = cpu <= N[i].cpu && card <= N[i].card;
        printf("noise of %.0f %%: wrong of 1000, processor %d, card %d%s\n", N[i].noise * 100, cpu, card, ok ? "" : "   <-- WRONG");
        failed += !ok;
    }
    printf(failed ? "dynamic resolution: %d wrong\n" : "dynamic resolution: ok\n", failed);
    return failed != 0;
}
