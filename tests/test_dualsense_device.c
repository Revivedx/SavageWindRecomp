// Two DualSense connected by cable: the sound and the haptics go to the sound card of the controller in use. Made-up
// controllers and lists of sound devices, no hardware: make test-dualsense-device
#undef NDEBUG
#include <assert.h>
#include <stdlib.h>

#define DS_DEVICE_TEST
#include "../runtime/hle/dualsense_device.c"
#include "../runtime/hle/dualsense_haptics.c"

Settings g_settings = {.rumble = true, .rumble_strength = 100, .dualsense_haptics = true};

// ---- the made-up system: SDL's list, Windows' list, the controllers
typedef struct { SDL_AudioDeviceID id; const char *name; int channels; } SdlDev;
static SdlDev sdl[8];
static int nsdl;
static struct { const char *name; uint8_t container; } win[8];  // (a container's id: this byte sixteen times, 0 unknown)
static int nwin, asked;
static const char *path[3] = {NULL, "hid-one", "hid-two"};
static uint8_t in_container[3];
static SDL_JoystickID joystick[3] = {0, 11, 12};
#define PAD(n) ((SDL_Gamepad *)(uintptr_t)(n))
#define NUM(p) ((int)(uintptr_t)(p))

static bool pad_container(const char *p, uint8_t out[16]) {
    asked++;
    for (int i = 1; i < 3; i++)
        if (path[i] && !strcmp(path[i], p)) return memset(out, in_container[i], 16), true;
    return false;
}
static int cards_list(Card *out, int max) {
    assert(nwin <= max);
    for (int i = 0; i < nwin; i++) {
        snprintf(out[i].name, sizeof out[i].name, "%s", win[i].name);
        memset(out[i].container, win[i].container, 16);
    }
    return nwin;
}
SDL_AudioDeviceID *SDL_GetAudioPlaybackDevices(int *count) {
    SDL_AudioDeviceID *ids = calloc((size_t)nsdl + 1, sizeof *ids);
    for (int i = 0; i < nsdl; i++) ids[i] = sdl[i].id;
    *count = nsdl;
    return ids;
}
static SdlDev *dev(SDL_AudioDeviceID id) {
    for (int i = 0; i < nsdl; i++)
        if (sdl[i].id == id) return &sdl[i];
    return NULL;
}
const char *SDL_GetAudioDeviceName(SDL_AudioDeviceID id) { return dev(id) ? dev(id)->name : NULL; }
bool SDL_GetAudioDeviceFormat(SDL_AudioDeviceID id, SDL_AudioSpec *spec, int *frames) {
    (void)frames;
    if (!dev(id)) return false;
    *spec = (SDL_AudioSpec){SDL_AUDIO_F32, dev(id)->channels, 48000};
    return true;
}
void SDL_free(void *p) { free(p); }
const char *SDL_GetGamepadPath(SDL_Gamepad *p) { return path[NUM(p)]; }
SDL_JoystickID SDL_GetGamepadID(SDL_Gamepad *p) { return joystick[NUM(p)]; }
SDL_GamepadType SDL_GetGamepadType(SDL_Gamepad *p) { (void)p; return SDL_GAMEPAD_TYPE_PS5; }
SDL_JoystickConnectionState SDL_GetGamepadConnectionState(SDL_Gamepad *p) { (void)p; return SDL_JOYSTICK_CONNECTION_WIRED; }

static Uint64 now = 1000;
static SDL_AudioDeviceID playing;  // the device the stream is open on
static int opened;
Uint64 SDL_GetTicks(void) { return now; }
bool SDL_InitSubSystem(SDL_InitFlags f) { (void)f; return true; }
SDL_AudioStream *SDL_OpenAudioDeviceStream(SDL_AudioDeviceID id, const SDL_AudioSpec *s, SDL_AudioStreamCallback cb, void *user) {
    (void)cb, (void)user;
    assert(s->channels == 4 && !playing);
    playing = id, opened++;
    return (SDL_AudioStream *)&playing;
}
bool SDL_ResumeAudioStreamDevice(SDL_AudioStream *s) { (void)s; return true; }
void SDL_DestroyAudioStream(SDL_AudioStream *s) { (void)s; playing = 0; }
bool SDL_PutAudioStreamData(SDL_AudioStream *s, const void *b, int n) { (void)s, (void)b, (void)n; return true; }
const char *SDL_GetError(void) { return "test"; }
VibrationValue vibration_get(uint32_t handle) { (void)handle; return (VibrationValue){0}; }
bool dualsense_speaker_want_stream(void) { return false; }
void dualsense_speaker_set_stream_ready(bool ready) { (void)ready; }
void dualsense_speaker_mix(float *out, int n) { memset(out, 0, (size_t)n * sizeof *out); }
void dualsense_cinema_mix(DsCinemaReader *r, float *l, float *r_out, int n, float rate, float gain, float native_amp) {
    (void)r; (void)l; (void)r_out; (void)n; (void)rate; (void)gain; (void)native_amp;
}
void dualsense_cinema_stop(void) {}
uint64_t rt_log_bytes;  // (rt.h's LOG: runtime/dispatch.c)
void rt_log_capped(void) {}

