// Gameplay > Up to 160 armors: the save side of it (runtime/more_armor.c). The option is changed in Savage Wind
// Configuration with the game closed only (runtime/ui/menu.mm more_armor_row), after a copy of the saves.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The pieces of armor in a game_data.sav (the whole file, n bytes); -1: not a save of the Switch's kind as expected.
int save_armor_count(const uint8_t *d, size_t n);

typedef struct {
    int profiles;         // save folders with saves in them: the active profile's, and every other one's
    int most;             // the most pieces a save in any of them holds
    int unread;           // saves whose pieces could not be counted
    char backup[1100];    // where the active profile's copy goes (or the first one's, if it has no saves)
} MoreArmorSaves;
void more_armor_look(MoreArmorSaves *s);  // reads only

// A copy of every save folder, each into its own save-backups. false: one failed (a running game holds it, no room),
// its folder in `why`; the copies made before it stay. s->backup is then where the active profile's really went.
bool more_armor_backup(MoreArmorSaves *s, char *why, size_t cap);

#ifdef __cplusplus
}
#endif
