// What is reported to RecompLauncher and when (achievements_report.h).
#include "achievements_report.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "achievements.h"
#include "launcher_channel.h"

#ifdef ACH_STANDALONE  // (tools/test_achievements_report.c gives these)
bool ach_report_option(void);  // the option alone
uint64_t renderer_present_count(void);
const char *rt_version(void);
#else
#include "settings.h"
uint64_t renderer_present_count(void);  // nvn/vulkan/device.c
const char *rt_version(void);           // ui/launcher.mm
static bool ach_report_option(void) { return g_settings.ach_report; }
#endif

#define MAX_REPORT 256  // (achievements.c MAX_ACH)

// OFF: nothing runs. NOTICE: the notice is queued or on screen. READY: it has been shown. ON: the channel runs.
// REFUSED: RL_SESSION can't be used, so nothing more until the option goes off.
enum { OFF, NOTICE, READY, ON, REFUSED };
static atomic_int g_state;
static atomic_bool g_news[MAX_REPORT];  // announced since the notice was queued, not sent yet
static atomic_bool g_loaded;            // the game loaded a save, not told yet
static bool g_sent[MAX_REPORT], g_casual;  // (the live thread's, with the next one)
static int g_events, g_earlier;            // given to the channel since the notice, and how many of them as earlier ones

static void on_announce(int i) {
    int s = atomic_load(&g_state);
    if (i >= 0 && i < MAX_REPORT && s != OFF && s != REFUSED) atomic_store(&g_news[i], true);
}
static void on_load(void) { atomic_store(&g_loaded, true); }

void ach_report_init(void) { ach_announce_hook = on_announce, ach_load_hook = on_load; }

void ach_report_noticed(void) {
    int want = NOTICE;
    atomic_compare_exchange_strong(&g_state, &want, READY);
}

// The last unlock before leaving still goes out, if the launcher takes it in this time
static void at_exit(void) { launcher_channel_stop(300); }

static void turn_off(void) {
    int was = atomic_exchange(&g_state, OFF);
    if (was == ON) launcher_channel_stop(200);
    for (int i = 0; i < MAX_REPORT; i++) atomic_store(&g_news[i], false);
    memset(g_sent, 0, sizeof g_sent);  // (turned on again: a new report, all of it. The launcher keeps each one once)
    g_casual = false, g_events = g_earlier = 0;
}

static void turn_on(const char *session) {
    if (!launcher_channel_start(session, rt_version())) {
        fprintf(stderr, "[achievements] RL_SESSION can't be used: nothing is reported\n");
        atomic_store(&g_state, REFUSED);
        return;
    }
    static bool registered;
    if (!registered) registered = atexit(at_exit) == 0;
    fprintf(stderr, "[achievements] reporting to RecompLauncher\n");
    atomic_store(&g_state, ON);
}

static void send_news(uint64_t frame) {
    for (int i = 0; i < g_ach_count && i < MAX_REPORT; i++) {
        if (!atomic_load(&g_news[i])) continue;
        if (!g_sent[i] && !launcher_channel_event(g_ach_defs[i].id, frame, false)) return;  // (full: the next look)
        g_sent[i] = true, g_events++;
        atomic_store(&g_news[i], false);
    }
}

// What the save being played has and wasn't announced: from before this session, or from another save
static void send_earlier(uint64_t frame) {
    char key[512];
    if (ach_live_settling() || !ach_play_save(key, sizeof key)) return;
    for (int i = 0; i < g_ach_count && i < MAX_REPORT; i++) {
        AchInfo in;
        if (g_sent[i]) continue;
        ach_info(i, &in);
        // (unlocked first, then the note: an unlock and its note are made under one lock, so one just made isn't taken
        // for an earlier one)
        if (!in.unlocked || atomic_load(&g_news[i]) || atomic_load(&g_loaded)) continue;
        if (!launcher_channel_event(g_ach_defs[i].id, frame, true)) return;
        g_sent[i] = true, g_events++, g_earlier++;
    }
}

void ach_report_tick(void) {
    const char *session = getenv("RL_SESSION");
    bool started = session && *session, achievements = ach_enabled(), option = ach_report_option();
    // (a report that never arrives: the log says which of its conditions was missing. Never the session's name)
    static int told = -1;
    if (started && told != (achievements | option << 1)) {
        told = achievements | option << 1;
        fprintf(stderr, "[achievements] started by RecompLauncher: Achievements %s, Report to RecompLauncher %s\n",
                achievements ? "on" : "off", option ? "on" : "off");
    }
    if (!started || !achievements || !option) {
        if (atomic_load(&g_state) != OFF) turn_off();
        return;
    }
    int s = atomic_load(&g_state);
    if (s == OFF) {
        atomic_store(&g_state, NOTICE);
        if (!ach_toast_push(ACH_TOAST_REPORT)) atomic_store(&g_state, OFF);  // (no room: the next look asks again)
        return;
    }
    if (s == READY) turn_on(session);
    if (atomic_load(&g_state) != ON) return;
    uint64_t frame = renderer_present_count();
    int before = g_events;
    if (!g_casual && ach_cheats_were_used()) g_casual = launcher_channel_casual("cheats");
    send_news(frame);  // (before the load: what the play until then earned)
    if (atomic_exchange(&g_loaded, false) && !launcher_channel_save_loaded(frame)) atomic_store(&g_loaded, true);
    send_earlier(frame);
    if (g_events != before)
        fprintf(stderr, "[achievements] events for RecompLauncher: %d, earlier ones among them: %d%s\n", g_events, g_earlier,
                launcher_channel_connected() ? "" : " (waiting for the connection)");
}