#define ONE "Speakers (DualSense Wireless Controller)"
#define TWO "Speakers (2- DualSense Wireless Controller)"

static void two(const char *second) {  // the second controller's card listed first by Windows, last by SDL
    nsdl = nwin = 0;
    sdl[nsdl++] = (SdlDev){100, "Headphones (High Definition Audio)", 2};
    sdl[nsdl++] = (SdlDev){101, ONE, 4};
    sdl[nsdl++] = (SdlDev){102, second, 4};
    win[nwin].name = second, win[nwin++].container = 0x22;
    win[nwin].name = "Headphones (High Definition Audio)", win[nwin++].container = 0xff;
    win[nwin].name = ONE, win[nwin++].container = 0x11;
    in_container[1] = 0x11, in_container[2] = 0x22;
}

int main(void) {
    // None, and one alone: as before, and Windows isn't asked
    assert(dualsense_device_find(PAD(1)) == 0);
    sdl[nsdl++] = (SdlDev){100, "Headphones (High Definition Audio)", 2};
    sdl[nsdl++] = (SdlDev){101, ONE, 2};
    assert(dualsense_device_find(PAD(1)) == 0);  // (two channels only: no actuators)
    sdl[1].channels = 4;
    assert(dualsense_device_find(PAD(1)) == 101 && dualsense_device_find(PAD(2)) == 101 && !asked);

    // Two: each controller its own, whatever the order of the lists; asked again only when something changed
    two(TWO);
    assert(dualsense_device_find(PAD(1)) == 101 && asked == 1);
    assert(dualsense_device_find(PAD(2)) == 102 && asked == 2);
    assert(dualsense_device_find(PAD(2)) == 102 && asked == 2);
    sdl[1].name = TWO, sdl[2].name = ONE, sdl[1].id = 104, sdl[2].id = 103;
    assert(dualsense_device_find(PAD(2)) == 104 && dualsense_device_find(PAD(1)) == 103);
    // A controller connected later at the same address
    joystick[1] = 13, in_container[1] = 0x22;
    assert(dualsense_device_find(PAD(1)) == 104);
    joystick[1] = 11;

    // It can't be told: the first one, as before
    two(ONE);  // the same name twice
    assert(dualsense_device_find(PAD(1)) == 101 && dualsense_device_find(PAD(2)) == 101);
    two(TWO), in_container[2] = 0;  // Windows knows no physical device
    win[0].container = 0;           // (nor for the card: two unknown ones aren't the same one)
    assert(dualsense_device_find(PAD(2)) == 101);
    two(TWO), in_container[2] = 0x33;  // its card isn't there
    assert(dualsense_device_find(PAD(2)) == 101);
    two(TWO), sdl[2].name = "Speakers (3- DualSense Wireless Controller)";  // SDL has no such name
    assert(dualsense_device_find(PAD(2)) == 101);
    two(TWO), path[2] = NULL;
    assert(dualsense_device_find(PAD(2)) == 101);
    path[2] = "hid-two";
    nwin = 0;  // (Linux, macOS)
    assert(dualsense_device_find(PAD(2)) == 101);
    two(TWO);  // and once it can be told again, its own
    assert(dualsense_device_find(PAD(2)) == 102);

    // The stream follows the controller in use at once, not at the next look (2 s), and stays put otherwise
    assert(dualsense_haptics(PAD(1)) && playing == 101 && opened == 1);
    now += 16;
    assert(dualsense_haptics(PAD(1)) && playing == 101 && opened == 1);
    now += 16;
    assert(dualsense_haptics(PAD(2)) && playing == 102 && opened == 2);
    now += 5000;
    assert(dualsense_haptics(PAD(2)) && playing == 102 && opened == 2);
    now += 16;
    assert(dualsense_haptics(PAD(1)) && playing == 101 && opened == 3);
    dualsense_haptics_stop();
    assert(!playing);
    puts("dualsense-device: one, two, renamed, reconnected, not known, the stream follows the controller: passed");
    return 0;
}
