// Tilink Beats: the Master Cycle Zero's radio (tilinkbeats.h; SheikaTunes is its playlist station, ST_LIST). This file
// is the radio itself: which stations there are, the selector on R, and when the tuned station sounds; the stations' sound is in tilinkbeats_fm.c (the game's
// music), tilinkbeats_media.c (the player's YouTube Music) and tilinkbeats_files.c (their own files).
#include "tilinkbeats.h"

#include <math.h>
#include <stdatomic.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "framepace.h"
#include "hle.h"
#include "input_bind.h"
#include "platform.h"
#include "rt.h"
#include "settings.h"

bool control_tp_link_pos(float pos[3]);   // runtime/control_tp.c: Link's position

#define NAV_REPEAT_NS 280000000ull
#define TOAST_NS 5000000000ull

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_station;            // the tuned station
static bool g_carry;             // it was tuned on the cycle and may go on on foot (tilinkbeats_on_foot)
static bool g_sounding;
static bool g_held, g_selector, g_moved;
static int g_cursor, g_nav_dir;
static uint64_t g_nav_ns, g_toast_ns;
static char g_last_title[160];
static uint64_t g_vol_ns;        // the notice shows the volume until then
// The cycle as a radio left behind: where Link got off it, and how loud it is from where he stands now
#define NEAR_M 4.0f              // full volume within this distance
#define FAR_M 45.0f              // silent, and switched off, past this one
static bool g_was_riding, g_parked;
static float g_park[3];
static _Atomic float g_distance_gain = 1.0f;
static _Atomic uint64_t g_gone_ns;   // when the game last played the cycle's vanishing sound
static atomic_bool g_no_energy;      // the cycle ran out of energy: its radio is off until it is fed (or a station picked)

const char *tilinkbeats_name(int station) {
    static const char *const names[ST_COUNT] = {"Off", "Hyrule FM", "YouTube Music", "SheikaTunes", "My Music"};
    return station >= 0 && station < ST_COUNT ? names[station] : "";
}

static bool station_on(int station) {
    switch (station) {
    case ST_FM: return g_settings.tilinkbeats_fm && st_fm_available();
    case ST_YTM: return g_settings.tilinkbeats_ytm && st_media_supported();
    case ST_OWN: return g_settings.tilinkbeats_files && st_own_count() > 0;
    case ST_LIST:   // (a playlist of YouTube Music: it needs that station's switch too)
        return g_settings.tilinkbeats_list && g_settings.tilinkbeats_ytm && st_media_supported() &&
               strstr(g_settings.tilinkbeats_playlist, "list=") != NULL;
    }
    return false;
}

static int entries(int *out) {   // the selector's: the stations that are on, then Off
    int n = 0;
    for (int s = ST_FM; s < ST_COUNT; s++)
        if (station_on(s)) out[n++] = s;
    if (n) out[n++] = ST_OFF;
    return n;
}

// Link rides the cycle. SAVAGEWIND_TILINKBEATS_TEST=1 (development): always, so the radio can be tried without one.
static bool riding_now(void) {
    static int test = -1;
    if (test < 0) test = getenv("SAVAGEWIND_TILINKBEATS_TEST") && !strcmp(getenv("SAVAGEWIND_TILINKBEATS_TEST"), "1");
    return test || act_cycle_live();
}

void tilinkbeats_voice(const int16_t *coefs) {
    int kind = __atomic_load_n(&g_station, __ATOMIC_RELAXED) == ST_OFF ? 0 : st_cycle_voice(coefs);
    if (kind == ST_CYCLE_GONE) {
        atomic_store(&g_gone_ns, plat_now_ns());
        LOG("[tilinkbeats] the cycle vanished: its radio goes with it\n");
    } else if (kind == ST_CYCLE_NO_ENERGY) {
        if (!atomic_exchange(&g_no_energy, true)) LOG("[tilinkbeats] the cycle is out of energy: its radio is off\n");
    } else if (kind == ST_CYCLE_CHARGED) {
        if (atomic_exchange(&g_no_energy, false)) LOG("[tilinkbeats] the cycle has energy again: its radio is back\n");
    }
}

