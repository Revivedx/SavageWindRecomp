// The channel to a launcher that keeps the player's achievements (docs/LAUNCHER-ACHIEVEMENTS.md): one JSON object per
// line over the pipe (Windows) or socket (Linux, macOS) named in RL_SESSION. Written from the public specification,
// "Recomp Achievements: list format and channel (version 1)", with none of its library's code.
//
// It only carries what achievements_report.c gives it: whether anything may be sent at all is decided there.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Starts the channel's own thread, which connects to `session` (the value of RL_SESSION) and says hello with `version`
// (ours, e.g. "0.7.3-beta.1"). It keeps trying about every 2 seconds, also after a lost connection. Nothing else in this
// file opens anything: before this call there is no thread and no pipe. false: an empty or unusable name, or no thread.
// Called again while running: true, nothing changes.
bool launcher_channel_start(const char *session, const char *version);

// Any thread. They only put a line in a queue and return: they never wait for the launcher. What the specification says
// to keep while there is no connection is kept, oldest first, up to a fixed limit (full: the newest is dropped and
// they return false). false too when not started.
bool launcher_channel_event(const char *name, uint64_t frame, bool earlier);
bool launcher_channel_save_loaded(uint64_t frame);
bool launcher_channel_casual(const char *reason);

bool launcher_channel_connected(void);

// Ends the thread and closes the connection; what is queued gets at most `ms` milliseconds to go out, whatever the
// launcher does (a launcher that never reads must not hold the game's exit). Can be started again afterwards.
void launcher_channel_stop(int ms);

#ifdef __cplusplus
}
#endif
