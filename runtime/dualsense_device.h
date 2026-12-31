#pragma once
// The sound device that belongs to a wired DualSense (runtime/hle/dualsense_device.c)
#include <SDL3/SDL.h>

// The four-channel playback device of this controller, 0 if there is none. With several DualSense connected, the one in
// the same physical device as pad; if that can't be told, the first (as with a single one).
SDL_AudioDeviceID dualsense_device_find(SDL_Gamepad *pad);