void tilinkbeats_shutdown(void) { st_media_shutdown(); }

static void shutdown_once(void) {
    static bool hooked;
    if (!hooked) hooked = true, atexit(st_media_shutdown);
}

// When the tuned station sounds: on the cycle (or carried on foot), outside cutscenes and dialogues. g_lock held.
static void update(void) {
    if (g_station != ST_OFF && !station_on(g_station)) g_station = ST_OFF;   // (its switch was turned off)
    bool riding = riding_now();
    if (riding && g_station != ST_OFF) g_carry = true;
    if (g_station == ST_OFF || !g_settings.tilinkbeats_on_foot) g_carry = g_carry && riding;
    // Off the cycle with the station on: the cycle keeps playing where it was left, quieter with the distance, until
    // Link is far from it (where he got off stands for where it is: the game does not tell us more about it)
    float pos[3], gain = 1.0f;
    // (the cycle vanished, by its sound: nothing is left to play from, whether Link was thrown off it just now or had
    // left it parked)
    uint64_t gone = atomic_load(&g_gone_ns), tick = plat_now_ns();
    bool vanished = gone && tick - gone < 3000000000ull;
    if (g_was_riding && !riding && g_station != ST_OFF) g_parked = !vanished && control_tp_link_pos(g_park);
    if (vanished && !riding) g_parked = false;
    if (riding || g_station == ST_OFF) g_parked = false;
    g_was_riding = riding;
    if (g_parked && !g_carry) {
        if (!control_tp_link_pos(pos)) g_parked = false;
        else {
            float dx = pos[0] - g_park[0], dy = pos[1] - g_park[1], dz = pos[2] - g_park[2];
            float d = sqrtf(dx * dx + dy * dy + dz * dz);
            if (d >= FAR_M) g_parked = false;
            else if (d > NEAR_M) {
                float edge = d > FAR_M - 10 ? (FAR_M - d) / 10 : 1;   // (the last 10 m fade to nothing)
                gain = powf(NEAR_M / d, 1.2f) * edge;
            }
        }
    }
    atomic_store(&g_distance_gain, gain);
    bool calm = !framepace_in_event() && !framepace_dialogue_ui() && !atomic_load(&g_no_energy);
    bool should = g_station != ST_OFF && calm && (riding || g_carry || g_parked);
    st_fm_play(should && g_station == ST_FM);
    st_own_play(should && g_station == ST_OWN);
    // (a cutscene or a dialogue pauses the player's music; with the cycle gone or far behind, its window closes too)
    bool present = riding || g_carry || g_parked;
    if (g_station == ST_YTM && present) st_media_want("", should);
    else if (g_station == ST_LIST && present) st_media_want(g_settings.tilinkbeats_playlist, should);
    else st_media_want(NULL, false);
    if (g_station == ST_YTM || g_station == ST_LIST) shutdown_once(), st_media_volume(tilinkbeats_level());
    if (should != g_sounding) LOG("[tilinkbeats] %s\n", should ? "on the air: the game's music gives way" : "silent: the game's music is back");
    g_sounding = should;
}

static void tune(int station) {
    if (station != g_station) LOG("[tilinkbeats] %s\n", tilinkbeats_name(station));
    g_station = station;
    if (station != ST_OFF) st_cycle_load();
    atomic_store(&g_no_energy, false);   // (picked by hand: on again, until the cycle next says it has none)
    g_last_title[0] = 0;
    g_toast_ns = plat_now_ns() + TOAST_NS;
}

