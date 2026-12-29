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

typedef struct { DynRes d; double t, ms[1024], at[1024], drift; double slow, slow_at, slow_s; double cap; int n, last, wait, steps, soft; unsigned seed; bool log; } Sim;
static Sim sim(unsigned seed) { return (Sim){.d = DYN_RES_START, .seed = seed}; }
static double rnd(Sim *s) {  // -1 to 1
    s->seed ^= s->seed << 13, s->seed ^= s->seed >> 17, s->seed ^= s->seed << 5;
    return s->seed / 2147483647.5 - 1;
}

static double frame_ms(const Place *p, int step) {
    double f = k_dyn_res_factors[step], gpu = p->fixed + p->pixels / (f * f) + (step ? p->upscale : 0);
    return gpu > p->cpu ? gpu : p->cpu;
}
// Plays there for some seconds. Between slow_at and slow_s later every frame takes slow times as long
static void play(Sim *s, Place p, double target, double seconds) {
    double end = s->t + seconds, second = -1;
    while (s->t < end) {
        if (floor(s->t) != second) second = floor(s->t), s->drift = rnd(s) * p.noise;
        double ms = frame_ms(&p, s->d.step) * (1 + s->drift + rnd(s) * p.noise);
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
        const char *why = dyn_res_frame(&s->d, fps, fps, target, DYN_RES_STEPS - 1, 0);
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
