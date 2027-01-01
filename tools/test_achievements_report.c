// What is reported to RecompLauncher and when (runtime/achievements_report.c), against a channel that only takes notes:
// nothing without the launcher, without the option or before the notice; unlocks, loads, earlier ones and cheats
// after it. tools/test_achievements.sh runs it. (The channel itself: tools/test_launcher_channel.c.)
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define SLEEP_S(n) Sleep((n) * 1000)
#else
#include <unistd.h>
#define SLEEP_S(n) sleep(n)
#endif

#include "achievements.h"
#include "achievements_report.h"
#include "launcher_channel.h"

static int fails;
#define CHECK(x) do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); fails++; } } while (0)

// ---- the channel: its calls, as text
static char said[16384];
static bool running, full, refuse;
static int starts, stops;
static bool say(const char *fmt, ...) {
    if (!running || full) return false;
    va_list ap;
    size_t n = strlen(said);
    va_start(ap, fmt);
    vsnprintf(said + n, sizeof said - n, fmt, ap);
    va_end(ap);
    return true;
}
bool launcher_channel_start(const char *session, const char *version) {
    if (refuse) return false;
    CHECK(!strcmp(session, "the-session") && !strcmp(version, "1.2.3"));
    running = true, starts++;
    return true;
}
bool launcher_channel_event(const char *name, uint64_t frame, bool earlier) {
    CHECK(frame == 77);
    return say("%s%s ", earlier ? "-" : "+", name);
}
bool launcher_channel_save_loaded(uint64_t frame) { CHECK(frame == 77); return say("LOAD "); }
bool launcher_channel_casual(const char *reason) { return say("CASUAL:%s ", reason); }
bool launcher_channel_connected(void) { return running; }
void launcher_channel_stop(int ms) { CHECK(ms <= 300); running = false, stops++; }

// ---- the game
static bool option, cheats;
bool ach_report_option(void) { return option; }
bool ach_cheats_were_used(void) { return cheats; }
uint64_t renderer_present_count(void) { return 77; }
const char *rt_version(void) { return "1.2.3"; }

static void session(const char *v) {
#ifdef _WIN32
    _putenv_s("RL_SESSION", v ? v : "");
#else
    if (v) setenv("RL_SESSION", v, 1);
    else unsetenv("RL_SESSION");
#endif
}

#define SLOT "rsave/save_1/0/game_data.sav"
static uint8_t image[2][4096];
static size_t image_n[2];
static void put(int k, const char *name, uint32_t v) {
    uint32_t h = ach_crc32(name);
    if (!image_n[k]) image_n[k] = 0xC;
    memcpy(image[k] + image_n[k], &h, 4), memcpy(image[k] + image_n[k] + 4, &v, 4), image_n[k] += 8;
}
static AchSave save(int k) { return (AchSave){image[k], image_n[k], false}; }
static int toasts(int code) {
    int t, n = 0;
    while (ach_toast_take(&t)) n += t == code;
    return n;
}
static bool said_is(const char *want) {
    bool ok = !strcmp(said, want);
    if (!ok) printf("  said \"%s\", not \"%s\"\n", said, want);
    said[0] = 0;
    return ok;
}

// ---- the log: how often a line is in it
#define LOG_FILE "achievements-report-test.log"
static int logged(const char *text) {
    char line[256];
    int n = 0;
    fflush(stderr);
    FILE *f = fopen(LOG_FILE, "r");
    while (f && fgets(line, sizeof line, f)) n += strstr(line, text) != NULL;
    if (f) fclose(f);
    return n;
}

