# Reporting achievements to RecompLauncher

[Achievements](ACHIEVEMENTS.md) | [Credits](third-party.md)

Savage Wind can tell RecompLauncher which of its achievements you unlock, so that they also count for your account there.
It is **off by default**: Options > Gameplay > Report to RecompLauncher. Savage Wind's own achievements, notices and
rewards work the same with it on or off, and nobody needs RecompLauncher for them.

Savage Wind is not made by or tied to RecompLauncher. The idea came from Junkasss (discussion #1662), and Liikevin77 asked for it too.

## When something is sent

All of this has to be true:

1. RecompLauncher started the game. It then gives the game the name of a local pipe or socket (`RL_SESSION`).
2. Achievements are on (Options > Gameplay).
3. "Report to RecompLauncher" is on.
4. The notice "Your achievements are reported" has been on screen for its whole time. It comes once in each session that
   reports, and again if you turn the option on during the game.

Otherwise no thread starts and the pipe isn't opened. Turning the option off during the game closes the connection.

## What leaves the game

The game sends lines of text to RecompLauncher **on the same PC**. It never uses the network for this.

| Line | What it says |
|---|---|
| `hello` | Savage Wind's version, and that it has no console memory to read |
| `event` | An achievement's id (`shrine_25`), the number of the frame, and `earlier` when the loaded save already had it |
| `save_loaded` | A save was loaded (not which one), and the frame |
| `casual` | A cheat, an assist or a test teleport was used in this session (not which one) |

No save, file name, path, user name, language or hardware is sent. What RecompLauncher sends back is read and thrown away.

**What leaves the PC is up to RecompLauncher**: it can send your unlocks to its website, under the account you signed in to
there. Its own privacy policy applies to that, not ours.

## Good to know

- An achievement unlocked while the notice is still up is reported after it.
- Achievements that the save already had are reported as earlier ones, some 10 seconds after the save loads.
- RecompLauncher may show a notice of its own, so you can see two. Savage Wind keeps its own, which also tells about rewards.
- The game never waits for RecompLauncher. If the connection drops, the lines wait and go when it is back.
- "Pause achievements when cheats are used" still applies: what doesn't unlock isn't reported.
- The notice of point 4 also comes with "Achievement popup style" at "None".
- When nothing arrives, `savagewind.log` says why. `started by RecompLauncher` comes with the state of both options; without
  that line, the launcher didn't start the game. `reporting to RecompLauncher` follows the notice, and
  `[launcher] connected` the connection. `events for RecompLauncher` counts what was handed over in this session.
- On Linux, a sandbox (Flatpak) can hide the socket from the game. This has not been tried.

## For developers

- `runtime/achievements_report.c` decides what is said and when. `runtime/launcher_channel.c` carries it: our own code
  (MIT), written only from the public specification "Recomp Achievements: list format and channel (version 1)",
  without looking at that project's library. Nothing of theirs is bundled.
- **The list.** RecompLauncher ignores events until a list with their titles is published on its side.
  `build/ach_tool list savagewind-achievements.json` writes it from `runtime/achievements_defs.c` and
  `tools/ach_launcher_list.h` (numbers, points, icon names, and our own title where the table's is also a name in the game).
  It only writes the file. Pictures are the list format's built-in ones, by name.
- **A new achievement** needs a row in `tools/ach_launcher_list.h` with the next free number. A published number is never
  changed or used again. `tools/test_achievements.sh` fails without the row.
- **Tests.** `tools/test_achievements.sh` runs `tools/test_achievements_report.c` (when something is said) and
  `tools/test_launcher_channel.c` (the connection, against a made-up launcher).
