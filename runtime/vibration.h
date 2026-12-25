// HID vibration values, consumed on the SDL event thread (runtime/hle/vibration.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct { float low_amplitude, low_frequency, high_amplitude, high_frequency; } VibrationValue;
typedef struct SDL_Gamepad SDL_Gamepad;

void vibration_send(uint32_t handle, const VibrationValue *value);
VibrationValue vibration_get(uint32_t handle);
void vibration_permit(bool permitted);
bool vibration_permitted(void);
void vibration_clear(void);
// tension: the trigger that is drawing the bow (Controls > Adaptive triggers; a DualSense's only)
enum { TENSION_NONE, TENSION_RIGHT, TENSION_LEFT };
void vibration_update(SDL_Gamepad *pad, bool focused, int tension);
void vibration_pad_closed(SDL_Gamepad *pad);
void vibration_flush(void);
// Controls > DualSense haptics (runtime/hle/dualsense_haptics.c): true while the rumble is played on that controller's
// actuators, so SDL's motors stay at zero. NULL: no controller. The window's event thread.
bool dualsense_haptics(SDL_Gamepad *pad);
// Stop the shared 4-ch DualSense USB audio stream (in-place reboot / shutdown).
void dualsense_haptics_stop(void);
// Flush a speaker-off HID report if speaker audio routing was enabled on the active DualSense.
void vibration_speaker_off(void);