int main(void) {
    CHECK(freopen(LOG_FILE, "w", stderr));
    remove("achievements-report-test.txt");
    ach_state_load("achievements-report-test.txt");
    ach_report_init();
    put(0, "IsGet_PlayerStole2", 1), put(0, "Npc_TripMaster_00_Talk", 0);
    put(1, "IsGet_PlayerStole2", 1), put(1, "Npc_TripMaster_00_Talk", 1), put(1, "IsGet_Obj_Maracas", 1);
    AchSave before = save(0), after = save(1);

    // a save is loaded and an achievement earned, with nothing on: no notice and no channel
    for (int k = 0; k < 4; k++) {
        option = k & 1, session(k & 2 ? "the-session" : NULL);
        if (k == 3) option = false;
        for (int i = 0; i < 3; i++) ach_report_tick(), ach_report_noticed();
        CHECK(!starts && !stops && !ach_toast_pending());
        CHECK(logged("started by RecompLauncher") == (k >= 2));  // (once, and only when it did)
    }
    CHECK(logged("Achievements on, Report to RecompLauncher off") == 1);
    ach_set_enabled(false), option = true;
    for (int i = 0; i < 3; i++) ach_report_tick(), ach_report_noticed();
    CHECK(!starts && !ach_toast_pending() && logged("Achievements off, Report to RecompLauncher on") == 1);
    ach_set_enabled(true);

    // the notice first: queued once, and nothing before it has been shown
    session("the-session"), option = true;
    for (int i = 0; i < 5; i++) ach_report_tick();
    CHECK(!starts && ach_toast_pending() == 1);
    CHECK(toasts(ACH_TOAST_REPORT) == 1);
    for (int i = 0; i < 5; i++) ach_report_tick();
    CHECK(!starts && !ach_toast_pending());
    // turned off while it is up, and on again: a new notice (the old one's end doesn't count for it)
    option = false, ach_report_tick(), ach_report_noticed(), option = true, ach_report_tick(), ach_report_tick();
    CHECK(!starts && toasts(ACH_TOAST_REPORT) == 1);
    ach_report_noticed();
    ach_report_tick();
    CHECK(starts == 1 && said_is(""));

    // a loaded save's achievements: earlier ones, once its flags have settled, and never as new
    ach_game_loaded(SLOT);
    ach_report_tick();
    CHECK(said_is("LOAD "));
    CHECK(ach_wants_reread(SLOT) && ach_update(SLOT, &before, 1000) == 0);
    ach_report_tick();
    CHECK(said_is(""));  // (still settling)
    SLEEP_S(11);
    ach_report_tick();
    CHECK(said_is("-paraglider "));
    CHECK(logged("events for RecompLauncher: 1, earlier ones among them: 1\n") == 1);
    ach_report_tick();
    CHECK(said_is(""));

    // earned now; the queue full at first: told at a later look, once
    CHECK(ach_update_played(SLOT, &after, 1100, 1100) == 2);
    full = true, ach_report_tick(), full = false;
    CHECK(said_is(""));
    ach_report_tick(), ach_report_tick();
    CHECK(said_is("+beedle +maracas "));
    CHECK(logged("events for RecompLauncher: 3, earlier ones among them: 1\n") == 1 && logged("events for") == 2);

    // the same save loaded again: nothing twice
    ach_game_loaded(SLOT), ach_report_tick();
    CHECK(said_is("LOAD "));

    // a cheat: said once
    cheats = true, ach_report_tick(), ach_report_tick();
    CHECK(said_is("CASUAL:cheats "));

    // the option off: the channel closes and nothing more goes. On again: another notice first
    option = false, ach_report_tick(), ach_report_tick();
    CHECK(stops == 1 && !running && said_is(""));
    toasts(0);
    option = true, ach_report_tick(), ach_report_tick();
    CHECK(starts == 1 && toasts(ACH_TOAST_REPORT) == 1);

    // a session name that can't be used: tried once
    refuse = true, ach_report_noticed();
    for (int i = 0; i < 5; i++) ach_report_tick();
    CHECK(starts == 1 && !running && !ach_toast_pending());

    CHECK(!logged("the-session"));
    fclose(stderr), remove(LOG_FILE);
    remove("achievements-report-test.txt");
    printf(fails ? "%d FAILED\n" : "all achievement report tests passed\n", fails);
    return fails ? 1 : 0;
}
