# Game files

[Back to the README](../README.md)

- Your own *Breath of the Wild* (cartridge or digital) and its **1.9.0 update**, the latest, extracted from your own
  console:
  - the **ExeFS** of that version (`main`, `main.npdm`, `rtld`, `sdk`, `subsdk0`)
  - the **RomFS** with that update applied (base game and update merged)
- Optional: the DLC, *The Master Trials* and *The Champions' Ballad*, from your own copy: the **RomFS** of each of
  the two DLC, version 3.0 (see [The DLC](#the-dlc) below).
- Windows 10 or later or Linux, on x86-64 (a CPU with SSE4.2; without AVX2 / FMA the game code runs in a slower
  compatible mode), and a GPU with Vulkan 1.3.

Keep them in one folder like this one. The setup asks for it, and its name and place don't matter; a source build
reads `extracted/` next to the program (git ignores this folder):

```
extracted/
  exefs/   main, main.npdm, rtld, sdk, subsdk0
  romfs/   the complete RomFS (base game + the 1.9.0 update merged)
  aoc1/    optional: the first DLC's RomFS (11 folders, about 7,000 files, 1.4 GB)
    Game/  Map/  Movie/  NavMesh/  Pack/  Physics/  Sound/  System/  Terrain/  UI/  Voice/
  aoc2/    optional: the second DLC's RomFS (1 folder, 1 file)
    System/AocVersion.txt
```

The `main` module's build id tells the exact version; `python tools/sw_probe.py` (it reads `extracted/exefs`)
prints it and what the recompiler will find there.

The copy Savage Wind makes goes in its data folder, or in another place you choose on the same page (another disk, for
example): see [Moving the data folder](data-folder.md).

## A NUP file

Instead of a folder, the setup takes a **NUP file** (`.nup`): an open container, without encryption, that holds the
extracted files of a game in one piece. Choose it under **Or a NUP file** on the game files page (or type its path, or
`setup <file.nup>` on the command line). It must hold your own copy of version **1.9.0**:

- **The game:** with the update merged, or the base game and its update as packages of the same file. The setup takes
  each file from the update first and then from the base game, so a complete romfs comes out either way.
- **The DLC:** none, or **both**, each as a package of its own (or as the folders `aoc1/` and `aoc2/` next to `exefs/` and
  `romfs/`). A file with only one of them is refused, and so is one with the DLC merged into the game's romfs (see
  [The DLC](#the-dlc)). A NUP file with just the two DLC adds them to the game files already set up.
- **In several files:** when the game was packed apart (`name.nup`, `name.update.<version>.nup`, `name.dlc.nup`), keep
  them in the same folder and choose the first one.

The game is then **played straight from the NUP file**, with no second copy of it on the disk. The setup reads its list of
files and checks every one of them before it touches the game files set up before, writes only the ExeFS (about 30 MB)
to the place for the game files, and builds the game code from it. It never changes the NUP file. A NUP file doesn't have
to be identical to anybody else's: only the game's files in it count. Version 1 of the format is supported, with its files
stored as they are or compressed with Zstandard.

- **Keep the file where it is.** Each start checks that it is still the same one. If you move or rename it, choose it again
  and set up: that takes a moment, and nothing is built again. If it is on a disk that isn't connected, connect it and start
  Savage Wind again.
- **Delete game files** only forgets the NUP file and frees the game code: the file is yours and stays.
- **From extracted files to a NUP file, or back:** set up again from the other one. Setting up from a NUP file deletes the copy
  Savage Wind made before, once everything in the file has been checked.
- **Going back to a version before 0.7.3:** those versions can't play from a NUP file and say that the game data is missing. Set
  up there from the folder with your extracted game files. Back in 0.7.3, the extracted copy is used until you set up from the
  NUP file again.

Savage Wind decrypts nothing: cartridge and eShop packages (`.xci`, `.nsp` and the like) don't work, renamed to `.nup`
or not.

## The DLC

Each DLC's RomFS goes in a folder of its own, named `aoc1/` and `aoc2/` as above, with its folders right inside it
(`aoc1/System/AocVersion.txt`). Keep the two DLC apart: the second one's RomFS is a single file, and extracting both
into one folder leaves only one DLC.

Do not merge the DLC into the game's `romfs/` either. A `romfs/` with the DLC inside (about 47,700 files instead of
41,062) lets the game start, but the loading screen after a Divine Beast boss then never ends
([#438](https://github.com/Revivedx/SavageWindRecomp/issues/438), [#570](https://github.com/Revivedx/SavageWindRecomp/issues/570)):
the same save loads on to the inside of the beast with a `romfs/` of 41,062 files and the DLC in `aoc1/` and `aoc2/`.
The game files page tells you when the DLC is merged.

- **With the game:** keep them in the same folder as `exefs/` and `romfs/`, and choose that folder at the first
  setup. The DLC is set up together with the game.
- **Later:** in Savage Wind Configuration's game files page, choose a folder that holds just the DLC folders and set
  up. The DLC is added to the game files already set up, without building the game code again.

The setup tells the game's RomFS (it has `System/Version.txt`) from a DLC's (`System/AocVersion.txt`) and copies the
DLC as `aoc1/` and `aoc2/` into the data folder. A folder the game reads in place (an `extracted/` folder next to the
program) is not copied, so there the DLC folders must already be named `aoc1/` and `aoc2/`. The game files page shows the DLC set
up (for example "1 + 2 (3.0)") and removes it; your saves stay.

The DLC are optional: the whole game plays without them. What you get depends on what you set up:

| Set up | What you get |
|---|---|
| No DLC | The whole game, as on a console without the DLC |
| Only the first or only the second DLC | The whole game, without DLC content: the game uses the DLC only when it finds both |
| Both DLC | The whole game plus Master Mode, the Trial of the Sword, the Travel Medallion and The Champions' Ballad; the title screen shows "DLC Ver.3.0" |

The two packs came out months apart in 2017, both part of the Expansion Pass. In the version the game has now (DLC
3.0), the first DLC holds the data of both packs, *The Champions' Ballad* included, and the second only tells the
game that you have the second pack. So setting up only one of them never breaks your game: it runs as without DLC.
To unlock the DLC content, set up both, from your own console and your own Expansion Pass.

## Setting up without a window

A launcher that already has your game folder (RecompLauncher passes the one you picked) can run the same setup with no
window:

```
savagewind --prepare --game <folder with exefs and romfs, or a .nup file> [--to <place for the game files>]
```

It copies the game files and builds the game code, printing `progress <0 to 1> <step>` lines, and exits with 0 when
they are ready. The shader pipelines need a window, so they are left out and compile the first time they are drawn.
`--game` on its own is unchanged: it is the Steam entry that goes straight into the game.
