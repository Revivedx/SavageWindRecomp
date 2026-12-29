<p align="center"><img src="docs/media/banner.png" alt="Savage Wind" width="640"></p>

<p align="center">
  <a href="https://github.com/Revivedx/SavageWindRecomp/releases/latest"><b>Download</b></a> ·
  <a href="#get-started">Get started</a> ·
  <a href="docs/STATUS.md">Status</a> ·
  <a href="docs/FAQ.md">FAQ</a> ·
  <a href="https://github.com/Revivedx/SavageWindRecomp/issues">Issues</a> ·
  <a href="CHANGELOG.md">Changelog</a>
</p>

**Savage Wind Recomp** is a work-in-progress static recompilation of *The Legend of Zelda: Breath of the Wild*
(Nintendo Switch, version 1.9.0) into a native application for Windows, Linux and macOS on Apple Silicon, built from
your own copy of the game.

<p align="center">
  <img src="https://i.imgur.com/BaTJyr9.jpg" alt="Screenshot of Savage Wind" width="24%">
  <img src="https://i.imgur.com/USibLkg.jpg" alt="Screenshot of Savage Wind" width="24%">
  <img src="https://i.imgur.com/z6dHHLP.jpg" alt="Screenshot of Savage Wind" width="24%">
  <img src="https://i.imgur.com/p12wEHG.jpg" alt="Screenshot of Savage Wind" width="24%">
</p>
<p align="center"><sub>Screenshots taken in Savage Wind. The game is © Nintendo; you need your own copy to run it.</sub></p>

<p align="center"><img src="docs/media/progress/overall.svg" alt="Overall progress" width="420"></p>

> [!IMPORTANT]
> **No game files are included.** You need your own legally obtained copy of the game, updated to **version 1.9.0**
> and dumped from **your own** Nintendo Switch. This project does not provide game files, keys, firmware, dumping or
> decryption tools, or instructions on how to obtain them. The game code is recompiled locally, on your machine,
> from your files.

