// Reporting achievements to RecompLauncher (Options > Gameplay > Report to RecompLauncher, discussion #1662):
// docs/LAUNCHER-ACHIEVEMENTS.md says what is sent. This file decides whether and when; launcher_channel.c carries it.
//
// Nothing starts (no thread, no pipe) unless all of these hold: the launcher started the game (RL_SESSION is set), the
// Achievements are on, the option is on (off by default) and the session's notice has been on screen for its whole time.
#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

void ach_report_init(void);     // before the achievements' threads start
void ach_report_tick(void);     // the live thread, every look at the game's flags (achievements_live.c)
void ach_report_noticed(void);  // the render thread: the notice (ACH_TOAST_REPORT) was shown and has gone

#ifdef __cplusplus
}
#endif
