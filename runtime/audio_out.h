// The game's sound output (runtime/audio_out.c): an SDL stream on the default playback device. An open that fails is tried
// again until it works, as the device can refuse one program for a moment, or one way of asking (#1955).
#pragma once
#include <SDL3/SDL.h>

// Opens now (asked as want, then as the device's own rate), not started yet. NULL: it failed, or SAVAGEWIND_NO_AUDIO
SDL_AudioStream *audio_out_open(const SDL_AudioSpec *want);
// While there is no stream, as often as wanted: asks for the next tries, which a thread of their own makes, and takes the
// stream once one worked. Never waits for a device. NULL: none yet
SDL_AudioStream *audio_out_later(const SDL_AudioSpec *want);
