# FAQ

[Back to the README](../README.md)

This page goes from the practical to the personal: first how to get the game running and what is known to be broken,
then how the recompilation works, and last why the project is the way it is.

> [!IMPORTANT]
> **Issues about something covered here are closed right away**, with a comment saying why. If you tried what this page
> says and the problem is still there on the latest release, say so and attach `savagewind.log`.

**[Why no NSP or XCI?](#why-dont-you-support-nsp-or-xci-files)** ·
**[Getting it running](#getting-it-running)** ·
**[Crashes](#crashes)** ·
**[Graphics](#graphics)** ·
**[Performance](#performance)** ·
**[Controls](#controls)** ·
**[Known issues](#known-issues)** ·
**[Reporting a problem](#reporting-a-problem)** ·
**[Other settings](#other-settings)** ·
**[How do I get the game files?](#how-do-i-get-the-game-files)** ·
**[The recompilation](#the-recompilation)** ·
**[Platforms and requests](#platforms-and-requests)** ·
**[Philosophy](#philosophy)** ·
**[Who is behind this?](#who-is-behind-this)**

---

## Getting it running

### Why don't you support NSP or XCI files?

Because Savage Wind doesn't decrypt anything, and NSP and XCI files can only be used after decrypting them.

- **What they are.** An NSP is a Switch installation package and an XCI is a cartridge image. Both are encrypted, and
  reading them takes keys that only the console has. Making them work means getting past the console's protection,
  which is the thing this project won't do.
- **The law.** Many countries restrict getting past that protection, separately from whether you own the game. See
  [How do I get the game files?](#how-do-i-get-the-game-files) for the full reasons.
- **It would put the project at risk.** Supporting NSP or XCI means shipping decryption code, or instructions and links
  to tools for it. That is what gets projects like this taken down, and then nobody has it.
- **The repository stays clean.** It holds no game files, no keys and no decryption tools, and that includes issues.

What works is your own copy, version 1.9.0, extracted from your own console into `exefs/` and `romfs/`. See
[Game files](game-files.md). The same files packed as a [NUP file](game-files.md#a-nup-file) work too:
that format has no encryption. How you get there is up to you, and we can't help with that step. Requests for NSP or XCI support are deleted, and asking again or repeatedly gets the
account banned from the repository.

### Which version of the game do I need?

**1.9.0**, and only 1.9.0. Support for 1.8.2 ended with Savage Wind 0.5.1: if your copy is older, update it on your own
console and extract it again. [Why only one version?](#why-only-one-version-of-the-game)

### What do the game files need to look like?

Folders named `exefs/` and `romfs/`, already extracted and decrypted. Savage Wind doesn't decrypt anything and doesn't
accept a cartridge image or an installation package. The exact layout, and how to add the DLC, are in
[Game files](game-files.md).

### Extracted folders or a NUP file: which one should I use?

Whichever you already have. Both hold the same files, from your own copy of version 1.9.0, and the game, the saves and
the mods are the same with either.

| | Extracted folders | A NUP file (`.nup`) |
|---|---|---|
| What you choose at setup | the folder with `exefs/` and `romfs/`, and `aoc1/` and `aoc2/` for the DLC | the `.nup` file: the game with its update, and both DLC or none |
| What setup does | copies the files (about 15 GB) and builds the game code | checks the file and builds the game code; the game plays straight from it, without a second copy |
| Afterwards | your original can go anywhere | keep the file where it is: if you move or rename it, choose it again |
| Savage Wind | any version | 0.7.3 or newer |
| With mods | any SWMM+ | SWMM+ 1.4.0 or newer: older ones find no game files |

You can change from one to the other later, on the game files page of Savage Wind Configuration: **Convert to a NUP file**, and
**Back to a folder**. Nothing is built again, and your saves, settings and mods stay. Details:
[Converting](game-files.md#converting-to-a-nup-file-and-back).

### Should I convert my extracted game files to a NUP file?

Only if you want the game in one file, or play from a hard drive, where it loads quicker. It saves little space (about 2 GB of
16.5 with both DLC) and doesn't change the fps. If you use an older version of Savage Wind, one based on it, or a program that
reads the extracted folder, keep the extracted copy when Savage Wind asks at the end, or don't convert. The file is your
personal copy of the game: don't share it.

### Setup says "No game files found in that folder"

Check that the folder you chose directly contains `exefs/` and `romfs/`, and not one more folder that holds them.

If you are reusing an install, extract the new Savage Wind in the same place and accept without choosing a folder: it
reads the `extracted` folder that is already there. If that fails, use a separate folder for the new Savage Wind and
copy `extracted` into it ([#590](https://github.com/Revivedx/SavageWindRecomp/issues/590)).

### "The game code has no address for opt_two_redraw", or setup says the version is wrong

Your game files are not version 1.9.0. Update your copy on your console and extract it again. We can't help you get a
newer copy, and asking for one in an issue gets the comment removed.

### Setup says "It has N files; with the update applied it has 41062"

Your extracted RomFS is incomplete: a complete 1.9.0 RomFS, with the update applied over the base game, has 41,062
files. Setup refuses fewer, because the game crashes as soon as it reads a missing file. Extract your copy again. How you
extract it is up to you, and we can't help with that part ([why](#how-do-i-get-the-game-files)).

### Setup says "A game file is damaged" or "A file that isn't the game's"

Setup checks individual files' sizes and checksums as well as the version and file count. "Damaged" means the named
file differs from the original, through a bad copy or a mod. "A file that isn't the game's" means an extra file in
`romfs/` with a name that the game knows, as the files of a mod have. Setup lists them all (`savagewind.log` too), most of
them before it copies anything.

Extra files that the game never reads don't stop it. The usual ones are left over when the update's files are copied over the
base game's, such as `romfs/Event/EventInfo.sbyml`. Since 0.7.3, setup leaves them out of its copy and names them in the log.

A video (`romfs/Movie`) or a streamed song (`romfs/Sound/Resource/Stream`) with the right size but other contents than the
ones Savage Wind knows doesn't stop it either, since 0.8.0. Setup says which they are at its end, and `savagewind.log` names
them too. You can play: only that scene may look wrong, or that song sound wrong. A missing one, one of another size, or a
song whose first part makes no sense still stops setup, and so does any other file with other contents.

Restore the damaged file from your own clean 1.9.0 copy with the update applied, or remove the extra file from the
folder you set up from, then choose **Set up game files** again. Translations and other game mods belong in the
[Mods tab](#can-i-use-mods); keep the [DLC separate](game-files.md#the-dlc) too. If it still fails on the latest release,
report it with `savagewind.log`.

### The loading screen never ends after boarding a Divine Beast

Your DLC is merged into `romfs`. Set the game up again with the DLC in its own folders, as
[Game files](game-files.md#the-dlc) shows: with it merged, the loading screen after boarding a Divine Beast never ends.
Keeping the DLC separate fixes it, and your saves stay.

### Setup stops at 5%, 10% or "The game code didn't build"

That step runs a compiler over your files, so it needs free space and a working toolchain. Check that:

- you have about 20 GB free on that drive;
- Savage Wind is in a folder you can write to, not Program Files or a synced folder such as OneDrive;
- your antivirus didn't quarantine anything from the Savage Wind folder.

If it still fails, [open an issue](#reporting-a-problem) with `savagewind.log`
([#618](https://github.com/Revivedx/SavageWindRecomp/issues/618)).

### Windows blocks Savage Wind (Smart App Control, error 4551)

Smart App Control is part of Windows 11's security. It only lets programs run that are signed or that Microsoft already
knows. Savage Wind isn't signed, and signing it wouldn't be enough: the game code is built on each PC from your own copy of
the game, so that library is new on every PC and can't be signed.

Smart App Control has no list of exceptions, so while it is on, Savage Wind can't run on that PC. An antivirus exclusion
doesn't change it.

Turning it off is your decision. It protects the whole PC, not only from this program, and older versions of Windows can't
turn it back on without being installed again. Its page in Windows Security, under App & browser control, shows whether it
is on. On a work or school PC, the block can also come from a policy of its administrator
([#2000](https://github.com/Revivedx/SavageWindRecomp/issues/2000)).

### How long does setup take?

About 15 minutes on a 12-thread CPU, and longer on fewer threads: a Steam Deck needs around 15 for the game code
alone. It only happens once, and again only if an update changes the game code.

### Do I have to extract the game again after updating Savage Wind?

No. The files you set up stay in the Savage Wind folder. An update can ask you to rebuild the game code from them, but
it doesn't need your original copy again.

### How do I update?

From 0.5.1 on, Savage Wind updates itself in one click from Savage Wind Configuration, on Windows and in the Linux
AppImages. If you are on 0.5.0 or older, install the latest version by hand once, by extracting the zip over the old folder
or by using the new AppImage. Your game files, saves and settings stay.

The first start of a new version empties the shader caches and precompiles them again, and it rebuilds the game code
only if that version needs it.

### Why is the first time I play slow or stuttery?

Shaders are built for your graphics card the first time they are needed. The precompilation step covers most of them,
and the rest appear as short stutters that go away once they are cached. On NVIDIA, a small driver cache can throw this
work away between sessions: in NVIDIA Control Panel > Manage 3D settings, raise **Shader Cache Size**
([#468](https://github.com/Revivedx/SavageWindRecomp/issues/468)).

### How much disk space and memory does it need?

About 20 GB of disk and 8 GB of RAM with a dedicated graphics card: the game takes about 4.5 GB of RAM and asks
Windows for about 6.5 GB, so keep the page file on and close other programs on an 8 GB PC. Integrated graphics take
their video memory from the PC's RAM: 16 GB there.

On Windows, if the PC runs out of memory, set **Video > Advanced > Use less RAM** to On and restart: the game takes about
1 GB less and runs a little slower. Automatic turns it on only for Intel integrated graphics with little memory to share.

### Where are my saves? Can I bring saves from the Wii U or Cemu?

See [Saves](saves.md). Wii U and Cemu saves can be imported from **Savage Wind Configuration > Settings > Saves**.

### Can I keep the game files on another drive?

Yes. In Savage Wind Configuration, on the Game files page, choose a **Place for the game files** and set them up (again):
they go there, and saves and settings stay where they are. Details, and how to move everything instead: [Moving the data
folder](data-folder.md).

---

## Crashes

### "Savage Wind stopped because of an error"

Attach the log and your zipped `save` folder as described in [Reporting a problem](#reporting-a-problem). The numbers in
the message are useful to us, even when they mean nothing to you.

Before reporting, check that you are on the latest release and on game version 1.9.0. Many old crashes are already
fixed.

### Crashes with `exception c0000005` on an Intel GPU or a GPU that shares system memory

Update to the latest version first. If you had set `sparse_heap = off` in `savagewind.ini` for this, it goes back to
`auto` by itself: the part that crashed is gone. If it still crashes, post the `savagewind.log` of that run on your issue
([#619](https://github.com/Revivedx/SavageWindRecomp/issues/619),
[#596](https://github.com/Revivedx/SavageWindRecomp/issues/596)).

### "Vulkan device lost" or "the GPU stopped responding"

Update your graphics driver first. Then lower the resolution and the shadow quality: running out of video memory is one
of the known causes on cards with little of it. If it keeps happening, report it with your log.

### It crashes while saving

Another program may be holding the save files, usually OneDrive or an antivirus. Keep the Savage Wind folder out of
synced folders and add it to your antivirus exceptions.

### It crashes after playing for hours

Long sessions are still being worked on, and memory use can grow as you play
([#640](https://github.com/Revivedx/SavageWindRecomp/issues/640)). Save often during long sessions, and tell us how
long you played and attach the log.

### It crashes in the old man's cutscene on top of the Temple of Time

That crash, a few seconds into the cutscene before you get the paraglider (`exception c0000005`, every time), comes
from a damaged copy of `Event/Demo154_2.sbeventpack` that goes around: the size is right, the contents aren't
([#368](https://github.com/Revivedx/SavageWindRecomp/issues/368),
[#1025](https://github.com/Revivedx/SavageWindRecomp/issues/1025)). Check it in a terminal in the Savage Wind folder:

```
certutil -hashfile extracted\romfs\Event\Demo154_2.sbeventpack SHA256
```

(On Linux, `sha256sum` on the same file in the data folder.) A good copy gives `b822e8a2dde222c17d249cb1ee465ee9f320e3313a729ef8097b74854997cab5`; the damaged one starts with
`e74e7826`. With the damaged one, dump the game from your Switch again and set up the game files again: your save
stays. Since Beta 1 the log names the damaged file at start, and the crash says so.

### A cutscene froze or broke

Set the frame rate to 30 fps for that scene, then raise it afterwards. Then tell us which scene it was on
[#425](https://github.com/Revivedx/SavageWindRecomp/issues/425).

### The game seems to keep running after I close it

Check your task manager for `savagewind.exe` and end it if it's there. If it comes back or won't end, report it.

---

## Graphics

### The window stays black on Windows with an AMD card

From 0.5.1 on, the first start of a new version tries to clear AMD's shader cache once. If it still happens, reset it by
hand:
in AMD Software: Adrenalin Edition, go to **Gaming > Graphics > Advanced** and click **Reset Shader Cache**, then start
Savage Wind again. AMD's driver can keep a damaged cache from an older version. Renaming the Savage Wind folder also
gives the driver a fresh cache.

### The sky is black, dark or wrong on my AMD card

Fixed in Alpha 6: 3D textures are now cleared when they're made, which AMD's Windows driver needed (RX 6000 cards
and older, Vega included). If the sky is still wrong on Alpha 6, add your card, driver, screenshots and log on
[#359](https://github.com/Revivedx/SavageWindRecomp/issues/359).

### The water is white, milky or transparent

Milky water after a loading screen was fixed for Alpha 5, and transparent water for Alpha 6
([#649](https://github.com/Revivedx/SavageWindRecomp/issues/649)). If you see either on the latest version, add your
GPU, driver and position.

### Which upscaler should I use?

Since Alpha 6, Video > Upscaler offers FSR 1, FSR 3, FSR 4 (AMD Radeon RX 6000 and newer) and NVIDIA DLSS (RTX cards; Savage
Wind Configuration downloads NVIDIA's library). They gain the most where the graphics card is the limit: 4K, the Savage
preset, Extreme shadows. Where the CPU is the limit (1080p on a fast card), they cost about as much as they save, and
their anti-aliasing is the reason to use them there. DLSS and FSR 3 look best in Quality or Native mode; Ultra
Performance is only offered on a 4K window.

FSR 4 on an RX 6000 or RX 7000: AMD supports it there, with a model of its own for those cards, and Savage Wind lists it
when AMD's library offers it. On Vulkan it is slow there: in AMD's own FSR sample on an RX 6800 XT at 1440p, FSR 4
costs about 4.6 ms a frame more than FSR 3 on Vulkan, against about 1 ms on DirectX 12, so it can cost more than it
saves, even in Performance. The time is
spent inside AMD's own library, and we have reported it to AMD
([FidelityFX-SDK#222](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/issues/222),
[#1610](https://github.com/Revivedx/SavageWindRecomp/issues/1610)). On these cards FSR 3 or XeSS run faster.

FSR 4 on Linux: AMD ships its FSR 4 libraries for Windows only, and Savage Wind doesn't ship or download one for
Linux. On an AMD Radeon, if an `amd_fidelityfx_upscaler_vk.so` with the FSR API is already next to the executable or in
the data folder (or `SAVAGEWIND_FSR4_LIB` points at it), Savage Wind loads it; otherwise FSR 4 is not offered there:
the Upscaler option says "(AMD library missing)", and the log says where it was looked for.

### Does frame generation work everywhere?

No. It depends on the system, the graphics card and its driver:

| | AMD FSR 3 (2x) | NVIDIA DLSS (2x; 3x and 4x on RTX 50) |
|---|---|---|
| Windows | any card with a Vulkan 1.3 driver | GeForce RTX 40 and newer |
| Linux | the same | GeForce RTX 40 and newer |
| Steam Deck | offered, but nobody has confirmed how it runs | no |
| macOS | no: about 2 fps in our contributors' test ([#1432](https://github.com/Revivedx/SavageWindRecomp/issues/1432)) | no |

On Linux, a player has run both kinds on a GeForce RTX 5070 laptop
([#1865](https://github.com/Revivedx/SavageWindRecomp/pull/1865)). We can't test it there ourselves, and nobody has told
us about AMD or Intel cards on Linux yet. DLSS needs NVIDIA's library: choose **Download NVIDIA DLSS** in Savage Wind
Configuration. If you downloaded it for Linux before 0.7.3, do it again: it only fetches the missing file.

**HDR:** from 0.7.3 the picture stays in HDR with frame generation on, with FSR 3 and with DLSS. Before, it fell back
to SDR.

It adds a cost of its own, and on some systems it is slower instead of faster
([#635](https://github.com/Revivedx/SavageWindRecomp/issues/635)). The performance overlay then says "Frame generation:
no net gain": turn it off. Don't combine it with the NVIDIA app's or your driver's own frame generation.

### Why does TAA cost so much?

It uses the same motion vectors as FSR 3, so it has the same cost, with the same redesign planned
([#654](https://github.com/Revivedx/SavageWindRecomp/issues/654)).

### Which GPU does it use? Can I choose?

See [Choosing the GPU](#choosing-the-gpu).

---

## Performance

### My PC is weak. Where do I report how it runs?

On the pinned issue: **[#589, performance or graphical issues on integrated or older GPUs](https://github.com/Revivedx/SavageWindRecomp/issues/589)**.
Please don't open a new issue for it. Attach:

- your `savagewind.log`, from a run where you got to the world;
- your CPU, GPU and amount of RAM;
- your settings and window size;
- where you were in the game.

In the game, press the key below Esc, left of 1 (`), type `report`, and paste what it copies. This helps a lot.

Reports like these decide what gets optimized next, so they are the most useful thing an owner of an older PC can send.

### What should I change first on a weak PC?

In a game, **Video > Automatic (benchmark)** (F1) runs the benchmark in two places and sets the highest quality that holds 60
fps. It leaves alone what you set by hand, shows what changed, and has an Undo. To do it yourself:

1. **Video > Graphics preset > Potato.** It lowers draw distance and shadows below the console's.
2. **Frame rate limit at 30.** A steady 30 fps feels better than a jumping 45.
3. **Lower the internal resolution, with FSR 1.**

If the resolution makes no difference, your CPU or driver is what limits you, and it is worth telling us on #589.

### What is the slowest setting?

Shadow resolution at Extreme, by far: in forests it can cut the frame rate to a third. After that, try lowering the
draw distance.

### What hardware is the minimum?

A GPU with a Vulkan 1.3 driver, a CPU with SSE4.2 and 4 threads, and 8 GB of RAM (16 GB with integrated graphics).
Without AVX2 and FMA the game code runs in a slower compatibility mode. With 2 threads the game runs but stutters.

A GPU whose driver stops at Vulkan 1.2 is taken when the driver has dynamic rendering, synchronization2 and extended
dynamic state 1 and 2 as extensions; FSR 3, FSR 4 and frame generation are off there. This path is new and no
such card has confirmed it yet: if yours doesn't start, the log names the extension that is missing, and
a report with that log helps.

### Is this faster than an emulator?

It depends on your PC, and we have no finished comparison to quote. Your CPU no longer translates the game while it
plays, but all the graphics work still has to be done, and the Vulkan drivers matter a lot.

### Things slow down at random or when I use a rune

Short drops right after a loading screen or when a rune starts were reduced in 0.5.1 by waiting less on the GPU
([#639](https://github.com/Revivedx/SavageWindRecomp/issues/639),
[#672](https://github.com/Revivedx/SavageWindRecomp/issues/672)). If you still see them on the latest version, report
how long they last and attach the log.

### It uses a lot of RAM

We are looking at reports of high use. Please post your log on the issue ([#525](https://github.com/Revivedx/SavageWindRecomp/issues/525)).

### Something behaves wrong above 30 or 60 fps

The game was made to run at 30 fps, and Savage Wind corrects each system that assumes that as it's found. Some still
break: physics puzzles, doors, platforms or scripted scenes. Tell us which one on
**[#425](https://github.com/Revivedx/SavageWindRecomp/issues/425)**, with a save from just before it. Going down to 30
fps gets you past it: **F5** caps the frame rate at 30 until you press it again, without changing your setting.

---

## Controls

### Can I change the keys and buttons?

Yes, every action in **Options > Key bindings**. Default keys are in [Controls](controls.md).

### Which controllers work?

Any controller SDL knows. Button prompts follow the device you use, or stay on the keyboard or controller you pick in
**Controls > Button icons**.

### Does gyro work?

Yes, with any controller SDL reads a gyro from: DualSense, DualShock 4, Switch Pro and Joy-Con, the Steam Deck, the
2026 Steam Controller, and others such as the 8BitDo Ultimate 2 in its Switch or DInput mode. **Options > Controls > Motion source** says where the
motion comes from right now, or why there is none.

| Your controller | What to do |
| --- | --- |
| DualSense, DualShock 4, Switch Pro, Joy-Con | Nothing. With Steam Input on, the game opens the controller behind it for its gyro. |
| Steam Deck | Nothing, in Gaming mode or Desktop mode. |
| Steam Controller (2026) | Nothing. With Steam Input on, the game opens the controller behind it for its gyro. |
| Steam Controller (2015) | Close Steam before starting the game, or set its gyro to act as a mouse in Steam Input. |
| Xbox and other XInput pads | XInput has no gyro. If yours has one, switch it to its Switch, DS4 or DInput mode. |
| ROG Ally, Legion Go, MSI Claw and other PC handhelds | Run Handheld Companion (or the handheld's own tool) with its DSU server on, or have it show a DualShock 4 with gyro. A DSU server that answers comes before the sensor SDL lends the handheld's gamepad. |
| A DSU server (DS4Windows, BetterJoy, SteamDeckGyroDSU...) | Start it; the game finds it at 127.0.0.1:26760 when the controller has no gyro. Motion source: DSU server takes it first. |
| Streaming (Moonlight, Artemis) | Have the host (Sunshine, Apollo) emulate a DualShock 4 or a DualSense, which carry the gyro. |

Sensitivity, vertical sensitivity, inversion and Lean to turn are in Options > Controls; they change motion aiming,
not shrine tilting. On a controller without a gyro, the sticks tilt the shrine apparatus, or hold T and move the mouse.
If the gyro still misbehaves, start the game with `SAVAGEWIND_MOTION_LOG=1` and attach `savagewind.log` to
[#136](https://github.com/Revivedx/SavageWindRecomp/issues/136).

### Does it work with mouse aiming?

Yes, the mouse turns the camera directly with no acceleration, and sensitivity is in **Options > Controls**.

### The mouse cursor escaped, or I can't click

F2 frees the cursor (Esc, with Controls > PC mouse pointer off), and clicking inside the window takes it back.

---

## Known issues

Everything here is confirmed or under investigation. If you know more about one, add it on its issue instead of opening
a new one. The full list is on the [issue tracker](https://github.com/Revivedx/SavageWindRecomp/issues).

### Gameplay

| Problem | Workaround | Issue |
|---|---|---|
| Mechanics and scripted scenes that break above 30 fps | Lower the frame rate to 30 for that moment | [#425](https://github.com/Revivedx/SavageWindRecomp/issues/425) |
| Game Over text stays half revealed, mainly between 70 and 120 fps | Try limiting to 60 fps | [#482](https://github.com/Revivedx/SavageWindRecomp/issues/482), [#507](https://github.com/Revivedx/SavageWindRecomp/issues/507) |
| Infinite loading screen after boarding a Divine Beast | Set the game up with the DLC in its own folders, not merged into `romfs` ([how](game-files.md#the-dlc)) | [#663](https://github.com/Revivedx/SavageWindRecomp/issues/663) |

### Graphics

| Problem | Seen on | Issue |
|---|---|---|
| Fog glitches in the intro | Under investigation | [#630](https://github.com/Revivedx/SavageWindRecomp/issues/630) |
| Corrupted footprints in sand | Under investigation | [#634](https://github.com/Revivedx/SavageWindRecomp/issues/634) |
| Corrupted picture | Under investigation | [#632](https://github.com/Revivedx/SavageWindRecomp/issues/632) |
| Flicker on distant surfaces with fast camera (not reproduced yet) | Under investigation | [#105](https://github.com/Revivedx/SavageWindRecomp/issues/105) |

### Crashes and memory

| Problem | Workaround | Issue |
|---|---|---|
| Crashes on Intel integrated graphics and Arc | Update to the latest version and attach your log if it still crashes | [#619](https://github.com/Revivedx/SavageWindRecomp/issues/619), [#596](https://github.com/Revivedx/SavageWindRecomp/issues/596), [#594](https://github.com/Revivedx/SavageWindRecomp/issues/594) |
| Crash at startup on older Intel UHD graphics | Testers needed, attach your log | [#622](https://github.com/Revivedx/SavageWindRecomp/issues/622), [#589](https://github.com/Revivedx/SavageWindRecomp/issues/589) |
| Crash in the old man's cutscene before the paraglider, every time | A damaged game file from a bad dump: [check it](#it-crashes-in-the-old-mans-cutscene-on-top-of-the-temple-of-time) and dump again | [#1025](https://github.com/Revivedx/SavageWindRecomp/issues/1025) |
| High RAM use | None yet | [#525](https://github.com/Revivedx/SavageWindRecomp/issues/525) |
| Intel integrated graphics with 8 GB of RAM run out of memory | 0.7.3 has a change for it, and we are waiting for someone to confirm it: tell us how it goes. We still ask for 16 GB of RAM with integrated graphics | [#1554](https://github.com/Revivedx/SavageWindRecomp/issues/1554) |

### Performance

| Problem | Workaround | Issue |
|---|---|---|
| Older GPUs and integrated graphics | Potato preset, and report on the tracker | [#589](https://github.com/Revivedx/SavageWindRecomp/issues/589) |
| Frame generation slower instead of faster on some systems | Turn it off | [#635](https://github.com/Revivedx/SavageWindRecomp/issues/635) |
| Frame generation ghosting around the Master Cycle Zero while the camera circles it | Less of it from 0.7.3; turn frame generation off if you still see it | - |
| TAA is expensive | Use another anti-aliasing option | [#654](https://github.com/Revivedx/SavageWindRecomp/issues/654) |

### Input and interface

| Problem | Workaround | Issue |
|---|---|---|
| Map controls with mouse and keyboard | None yet | [#440](https://github.com/Revivedx/SavageWindRecomp/issues/440) |
| Button prompts and layout on DualSense | None yet | [#604](https://github.com/Revivedx/SavageWindRecomp/issues/604) |
| Gyro not found or wrong on some controllers and handhelds | Reworked for Alpha 6, testing: post your controller | [#136](https://github.com/Revivedx/SavageWindRecomp/issues/136) |
| Gaps in Thai subtitles | Set Voices to "Same as text" | [#516](https://github.com/Revivedx/SavageWindRecomp/issues/516) |

### Setup

| Problem | Workaround | Issue |
|---|---|---|
| Setup stops at the start of the build | [See above](#setup-stops-at-5-10-or-the-game-code-didnt-build) | [#618](https://github.com/Revivedx/SavageWindRecomp/issues/618) |

---

## Reporting a problem

1. **Use the [latest release](https://github.com/Revivedx/SavageWindRecomp/releases/latest)** and game version 1.9.0.
2. **Search the [existing issues](https://github.com/Revivedx/SavageWindRecomp/issues?q=is%3Aissue)** first.
3. **[Open a new issue](https://github.com/Revivedx/SavageWindRecomp/issues/new/choose)** and attach:
   - `savagewind.log`. On Windows it's next to `savagewind.exe`, on Linux in `~/.local/share/savagewind/`. A new one is
     written at each start, so take it right after the bug.
   - For a crash or a cutscene bug, your `save` folder, zipped, after closing the game.

**Make a problem report**, in Savage Wind Configuration, gathers these into one zip for you.

Where each kind of report goes:

| What | Where |
|---|---|
| Poor performance or broken graphics on an older or integrated GPU | [#589](https://github.com/Revivedx/SavageWindRecomp/issues/589) |
| Something that breaks at high frame rates | [#425](https://github.com/Revivedx/SavageWindRecomp/issues/425) |
| Anything else | [A new issue](https://github.com/Revivedx/SavageWindRecomp/issues/new/choose) |
| Code, a patch or a fix | [A pull request against `test`](../CONTRIBUTING.md), not an issue |

Before opening one, read this page. An issue about something it already covers, including a new report of a
[known issue](#known-issues), is closed right away with the reason and a link to the answer. If what it says didn't help
on the latest release, say so in your report and attach the log, and it stays open. A closed one is reopened if you
comment with that.

Reports missing the log get a `needs-info` label and are closed after 24 hours without it. Never attach or link game
files, keys or firmware.

---

## Other settings

### Choosing the GPU

Close Savage Wind and edit `savagewind.ini`, in the same data folder as `savagewind.log`. Set `gpu = 1`, for example,
using the number printed beside your preferred adapter in the log's `[vk] gpu 0: ...`, `[vk] gpu 1: ...` lines, then
restart. `gpu = auto` (the default) prefers a discrete GPU. An unavailable adapter falls back to automatic selection
with a warning in the log. Adapter numbers can change after hardware or driver changes, so check the log again if
necessary. The `SAVAGEWIND_GPU` environment variable overrides this setting for one launch (an index or `auto`). This
selects the rendering GPU. The `display` setting selects the monitor.

On a laptop with an NVIDIA or AMD card beside the Intel or AMD integrated GPU, the card's driver can hide it from
Savage Wind: then only the integrated GPU is in the `[vk] gpu` lines, and the log says which card Windows has but
Vulkan was not offered. Set `savagewind.exe` to **High performance** in Windows Settings > System > Display > Graphics,
and in the NVIDIA Control Panel (Manage 3D settings > Program settings) or AMD Software, then start it again. If the
card is missing from the log's `[vk] Windows adapter` lines too, it is switched off: check the laptop's GPU mode (an
"Eco" or integrated-only mode in its control app or BIOS) and Device Manager.

### We asked you to try a test setting

Use the Launch options list on the start screen, so you don't need a terminal:
[launch-options.md](launch-options.md).

### What is `vk_pipelines.seed`?

A list of shader hashes and draw states met in a full playthrough, next to the executable (about 18,000 pipelines, 410
KB; it holds nothing of the game itself). The shader precompilation reads it so that the first boot already has every
pipeline that playthrough needed. Deleting it only costs some stutter on the first boots.

### Can I change the picture on the start screen?

Yes. Put your own next to `savagewind.exe` (on Linux, in the data folder) as `splash.jpg` or `splash.png`. It's only
read from your folder and is never part of Savage Wind.

### What are the F keys for?

F1 opens the overlay (with Cheats and more). F10 cycles the performance overlay. The key below Esc (`) opens the
[console](CONTROL.md); F12 is left free for Steam's screenshots. All the keys: [Controls](controls.md).

---

## How do I get the game files?

**We won't tell you, and nobody here will.**

Not how to dump a cartridge, not which tool to use, not where to get keys or firmware, not which guide to follow, and
not "just a hint in private". Questions like this in issues get removed, and accounts that keep asking are blocked.

That isn't unfriendliness, and there are good reasons for it:

- **The law.** Getting the game out of a console means getting past its technical protection. Many countries restrict
  circumvention and helping others do it, separately from whether you own the game. What is allowed differs from one
  country to another. We aren't lawyers, and we can't tell you what's legal where you live.
- **It would put the project at risk.** Savage Wind can exist because it's only code of its own, and because everything
  of Nintendo's comes from the player. Instructions for circumventing protection, or links to tools, are the kind of
  thing that gets projects like this taken down, and then nobody has it.
- **We can't tell who owns what.** A guide written for owners helps anyone at all, and the project doesn't support piracy
  in any form.
- **It has to stay clean.** For the same reason the repository has no game files, no keys and no generated game code,
  and Savage Wind doesn't include anything that decrypts.

**What you need to know:** Savage Wind needs your own copy, version 1.9.0, from your own console, already extracted to
`exefs/` and `romfs/` folders. Once you have that, we are glad to help with anything that goes wrong
([Game files](game-files.md)). What happens before that point is up to you.

**And "can you send me the files?"** No. Don't ask anyone here, and don't post links. See also
[Respect copyright](../README.md#respect-copyright).

---

## The recompilation

### What is a static recompilation?

An emulator translates a game's machine code while the game runs. A static recompiler does it once, ahead of time: it
reads the Switch executables, turns every function into C code and compiles that into a program for your PC. When you
play, your CPU runs native code.

### Is this an emulator?

No. There's no Switch being imitated while the game code runs. The game's code runs directly, and Savage Wind replaces
what is around it: the operating system services, the graphics API, audio and input. It keeps one thing an emulator also
needs, a translator for the game's GPU shaders.

### What does Savage Wind actually do at setup?

1. It checks your files are version 1.9.0.
2. It copies them to its own data folder.
3. It recompiles the executables into C on your machine, with a bundled compiler, and builds them into a game library.
4. It translates and precompiles the shaders for your graphics card.

### Why is the compile done on my PC and not shipped?

Because the result contains Nintendo's code. It's generated on your machine from your files, it's for your own use, and
you must not share it. Our releases only contain Savage Wind's own code.

### How does it draw the game?

The game talks to NVN, the Switch's graphics API. Savage Wind implements NVN on top of Vulkan, and has its own translator
from the Switch's Maxwell GPU shaders to Vulkan. That layer is where most of the graphics bugs live, and it's why a
problem can be specific to one vendor or one driver.

### Is it a decompilation? Does it use the decompilation projects?

No. The recompiler translates machine code automatically, and nothing is written from a decompilation project. Code from
those projects isn't accepted (see [CONTRIBUTING](../CONTRIBUTING.md)). The game's own behaviour is studied in our own
copy of the game.

### Why only one version of the game?

The recompiler, and the patches that add higher frame rates, wider screens, the options menu and more, are tied to exact
addresses in one build. Every other version would be close to a separate project to maintain. Version 1.9.0 is the
latest one, and is what you have after updating. For this reason, older versions and other sources of the game such as
the Wii U version won't be supported.

### Why do some glitches work differently?

They depend on the game version and sometimes on the frame rate. Savage Wind is 1.9.0, so what the official updates
removed stays removed, such as some windbomb variants
([#508](https://github.com/Revivedx/SavageWindRecomp/issues/508)). There's a
[glitch compatibility tracker](glitch-compatibility.md) to record results.

### Why are there still bugs if the code is the original?

Because everything around it is new: graphics, OS services, timing. A real Switch does some things in an order or a time
that the game has silently come to depend on. High frame rates and huge resolutions are also things the game was never
written for.

### Can I use mods?

Yes, since Beta 1. Put each mod in its own folder in the `mods` folder next to Savage
Wind (`mods/<name>/romfs/Actor/...`, or `mods/<name>/Actor/...` directly), then turn it on in the **Mods** tab (Settings
on the start screen, or F1 in game) and restart. The tab also sets the load order and shows conflicts. Mods made for
the Switch version 1.9.0 fit best; Wii U and Cemu packs need adapting, because the file formats differ. On Alpha 6
(0.6.0), a mod's `romfs` folder can be loaded with the launch option `SAVAGEWIND_ROMFS_OVERLAY=<folder>`.

A mod's files for the DLC go in `aoc/0010` inside the same folder, not in `aoc1`: `mods/<name>/romfs/aoc/0010/Voice/...`
replaces `extracted/aoc1/Voice/...`.

HD texture packs use the same mod folders (`mods/<name>/romfs/...`) and enabling steps above. For big packs, also turn
on **Mods > HD texture packs > More memory for HD textures** (needs 16 GB of RAM), then restart Savage Wind. This gives the game 6 GB
instead of its own 3 GB, using about 3 GB more RAM; it takes effect on the next start. More memory does not convert
file formats or make an incompatible pack work.

If textures of a big pack still go missing with it **On**, there is **Maximum**: 8 GB for the game, up to 3.5 GB of it for
textures. The game then takes 13 to 15 GB of RAM. It's only for Windows PCs with 32 GB of RAM and an NVIDIA card with 8 GB of
memory or more, and it is new and little tested. Close other programs first: with less than 18.5 GB of memory (RAM and page
file) free when Savage Wind starts, it runs as **On** and the option says so. If Windows manages the page
file's size itself, what the file could still grow doesn't count as free, so a PC with plenty of RAM can get **On** too:
closing programs helps there as well.

**Mods are other people's work.** Savage Wind doesn't check, test or support them, and isn't responsible for what they
do, including if they break the game or your saves. Back up your saves before trying one. `savagewind.log` lists the
mods each run loads, so a bug report with mods on first gets asked to try again with every mod off. If the bug is still
there without mods, report it here as usual. If it goes away, a mod causes it: the report here is closed, and it belongs in
[SWMM+'s issues](https://github.com/Revivedx/SWMMPlus/issues), where it's narrowed down to the mod at fault. Savage Wind
releases never include mods, and mods must not be shared with game files in them
([#647](https://github.com/Revivedx/SavageWindRecomp/issues/647),
[#645](https://github.com/Revivedx/SavageWindRecomp/issues/645)). In the future we may point to mods we've found to
play well with Savage Wind.

**Mods with code** (an `exefs/subsdk9` made with exlaunch or Skyline, such as Navi, or patches to the game's code:
`.pchtxt`, `.ips`) install from [SWMM+](https://github.com/Revivedx/SWMMPlus) like any other: Savage Wind translates the
mod's code, and the game's functions it changes, on your PC the first time (up to a minute) and runs them. It has to be
made for version 1.9.0, except for mods for 1.6.0 that Savage Wind knows how to run: so far, Faster Master Cycle Zero
1.0 ([#1873](https://github.com/Revivedx/SavageWindRecomp/issues/1873)). That code has the same access to your PC as any
other program, so only turn on mods from authors you trust. Changes a mod makes to the game's code once the game is
running aren't supported; `savagewind.log` names what couldn't be applied. To start with the mods' files but without
their code, use the launch option `SAVAGEWIND_NO_CODE_MODS=1`.

Language packs for Savage Wind's own menus are separate: `lang/<language>.txt` in the data folder is read over the
built-in translations ([menu language packs](menu-language-packs.md)).

### Does it support amiibo?

There's a virtual reader for your own figure dumps, in the overlay (F1 > amiibo). Savage Wind doesn't include any figure
data, and won't. Getting amiibo rewards without figures is planned.

### What is built on what?

Savage Wind is built on [LAS Recomp](https://github.com/peiikai/LASRecomp), with
[TotK Recomp](https://github.com/valentderah/totk-pc-recomp) and [Ryujinx](https://github.com/Ryujinx/Ryujinx) as
references. Details: [Credits](third-party.md).

---

## Platforms and requests

### Windows and Linux?

Both are maintained, on x86-64. On Linux use the AppImage ([linux.md](linux.md)).

### Steam Deck and handhelds?

The Steam Deck works and is the handheld that gets tested. Other PC handhelds are recognized and have a preset, but only
the Deck has been tried by us.

### Wine or Proton?

Not supported. The AppImage exists so that Linux doesn't need them
([#366](https://github.com/Revivedx/SavageWindRecomp/issues/366)).

### macOS?

Yes, on Apple Silicon (M1 or later, macOS 15 or later): the same Vulkan renderer runs through MoltenVK. It's
experimental and the maintainers don't test it themselves; see [macOS](macos.md).

### Linux on ARM? Android?

The ARM AppImage is highly experimental. Android is outside the project's scope, though a good pull request would be looked at
([#433](https://github.com/Revivedx/SavageWindRecomp/issues/433)).

### Tears of the Kingdom?

No plans. Savage Wind is only this game, at least until it ends its Beta phase. There are separate projects for that game.

### Multiplayer?

No. It's an open request ([#617](https://github.com/Revivedx/SavageWindRecomp/issues/617)), but nothing like it is in the
game.

### What's planned next?

The [Status](STATUS.md) page shows every part, how far it is and what's planned. After Beta 1, Beta 2 has render
interpolation as its main job: the game's physics at 30 fps and smooth pictures at any frame rate.

---

## Philosophy

### Why does this project exist?

To give a game that deserves it a real PC version, on real PC terms: native code, any frame rate, any resolution, proper
keyboard and mouse. And to make sure nobody with an old PC is left out, which is why Alpha 5 was the "Potato" update.

### Why is it made with AI?

Because that's how a project this size can be made by one person. Nearly all of the code, tooling and reverse engineering
is written by an AI (Anthropic's Claude, through Claude Code), directed, tested and reviewed by a human. We say so up
front, because people have a right to decide with that information. If you don't trust code written by AI, you can
simply ignore this project.

### Why is it free? Can I donate?

It's free, and the project takes no donations, on purpose. Nintendo still sells this game, and a fan project that takes
money is a different thing, legally and morally, from one that doesn't. There are no paid versions, no early access and
no sponsors. The developer has a personal tip page on their own profile: it isn't part of Savage Wind, and tipping there
gets you nothing extra here. The best way to help is a good bug report.

### Why do I have to own the game?

Because it's the only honest way to do this. Savage Wind is a new way to play a game you already have, not a replacement
for buying it. If you like what it does, Nintendo made the game, and they deserve the sale.

### What does the project refuse to do?

- Ship, host or link game files, keys, firmware or translated game text.
- Help anyone circumvent anything.
- Take money.
- Add its cheats into the game's own menus. They stay in the overlay and the console, so the game looks as it should.

### How is the Status number calculated?

It's a weighted average, and how it's weighed is on the [Status](STATUS.md) page. It is an estimate of how far the project
has come against what it set out to do, not a promise.

### How can I help?

- **Report bugs well.** A log and a save are worth more than a long description.
- **Test on hardware we don't have**, especially older GPUs, Intel and AMD on Windows.
- **Write code:** read [CONTRIBUTING](../CONTRIBUTING.md) first. Open pull requests against `test`, keep each one to one
  change, and say how you tested it. Every pull request is tested by the maintainer before it goes in, and its author is
  credited.

### Why do you close issues so fast?

Because one person reads all of them. Anything this page already answers is closed at once with the reason, duplicates
point to one place, reports without a log can't be acted on, and every closed issue can be reopened by commenting with
new information.

---

## Who is behind this?

> Arriba el Perú, carajo.

Savage Wind is maintained by **ReviveDx** ([GitHub](https://github.com/Revivedx)), who directs the project and reviews
and tests what goes into it, with the help of its
[contributors](https://github.com/Revivedx/SavageWindRecomp/graphs/contributors) and everyone who has sent a
useful report.

**Discord:** `@ReviveDx` · **Website:** [revi.contact](https://revi.contact)

If you want to contribute, you can contact me there to coordinate with the rest of the contributors. Please don't use
either for bug reports or support, and never to ask for game files: bugs go on [GitHub](#reporting-a-problem), where
other people can find the answer.
