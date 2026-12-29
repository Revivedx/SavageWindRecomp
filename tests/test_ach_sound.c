// runtime/achievements_sound.c with a sound device that refuses the first opens: the next achievement asks again, and an
// open stream is kept. No device is opened and no game file is read (the made-up jingle is what plays).
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>

static SDL_AudioStream *const STREAM = (SDL_AudioStream *)16;
static int refuse, opens, played;

static SDL_AudioStream *f_open(const SDL_AudioSpec *s) { return opens++, s->freq == 48000 && refuse-- <= 0 ? STREAM : NULL; }
#define audio_out_open f_open
#define SDL_OpenAudioDeviceStream(d, s, c, u) f_open(s)  // (not to be called: the sound asks through audio_out.h)
#define SDL_InitSubSystem(f) true
#define SDL_ResumeAudioStreamDevice(s) (void)(s)
#define SDL_ClearAudioStream(s) (void)(s)
#define SDL_SetAudioStreamGain(s, g) (void)(s)
#define SDL_PutAudioStreamData(s, p, n) (played += (s) == STREAM && (n) > 0)
#define SDL_FlushAudioStream(s) (void)(s)
#include "../runtime/achievements_sound.c"

Settings g_settings;
bool rt_game_path(const char *a, char *b, size_t n) { return (void)a, (void)b, (void)n, false; }
uint8_t *gf_load(const char *p, size_t m, size_t *n) { return (void)p, (void)m, (void)n, NULL; }

#define CHECK(x) do { if (!(x)) { printf("test_ach_sound: line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void) {
    refuse = 2;
    ach_sound_play();
    ach_sound_play_final();  // (without the game's jingle: the usual one)
    CHECK(opens == 2 && played == 0);
    ach_sound_play();
    CHECK(opens == 3 && played == 1);
    ach_sound_play_final();
    CHECK(opens == 3 && played == 2);
    printf("test_ach_sound: ok\n");
    return 0;
}
