// Cheats > Weather in the Savage Wind overlay, and `weather` (settings.h weather): holds the weather the player picks,
// or keeps out rain or thunderstorms. No patch in the game's code: once a frame, ksys::world::Manager's current weather
// is replaced before the game reads it, the way the game's own setWeatherType does (mWeatherType at +0x7d1, its timer
// at +0x794). A cutscene's own weather (mWeatherSetForDemo at +0x7d6) is left alone, so story scenes keep theirs.
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

#include "control.h"
#include "dualsense_speaker.h"
#include "game_sites.h"
#include "hle.h"
#include "settings.h"

// The game's weather types: 0 clear, 1 cloudy, 2 rain, 3 heavy rain, 4 snow, 5 heavy snow, 6 thunderstorm,
// 7 thunder rain, 8 rain in sunshine. The setting: 0 the game's, 1 no rain, 2 no thunderstorms, 3 + n: n held.
static int logged;  // (changes written to the log this boot: the first few)

static _Thread_local unsigned refresh_options;  // frozen for one refresh, even if the player makes another change

// The weather pane caches its icons until it scrolls or the region/override changes. Request its own redraw
// after WeatherJob has finished publishing the resolved slots, which include the game's weather overrides.
enum { HUD_WEATHER_IDLE, HUD_WEATHER_AWAITING_FORECAST, HUD_WEATHER_READY };
static atomic_int hud_refresh_state;

static bool hud_refresh_transition(int from, int to) {
    return atomic_load_explicit(&hud_refresh_state, memory_order_relaxed) == from &&
        atomic_compare_exchange_strong_explicit(&hud_refresh_state, &from, to, memory_order_acq_rel, memory_order_relaxed);
}

void rt_weather_forecast_published(void) {
    hud_refresh_transition(HUD_WEATHER_AWAITING_FORECAST, HUD_WEATHER_READY);
}

int rt_weather_hud_take_refresh(void) {
    return hud_refresh_transition(HUD_WEATHER_READY, HUD_WEATHER_IDLE);
}

// Called by WeatherJob before it reads the current slot. Three native rotations regenerate today's and both
// upcoming days' slots and update the game's saved forecasts. The world clock and the game's override checks
// stay in the existing update path.
void rt_weather_forecast_refresh(Cpu *c, uint64_t job, uint64_t world) {
    if (!(settings_weather_forecast_options() & FORECAST_REFRESH_PENDING) ||
        !g_site.weather_forecast_rotate) return;
    unsigned world_kind = LD32(world + 0x6b8);
    if ((world_kind != 1 && world_kind != 4) || LD8(world + 0x7d6)) return;

    refresh_options = settings_take_weather_refresh();
    if (!(refresh_options & FORECAST_REFRESH_PENDING)) {
        refresh_options = 0;
        return;
    }
    Cpu call = *c;
    for (int day = 0; day < 3; day++) {
        call.x[0] = job;
        guest_call(&call, g_site.weather_forecast_rotate);
    }
    refresh_options = 0;
    atomic_store_explicit(&hud_refresh_state, HUD_WEATHER_AWAITING_FORECAST, memory_order_release);
}

// Less and More halve and double the odds within a group. A climate with no chance of a kind of weather
// keeps it absent, and a group with no alternative keeps its full share.
static unsigned forecast_frequency(unsigned count, unsigned total, int mode) {
    if (count == 0 || count == total) return count;
    switch (mode) {
    case FORECAST_LESS: return count * total / (2 * total - count);
    case FORECAST_MORE: return (2 * count * total + total + count - 1) / (total + count);
    case FORECAST_NEVER: return 0;
    case FORECAST_ALWAYS: return total;
    default: return count;
    }
}

static unsigned forecast_share(unsigned count, unsigned total, unsigned target) {
    return total ? (count * target + total / 2) / total : 0;
}

// tools/patches.py calls this after the ordinary forecast roll. The guest still applies its weather locks to
// the returned candidate and chooses whether to use a forecast or explicitly set the weather.
int rt_weather_forecast(unsigned roll, unsigned clear, unsigned cloudy, unsigned rain, unsigned heavy, int vanilla) {
    unsigned options = refresh_options ? refresh_options : settings_weather_forecast_options();
    options &= ~FORECAST_REFRESH_PENDING;
    if (!options) return vanilla;
    int rain_mode = options % FORECAST_FREQUENCY_COUNT;
    options /= FORECAST_FREQUENCY_COUNT;
    int storm_mode = options % FORECAST_FREQUENCY_COUNT;
    int intensity = options / FORECAST_FREQUENCY_COUNT;

    // The guest rolls 0..98, with thunder rain taking the slots left after the other four thresholds.
    enum { ROLLS = 99 };
    if (roll >= ROLLS || clear > 100 || cloudy > 100 || rain > 100 || heavy > 100) return vanilla;
    unsigned sum = clear + cloudy + rain + heavy;
    if (sum > 100) return vanilla;
    if (sum == 100) {
        if (heavy) --heavy;
        else if (rain) --rain;
        else if (cloudy) --cloudy;
        else --clear;
        --sum;
    }
    unsigned storm = ROLLS - sum;
    if (clear == ROLLS || cloudy == ROLLS || rain == ROLLS || heavy == ROLLS || storm == ROLLS) return vanilla;

    // Storms get their own share. Rain frequency applies to the remaining slots, and intensity divides those
    // rainy slots between rain and heavy rain. Keep the clear-to-cloudy ratio from the climate.
    unsigned dry = clear + cloudy;
    unsigned wet = rain + heavy;
    unsigned next_nonstorm = ROLLS - forecast_frequency(storm, ROLLS, storm_mode);
    unsigned next_wet = forecast_share(forecast_frequency(wet, sum, rain_mode), sum, next_nonstorm);
    unsigned next_dry = next_nonstorm - next_wet;
    unsigned next_clear = forecast_share(clear, dry, next_dry);
    unsigned next_heavy = forecast_share(heavy, wet, next_wet);
    if (intensity == RAIN_LIGHTER) next_heavy /= 2;
    if (intensity == RAIN_HEAVIER) next_heavy += (next_wet - next_heavy + 1) / 2;

    if (roll < next_clear) return 0;
    if (roll < next_dry) return 1;
    if (roll < next_nonstorm - next_heavy) return 2;
    return roll < next_nonstorm ? 3 : 7;
}