> [!NOTE]
> **Made almost entirely with AI.** Nearly all of the code, tooling, reverse engineering and documentation is written
> by an AI (Anthropic's Claude, through Claude Code), directed, tested and reviewed by a human. It builds on
> [LAS Recomp](https://github.com/peiikai/LASRecomp), made the same way. If you don't trust code written by AI, you
> can simply ignore this project.

> [!WARNING]
> **This is a beta.** The whole game can be finished from start to end, and as of Beta 1 no known bug stops you
> from progressing, but expect bugs and crashes in some places, and some mechanics that break above 30 fps
> ([#425](https://github.com/Revivedx/SavageWindRecomp/issues/425)). If a cutscene freezes or breaks, lower the frame
> rate to 30 fps for that scene.
>
> **Please read the [FAQ](docs/FAQ.md) before asking** about game file formats, mod support or testing. Many great
> contributors help out, but every review, approval and release test is done by one person with limited hardware.

## Features

- The whole game and both DLC, from your own copy, every file checked at setup: from extracted folders, or played
  straight from a NUP file
- Frame rates from 30 to 360 fps, or your display's own rate
- Resolutions up to 4K and beyond, and ultrawide
- Upscaling with NVIDIA DLSS (and DLAA), Intel XeSS, AMD FSR 3, FSR 4 and FSR 1
- Frame generation with AMD FSR 3 or NVIDIA DLSS (RTX 40 and newer; 3x and 4x on RTX 50), and NVIDIA Reflex
- Ray tracing (work in progress, off by default): traced sun, lamp and torch shadows, reflections and indirect light,
  with RT presets, on graphics cards that have it
- Graphics presets from Potato, below console quality, to Savage, far beyond it
- Longer draw distance, sharper shadows, adjustable field of view, colour grading and HDR
- Keyboard and mouse with real mouse camera, and any controller, gyro included (Steam Input, DSU servers, handhelds)
- Button prompts that match your device, and Xbox and PlayStation button packs in one click through SWMM+
- Save profiles, backups, a history of your manual saves, a custom save folder, and Wii U / Cemu save import
- Steam Deck and PC handhelds, and Add to Steam
- One-click updates from Savage Wind Configuration, with Stable or Nightly builds
- Mods: a mod loader with load order and conflicts, mods with their own code and code patches (.pchtxt, .ips), and
  [SWMM+](https://github.com/Revivedx/SWMMPlus), which ports Wii U and Switch 1.6.0 mods to 1.9.0 ([Mods](#mods))
- 64 achievements and three bonus ones (off by default), many with a reward: the items only amiibo figures drop
- Gameplay options such as Mirrored world, rain and thunderstorm frequency, Skip fast travel animation, Equip Set and
  equipment durability numbers, all off by default
- Photo mode, colour vision filters, accessibility options, cheats and a teleport
  ([Cheats and assists](docs/cheats-and-assists.md))
- An interactive map with Korok seeds, shrines, chests and more, what is done and what is left (off by default)
- Settings search in the F1 menu and in Savage Wind Configuration
- Discord Rich Presence (off by default)
- Tilink Beats (experimental, off by default): a radio for the Master Cycle Zero, with the game's own music or your
  YouTube Music ([Tilink Beats](docs/tilink-beats.md))

## Get started

**You need:** your own game files (see [Game files](docs/game-files.md)), Windows 10 or later or Linux on x86-64, a
GPU with Vulkan 1.3, 8 GB of RAM (16 GB with integrated graphics), a 4-thread CPU with SSE4.2 (AVX2 runs faster) and
about 20 GB of free disk space. On a Mac: Apple Silicon (M1 or later) and macOS 15 or later; Intel Macs are not
supported.

1. Download the latest build from [Releases](https://github.com/Revivedx/SavageWindRecomp/releases/latest):
   - **Windows:** the file ending in `windows.zip`. Extract it to a folder you can write to, not Program Files.
   - **Linux and Steam Deck:** the file ending in `x86_64.AppImage`. Make it executable and run it
     ([docs/linux.md](docs/linux.md)).
   - **Linux on ARM:** the file ending in `aarch64.AppImage`. It is highly experimental.
   - **macOS (Apple Silicon):** the file ending in `macOS.dmg`. Open it and drag **Savage Wind** onto Applications.
     It isn't notarized, so macOS blocks the first start: then choose **Open Anyway** in System Settings >
     Privacy & Security ([docs/macos.md](docs/macos.md)). Experimental: the maintainers don't test macOS themselves.
2. Start it and choose the folder with your extracted game (`exefs/` and `romfs/`), or your NUP file ([what they must
   hold](#your-game-files)). Then choose **Set up game files**. It checks every file, copies a folder's files (a NUP file is
   played where it is) and recompiles the game code once, about 15 minutes on a 12-thread CPU.
   Your own files aren't changed.
3. Play. Settings and languages are in the game's Options. **Savage Wind Configuration** has your game files and the
   rest of the settings.

**Updating:** from version 0.5.1 on, Savage Wind Configuration updates it in one click, on Windows and in the Linux
AppImages. Before that, extract the new zip over the old folder or use the new AppImage. On a Mac, drag the new
release's app over the old one. Your game files, saves and settings stay.

Something wrong? See the [FAQ](docs/FAQ.md), which also lists the known issues.

## Your game files

Only version **1.9.0** works, as extracted folders or as one NUP file (`.nup`, since 0.7.3).

**Extracted folders:**

```
any folder/
  exefs/   main, main.npdm, rtld, sdk, subsdk0
  romfs/   the complete RomFS: base game + the 1.9.0 update
  aoc1/    optional: the first DLC's RomFS, version 3.0
  aoc2/    optional: the second DLC's RomFS (System/AocVersion.txt)
```

**A NUP file:** the same files in one container, without encryption. The game is played straight from it.

```
YourGame.nup
  the game
    exefs/   main, main.npdm, rtld, sdk, subsdk0
    romfs/   the complete RomFS: base game + the 1.9.0 update
  first DLC (optional)
    romfs/   the first DLC's RomFS, version 3.0
  second DLC (optional)
    romfs/   System/AocVersion.txt
```

- The update can also be a package of its own beside the base game's.
- The DLC goes in whole, both or none, and never merged into the game's `romfs/`.
- Already set up from folders? **Convert to a NUP file**, on the Game files page of Savage Wind Configuration, makes one.
- `.nsp` and `.xci` files don't work, renamed to `.nup` neither, and support for them will not be added.

**Nintendo Switch 2 is not supported for now**, and neither is the game's Nintendo Switch 2 Edition.

More in [Game files](docs/game-files.md) and the [FAQ](docs/FAQ.md#extracted-folders-or-a-nup-file-which-one-should-i-use).

## Saves

Saves are in the `save` folder of Savage Wind's data folder: next to `savagewind.exe` on Windows, in
`~/.local/share/savagewind/save/` on Linux and the Steam Deck, and in
`~/Library/Application Support/local.savagewind/save/` on a Mac. To back them up or move them, close the game and copy
the whole folder. More in [Saves](docs/saves.md), including profiles and Wii U / Cemu import.

## Cheats, assists and amiibo

Colour vision for colour-blind players, god mode, infinite stamina, damage and weapon wear settings, items, rupees,
weather, teleporting and the virtual amiibo reader: how to use them in [Cheats and assists](docs/cheats-and-assists.md).

## Mods

Since Beta 1, Savage Wind loads mods from the `mods` folder next to it, with a **Mods** tab to turn them on and set
their order. Mods are other people's work: Savage Wind doesn't check, test or support them,
and isn't responsible for what they do, including if they break the game or your saves. Back up your saves before
trying one. Releases never include mods. In the future we may point to mods we've found to play well with Savage Wind.
More in the [FAQ](docs/FAQ.md#can-i-use-mods).

## Status

| Area | Share | Progress |
|---|---|---|
| Core game | 45% | ![Core game](docs/media/progress/area-core-game.svg) |
| Platforms and input | 15% | ![Platforms and input](docs/media/progress/area-platforms-and-input.svg) |
| Performance | 15% | ![Performance](docs/media/progress/area-performance.svg) |
| Graphics options | 12% | ![Graphics options](docs/media/progress/area-graphics-options.svg) |
| Player features | 13% | ![Player features](docs/media/progress/area-player-features.svg) |

Every part, what it means and how the average is calculated: [Status](docs/STATUS.md).

## Controls

Any controller SDL knows works. Keyboard and mouse defaults:

| Action | Key | Action | Key |
|---|---|---|---|
| Move | W A S D | Camera | Mouse |
| Jump | Space | Sprint / back | Left Shift |
| Interact | E | Attack | Left click |
| Shield | Right click | Bow | F |
| Rune | Q | Throw | R |
| Inventory | Tab | Map | M |

Every action can be rebound in the game's Options. All the keys: [Controls](docs/controls.md).

## Found a bug?

Read the [FAQ](docs/FAQ.md) first: issues about something it already covers are closed right away. Use the latest
release and game version 1.9.0, search the [existing issues](https://github.com/Revivedx/SavageWindRecomp/issues?q=is%3Aissue),
and [open one](https://github.com/Revivedx/SavageWindRecomp/issues/new/choose) with your `savagewind.log`. On a crash
or a cutscene bug, attach your zipped `save` folder too. Reports without these are closed after 24 hours. Turn every
mod off and check that the bug still happens. A bug that goes away without mods belongs in
[SWMM+'s issues](https://github.com/Revivedx/SWMMPlus/issues), where it's narrowed down to the mod at fault.

## Contributing and building

Open pull requests against the [`test`](https://github.com/Revivedx/SavageWindRecomp/tree/test) branch, which has
everything ahead of the latest release. See [CONTRIBUTING.md](CONTRIBUTING.md). To build from source:
[Windows](docs/BUILD-windows.md), [Linux](docs/linux.md) and [macOS](docs/macos.md).

## Respect copyright

- *The Legend of Zelda: Breath of the Wild* is © Nintendo. This is a fan project. It is not affiliated with,
  endorsed by or sponsored by Nintendo. *Nintendo Switch* and *The Legend of Zelda* are trademarks of Nintendo.
- This repository contains no game files, no game code (also not the C code the recompiler generates from it), no
  assets, no fonts, no keys - and release builds won't either.
- The game code you generate and the build made from it contain Nintendo's code. They are for your own use only:
  don't share them, upload them or ship them.
- Issues, pull requests or discussions that contain game files, keys, generated code or links to pirated copies
  will be removed. Piracy is not supported in any way.
- Follow the copyright laws of your country. Dumping a game you own for personal use is legal in some countries and
  not in others; that is your responsibility.

## Credits and license

Built on **[LAS Recomp](https://github.com/peiikai/LASRecomp)** by peiikai (MIT), with
[TotK Recomp](https://github.com/valentderah/totk-pc-recomp) by Valiantsin Dzerakh (MIT) and
[Ryujinx](https://github.com/Ryujinx/Ryujinx) (MIT) as references. Full list and the licenses of what releases bundle:
[Credits](docs/third-party.md).

Savage Wind Recomp's own code is under the [MIT License](LICENSE). The license covers this project's code only: it
grants nothing for Nintendo's game, which you must supply yourself.
