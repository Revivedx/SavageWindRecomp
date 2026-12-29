// The game's sound output (audio_out.h).
#ifdef _WIN32
#define COBJMACROS
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#endif
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio_out.h"
#include "rt.h"

#define LOGGED_TRIES 12      // (then only a reason not seen before)
#define DRIVER_AFTER 3       // later tries that fail before SDL's other Windows driver
#define SAME_REASON_MS 5000  // between tries once the first ones failed

static pthread_mutex_t g_open_lock = PTHREAD_MUTEX_INITIALIZER;  // one open, or change of driver, at a time
// g_open_lock's: our one hold on SDL's audio, whether an open ever worked, and whether the other driver had its turn
static bool g_inited, g_worked, g_driver_tried;
static int g_tries;
static char g_reason[256];

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;  // the fields below; never held while a device opens
static bool g_thread;
static uint64_t g_asked_ms;  // audio_out_later was last called
static SDL_AudioSpec g_want;
static SDL_AudioStream *g_ready;

static bool no_audio(void) {
    const char *e = getenv("SAVAGEWIND_NO_AUDIO");
    return e && strcmp(e, "0");
}

static const char *driver(void) {
    const char *d = SDL_GetCurrentAudioDriver();
    return d ? d : "no driver";
}

static const char *device_name(void) {
    const char *n = SDL_GetAudioDeviceName(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK);
    return n ? n : "default device";
}

static int device_count(void) {
    int n = 0;
    SDL_free(SDL_GetAudioPlaybackDevices(&n));
    return n;
}

#ifdef _WIN32
// What Windows itself says of the default device: SDL's message leaves the code out, and has no words for the audio
// client's own ones.
static void log_windows_reason(int rate) {
    static const GUID k_enumerator = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
    static const GUID k_ienumerator = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
    static const GUID k_iclient = {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
    static const struct { uint32_t hr; const char *name; } k_names[] = {
        {0x88890004, "device invalidated"}, {0x88890008, "unsupported format"}, {0x8889000A, "device in use"},
        {0x8889000E, "exclusive mode not allowed"}, {0x8889000F, "endpoint create failed"},
        {0x88890010, "Windows Audio service not running"}, {0x88890017, "CPU usage exceeded"},
        {0x88890026, "resources invalidated"}, {0x88890028, "engine periodicity locked"},
        {0x88890029, "engine format locked"}, {0x80070005, "access denied"},
    };
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED), hr;
    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dev = NULL;
    IAudioClient *client = NULL;
    WAVEFORMATEX *f = NULL;
    const char *step = "enumerator";
    int hz = 0, ch = 0, bits = 0;
    hr = CoCreateInstance(&k_enumerator, NULL, CLSCTX_ALL, &k_ienumerator, (void **)&en);
    if (SUCCEEDED(hr)) step = "default device", hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &dev);
    if (SUCCEEDED(hr)) step = "audio client", hr = IMMDevice_Activate(dev, &k_iclient, CLSCTX_ALL, NULL, (void **)&client);
    if (SUCCEEDED(hr)) step = "mix format", hr = IAudioClient_GetMixFormat(client, &f);
    if (SUCCEEDED(hr)) {
        hz = (int)f->nSamplesPerSec, ch = f->nChannels, bits = f->wBitsPerSample;
        DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
        if (hz != rate) {  // (as SDL asks for it: Windows converts the rate)
            flags |= AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
            f->nSamplesPerSec = (DWORD)rate, f->nAvgBytesPerSec = (DWORD)rate * f->nBlockAlign;
        }
        step = "initialize", hr = IAudioClient_Initialize(client, AUDCLNT_SHAREMODE_SHARED, flags, 0, 0, f, NULL);
    }
    const char *name = SUCCEEDED(hr) ? "works" : "";
    for (size_t i = 0; i < sizeof k_names / sizeof *k_names; i++)
        if (k_names[i].hr == (uint32_t)hr) name = k_names[i].name;
    LOG("[audio] Windows, asked directly: %s 0x%08x %s (its format: %d Hz, %d ch, %d bits)\n", step, (unsigned)hr, name, hz, ch, bits);
    CoTaskMemFree(f);
    if (client) IAudioClient_Release(client);
    if (dev) IMMDevice_Release(dev);
    if (en) IMMDeviceEnumerator_Release(en);
    if (SUCCEEDED(co)) CoUninitialize();
}
#endif

static bool init(void) {
    if (g_inited) return true;
    return g_inited = SDL_InitSubSystem(SDL_INIT_AUDIO);
}

static void failed(const char *how, int rate) {
    const char *why = SDL_GetError();
    bool other = strcmp(g_reason, why) != 0;
    g_tries++;
    if (other || g_tries <= LOGGED_TRIES)
        LOG("[audio] try %d failed: %s, %s, %s %d Hz: %s\n", g_tries, driver(), device_name(), how, rate, why);
    snprintf(g_reason, sizeof g_reason, "%s", why);
}

