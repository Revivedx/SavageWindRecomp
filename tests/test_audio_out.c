// runtime/audio_out.c with a sound card that refuses: the later tries, the device's own rate, SDL's other Windows driver,
// and a new default device. No real device is opened and the clock runs 20 times as fast.
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static SDL_AudioStream *const STREAM = (SDL_AudioStream *)16;
static _Atomic int refuse, refuse_rate, opens, devices = 1, holds, formats;
static bool only_directsound;
static const char *hint, *device = "Speakers";

static SDL_AudioStream *f_open(SDL_AudioDeviceID d, const SDL_AudioSpec *s, SDL_AudioStreamCallback c, void *u) {
    (void)d, (void)c, (void)u;
    opens++;
    if (refuse > 0) refuse--;
    else if (s->freq != refuse_rate && (!only_directsound || (hint && !strcmp(hint, "directsound")))) return STREAM;
    SDL_SetError("refused");
    return NULL;
}
static bool f_format(SDL_AudioDeviceID d, SDL_AudioSpec *s, int *n) { return (void)d, (void)n, *s = (SDL_AudioSpec){SDL_AUDIO_F32, 2, 44100}, true; }
static SDL_AudioDeviceID *f_devices(int *n) { return *n = devices, NULL; }
static bool f_init(SDL_InitFlags f) { return (void)f, holds++, true; }
static void f_quit(SDL_InitFlags f) { (void)f, holds--; }
static bool f_stream_format(SDL_AudioStream *s, const SDL_AudioSpec *a, const SDL_AudioSpec *b) { return (void)s, (void)a, (void)b, formats++, true; }
#define SDL_OpenAudioDeviceStream f_open
#define SDL_GetAudioDeviceFormat f_format
#define SDL_GetAudioPlaybackDevices f_devices
#define SDL_GetAudioDeviceName(d) device
#define SDL_InitSubSystem f_init
#define SDL_QuitSubSystem f_quit
#define SDL_WasInit(f) (holds > 0 ? (f) : 0)
#define SDL_GetCurrentAudioDriver() (hint ? hint : "wasapi")
#define SDL_GetNumAudioDrivers() 2
#define SDL_GetAudioDriver(i) ((i) ? "directsound" : "wasapi")
#define SDL_GetHint(n) hint
#define SDL_SetHint(n, v) (hint = (v))
#define SDL_ResetHint(n) (hint = NULL)
#define SDL_SetAudioStreamFormat f_stream_format
#define SDL_DestroyAudioStream(s) (void)(s)
static uint64_t f_ticks(void) { return SDL_GetTicksNS() / 50000; }
#define SDL_GetTicks f_ticks
#define SDL_Delay(ms) SDL_DelayNS((ms) * 50000ull)
#include "../runtime/audio_out.c"

uint64_t rt_log_bytes;  // (rt.h's LOG: runtime/dispatch.c)
void rt_log_capped(void) {}

static const SDL_AudioSpec want = {SDL_AUDIO_F32, 2, 48000};
// Asks as the renderer does; the time until a stream came (-1: none in that time)
static int wait_stream(int ms) {
    for (uint64_t t0 = f_ticks(); f_ticks() - t0 < (uint64_t)ms; SDL_DelayNS(200000))
        if (audio_out_later(&want)) return (int)(f_ticks() - t0);
    return -1;
}
#define CHECK(x) do { if (!(x)) { printf("test_audio_out: line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    // a device that takes only its own rate: at once, and the renderer's format is put on the stream
    refuse_rate = 48000;
    CHECK(audio_out_open(&want) == STREAM && opens == 2 && formats == 1);
    refuse_rate = 0;
    // refused for a moment (each try asks twice)
    refuse = 4, g_worked = false;
    CHECK(!audio_out_open(&want));
    int ms = wait_stream(20000);
    printf("sound after %d ms\n", ms);
    CHECK(ms > 0 && ms < 4000 && !hint);
    // nothing asks (the game is closed or has its stream): nothing is opened
    SDL_Delay(3000);
    int before = opens;
    refuse = 1000, SDL_Delay(20000);
    CHECK(opens == before);
    // a new default device is tried at once
    CHECK(wait_stream(12000) < 0);
    refuse = 0, device = "Headphones";
    ms = wait_stream(20000);
    CHECK(ms >= 0 && ms < 1500);
    // no device at all: nothing to open, until there is one
    SDL_Delay(3000);
    devices = 0, before = opens;
    CHECK(wait_stream(8000) < 0 && opens == before);
    devices = 1;
    CHECK(wait_stream(8000) >= 0);
#ifdef _WIN32
    // SDL's other driver, but not while somebody else has SDL's audio
    SDL_Delay(3000);
    g_worked = false, only_directsound = true, holds++;
    CHECK(wait_stream(20000) < 0 && !hint);
    holds--, g_driver_tried = false;
    SDL_Delay(3000);
    CHECK(wait_stream(20000) > 0 && hint && !strcmp(hint, "directsound") && holds == 1);
#endif
    printf("test_audio_out: ok\n");
    return 0;
}