// The mouse wheel while the selector is open (the window's event thread): notches the input side takes
static _Atomic int g_wheel;
static atomic_bool g_selector_open;
bool tilinkbeats_wheel(float notches) {
    if (!atomic_load(&g_selector_open) || notches == 0) return false;
    atomic_fetch_add(&g_wheel, notches > 0 ? -1 : 1);   // (down: the next station)
    return true;
}

void tilinkbeats_input(uint64_t *buttons, int32_t *rx, int32_t *ry, bool in_play, uint64_t r_bit, uint64_t left_bit,
                       uint64_t right_bit) {
    // (no station can be on, and none is still tuned from before its switch was turned off)
    if (!g_settings.tilinkbeats_fm && !g_settings.tilinkbeats_ytm && !g_settings.tilinkbeats_files &&
        !__atomic_load_n(&g_station, __ATOMIC_RELAXED)) return;
    pthread_mutex_lock(&g_lock);
    int list[ST_COUNT], n = entries(list);
    bool can = n > 0 && in_play && riding_now();
    if (!can) {   // off the cycle R is the game's; a selector left open closes without tuning
        g_held = g_selector = false;
        atomic_store(&g_selector_open, false);
        update();
        pthread_mutex_unlock(&g_lock);
        return;
    }
    bool r = (*buttons & r_bit) != 0;
    uint64_t now = plat_now_ns();
    *buttons &= ~r_bit;
    if (r && !g_held) {
        g_held = g_selector = true, g_moved = false, g_nav_dir = 0;
        atomic_store(&g_wheel, 0);
        g_cursor = 0;   // (nothing tuned: the first station, so a short press turns the radio on)
        for (int i = 0; i < n && g_station != ST_OFF; i++)
            if (list[i] == g_station) g_cursor = i;
    }
    if (g_held && r) {
        int dir = *rx > 16000 || (*buttons & right_bit) ? 1 : *rx < -16000 || (*buttons & left_bit) ? -1 : 0;
        if (dir && (dir != g_nav_dir || now - g_nav_ns > NAV_REPEAT_NS)) {
            g_cursor = (g_cursor + dir + n) % n;
            g_nav_ns = now, g_moved = true;
        }
        g_nav_dir = dir;
        int wheel = atomic_exchange(&g_wheel, 0);
        if (wheel) g_cursor = ((g_cursor + wheel) % n + n) % n, g_moved = true;
        if (g_cursor >= n) g_cursor = n - 1;
        *rx = *ry = 0;
        *buttons &= ~(left_bit | right_bit);
    } else if (g_held) {   // let go: tune the highlighted one; the tuned one again without moving skips its track
        g_held = g_selector = false;
        int pick = list[g_cursor < n ? g_cursor : n - 1];
        if (pick == g_station && !g_moved && pick != ST_OFF) {
            if (pick == ST_FM) st_fm_next();
            else if (pick == ST_OWN) st_own_next();
            else st_media_next();
            g_toast_ns = now + TOAST_NS;
        } else tune(pick);
    }
    atomic_store(&g_selector_open, g_selector);
    update();
    pthread_mutex_unlock(&g_lock);
}

float tilinkbeats_level(void) {
    float pct = (float)g_settings.tilinkbeats_volume / 100.0f;
    return powf(pct < 0 ? 0 : pct > 1 ? 1 : pct, 1.5f) * atomic_load(&g_distance_gain);   // (perceptual, as the music volume)
}

bool tilinkbeats_key(int key) {
    if (!__atomic_load_n(&g_sounding, __ATOMIC_RELAXED)) return false;
    pthread_mutex_lock(&g_lock);
    uint64_t now = plat_now_ns();
    if (key == ST_KEY_VOL_UP || key == ST_KEY_VOL_DOWN) {
        int v = g_settings.tilinkbeats_volume + (key == ST_KEY_VOL_UP ? 10 : -10);
        g_settings.tilinkbeats_volume = v < 0 ? 0 : v > 100 ? 100 : v;
        settings_save();
        g_vol_ns = now + 2000000000ull;
        if (g_toast_ns < g_vol_ns) g_toast_ns = g_vol_ns;
    } else {
        bool next = key == ST_KEY_NEXT;
        if (g_station == ST_FM) next ? st_fm_next() : st_fm_prev();
        else if (g_station == ST_OWN) next ? st_own_next() : st_own_prev();
        else next ? st_media_next() : st_media_prev();
        g_toast_ns = now + TOAST_NS;
    }
    pthread_mutex_unlock(&g_lock);
    return true;
}