void weather_frame(void) {
    int w = g_settings.weather;
    if (w > 0 && w < WEATHER_COUNT && g_site.world_mgr) {
        uint64_t wm = *(uint64_t *)(uintptr_t)g_site.world_mgr;
        if (wm && *(uint32_t *)(uintptr_t)(wm + 0x5c0) && !*(volatile uint8_t *)(uintptr_t)(wm + 0x7d6)) {
            volatile uint8_t *now = (volatile uint8_t *)(uintptr_t)(wm + 0x7d1);
            uint8_t cur = *now;
            int want = w >= 3 ? w - 3 : -1;
            if (w == 1 && (cur == 2 || cur == 3 || cur == 6 || cur == 7 || cur == 8)) want = 1;  // (rain of any kind: cloudy)
            if (w == 2 && cur == 6) want = 1;                                                    // (a dry storm: cloudy)
            if (w == 2 && cur == 7) want = 2;                                                    // (thunder rain: rain)
            if (want >= 0) {
                if (cur != want && logged < 20 && (cur != 255 || !logged)) {  // (255: none requested; held: rewritten each frame)
                    LOG("[weather] %d -> %d (setting %d)\n", cur, want, w);
                    logged++;
                }
                *now = (uint8_t)want;
                *(volatile int32_t *)(uintptr_t)(wm + 0x794) = 4;  // (as setWeatherType leaves it: the change is taken up)
            }
        }
    }
    dualsense_speaker_weather_frame();
}

// weather: show | <name>: game (the game's own again), no_rain, no_storms, or one weather held (settings.h names)
static void cmd_weather(int argc, char **argv, ControlReply *r) {
    static const char *const usage = "weather: use weather game, no_rain, no_storms, clear, cloudy, rain, heavy_rain, "
                                     "snow, heavy_snow, thunderstorm, thunder_rain or sun_shower";
    if (argc > 2) { control_fail(r, "%s", usage); return; }
    if (argc == 2) {
        int w = -1;
        for (int i = 0; i < WEATHER_COUNT; i++)
            if (!strcmp(argv[1], g_weather_keys[i])) w = i;
        if (w < 0) { control_fail(r, "%s", usage); return; }
        g_settings.weather = w;  // (weather_frame writes it from the next frame; as `set`, the ini isn't written)
        logged = 0;
    }
    int w = g_settings.weather >= 0 && g_settings.weather < WEATHER_COUNT ? g_settings.weather : 0;
    control_field_str(r, "weather", g_weather_keys[w]);
    control_text(r, "Weather: %s", w == 0 ? "the game's own" : g_weather_keys[w]);
    uint64_t wm = g_site.world_mgr ? *(uint64_t *)(uintptr_t)g_site.world_mgr : 0;
    if (wm && *(uint32_t *)(uintptr_t)(wm + 0x5c0)) {
        uint8_t cur = *(volatile uint8_t *)(uintptr_t)(wm + 0x7d1);
        if (cur < 9) {  // (the game's types, as g_weather_keys from 3 on)
            control_field_str(r, "now", g_weather_keys[3 + cur]);
            control_text(r, "Now: %s", g_weather_keys[3 + cur]);
        }
        if (*(volatile uint8_t *)(uintptr_t)(wm + 0x7d6)) control_text(r, "A cutscene sets the weather now: it keeps it");
    } else if (argc == 2) control_text(r, "No world yet: it applies once one is loaded");
}

// (runtime/control_game.c: developer mode only - it writes the game's memory)
void weather_control_init(void) {
    static const ControlCmd cmds[] = {
        {"weather", "[game | no_rain | no_storms | clear | cloudy | rain | heavy_rain | snow | heavy_snow | thunderstorm | "
                    "thunder_rain | sun_shower]",
         "Cheat: show, hold or limit the weather (game: the game's own again)", cmd_weather, 0},
    };
    control_register(cmds, 1);
}

RT_ON_RESET(weather_reset) {
    logged = 0;
    settings_take_weather_refresh();
    atomic_store_explicit(&hud_refresh_state, HUD_WEATHER_IDLE, memory_order_relaxed);
}