// g_open_lock held
static SDL_AudioStream *open_now(const SDL_AudioSpec *want) {
    if (!init()) { failed("SDL's audio", want->freq); return NULL; }
    SDL_AudioStream *st = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, want, NULL, NULL);
    if (!st) {
        failed("asked for", want->freq);
        SDL_AudioSpec own;
        if (SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &own, NULL) && own.freq > 0 && own.freq != want->freq) {
            st = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &own, NULL, NULL);
            if (!st) failed("its own", own.freq);
            else if (!SDL_SetAudioStreamFormat(st, want, NULL)) SDL_DestroyAudioStream(st), st = NULL;
        }
    }
    if (st && g_tries) LOG("[audio] sound after %d failed tries: %s, %s\n", g_tries, driver(), device_name());
    if (st) g_worked = true, g_tries = 0, g_reason[0] = 0;
    return st;
}

// SDL's audio started again on another driver (NULL: the one it picks). Only when nobody else has it: their streams would
// go with it. g_open_lock held
static bool change_driver(const char *name) {
    if (g_inited) SDL_QuitSubSystem(SDL_INIT_AUDIO), g_inited = false;
    if (SDL_WasInit(SDL_INIT_AUDIO)) {
        init();
        LOG("[audio] %s stays: something else uses it\n", driver());
        return false;
    }
    if (name) SDL_SetHint(SDL_HINT_AUDIO_DRIVER, name);
    else SDL_ResetHint(SDL_HINT_AUDIO_DRIVER);
    bool ok = init();
    LOG("[audio] now with %s%s\n", ok ? driver() : name ? name : "SDL's own choice", ok ? "" : ": it doesn't start");
    return ok;
}

static bool other_driver_there(void) {
#ifdef _WIN32
    if (g_worked || SDL_GetHint(SDL_HINT_AUDIO_DRIVER) || !strcmp(driver(), "directsound")) return false;
    for (int i = 0; i < SDL_GetNumAudioDrivers(); i++)
        if (!strcmp(SDL_GetAudioDriver(i), "directsound")) return true;
#endif
    return false;
}

// One later try. *n: how many failed since the sound was last asked for anew
static SDL_AudioStream *later_try(const SDL_AudioSpec *want, int *n) {
    if (init() && !device_count()) return NULL;  // (nothing to open: one plugged in is seen by its name)
    SDL_AudioStream *st = open_now(want);
    if (st) return st;
#ifdef _WIN32
    if (!*n) log_windows_reason(want->freq);
#endif
    if (++*n < DRIVER_AFTER || g_driver_tried || !other_driver_there()) return NULL;
    g_driver_tried = true;
    if (!change_driver("directsound")) {
        if (!g_inited) change_driver(NULL);
        return NULL;
    }
    st = open_now(want);
    if (!st) change_driver(NULL);
    return st;
}

static void *later_thread(void *arg) {
    (void)arg;
    uint64_t next = 0;
    int n = 0;
    bool was_asked = false;
    char last_device[256] = "";
    for (;;) {
        SDL_Delay(100);
        uint64_t now = SDL_GetTicks();
        pthread_mutex_lock(&g_lock);
        bool asked = !g_ready && now - g_asked_ms < 1000;
        SDL_AudioSpec want = g_want;
        pthread_mutex_unlock(&g_lock);
        if (!asked) { was_asked = false; continue; }
        if (!was_asked) was_asked = true, n = 0, next = now + 500;
        pthread_mutex_lock(&g_open_lock);
        const char *device = g_inited ? device_name() : "";
        bool changed = last_device[0] && strcmp(last_device, device) != 0;
        snprintf(last_device, sizeof last_device, "%s", device);
        SDL_AudioStream *st = NULL;
        if (now >= next || changed) {
            st = later_try(&want, &n);
            next = SDL_GetTicks() + (n < 2 ? 1000 : n < 4 ? 2000 : SAME_REASON_MS);
        }
        pthread_mutex_unlock(&g_open_lock);
        if (!st) continue;
        pthread_mutex_lock(&g_lock);
        g_ready = st;
        pthread_mutex_unlock(&g_lock);
    }
    return NULL;
}

SDL_AudioStream *audio_out_open(const SDL_AudioSpec *want) {
    if (no_audio()) return NULL;
    pthread_mutex_lock(&g_open_lock);
    SDL_AudioStream *st = open_now(want);
    pthread_mutex_unlock(&g_open_lock);
    return st;
}

SDL_AudioStream *audio_out_later(const SDL_AudioSpec *want) {
    if (no_audio()) return NULL;
    pthread_mutex_lock(&g_lock);
    SDL_AudioStream *st = g_ready;
    g_ready = NULL;
    g_want = *want;
    g_asked_ms = SDL_GetTicks();
    if (!g_thread) {
        pthread_t t;
        g_thread = !pthread_create(&t, NULL, later_thread, NULL);
        if (g_thread) pthread_detach(t);
    }
    pthread_mutex_unlock(&g_lock);
    if (st && !SDL_SetAudioStreamFormat(st, want, NULL)) SDL_DestroyAudioStream(st), st = NULL;  // (stereo to 5.1 meanwhile)
    return st;
}