float tilinkbeats_music_gain(void) { return __atomic_load_n(&g_sounding, __ATOMIC_RELAXED) ? 0.0f : 1.0f; }

bool tilinkbeats_draws(void) {
    if (!g_settings.tilinkbeats_fm && !g_settings.tilinkbeats_ytm && !g_settings.tilinkbeats_files) return false;
    return __atomic_load_n(&g_selector, __ATOMIC_RELAXED) ||
           (__atomic_load_n(&g_station, __ATOMIC_RELAXED) != ST_OFF && plat_now_ns() < __atomic_load_n(&g_toast_ns, __ATOMIC_RELAXED) + 400000000ull);
}

void tilinkbeats_view(TilinkBeatsView *v) {
    memset(v, 0, sizeof *v);
    pthread_mutex_lock(&g_lock);
    v->count = entries(v->entry);
    v->selector = g_selector && v->count > 0;
    v->cursor = g_cursor < v->count ? g_cursor : 0;
    v->station = g_station;
    v->sounding = g_sounding;
    v->volume = plat_now_ns() < g_vol_ns ? g_settings.tilinkbeats_volume : -1;
    unsigned gen = 0;
    if (g_station == ST_FM) {
        if (!st_fm_now(v->title, sizeof v->title)) v->note = ST_NOTE_TUNING;
    } else if (g_station == ST_OWN) {
        if (!st_own_now(v->title, sizeof v->title, v->artist, sizeof v->artist)) v->note = ST_NOTE_TUNING;
    } else if (g_station == ST_YTM || g_station == ST_LIST) {
        int state = st_media_now(v->title, sizeof v->title, v->artist, sizeof v->artist, &gen);
        if (state < 2 || !v->title[0]) {
            v->title[0] = v->artist[0] = 0;
            v->note = state == 1 ? ST_NOTE_STARTING : ST_NOTE_WAITING;
        }
        if (g_station == ST_LIST) st_media_playlist_cover(g_settings.tilinkbeats_playlist, NULL, NULL, &gen);
    }
    v->cover_gen = gen ? (unsigned)g_station << 24 | (gen & 0xFFFFFF) : 0;
    uint64_t now = plat_now_ns();
    if (g_sounding && v->title[0] && strcmp(v->title, g_last_title)) {   // a new track: the notice shows it
        snprintf(g_last_title, sizeof g_last_title, "%s", v->title);
        g_toast_ns = now + TOAST_NS;
    }
    float left = g_toast_ns > now ? (float)(g_toast_ns - now) / 4e8f : 0;   // (fades over its last 0.4 s)
    v->toast = g_station == ST_OFF ? 0 : left > 1 ? 1 : left;
    pthread_mutex_unlock(&g_lock);
}

uint8_t *tilinkbeats_cover(int *w, int *h) {
    int station = __atomic_load_n(&g_station, __ATOMIC_RELAXED);
    unsigned gen;
    if (station == ST_YTM) return st_media_cover(w, h);
    if (station == ST_LIST) return st_media_playlist_cover(g_settings.tilinkbeats_playlist, w, h, &gen);
    return NULL;
}

// A reboot to the title screen: Link is on no cycle; the station stays tuned for the next ride
RT_ON_RESET(tilinkbeats_reset) {
    pthread_mutex_lock(&g_lock);
    g_held = g_selector = g_carry = g_parked = g_was_riding = false;
    pthread_mutex_unlock(&g_lock);
}
