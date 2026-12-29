// The sound played when an achievement is unlocked (the overlay calls ach_sound_play when it shows the notice).
//
// The game's own: a hidden Korok's "Yahaha!", read from the player's RomFS (extracted/romfs, a voice bank common to every
// language) and decoded the first time a sound is needed (achievements_bars.c); nothing of the game ships with Savage Wind.
// Without it (game files not set up, another game version), a WAV file named achievement.wav (or sounds/achievement.wav)
// in the data root, next to savagewind.ini; failing that, a short original "ya-ha-ha!" (achievements_synth.c). The last
// achievement (ACH_META: all the others) has its own: the jingle of a quest completed, from the same RomFS (the usual
// sound without it). The volume follows the game's master volume. SAVAGEWIND_ACH_SOUND=0 turns the sound off, and so
// does SAVAGEWIND_NO_AUDIO.
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "achievements.h"
#include "audio_out.h"
#include "gamefs.h"
#include "paths.h"
#include "settings.h"

#define GAME_BANK "romfs/Voice/Common/NV_Korogu_Man_Young_Normal00.bars"
#define GAME_SOUND "NV_Korogu_Man_Young_Normal00_HiddenKorok_Appear00"
#define FINAL_BANK "romfs/Sound/Resource/M_UI.bars"
#define FINAL_SOUND "Sys_Challenge_Complete"

typedef struct {
    SDL_AudioStream *stream;  // (NULL until first played and while the device refuses: the next notice asks again)
    SDL_AudioSpec spec;
    Uint8 *pcm;
    Uint32 len;
} Sound;

static Sound usual, final;
static bool loaded;

static bool off(const char *var) { return getenv(var) && !strcmp(getenv(var), "0"); }

// One sound out of a game sound bank (bank_path: in the game files' folder); false when it isn't there.
static bool game_sound(const char *bank_path, const char *name, Sound *out) {
    char path[1200];
    size_t sz = 0, n = 0;
    uint8_t *bank = rt_game_path(bank_path, path, sizeof path) ? gf_load(path, 64u << 20, &sz) : NULL;
    if (!bank) return false;
    int rate = 0;
    int16_t *samples = ach_bars_sound(bank, sz, name, &rate, &n);
    free(bank);
    if (!samples) return false;
    out->spec = (SDL_AudioSpec){SDL_AUDIO_S16, 1, rate};
    out->pcm = (Uint8 *)samples, out->len = (Uint32)(n * sizeof *samples);
    return true;
}

static void load_once(void) {
    loaded = true;
    if (off("SAVAGEWIND_ACH_SOUND")) return;
    if (getenv("SAVAGEWIND_NO_AUDIO") && strcmp(getenv("SAVAGEWIND_NO_AUDIO"), "0")) return;
    game_sound(GAME_BANK, GAME_SOUND, &usual);
    game_sound(FINAL_BANK, FINAL_SOUND, &final);
    static const char *const files[] = {"achievement.wav", "sounds/achievement.wav"};
    for (size_t i = 0; i < sizeof files / sizeof files[0] && !usual.pcm; i++) {
        SDL_AudioSpec w;
        Uint8 *buf;
        Uint32 len;
        if (SDL_LoadWAV(files[i], &w, &buf, &len)) usual.spec = w, usual.pcm = buf, usual.len = len;
    }
    if (!usual.pcm) {  // (SDL_free on a malloc'd block is fine: the buffer is never freed, it lives as long as the process)
        int16_t *samples = malloc(48000 * sizeof *samples);
        if (!samples) return;
        size_t n = ach_synth_jingle(samples, 48000, 48000);
        usual.spec = (SDL_AudioSpec){SDL_AUDIO_S16, 1, 48000};
        usual.pcm = (Uint8 *)samples, usual.len = (Uint32)(n * sizeof *samples);
    }
}

static void play(Sound *s) {
    if (!s->pcm || !s->len) return;
    if (!s->stream && (s->stream = audio_out_open(&s->spec))) SDL_ResumeAudioStreamDevice(s->stream);
    if (!s->stream) return;
    SDL_ClearAudioStream(s->stream);  // (two unlocks in a row restart it rather than queue it twice)
    SDL_SetAudioStreamGain(s->stream, g_settings.volume);
    SDL_PutAudioStreamData(s->stream, s->pcm, (int)s->len);
    SDL_FlushAudioStream(s->stream);
}

void ach_sound_play(void) {
    if (!loaded) load_once();
    play(&usual);
}

void ach_sound_play_final(void) {
    if (!loaded) load_once();
    play(final.pcm ? &final : &usual);
}
