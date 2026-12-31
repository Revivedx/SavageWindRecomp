# Saves

[Back to the README](../README.md)

Saves are in the `save` folder inside Savage Wind's data folder:

| Platform | Default save location |
| --- | --- |
| Windows | `save` next to `savagewind.exe` |
| Linux / Steam Deck | `~/.local/share/savagewind/save/`, or `$XDG_DATA_HOME/savagewind/save/` if `XDG_DATA_HOME` is set to an absolute path |

If you set `SAVAGEWIND_DATA_ROOT`, look for `save` inside that folder instead. Source builds started from a folder
containing `extracted/` use that starting folder as the data folder. The startup log's `[paths] data: ...` line shows
the data folder actually in use. `SAVAGEWIND_SAVE_DIR`, when set for a test run, overrides the save folder separately.

To back up your progress or move it to another Savage Wind installation, close the game and copy the **whole
`save` folder**, including `save_0` and its contents. Keep a backup of the destination's saves before replacing them.

Want more than one set of saves, for example your own playthrough and a 100% save for testing? **Settings > Saves**
keeps several profiles and switches between them. See [Save profiles](save-profiles.md).

Played on the Wii U or in Cemu? Savage Wind Configuration can import that save: open **Settings > Saves** and choose
**Import from Wii U / Cemu...**. It backs up your current saves first and asks before it replaces them. See
[Importing Wii U / Cemu saves](save-converter.md).

## Save History

**Retain manual saves** is off by default; turn it on to start keeping them. Savage Wind keeps a copy of each unique manual save.
Autosaves keep using the game's normal rotation. Turn retention off in **F1 → Save History**
or **Savage Wind Configuration → Settings → Saves** to pause archiving. Your existing checkpoints
remain available.

With **Gameplay > Continue after Game Over** on, the Game Over menu's Continue is taken by itself when Link dies. If he
dies again within a minute of being back in play, the menu stays; any button in it leaves the choice to you.

**Gameplay > Minimum loading screen time** (off by default) keeps each loading screen up for at least 5, 10 or 15 seconds, so
its tip can be read. The game waits behind it, in silence: the clock, Link and the enemies stand still. Loads that take longer,
or that show no loading screen, stay as they are.

To load a checkpoint from the overlay, open **Continue** on the title screen or **System → Load**
while playing. Open **Save History** with **F1** or the controller's overlay shortcut, then choose
a checkpoint and confirm **Load**. The game loads that checkpoint through its normal loading
transition and leaves the existing slots in place. Use the same difficulty as the checkpoint.

To browse archived checkpoints in the game's own Load list, turn on **Include manual saves in native
load screen**. The option starts off and applies the next time Continue or Load opens. On game version
1.9.0, the expanded list appears once the current difficulty has six valid native slots. It shows
newest saves first, with region, play time and screenshots where available.

Use **Settings → Saves → Save History** in Savage Wind Configuration to restore an archived checkpoint
while the game is closed. Savage Wind backs up the save folder before putting the checkpoint into a
native slot. Start the game and choose the restored checkpoint from **Load**.

The archive is stored beside your save folder, with `-manual-history` appended to the save folder's
name. Copy both folders when moving to another machine. This also applies to a custom save folder or
`SAVAGEWIND_SAVE_DIR`. The active album, compendium and Hero's Path keep their current data.

## Up to 160 armors

The game has room for 100 pieces of armor. **Settings > Gameplay > Up to 160 armors** makes it 160, on more pages of the
pouch. It is off by default and is only changed in Savage Wind Configuration with the game closed: a box says what
changes, and your saves are copied to their backup folder before the setting is.

- The pouch has 420 places for everything Link carries. Past 100 pieces, armor and meals share what is left once every
  weapon, bow, shield, material and key item has its place: with all 60 meals there is room for 109 pieces, with 160 pieces
  for 9 meals. When it is full, the game refuses a new piece or meal as it does at 100 today. The game has 108 different pieces.
- A save with more than 100 pieces needs the option from then on. With it off, or in an older version, the game only loads the
  first 100 in the pouch. The rest are gone for good once what Link carries changes and the game is saved, which it also does
  by itself; turned on again before that, they are all there. The box for turning it off says how many pieces your fullest
  save has.
- If a mod already makes room for more armor, the mod's own limit is used.
- It takes effect the next time the game starts.
