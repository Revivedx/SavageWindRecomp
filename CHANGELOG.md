# Changelog

What changed in each Savage Wind release. The `test` branch holds what the next one will contain.

## 0.8.0 (in progress)

### Added

- **Clarity** (Video > Colour > Clarity, off by default): the 20 looks of Cemu's Clarity graphic pack, built in, with their
  own names: Serfrost, Bruz, CellHunter, Jamie, t3nka, ViskClarity and the others. A look brings its own tone mapper and
  takes the place of the tone mapper and the LUT; Bloom and the colour sliders still count. Its sharpening works with
  Sharpening at 0 and no upscaler or TAA, and no look is used with HDR on. It costs about 0.1 ms a frame on an RTX 3060 at
  1080p. Thanks to Jamie, Kiri and Crementif for the pack, to everyone who made its presets, and to devall96, whose
  [Clear Skies](https://github.com/devall96/ClearSkies) brought Clarity to the PC version first and gave us the idea.
- **Achievement popup style: None** (Options > Gameplay): achievements unlock with no popup and no sound, for an overlay
  of your own that follows `achievements.txt`. Notices about a reward that has no room in the pouch still show, and progress
  popups keep their own option ([#1994](https://github.com/Revivedx/SavageWindRecomp/discussions/1994), asked for by
  UzR-VIII). The log also says why nothing is reported to RecompLauncher.
- **Ride the Master Cycle Zero on water** (Cheats, off by default): it drives on seas, lakes and rivers, and its wheels lie
  flat while it does. Our own work, from an idea by pasifuer
  ([SWMMPlus#42](https://github.com/Revivedx/SWMMPlus/issues/42)).
- **Wind strength** (Options > Video > Advanced, 100% by default): how strongly the wind moves hair, clothes, grass and
  trees, from 10% to 400%. Only what you see changes: gliding, arrows and fire stay the same.
- **Pause when the controller disconnects** (Options > Controls, off by default): the game's pause menu opens when the
  controller you are playing with goes away, as with an empty battery. It waits a second in case the controller comes
  back, and in a cutscene or a talk until it ends. Thanks to seeebek
  ([#1989](https://github.com/Revivedx/SavageWindRecomp/pull/1989)).
- **DualSense haptics over Bluetooth** (Options > Controls > DualSense haptics, off by default): the fine vibration that
  needed a USB cable now works over Bluetooth too. The normal rumble stays until the controller accepts it. Thanks to
  ddd-ms ([#1946](https://github.com/Revivedx/SavageWindRecomp/pull/1946)), with the packet format from Pedro Cesar
  Rocha's fork. We couldn't try it with a real DualSense.

### Changed

- **Use less RAM on AMD integrated graphics (Windows):** with the option on Automatic, it now turns itself on when Windows
  grants the graphics less shared memory than the game needs, as it already did on Intel's. If you chose On or Off
  yourself, that stays. The log says when it was turned on by itself.
- **DLSS with Quality on Dynamic:** changing the resolution no longer makes DLSS start again, so the hitch at each change is
  shorter with preset K (at 4K on an RTX 3060, the longest frame went from 34 to 19 ms at 60 fps). At full size, Dynamic now
  uses DLSS Quality instead of DLAA; choosing DLAA yourself stays the same. Thanks to alejandro-kid
  ([#1990](https://github.com/Revivedx/SavageWindRecomp/pull/1990)).
- **More of the game's own jumps take the quick way:** the part that turns your game's program into PC code finds nearly
  all of its jump tables now, and it is half the size. Thanks to rimacias, who brought it over from TotK Recomp, and to
  Dathinel, who fitted it to our generator ([#1548](https://github.com/Revivedx/SavageWindRecomp/pull/1548)).
- **Smart App Control (Windows, error 4551):** when Windows blocks Savage Wind for not being signed, setup and Play now say
  so and explain what it means, instead of blaming an antivirus. New FAQ entry
  ([#2000](https://github.com/Revivedx/SavageWindRecomp/issues/2000)).
- **Sunlight through windows with ray-traced shadows** (Video): with Ray-traced shadows on, window glass no longer
  stops the sun, so a patch of sunlight falls on the floor behind a window when the sun is low enough. Savage Wind
  learns which shapes are glass from your own game files the first time (a few seconds while you already play, kept in
  the cache folder afterwards). Glass in a model that a mod replaces still stops the sun. Nothing changes with
  ray tracing off. The launch option `SAVAGEWIND_RT_GLASS=0` brings back the earlier behaviour, for bug reports.

### Fixed

- A controller that connected but couldn't be opened stayed dead until the next start, with nothing in the log. It can
  happen when two Joy-Cons join or part during play: SDL reads the Joy-Con again and gives up on it if it doesn't answer
  in time. Savage Wind now says so in the log and, while no other controller is connected, tries again
  ([#1998](https://github.com/Revivedx/SavageWindRecomp/discussions/1998), reported by zhangxianjun666).
- The game's own Options screen (Use old UI) left out % and a few other signs in the help line: "100 is its own level".
  In Japanese, some kanji were missing too.
- **A start that took one or two minutes on some PCs** before the first picture, with the disk idle: the thread that loads
  the game waited for a core that the main one never gave up
  ([#1991](https://github.com/Revivedx/SavageWindRecomp/issues/1991)).
- **Closing the game while it prepares shaders** no longer keeps it open for a minute or more, and closing it during the
  first setup no longer counts as a crash of the graphics driver. Thanks to alejandro-kid
  ([#1993](https://github.com/Revivedx/SavageWindRecomp/pull/1993)).
- **Jump and Attack exchanged under Bindings:** one press with the shield up no longer hops and attacks at once. Dodge,
  Crouch step and Paraglider go with Jump, and Water spin attack with Attack, unless they have a binding of their own
  ([#1970](https://github.com/Revivedx/SavageWindRecomp/issues/1970)).
- **Adreno graphics (Turnip driver):** Link no longer turns black in some shrines, with a ghost of the scene over the
  picture. Found and tried on an AYN Odin 3 by DoomCanoe
  ([#875](https://github.com/Revivedx/SavageWindRecomp/issues/875)).
- **Item outlines** no longer go around lotus pads, the paraglider or remote bombs
  ([#1995](https://github.com/Revivedx/SavageWindRecomp/issues/1995)).
- **Button icons** changed twice in a row no longer stay on the first choice, and the option says when the Controls page's
  drawing needs a restart ([#1969](https://github.com/Revivedx/SavageWindRecomp/issues/1969)).
- **Hestu's dance and the Great Fairies' upgrades**, skipped by hand, go on without the wait they still made
  ([#610](https://github.com/Revivedx/SavageWindRecomp/issues/610)).
- **Convert to a NUP file, and Back to a folder,** no longer stop at an empty folder in the game's `romfs/` or DLC, as SWMM+
  can make there for a mod. Empty folders are left out; a mod's file is still named and refused.

## 0.7.3 (0.7.3-beta.1) - 2026-12-27

The game played straight from a NUP file, an interactive map, many new cheats and options, shadows from lamps and
torches with ray tracing, HDR with frame generation, much shorter loading at high frame rates, and fixes for Intel
graphics and PCs with 8 GB of RAM. Every new option is off, or at the game's own value, until you change it, except
where it says otherwise. On the first start the game code is built again for this version (a few minutes); your game
files, saves and settings stay.

### Known issues (still working on them)

- **FSR 4 on AMD Radeon RX 6000 and RX 7000 is slow on Vulkan**, inside AMD's own library, and we have reported it to
  AMD ([FidelityFX-SDK#222](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/issues/222),
  [#1610](https://github.com/Revivedx/SavageWindRecomp/issues/1610)). On these cards FSR 3 or XeSS run faster.
- **Intel integrated graphics with 8 GB of RAM:** this version has a change for it that nobody has confirmed yet
  ([#1554](https://github.com/Revivedx/SavageWindRecomp/issues/1554)). We still ask for 16 GB of RAM with integrated
  graphics.
- **Above 30 fps** some mechanics still differ from the console
  ([#425](https://github.com/Revivedx/SavageWindRecomp/issues/425)). Lower the frame rate to 30 for that moment.
- **macOS** is experimental: we have no Mac to test on. A crash after changing the graphics settings is being looked
  into ([#1938](https://github.com/Revivedx/SavageWindRecomp/issues/1938)).

### Changed

- **NUP files:** the game is played straight from your own `.nup`, without a second copy of it on the disk, in every
  build. Setup checks every file in it first, and a `.nup` you moved or renamed is chosen again in a moment. The Game
  files page converts an extracted copy to a NUP file and back, comparing every file
  ([#424](https://github.com/Revivedx/SavageWindRecomp/issues/424),
  [#1671](https://github.com/Revivedx/SavageWindRecomp/discussions/1671)). Guide:
  [Game files](docs/game-files.md#a-nup-file).
- **Draw distance, Savage:** objects fade in over a second instead of popping in, and far landmarks and trees show
  from twice the game's distance instead of 1.5x ([#1556](https://github.com/Revivedx/SavageWindRecomp/issues/1556)).
- **Koroks as a sensor target** are now part of the game's own Sensor+ picker, on the Hyrule Castle map too, and the
  choice is saved with the game. Early Sensor+ (Accessibility) unlocks Sensor+ as soon as Link has the Sheikah Sensor
  ([#1790](https://github.com/Revivedx/SavageWindRecomp/pull/1790) by machinewrapped).
- **Buttons:** each action answers on the button the Controls page shows for it. Moving Interact or Cancel no longer
  takes Shield bash, Activate rune, Sprint and others along
  ([#1835](https://github.com/Revivedx/SavageWindRecomp/pull/1835),
  [#1836](https://github.com/Revivedx/SavageWindRecomp/pull/1836) by SupremeTitan48;
  [#1868](https://github.com/Revivedx/SavageWindRecomp/pull/1868) by Pototoooo).
- **Finer ambient occlusion** has a Half size step, nearly the same picture for about a third of the graphics card's
  time ([#1881](https://github.com/Revivedx/SavageWindRecomp/pull/1881) by Katkat95).
- **Every logical processor is used by default on Windows.** One per core, the default before, made the game hitch on
  some CPUs ([#1803](https://github.com/Revivedx/SavageWindRecomp/issues/1803)). `SAVAGEWIND_ONE_PER_CORE=1` brings it
  back.
- **Setup** goes on with a `main.npdm` or `rtld` that isn't from a clean dump, or with no `rtld` at all, as the game's
  code doesn't come from them. It also goes on with extra files that the game never reads, such as those left over when
  the update is copied over the base game: it leaves them out and names them in the log. Mods copied into the game files
  still stop it ([#1847](https://github.com/Revivedx/SavageWindRecomp/issues/1847),
  [#1699](https://github.com/Revivedx/SavageWindRecomp/issues/1699),
  [#1704](https://github.com/Revivedx/SavageWindRecomp/pull/1704) by wazerxo).

### New options

- **Interactive map** (Cheats): D-pad Down on the game's map shows the exact places of Korok seeds, shrines,
  mini-bosses, treasure chests, stables, great fairies, memories and towers, with what is done and what is left. It
  works with a controller, the keyboard and the mouse
  ([#1308](https://github.com/Revivedx/SavageWindRecomp/issues/1308)).
- **Map:** hints for mini-bosses ([#1623](https://github.com/Revivedx/SavageWindRecomp/pull/1623)) and treasure chests
  ([#1627](https://github.com/Revivedx/SavageWindRecomp/pull/1627)), by jfpaardoo; More light beacons, up to 200
  besides the game's five, on the map or in the world too
  ([#1729](https://github.com/Revivedx/SavageWindRecomp/discussions/1729)).
- **Cheats:** running, climbing and swimming speed from 50% to 300% (the slower ones:
  [#1905](https://github.com/Revivedx/SavageWindRecomp/pull/1905) by jfpaardoo); Heatproof, Coldproof, Fireproof,
  Freezeproof and Shockproof ([#1664](https://github.com/Revivedx/SavageWindRecomp/discussions/1664)); No slipping in
  the rain ([#1714](https://github.com/Revivedx/SavageWindRecomp/discussions/1714)); up to 20 Cryonis blocks
  ([#1728](https://github.com/Revivedx/SavageWindRecomp/discussions/1728)); Call your horse from anywhere
  ([#1782](https://github.com/Revivedx/SavageWindRecomp/discussions/1782)); Champion abilities no cooldown
  ([#1795](https://github.com/Revivedx/SavageWindRecomp/discussions/1795),
  [#1818](https://github.com/Revivedx/SavageWindRecomp/discussions/1818)); Enemies chase farther
  ([#1374](https://github.com/Revivedx/SavageWindRecomp/issues/1374)); Remove armor, to take one unequipped piece out
  of the pouch ([#1754](https://github.com/Revivedx/SavageWindRecomp/pull/1754) by jfpaardoo). With Infinite arrows
  on, chests with arrows open with a full quiver
  ([#1783](https://github.com/Revivedx/SavageWindRecomp/discussions/1783)).
- **Gameplay:** Armor look, to wear one piece with the looks of another
  ([#1664](https://github.com/Revivedx/SavageWindRecomp/discussions/1664)); Skip cutscenes, for those the game lets
  you skip ([#1714](https://github.com/Revivedx/SavageWindRecomp/discussions/1714)); Champion staged recharge, one
  charge at a time ([#1692](https://github.com/Revivedx/SavageWindRecomp/pull/1692) by jfpaardoo, made lighter with
  [#1887](https://github.com/Revivedx/SavageWindRecomp/pull/1887) by nefilbatabk-dev); Default compendium pictures
  ([#638](https://github.com/Revivedx/SavageWindRecomp/issues/638)); Save high-res Camera photos
  ([#1758](https://github.com/Revivedx/SavageWindRecomp/pull/1758) by jfpaardoo); Bow Lift Smuggle Slide (BLSS), a
  speedrun glitch that version 1.8.0 of the game removed
  ([#1824](https://github.com/Revivedx/SavageWindRecomp/pull/1824) by Kyursola).
- **Accessibility:** Enemy outlines and Item outlines in eight colours
  ([#1379](https://github.com/Revivedx/SavageWindRecomp/issues/1379)); No bullet time, and Off for the Perfect dodge
  window, to play without Flurry Rush ([#1714](https://github.com/Revivedx/SavageWindRecomp/discussions/1714));
  Shrines with any sensor target, so the Sheikah Sensor also reacts to shrines while it looks for something else
  ([#1669](https://github.com/Revivedx/SavageWindRecomp/discussions/1669)).
- **Ray-traced lamp and torch shadows** (Video): with ray tracing, the light of lamps, torches, fires and the Master
  Cycle Zero's headlight no longer goes through walls and characters. On by default with ray tracing, except in the
  Console RT profile ([#1670](https://github.com/Revivedx/SavageWindRecomp/discussions/1670)).
- **Ray-traced ambient occlusion** (Video): corners, gaps and the ground under things get darker from traced rays.
- **Light colours** (Video > Colour): a colour of your own for lamps and lanterns, for torches and fires, and for the
  Master Cycle Zero's headlight.
- **Video:** Volumetric fog ([#1522](https://github.com/Revivedx/SavageWindRecomp/pull/1522) by jfpaardoo), lit by the
  game's own sun and sky, with light shafts ([#1883](https://github.com/Revivedx/SavageWindRecomp/pull/1883) by
  Katkat95); Debanding ([#1761](https://github.com/Revivedx/SavageWindRecomp/pull/1761) by jfpaardoo); Screen filter,
  with old televisions, handheld screens, pixels and red and cyan 3D glasses
  ([#1701](https://github.com/Revivedx/SavageWindRecomp/discussions/1701)); Vignette
  ([#1909](https://github.com/Revivedx/SavageWindRecomp/pull/1909)) and Film grain
  ([#1910](https://github.com/Revivedx/SavageWindRecomp/pull/1910)), both light, by jfpaardoo; Custom window size
  ([#1752](https://github.com/Revivedx/SavageWindRecomp/pull/1752) by jfpaardoo); a 40 fps limit on desktop
  ([#1814](https://github.com/Revivedx/SavageWindRecomp/pull/1814) by ShannoonRuaaa).
- **Use less RAM** (Video > Advanced, Windows): the game takes about 1 GB less RAM and runs a little slower, for PCs
  that run out of memory ([#1908](https://github.com/Revivedx/SavageWindRecomp/pull/1908) by jfpaardoo).
- **Audio:** separate Voice and Sound effects volumes ([#1755](https://github.com/Revivedx/SavageWindRecomp/pull/1755)
  by jfpaardoo); My Music, a Tilink Beats station that plays your own files
  ([#1842](https://github.com/Revivedx/SavageWindRecomp/discussions/1842)).
- **DualSense:** Adaptive triggers, where the trigger gets heavier as the bow is drawn, and DualSense haptics over USB
  ([#1676](https://github.com/Revivedx/SavageWindRecomp/discussions/1676)). We haven't tried the haptics on a real
  controller yet: tell us how they feel. The lightbar of a DualSense or a DualShock 4 can show Link's health
  ([#1906](https://github.com/Revivedx/SavageWindRecomp/pull/1906) by jfpaardoo); not tried on a real controller
  either.
- **Controls:** Swap A and B in game menus ([#1760](https://github.com/Revivedx/SavageWindRecomp/pull/1760) by
  jfpaardoo).
- **Achievements:** four more: Plus Ultra ([#1802](https://github.com/Revivedx/SavageWindRecomp/pull/1802) by
  Dathinel), Straight to the Castle ([#1756](https://github.com/Revivedx/SavageWindRecomp/pull/1756) by jfpaardoo),
  Yiga Threat and Caught Ya ([#1668](https://github.com/Revivedx/SavageWindRecomp/discussions/1668)). Report to
  RecompLauncher sends them to that launcher on your PC when it starts the game, and a notice says so each session
  ([#1662](https://github.com/Revivedx/SavageWindRecomp/discussions/1662)).
- **Arabic:** right-to-left text for an Arabic text pack you build from your own game files
  ([#1724](https://github.com/Revivedx/SavageWindRecomp/pull/1724) by 7akeem0). Guide:
  [Arabic text packs](docs/ARABIC.md).
- **Benchmark:** Hide the game and Mute the game while it runs, against spoilers
  ([#1733](https://github.com/Revivedx/SavageWindRecomp/discussions/1733)), and Show benchmark overlay
  ([#1753](https://github.com/Revivedx/SavageWindRecomp/pull/1753) by jfpaardoo).
- **Configuration:** a Wrapper command in the launch options, to start the game inside a sandbox
  ([#1759](https://github.com/Revivedx/SavageWindRecomp/pull/1759)), a Discord application ID of your own
  ([#1757](https://github.com/Revivedx/SavageWindRecomp/pull/1757)) and the Sheikah cursor saved as a Windows `.cur`
  file ([#1624](https://github.com/Revivedx/SavageWindRecomp/pull/1624)), by jfpaardoo.
- **Mods page:** links to two community versions, BOTW VR Recomp by guideahon and Savage Wind Co-op by Jaumjvrs. They
  are separate downloads.

### Performance and loading

- **Fast travel and shrines load much faster at high frame rates:** the loading screen waited for a sound whose fade
  grew with the frame rate. At a 240 fps limit, entering a shrine went from 12.6 to 3.9 s and fast travel from 13 to
  about 4 s on an RTX 3060 ([#1812](https://github.com/Revivedx/SavageWindRecomp/issues/1812),
  [#1816](https://github.com/Revivedx/SavageWindRecomp/pull/1816),
  [#1817](https://github.com/Revivedx/SavageWindRecomp/pull/1817) by Dathinel).
- **DLSS, FSR 3, XeSS and TAA** no longer cost 0.7.2's extra processor time: 87 to 120 fps, the cap, in the same scene
  on a Ryzen 5 5600X ([#1859](https://github.com/Revivedx/SavageWindRecomp/issues/1859)).
- **Faster ray tracing:** one ray a pixel by default, with the same look: 36 to 48 fps in Kakariko at 1440p on an RTX
  3060. Shadows, reflections and indirect light also trace fewer rays. A number of rays you chose yourself stays,
  except the old defaults: four, and two in High RT.
- **Game code and textures:** the game's code is translated into faster code, and helper threads prepare textures. The
  ideas are [TotK Recomp](https://github.com/valentderah/totk-pc-recomp)'s, by valentderah. We have no frame rate
  figure for these on their own.
- **Setup** builds the game code faster (391 to 330 s with 12 processors, one run each) and leaves room for the PC's
  other programs.
- **Shaders and picture copies** wait less on other threads
  ([#1876](https://github.com/Revivedx/SavageWindRecomp/pull/1876),
  [#1877](https://github.com/Revivedx/SavageWindRecomp/pull/1877) by Katkat95).
- **Drawing** finds the last few materials faster ([#1893](https://github.com/Revivedx/SavageWindRecomp/pull/1893) by
  Toyo-tez).
- **Ray tracing** no longer keeps video memory each time the picture's size changes
  ([#1911](https://github.com/Revivedx/SavageWindRecomp/pull/1911) by Dathinel).
- **Shader caches** are written to the disk less often, and what a crash left of one is deleted
  ([#1644](https://github.com/Revivedx/SavageWindRecomp/issues/1644)).
- **Quick menus** open and close with less of a hitch when Prompts follow action bindings is on and the overlay shows
  something, such as the FPS counter ([#1888](https://github.com/Revivedx/SavageWindRecomp/pull/1888) by
  nefilbatabk-dev).

### Graphics

- **HDR stays on with frame generation**, with FSR 3 and with DLSS; before, the picture fell back to SDR
  ([#1865](https://github.com/Revivedx/SavageWindRecomp/pull/1865) by alejandro-kid).
- **Frame generation:** the generated frames and the game's own get even time on screen with a frame rate limit, and
  there is less ghosting on Link and around the Master Cycle Zero. Measured with FSR 3 on an RTX 3060 only: not tried
  with DLSS, or on AMD and Intel cards. A finding of [TotK Recomp](https://github.com/valentderah/totk-pc-recomp) by
  valentderah helped with the picture without the HUD.
- **DLSS and frame generation on Linux:** setup also downloads NVIDIA's frame generation library
  ([#1674](https://github.com/Revivedx/SavageWindRecomp/discussions/1674)).
- **Distant trees** no longer take another place's motion with DLSS, FSR 3 and TAA as the camera turns
  ([#1865](https://github.com/Revivedx/SavageWindRecomp/pull/1865) by alejandro-kid), and ray tracing lines up with
  the picture when the upscaler's size isn't a whole number
  ([#1872](https://github.com/Revivedx/SavageWindRecomp/pull/1872) by alejandro-kid).
- **Trees** no longer flick between their near and far models at one distance, except with Draw distance on Original,
  which stays as on the console.
- **Ray tracing:** shrine rooms are no longer far too dark, and their reflections cover the whole picture. Reflections
  show fires, torches and open lamps, and indirect light reaches more places.
- **Link near the camera:** no black teeth and hair while he is see-through
  ([#1820](https://github.com/Revivedx/SavageWindRecomp/pull/1820) by Pancakse).
- **Heat haze** is as sharp as the rest of the picture above the console's resolution
  ([#1819](https://github.com/Revivedx/SavageWindRecomp/pull/1819) by Pancakse).
- **Warping:** Link dissolves into rings again, as in older versions of the game
  ([#1850](https://github.com/Revivedx/SavageWindRecomp/issues/1850)).
- **Death Mountain:** the crater's rim no longer flickers from far away, and the top of its fire jumps much less
  ([#1852](https://github.com/Revivedx/SavageWindRecomp/issues/1852)).
- **Sun contact shadows** no longer draw black strokes on trees, grass and walls
  ([#1840](https://github.com/Revivedx/SavageWindRecomp/issues/1840)).
- **Screens taller than 16:9** (16:10, 4:3): a shrine's name and the sharper messages stay on their glow, and the
  dimmed map reaches the frame ([#1897](https://github.com/Revivedx/SavageWindRecomp/pull/1897),
  [#1903](https://github.com/Revivedx/SavageWindRecomp/pull/1903),
  [#1904](https://github.com/Revivedx/SavageWindRecomp/pull/1904) by sandymac).
- **Changing the window's shape while playing:** the menus, the HUD, the picture behind the inventory and FSR 3 stay
  right ([#1849](https://github.com/Revivedx/SavageWindRecomp/issues/1849)).
- **HUD at edges:** a sandstorm's static stays on the minimap, and the strip behind the sensor's message stays with
  its text ([#1839](https://github.com/Revivedx/SavageWindRecomp/discussions/1839)).
- **FSR 3** no longer fills the picture with noise on AMD cards whose driver offers protected memory, such as the 780M
  on Linux; not confirmed on one yet ([#1885](https://github.com/Revivedx/SavageWindRecomp/issues/1885)). **FSR 4** no
  longer crashes after its picture size changes many times, as when going in and out of shops
  ([#1798](https://github.com/Revivedx/SavageWindRecomp/issues/1798)).
- **TAA:** the thin lights of distant towers stay lit while the camera stands still
  ([#1890](https://github.com/Revivedx/SavageWindRecomp/issues/1890)). Not tried on the AMD card of the report.
- **Bullet time after a swim:** the drops falling off Link no longer draw white lines across the screen
  ([#1891](https://github.com/Revivedx/SavageWindRecomp/issues/1891)).
- **"More memory for HD textures":** the texts are back on Intel Arc
  ([#1871](https://github.com/Revivedx/SavageWindRecomp/issues/1871)), and no more triangles across the sky, or meshes
  cut short, on AMD cards on Linux ([#1884](https://github.com/Revivedx/SavageWindRecomp/issues/1884)). We tested both
  by imitating those drivers, not on the cards themselves.
- **Shaders:** four of the game's shaders that failed to translate now do
  ([#1809](https://github.com/Revivedx/SavageWindRecomp/pull/1809) by ShannoonRuaaa).
- **Button icons:** changing the icon style together with the HUD button layout no longer leaves the old icons on
  screen.

### Fixes

- **Saving:** on PCs with few processor cores, a save could stay on "Saving" for good. No later save was written until
  the game was closed, and the Hyrule Compendium and the Album had no pictures
  ([#1899](https://github.com/Revivedx/SavageWindRecomp/issues/1899)). The first save of a new game no longer stops the
  achievements with an error ([SWMMPlus#34](https://github.com/Revivedx/SWMMPlus/issues/34)).
- **Intel graphics:** no crash from memory damaged while it is shared with the graphics card
  ([#1644](https://github.com/Revivedx/SavageWindRecomp/issues/1644),
  [#596](https://github.com/Revivedx/SavageWindRecomp/issues/596),
  [#619](https://github.com/Revivedx/SavageWindRecomp/issues/619),
  [#1405](https://github.com/Revivedx/SavageWindRecomp/issues/1405),
  [#1445](https://github.com/Revivedx/SavageWindRecomp/issues/1445)), and Intel graphics of 2015-2020 with 8 GB of RAM
  use only the memory the game needs ([#1554](https://github.com/Revivedx/SavageWindRecomp/issues/1554)). That last
  one isn't confirmed on such a PC yet: tell us how it goes.
- **AMD cards on Linux with 8 GB of RAM:** the game runs when its memory can't be shared with the graphics card, and
  keeps its geometry in video memory there, which is much faster
  ([#1901](https://github.com/Revivedx/SavageWindRecomp/pull/1901),
  [#1902](https://github.com/Revivedx/SavageWindRecomp/pull/1902) by Dathinel). We tested it by turning the sharing
  off on another card.
- **PCs with 8 GB of RAM and a newer graphics card:** the game starts
  ([#1697](https://github.com/Revivedx/SavageWindRecomp/issues/1697)). Tested by imitating the memory limit, not on
  such a PC.
- **Crashes:** aiming Magnesis at an object that is gone
  ([#1829](https://github.com/Revivedx/SavageWindRecomp/issues/1829)); the list of threads written to the log after a
  loading screen of 90 seconds, or sooner with `SAVAGEWIND_LOAD_WATCH`
  ([#1841](https://github.com/Revivedx/SavageWindRecomp/issues/1841)); on Linux, now and then, right after a thread
  starts ([#1865](https://github.com/Revivedx/SavageWindRecomp/pull/1865) by alejandro-kid); threads that can't start
  ([#1821](https://github.com/Revivedx/SavageWindRecomp/pull/1821),
  [#1828](https://github.com/Revivedx/SavageWindRecomp/pull/1828) by Dathinel).
- **Closing the game** with frame generation on no longer takes several seconds now and then
  ([#1872](https://github.com/Revivedx/SavageWindRecomp/pull/1872) by alejandro-kid).
- **Starting and updating:** a `pdh.dll` in the game's folder no longer keeps the program from starting
  ([#1846](https://github.com/Revivedx/SavageWindRecomp/issues/1846)); an update that mixed files of two versions is
  named before the build, with what to do ([#1823](https://github.com/Revivedx/SavageWindRecomp/issues/1823)).
- **Windows:** the game goes on when the graphics driver gives an error as the window comes back from minimized
  ([#1923](https://github.com/Revivedx/SavageWindRecomp/issues/1923)), and the desktop no longer flashes over the game
  on a PC with two graphics cards ([#1931](https://github.com/Revivedx/SavageWindRecomp/issues/1931)). Neither is
  confirmed on the PCs of the reports yet.
- **Subtitles:** with voices in another language, every page of a long line is shown again
  ([#1916](https://github.com/Revivedx/SavageWindRecomp/issues/1916)).
- **High frame rates:** arrows start to drop where they do at 30 fps
  ([#425](https://github.com/Revivedx/SavageWindRecomp/issues/425)); motion aiming has the same speed at any frame
  rate ([#1856](https://github.com/Revivedx/SavageWindRecomp/issues/1856)), and the tilt key and the gyro keys move
  the aim at 60 fps and below too; the chains of Dako Tah Shrine stay on their posts at 75 to 110 fps
  ([#1864](https://github.com/Revivedx/SavageWindRecomp/issues/1864)).
- **Controls:** Back + Start opens the menu once per press
  ([#1831](https://github.com/Revivedx/SavageWindRecomp/issues/1831); not tried on the handheld of the report); the
  Dynamic HUD no longer stays on the screen after a bow breaks
  ([#1676](https://github.com/Revivedx/SavageWindRecomp/discussions/1676)); clicks work on the quick menu's prompts
  ([#1839](https://github.com/Revivedx/SavageWindRecomp/discussions/1839)); the mouse wheel turns the pages of the
  Album and the Hyrule Compendium ([#1864](https://github.com/Revivedx/SavageWindRecomp/issues/1864)); moving the mouse
  left and right chooses the item in the quick menus with the PC mouse pointer on too, not only the wheel
  ([#1564](https://github.com/Revivedx/SavageWindRecomp/issues/1564)); the Durability
  button always shows or hides the numbers ([#1838](https://github.com/Revivedx/SavageWindRecomp/issues/1838)).
- **The game's own options** can be set in Configuration before the first game
  ([#1848](https://github.com/Revivedx/SavageWindRecomp/issues/1848)).
- **Champions' powers:** with Staged recharge on, the charges take the time they should and no longer come back in
  seconds ([#1926](https://github.com/Revivedx/SavageWindRecomp/pull/1926) by nefilbatabk-dev).
- **macOS:** the world is no longer black with "More memory for HD textures" on
  ([#1837](https://github.com/Revivedx/SavageWindRecomp/pull/1837) by kevinherzig,
  [#1832](https://github.com/Revivedx/SavageWindRecomp/issues/1832)), and Chinese reads in Savage Wind's settings on newer versions of
  macOS, not confirmed on one yet ([#1925](https://github.com/Revivedx/SavageWindRecomp/issues/1925)).
- **Overlay and benchmark:** a full second of frame times above 120 fps, and a missing graphics card reading shows as
  missing instead of zero ([#1826](https://github.com/Revivedx/SavageWindRecomp/pull/1826),
  [#1827](https://github.com/Revivedx/SavageWindRecomp/pull/1827) by Dathinel).
- **Crash report:** it names the model file the game was handling, which helps find a faulty mod
  ([SWMMPlus#33](https://github.com/Revivedx/SWMMPlus/issues/33)).
- **Mods with code:** a code mod made for version 1.6.0 of the game can run on 1.9.0, Faster Master Cycle Zero the
  first ([#1873](https://github.com/Revivedx/SavageWindRecomp/issues/1873)), and patches that add code after the end
  of the game's own work ([SWMMPlus#35](https://github.com/Revivedx/SWMMPlus/issues/35)).
- **Savage Wind Configuration** opens at the size you left it, maximized too
  ([#1933](https://github.com/Revivedx/SavageWindRecomp/issues/1933)).
- **Mirrored world:** the N on the minimap's edge goes round with the mirrored map, and Link's arrow on the big map no
  longer flips when the cursor is on it ([#1936](https://github.com/Revivedx/SavageWindRecomp/issues/1936)).
- **Map hints:** a mod that changes one kind, such as the mini-bosses, no longer turns off the others.
- **Logs:** a crash in a second thread no longer breaks up the crash report, and the log names every game code library
  tried and why it wasn't used.
- **Linux, builds from source:** a menu entry with the game's own icon
  ([#1747](https://github.com/Revivedx/SavageWindRecomp/pull/1747) by alejandro-kid).

### For contributors

- Tools and tests: a fault detector for test results, tests that run under AddressSanitizer and fixes to the
  performance routes ([#1746](https://github.com/Revivedx/SavageWindRecomp/pull/1746) by alejandro-kid); a shader
  replaced by an edited copy of its GLSL, and compute stores through video memory, off by default
  ([#1745](https://github.com/Revivedx/SavageWindRecomp/pull/1745) by alejandro-kid); the sampling profiler on Windows
  ([#1879](https://github.com/Revivedx/SavageWindRecomp/pull/1879),
  [#1880](https://github.com/Revivedx/SavageWindRecomp/pull/1880) by Katkat95); storage images told apart in shader
  reflection ([#1810](https://github.com/Revivedx/SavageWindRecomp/pull/1810)), `swbench` and frame captures
  ([#1813](https://github.com/Revivedx/SavageWindRecomp/pull/1813),
  [#1815](https://github.com/Revivedx/SavageWindRecomp/pull/1815) by ShannoonRuaaa); the motion tests on Linux
  ([#1889](https://github.com/Revivedx/SavageWindRecomp/pull/1889) by Dathinel); command records and descriptor tests
  ([#1780](https://github.com/Revivedx/SavageWindRecomp/pull/1780),
  [#1739](https://github.com/Revivedx/SavageWindRecomp/pull/1739) by Dathinel).
- RecompLauncher's file says that Play opens the game and what the PC needs
  ([#1920](https://github.com/Revivedx/SavageWindRecomp/pull/1920) by Xarishark).
- A build stops with one line when `generated/` comes from an older generator, and `SAVAGEWIND_LOG_READS` logs how
  long reads of the game's files take.
- Documentation: menu paths, assists and cheats ([#1811](https://github.com/Revivedx/SavageWindRecomp/pull/1811) by
  Dathinel); the virtual gyro and performance route guides
  ([#1747](https://github.com/Revivedx/SavageWindRecomp/pull/1747) by alejandro-kid); clearer rules for coding agents
  ([#1882](https://github.com/Revivedx/SavageWindRecomp/pull/1882)); where a mod's DLC files go
  ([SWMMPlus#25](https://github.com/Revivedx/SWMMPlus/issues/25)).

## 0.7.2 (0.7.2-beta.1) - 2026-12-21

New options from the community and from us, more speed on PC and on the Steam Deck, mods that bring their own code,
and a long list of fixes: Tilink Beats, Mirrored world, settings search, code mods and code patches, every game file
checked at setup, NVIDIA Reflex and save history. **Updating:** Savage Wind Configuration offers it in one click. On
the first start the game code is built again for this version (a few minutes); your game files, saves and settings
stay.

### Known issues (still working on them)

- **FSR 4 on AMD Radeon RX 6000 and RX 7000 is slow on Vulkan.** In AMD's own FSR sample on an RX 6800 XT at
  1440p, FSR 4 costs about 4.6 ms a frame more than FSR 3 on Vulkan, against about 1 ms on DirectX 12. The time is
  spent inside AMD's own library, and we have reported it to AMD ([FidelityFX-SDK#222](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/issues/222),
  [#1610](https://github.com/Revivedx/SavageWindRecomp/issues/1610)). On these cards FSR 3 or XeSS run faster.
- **Frame generation around the Master Cycle Zero:** while the camera circles the cycle as you ride, frame generation
  can leave ghosting around it. A fix is planned for 0.7.3; until then, frame generation off avoids it.
- **Intel integrated GPUs with 8 GB of RAM** may run out of memory
  ([#1554](https://github.com/Revivedx/SavageWindRecomp/issues/1554)). Planned for 0.7.3. With integrated graphics we
  ask for 16 GB of RAM.

### Changed

- **VSync On and Adaptive cap at the refresh rate itself**, not a little under it: on a display at a fixed rate that
  repeated a frame about once a second, a hitch every second at 59 fps
  ([#1582](https://github.com/Revivedx/SavageWindRecomp/issues/1582),
  [#1450](https://github.com/Revivedx/SavageWindRecomp/issues/1450)). `SAVAGEWIND_VSYNC_MARGIN=1` puts it under again,
  for G-SYNC and FreeSync.
- **Draw distance:** enemies, people and animals at 1.3x from Medium up, and Savage shows objects, creatures and far
  models at 1.5x, with room for every placed object in range
  ([#1556](https://github.com/Revivedx/SavageWindRecomp/issues/1556),
  [#1407](https://github.com/Revivedx/SavageWindRecomp/pull/1407) by itaskaev2).
- **Quick weapon selector:** Y sorts and X drops, as in Tears of the Kingdom, and the hints show it
  ([#1458](https://github.com/Revivedx/SavageWindRecomp/issues/1458)). Quick replace from a chest opens the chest and
  shows its item before the selector ([#1474](https://github.com/Revivedx/SavageWindRecomp/issues/1474)).
- **The mouse pointer hides while a controller is in use** and comes back when the mouse moves
  ([#1481](https://github.com/Revivedx/SavageWindRecomp/issues/1481),
  [#1614](https://github.com/Revivedx/SavageWindRecomp/issues/1614)).
- **amiibo:** Unlimited amiibo usage replaces Randomize amiibo UID. The figure keeps its own UID, so Epona, Wolf Link
  and the Great Hit count work as on the console; an old `amiibo_random_uid = 1` turns it on
  ([#1494](https://github.com/Revivedx/SavageWindRecomp/pull/1494) by Pancakse).
- **Sharper UI text:** Savage Wind's own text (F1 menu, popups) is made at the UI scale up to 1.5x instead of scaled
  up, and with Gameplay > Sharper text the game's menu text drawn apart (the map's bars, tabs, region names and hints)
  follows the window's resolution, so both stay sharp at 1440p and 4K
  ([#1316](https://github.com/Revivedx/SavageWindRecomp/issues/1316)).
- **The benchmark** can be started from the pause menu, and talks its way through Kakariko's guards
  ([#1330](https://github.com/Revivedx/SavageWindRecomp/issues/1330),
  [#1711](https://github.com/Revivedx/SavageWindRecomp/issues/1711)).
- **NUP files** stay in the nightly builds until 0.7.3, which plays the game straight from the file without a second
  copy on the disk. 0.7.2 greys that choice out and says so.

### New options

- **Tilink Beats (experimental):** a radio for the Master Cycle Zero. While riding, hold R to pick a station: Hyrule FM
  (the game's own music, from your files), YouTube Music and SheikaTunes (a playlist), both played by your own browser
  on Windows. Options > Audio > Tilink Beats; every station is off by default. Guide:
  [Tilink Beats](docs/tilink-beats.md).
- **Mirrored world** (Gameplay, off by default): the whole game flipped left to right. Sticks, mouse, motion and the
  stereo sound are swapped to match, and the HUD and menus stay readable
  ([#1459](https://github.com/Revivedx/SavageWindRecomp/pull/1459) by AceOfSpades-JFK).
- **Settings search** in the F1 menu and in Configuration: finds any option by its name, description or initials
  ("FOV"), in your menu language or English, and opens its page on it. Works with a controller through the on-screen
  keyboard ([#1719](https://github.com/Revivedx/SavageWindRecomp/discussions/1719)).
- **Gameplay:** Skip fast travel animation ([#1263](https://github.com/Revivedx/SavageWindRecomp/issues/1263)); Rain
  frequency, Thunderstorm frequency and Rain intensity from Never to Always, where the game's fixed weather still wins
  ([#1372](https://github.com/Revivedx/SavageWindRecomp/pull/1372) by machinewrapped); Save history, to keep your manual
  saves and load any of them from F1 or the game's Load screen
  ([#1465](https://github.com/Revivedx/SavageWindRecomp/pull/1465) by machinewrapped); Autosave after an achievement
  ([#1275](https://github.com/Revivedx/SavageWindRecomp/issues/1275)). All off by default.
- **Inventory:** Equip Set puts on the owned pieces of the chosen piece's set
  ([#1631](https://github.com/Revivedx/SavageWindRecomp/pull/1631)), and Show Equipment Durability gives current and
  maximum durability in the inventory and Quick Replace
  ([#1705](https://github.com/Revivedx/SavageWindRecomp/pull/1705)), by machinewrapped.
- **Video:** NVIDIA Reflex, Off / On / On + Boost
  ([#1427](https://github.com/Revivedx/SavageWindRecomp/pull/1427) by itaskaev2); Finer ambient occlusion (GTAO)
  ([#1521](https://github.com/Revivedx/SavageWindRecomp/pull/1521) by jfpaardoo) and Sun contact shadows
  ([#1431](https://github.com/Revivedx/SavageWindRecomp/pull/1431) by itaskaev2), both off by default; Bloom strength,
  0-200% ([#1643](https://github.com/Revivedx/SavageWindRecomp/pull/1643) by zarkay); Frame generation base FPS, a limit
  for the frames the game itself draws ([#1625](https://github.com/Revivedx/SavageWindRecomp/pull/1625) by jfpaardoo);
  32:9 window presets ([#1621](https://github.com/Revivedx/SavageWindRecomp/pull/1621) by jfpaardoo).
- **HUD:** Hide Master Mode emblem ([#1391](https://github.com/Revivedx/SavageWindRecomp/issues/1391)) and Hide enemy
  awareness, the ? and ! marks ([#1523](https://github.com/Revivedx/SavageWindRecomp/pull/1523) by jfpaardoo).
- **Accessibility:** wider perfect dodge and perfect guard windows, the same at any frame rate
  ([#1482](https://github.com/Revivedx/SavageWindRecomp/pull/1482) by TDforW); No enemy health regeneration for Master
  Mode ([#1429](https://github.com/Revivedx/SavageWindRecomp/issues/1429)); Korok Sensor, Koroks as a target of the
  Sheikah Sensor ([#1723](https://github.com/Revivedx/SavageWindRecomp/pull/1723) by machinewrapped).
- **Controls:** a simple page to change the buttons
  ([#1344](https://github.com/Revivedx/SavageWindRecomp/issues/1344)); Shrine stick tilt speed and Invert shrine stick
  tilt, for the motion-control shrines played with the sticks
  ([#1383](https://github.com/Revivedx/SavageWindRecomp/issues/1383)); Disable keyboard in play and Clear keyboard
  bindings ([#1515](https://github.com/Revivedx/SavageWindRecomp/pull/1515)) and Menu: previous / next sub-tab bindings
  ([#1690](https://github.com/Revivedx/SavageWindRecomp/pull/1690)), by jfpaardoo; the Active motion device behind Steam
  Input ([#1605](https://github.com/Revivedx/SavageWindRecomp/pull/1605) by AlTavares).
- **Cheats and achievements:** More map stamps, up to 99,999 instead of 100; Pause achievements when cheats are used
  ([#1626](https://github.com/Revivedx/SavageWindRecomp/pull/1626)) and the Traveler's Bridle and Saddle as the Horse
  Lover reward ([#1524](https://github.com/Revivedx/SavageWindRecomp/pull/1524)), by jfpaardoo; amiibo > Reset saved
  figure data ([#1517](https://github.com/Revivedx/SavageWindRecomp/pull/1517) by jfpaardoo).
- **F1 menu:** five options only the old Options screen had
  ([#1801](https://github.com/Revivedx/SavageWindRecomp/pull/1801) by Dathinel), and Hide enemy awareness.
- **Menus** follow the system's display language for Turkish, Hebrew and Thai when Text is Auto
  ([#1529](https://github.com/Revivedx/SavageWindRecomp/pull/1529) by YusufAlisan53).
- **Linux:** HDR10 in Gamescope sessions ([#1575](https://github.com/Revivedx/SavageWindRecomp/pull/1575) by
  illustrious-rabbit).

### Setup

- **Every game file is checked at setup** by size and CRC-32 against a table made from a clean 1.9.0 dump (no game
  data in it). Before anything is copied, setup lists every damaged, missing or foreign file together and stops
  ([#1439](https://github.com/Revivedx/SavageWindRecomp/issues/1439),
  [#1699](https://github.com/Revivedx/SavageWindRecomp/issues/1699),
  [#1702](https://github.com/Revivedx/SavageWindRecomp/issues/1702)).
- **The game files can live on another disk:** the Game files page has a place for them (`savagewind setup --to
  <folder>` too). The files are copied and checked there before the old copy is deleted, and `extracted/` keeps links
  to them for SWMM+ and older versions ([#1687](https://github.com/Revivedx/SavageWindRecomp/discussions/1687)).
- **Shader precompiling** spends half the time translating (69 to 33 s on a Ryzen 5 5600X) and its progress bar keeps
  moving ([#1502](https://github.com/Revivedx/SavageWindRecomp/issues/1502)); the box names the graphics card building
  the shaders, for laptops with two GPUs.
- **Fixed:** an `exefs` folder holding a copy of the RomFS taken for the RomFS
  ([#1594](https://github.com/Revivedx/SavageWindRecomp/issues/1594)); a `romfs` folder with the ExeFS's files in it
  ([#1767](https://github.com/Revivedx/SavageWindRecomp/issues/1767)); a compiler crash during the game code build is
  tried again ([#1718](https://github.com/Revivedx/SavageWindRecomp/issues/1718)); the Steam Deck's game code build from
  26 to 15 minutes ([#1771](https://github.com/Revivedx/SavageWindRecomp/issues/1771)); shader setup on AMD RX 6000 and
  older ([#1766](https://github.com/Revivedx/SavageWindRecomp/issues/1766),
  [#1735](https://github.com/Revivedx/SavageWindRecomp/issues/1735),
  [#1796](https://github.com/Revivedx/SavageWindRecomp/issues/1796),
  [#1797](https://github.com/Revivedx/SavageWindRecomp/issues/1797),
  [#1800](https://github.com/Revivedx/SavageWindRecomp/issues/1800)) and on Intel integrated GPUs
  ([#1502](https://github.com/Revivedx/SavageWindRecomp/issues/1502),
  [#1579](https://github.com/Revivedx/SavageWindRecomp/issues/1579),
  [#1587](https://github.com/Revivedx/SavageWindRecomp/issues/1587)).

### Mods

- **Code mods:** mods that bring their own code (`exefs/subsdk1..9`, such as Navi) work. Installed with SWMM+, their
  code is translated and built on your PC the first time, in a few seconds.
- **Code patches (.pchtxt, .ips)** for 1.9.0, and hooks a mod sets in the middle of a function, are applied as the game
  loads.
- **HD texture packs:** shrines and Divine Beasts with a big pack load instead of loading forever
  ([SWMMPlus#16](https://github.com/Revivedx/SWMMPlus/issues/16)); no blood moons asked for when model textures found
  no room ([#1762](https://github.com/Revivedx/SavageWindRecomp/issues/1762)); "More memory for HD textures" works on
  GeForce drivers before 595 ([#1748](https://github.com/Revivedx/SavageWindRecomp/issues/1748)).
- **Saves with a mod that adds game data** (1000 Item Limit) are written again
  ([SWMMPlus#22](https://github.com/Revivedx/SWMMPlus/issues/22),
  [SWMMPlus#24](https://github.com/Revivedx/SWMMPlus/issues/24)).
- **No crash at start** with a mod deployed by a mod manager (Linkle), or after turning off a mod with its own title
  pack ([SWMMPlus#20](https://github.com/Revivedx/SWMMPlus/issues/20)).

### Performance

- **Windows** (Ryzen 5 5600X + RTX 3060, 1920x1200, against the official 0.7.1): Hateno 170.7 to 199.5 fps, Korok
  Forest 187.3 to 197.4, Kakariko 184.7 to 191.2, the Great Plateau at our test's 240 fps cap on both. The profile the
  release build is optimised with was retrained for 0.7.2
  ([#1632](https://github.com/Revivedx/SavageWindRecomp/issues/1632)).
- **Steam Deck:** optimisations for the render thread, the dispatcher and the generated game code, and a Linux build
  optimised with a profile trained on a Deck ([#1285](https://github.com/Revivedx/SavageWindRecomp/pull/1285),
  [#1286](https://github.com/Revivedx/SavageWindRecomp/pull/1286),
  [#1287](https://github.com/Revivedx/SavageWindRecomp/pull/1287),
  [#1288](https://github.com/Revivedx/SavageWindRecomp/pull/1288),
  [#1601](https://github.com/Revivedx/SavageWindRecomp/pull/1601) by FanDoster). Deck LCD at 150% render scale and a
  60 fps cap: Hyrule Castle 47-48 to 59.6 fps, Kakariko 55-58 to 59.9.
- **Smoother play:** fewer drops when a dialogue or an event opens or the camera turns
  ([#1595](https://github.com/Revivedx/SavageWindRecomp/issues/1595)); no stops while a file is read from a hard drive
  ([#1580](https://github.com/Revivedx/SavageWindRecomp/issues/1580)); no Steam Deck stutter when the trackpad or gyro
  camera and the buttons are used together ([#1744](https://github.com/Revivedx/SavageWindRecomp/issues/1744)); 60 fps
  on the Deck with VSync Off no longer drops a picture every few seconds
  ([#1588](https://github.com/Revivedx/SavageWindRecomp/issues/1588)); FSR keeps its context through item-get events on
  ultrawide instead of stalling ([#1595](https://github.com/Revivedx/SavageWindRecomp/issues/1595)); the 30 fps limit
  follows frame drops faster ([#1764](https://github.com/Revivedx/SavageWindRecomp/issues/1764)).
- **Intel integrated GPUs** read the game's memory in 32 bits in shaders
  ([#1579](https://github.com/Revivedx/SavageWindRecomp/issues/1579)); **macOS and Mali** use the pipeline seed, so a
  fresh install's first walk no longer waits on pipelines
  ([#1349](https://github.com/Revivedx/SavageWindRecomp/pull/1349) by devall96).
- **Little video memory:** a texture that doesn't fit goes to system memory instead of ending the game
  ([#1592](https://github.com/Revivedx/SavageWindRecomp/issues/1592)).

### Wider and taller screens

- **32:9:** TAA, FSR 3, DLSS and XeSS get the world camera again, so the picture no longer crawls
  ([#1244](https://github.com/Revivedx/SavageWindRecomp/issues/1244)).
- **16:10 and 4:3:** no marker, map, album and pause page flicker, and the shop list and the map's last zoom fit
  ([#1551](https://github.com/Revivedx/SavageWindRecomp/issues/1551)). The Camera rune's album, map and inventory fill
  the window, and the quick menus have no box of other background at their right end
  ([#1551](https://github.com/Revivedx/SavageWindRecomp/issues/1551)).
- **Ultrawide:** the runes, album and compendium end where the map does
  ([#1707](https://github.com/Revivedx/SavageWindRecomp/issues/1707)); speech bubbles stay over their speaker
  ([#1479](https://github.com/Revivedx/SavageWindRecomp/issues/1479)); the scope stays 16:9 with frame generation
  ([#1572](https://github.com/Revivedx/SavageWindRecomp/issues/1572)).
- **HUD at edges:** shop screens stay whole ([#1552](https://github.com/Revivedx/SavageWindRecomp/issues/1552)), and
  the horse's spurs stay together ([#1585](https://github.com/Revivedx/SavageWindRecomp/issues/1585)).
- **Stamina wheel:** its ring no longer goes missing at random
  ([#1731](https://github.com/Revivedx/SavageWindRecomp/issues/1731)), and no line down it with Sharper text
  ([#1695](https://github.com/Revivedx/SavageWindRecomp/issues/1695)).
- **The scope and the Camera rune** turn smoothly at 60 fps and above
  ([#1726](https://github.com/Revivedx/SavageWindRecomp/issues/1726)).

### Graphics

- **Terrain:** no squares of the previous place's sand in the desert
  ([#1470](https://github.com/Revivedx/SavageWindRecomp/issues/1470)), and no dark sand without grass after loading a
  save ([#1574](https://github.com/Revivedx/SavageWindRecomp/issues/1574)).
- **Sword hit effects** (sneak strikes, flurry rushes) are whole again instead of broken into dashes
  ([#1574](https://github.com/Revivedx/SavageWindRecomp/issues/1574)).
- **Fine, far detail:** render scale over 100% is averaged over each window pixel, and sharpening without TAA no longer
  makes far tower lattices flicker as dots ([#1720](https://github.com/Revivedx/SavageWindRecomp/issues/1720)).
- **Water reflections:** thin far lights (a tower's glow) show as a faint tint instead of popping in and out, and the
  reflections fade at the same speed at any frame rate
  ([#1765](https://github.com/Revivedx/SavageWindRecomp/issues/1765)).
- **Frame generation (FSR 3):** Link no longer steps back and forth in generated frames, and the game's frames and the
  generated ones get even time on screen. Still trees no longer take another tree's motion
  ([#1785](https://github.com/Revivedx/SavageWindRecomp/issues/1785)).
- **Ray tracing:** the device lost in shrines ([#1586](https://github.com/Revivedx/SavageWindRecomp/issues/1586),
  [#1686](https://github.com/Revivedx/SavageWindRecomp/issues/1686)).
- **Upscalers:** FSR 3's luma and shading-change passes do their work, and FSR 3 runs on AMD's driver for older cards
  ([#1611](https://github.com/Revivedx/SavageWindRecomp/issues/1611)); XeSS no longer destroys what the GPU still uses,
  and FSR 3 takes over if it fails ([#1763](https://github.com/Revivedx/SavageWindRecomp/issues/1763)); a failed FSR
  allocation no longer loses the device ([#1749](https://github.com/Revivedx/SavageWindRecomp/issues/1749)); AMD's FSR
  API path ([#1798](https://github.com/Revivedx/SavageWindRecomp/issues/1798)).
- **Intel:** footprints no longer black ([#1066](https://github.com/Revivedx/SavageWindRecomp/issues/1066)).
- **Button icons:** no line under the dim A and B and no faint box around them
  ([#1598](https://github.com/Revivedx/SavageWindRecomp/issues/1598),
  [#1640](https://github.com/Revivedx/SavageWindRecomp/pull/1640) by Dathinel); the Controls page's drawings mark the
  right buttons, and the Xbox controller looks like one
  ([#1651](https://github.com/Revivedx/SavageWindRecomp/issues/1651),
  [#1650](https://github.com/Revivedx/SavageWindRecomp/issues/1650)).

### Fixes

- **Crashes:** a buffer bound outside the game's memory with FSR, DLSS or TAA, after fast travel
  ([#1709](https://github.com/Revivedx/SavageWindRecomp/issues/1709)); Intel graphics short of memory
  ([#1644](https://github.com/Revivedx/SavageWindRecomp/issues/1644)); Intel HD and UHD 6th to 10th gen as a new game
  starts ([#1554](https://github.com/Revivedx/SavageWindRecomp/issues/1554),
  [#1768](https://github.com/Revivedx/SavageWindRecomp/issues/1768)); Intel's pipeline cache
  ([#1502](https://github.com/Revivedx/SavageWindRecomp/issues/1502),
  [#1587](https://github.com/Revivedx/SavageWindRecomp/issues/1587)); the Vulkan queue during menu uploads
  ([#1736](https://github.com/Revivedx/SavageWindRecomp/issues/1736)); quitting with DLSS on Linux, and through Steam's
  shader layer ([#1589](https://github.com/Revivedx/SavageWindRecomp/issues/1589),
  [#1808](https://github.com/Revivedx/SavageWindRecomp/issues/1808)); threads that can't start
  ([#1738](https://github.com/Revivedx/SavageWindRecomp/pull/1738),
  [#1774](https://github.com/Revivedx/SavageWindRecomp/pull/1774),
  [#1776](https://github.com/Revivedx/SavageWindRecomp/pull/1776),
  [#1777](https://github.com/Revivedx/SavageWindRecomp/pull/1777),
  [#1775](https://github.com/Revivedx/SavageWindRecomp/pull/1775) by Dathinel).
- **Gameplay:** D-pad as left stick no longer walks Link while Magnesis holds an object
  ([#1581](https://github.com/Revivedx/SavageWindRecomp/issues/1581)); quick replace takes the chosen weapon, swaps
  back and lets go of a weapon a chest just gave ([#1638](https://github.com/Revivedx/SavageWindRecomp/issues/1638)),
  and works from chests above 165 fps ([#425](https://github.com/Revivedx/SavageWindRecomp/issues/425)); the game's own
  options set in F1 stay after loading a save ([#1652](https://github.com/Revivedx/SavageWindRecomp/issues/1652)); the
  whole Master Mode emblem hides ([#1606](https://github.com/Revivedx/SavageWindRecomp/issues/1606)); achievement
  progress notices show with no overlay open ([#1654](https://github.com/Revivedx/SavageWindRecomp/issues/1654)); the
  benchmark's result cards fit ([#1591](https://github.com/Revivedx/SavageWindRecomp/issues/1591)); durability numbers
  not drawn over the Equip / Drop / Cancel window ([#1732](https://github.com/Revivedx/SavageWindRecomp/issues/1732)).
- **Controls and motion:** Sprint on L3 no longer crouches before running
  ([#1468](https://github.com/Revivedx/SavageWindRecomp/issues/1468)); no tilt drift in fast motion-aim turns
  ([#1646](https://github.com/Revivedx/SavageWindRecomp/issues/1646)); the shrine apparatus keeps the gyroscope
  ([#1685](https://github.com/Revivedx/SavageWindRecomp/issues/1685)); gyro aim with a stick dead zone of 0, and small
  right-stick tilts aim the bow and the scope again
  ([#1712](https://github.com/Revivedx/SavageWindRecomp/issues/1712),
  [#1772](https://github.com/Revivedx/SavageWindRecomp/issues/1772)); a DualSense over a stalling Bluetooth link keeps
  its gyro; a chosen controller's button icons stay whatever device is used
  ([#1770](https://github.com/Revivedx/SavageWindRecomp/issues/1770)); prompts with mod fonts no longer overlap
  ([#1799](https://github.com/Revivedx/SavageWindRecomp/issues/1799)); the mouse pointer with slow mice, held keys and
  the game's menus under Savage Wind's ([#1614](https://github.com/Revivedx/SavageWindRecomp/issues/1614),
  [#1691](https://github.com/Revivedx/SavageWindRecomp/issues/1691),
  [#1710](https://github.com/Revivedx/SavageWindRecomp/issues/1710)); controllers where DirectInput doesn't start
  ([#1615](https://github.com/Revivedx/SavageWindRecomp/issues/1615)); the Steam Controller 2026's gyro
  ([#1788](https://github.com/Revivedx/SavageWindRecomp/pull/1788) by SystemHunterD).
- **Windows:** the right monitor's HDR profile ([#1645](https://github.com/Revivedx/SavageWindRecomp/issues/1645)).
  **Frame generation** isn't turned off by low fps measured at start or in menus
  ([#1778](https://github.com/Revivedx/SavageWindRecomp/pull/1778) by Dathinel).
- **Updates:** a nightly installed by RecompLauncher checks for updates again
  ([#1598](https://github.com/Revivedx/SavageWindRecomp/issues/1598)); nightly notes list every change since the last
  release ([#1706](https://github.com/Revivedx/SavageWindRecomp/discussions/1706)); the macOS disk image's checksum
  names the file GitHub serves ([#1727](https://github.com/Revivedx/SavageWindRecomp/pull/1727) by devall96).
- **Configuration:** the busy overlay blocks the page under it
  ([#1562](https://github.com/Revivedx/SavageWindRecomp/pull/1562) by ryan-weil); the Linux AppImage build on SELinux
  hosts ([#1576](https://github.com/Revivedx/SavageWindRecomp/pull/1576) by illustrious-rabbit).
- **Logs and reports:** a `[perf]` line every 10 s with GPU and CPU load, clocks, temperatures, memory and the frame
  time split ([#1803](https://github.com/Revivedx/SavageWindRecomp/issues/1803)); every Windows graphics adapter, with a
  hint when a card is hidden from Vulkan ([#1806](https://github.com/Revivedx/SavageWindRecomp/issues/1806)); the
  overlay's GPU readings and video memory without NVML
  ([#1642](https://github.com/Revivedx/SavageWindRecomp/pull/1642),
  [#1622](https://github.com/Revivedx/SavageWindRecomp/pull/1622)), one fatal error per process
  ([#1628](https://github.com/Revivedx/SavageWindRecomp/pull/1628)) and an optional game file check in the crash report
  ([#1641](https://github.com/Revivedx/SavageWindRecomp/pull/1641)), by Dathinel.

### For contributors

- `exec.c` split into `exec_desc.c` and `exec_memory.c`
  ([#1214](https://github.com/Revivedx/SavageWindRecomp/pull/1214),
  [#1216](https://github.com/Revivedx/SavageWindRecomp/pull/1216) by igeligel); tests and tools that build and pass
  again, Linux included ([#1647](https://github.com/Revivedx/SavageWindRecomp/pull/1647),
  [#1653](https://github.com/Revivedx/SavageWindRecomp/pull/1653),
  [#1684](https://github.com/Revivedx/SavageWindRecomp/pull/1684),
  [#1688](https://github.com/Revivedx/SavageWindRecomp/pull/1688),
  [#1689](https://github.com/Revivedx/SavageWindRecomp/pull/1689) by alejandro-kid;
  [#1633](https://github.com/Revivedx/SavageWindRecomp/pull/1633) by machinewrapped;
  [#1629](https://github.com/Revivedx/SavageWindRecomp/pull/1629),
  [#1779](https://github.com/Revivedx/SavageWindRecomp/pull/1779),
  [#1781](https://github.com/Revivedx/SavageWindRecomp/pull/1781),
  [#1740](https://github.com/Revivedx/SavageWindRecomp/pull/1740),
  [#1741](https://github.com/Revivedx/SavageWindRecomp/pull/1741),
  [#1742](https://github.com/Revivedx/SavageWindRecomp/pull/1742),
  [#1743](https://github.com/Revivedx/SavageWindRecomp/pull/1743) by Dathinel); FAQ and Status updates
  ([#1635](https://github.com/Revivedx/SavageWindRecomp/pull/1635),
  [#1636](https://github.com/Revivedx/SavageWindRecomp/pull/1636),
  [#1637](https://github.com/Revivedx/SavageWindRecomp/pull/1637),
  [#1639](https://github.com/Revivedx/SavageWindRecomp/pull/1639),
  [#1792](https://github.com/Revivedx/SavageWindRecomp/pull/1792),
  [#1793](https://github.com/Revivedx/SavageWindRecomp/pull/1793),
  [#1794](https://github.com/Revivedx/SavageWindRecomp/pull/1794) by Dathinel).
- Enhancement requests and questions now go to Discussions; issues are for bugs.

## 0.7.1 (0.7.1-beta.1) - 2026-12-09

Beta 1's fixes and the community's options: ray tracing on AMD, wider and taller screens, the Divine Beasts' map on
ultrawide, Linux, Intel graphics, both DLC set up one at a time, and nightly builds. **Updating:** Savage Wind
Configuration offers it in one click. On the first start the game code is built again for this version (a few minutes);
your game files, saves and settings stay.

### Known issues (still working on them)

- **Intel integrated GPUs (UHD / Iris Xe):** the game could crash while building shaders during setup or at start
  ([#1502](https://github.com/Revivedx/SavageWindRecomp/issues/1502)). 0.7.1 builds them one at a time on Intel's
  integrated GPUs, which should get it through, but no tester has confirmed it yet. If it still crashes, please attach
  your `savagewind.log` to #1502.

### Changed

- **Video > Fixed high LOD is gone.** At its range the game left nearby rocks, houses and placed objects out, and it
  crashed the Final Trial ([#1395](https://github.com/Revivedx/SavageWindRecomp/issues/1395),
  [#1311](https://github.com/Revivedx/SavageWindRecomp/issues/1311),
  [#1362](https://github.com/Revivedx/SavageWindRecomp/issues/1362)). The Savage presets no longer turn it on, and a
  setting kept from Beta 1 is ignored. Draw distance Savage keeps characters and objects at High's 1.15, with the grass
  still further.
- **Achievements and their rewards are off by default**, and turned off once for everyone who had them on: Options >
  Gameplay > Achievements turns them on.
- **Ray tracing is chosen on the start screen.** It only took effect from the next start, so the first launch ran at
  full speed and the second at about half ([#1363](https://github.com/Revivedx/SavageWindRecomp/issues/1363)). Now PLAY
  restarts the game when the ray tracing rows change. In game those rows are greyed, and the Graphics preset list holds
  only the presets of the kind the game started with. The start screen says what ray tracing costs, and a game started
  with it says how to turn it off.
- **Draw distance Potato** brings only the scenery nearer: people and enemies keep the game's own distance, so enemies
  at the edge no longer stand still and take hits ([#1361](https://github.com/Revivedx/SavageWindRecomp/issues/1361)),
  and Riju is on her lookout again ([#1516](https://github.com/Revivedx/SavageWindRecomp/issues/1516),
  [#1519](https://github.com/Revivedx/SavageWindRecomp/issues/1519)).
- **Updates:** Configuration > General > Updates picks Stable or **Nightly**. Every change that reaches the `test`
  branch is built and signed as a rolling nightly pre-release, for testing fixes before a release.

### New options

- **Better controllers** at the top of Controls on the start screen: Proofeek's Ultimate Xbox UI and Ultimate PS5 UI
  installed or removed in one click through SWMM+, which downloads each pack from its author's page and converts it on
  your PC. Nothing of the packs is included. The pack's button icons follow your bindings in the pause menu and prompts,
  and its own controller page replaces the Switch one.
- **Controls:** Simple or Advanced button remapping ([#1435](https://github.com/Revivedx/SavageWindRecomp/pull/1435)),
  right stick rotation in 90° steps ([#1434](https://github.com/Revivedx/SavageWindRecomp/pull/1434)), the Guide button
  opening the menu (on by default, [#1433](https://github.com/Revivedx/SavageWindRecomp/pull/1433)), Xbox confirm and
  back in Savage Wind's menus ([#1413](https://github.com/Revivedx/SavageWindRecomp/pull/1413)), the custom cursor (on
  by default, [#1376](https://github.com/Revivedx/SavageWindRecomp/pull/1376)), the stick dead zone sliders back in
  Controls ([#1377](https://github.com/Revivedx/SavageWindRecomp/pull/1377)), and Allow Controller in background keeps
  the pad playing while the window is unfocused ([#1339](https://github.com/Revivedx/SavageWindRecomp/pull/1339)), by
  jfpaardoo, adriaespii and llitz.
- **Achievements:** popup styles and progress popups ([#1417](https://github.com/Revivedx/SavageWindRecomp/pull/1417)),
  rewards claimed by hand ([#1416](https://github.com/Revivedx/SavageWindRecomp/pull/1416)), and a switch of their own
  for the rewards ([#1364](https://github.com/Revivedx/SavageWindRecomp/pull/1364)), by jfpaardoo and jrmoore.
- **Gameplay:** total play time in Saves and on F1 > Gameplay
  ([#1436](https://github.com/Revivedx/SavageWindRecomp/pull/1436)); quick inventory replacement split into chests and
  ground ([#1412](https://github.com/Revivedx/SavageWindRecomp/pull/1412)) and the map hints into Koroks and shrines
  ([#1411](https://github.com/Revivedx/SavageWindRecomp/pull/1411)), by jfpaardoo; **80 fps** in Frame rate
  ([#1331](https://github.com/Revivedx/SavageWindRecomp/pull/1331) by Dathinel); Fast and Instant text speed work again
  ([#1234](https://github.com/Revivedx/SavageWindRecomp/pull/1234) by machinewrapped).
- **Cheats:** runes without cooldown ([#1225](https://github.com/Revivedx/SavageWindRecomp/pull/1225),
  [#1348](https://github.com/Revivedx/SavageWindRecomp/pull/1348)), enemy health numbers without the Champion's Tunic
  ([#1298](https://github.com/Revivedx/SavageWindRecomp/pull/1298)) and every cooked dish a great success
  ([#1342](https://github.com/Revivedx/SavageWindRecomp/pull/1342)), by ashe27 and devall96.
- **Video:** a transparent graphics menu ([#1414](https://github.com/Revivedx/SavageWindRecomp/pull/1414) by jfpaardoo).
- **Menus in Turkish** ([#1396](https://github.com/Revivedx/SavageWindRecomp/pull/1396) by YusufAlisan53), and Russian
  menus in the game's own terms ([#1430](https://github.com/Revivedx/SavageWindRecomp/pull/1430) by itaskaev2).
- **Configuration:** main actions as buttons, Set up game files and Add to Steam pinned under the rows
  ([#1252](https://github.com/Revivedx/SavageWindRecomp/pull/1252) by conongnang), Use old UI, and Video and Gameplay in
  folding sections with the preset and the video memory estimate above them.
- **Linux:** NVIDIA DLSS, Wayland HDR10 and a NixOS package
  ([#1191](https://github.com/Revivedx/SavageWindRecomp/pull/1191) by Supersonic2510); FSR 4 on AMD Radeon when
  `amd_fidelityfx_upscaler_vk.so` is already next to Savage Wind or in its data folder
  ([#1218](https://github.com/Revivedx/SavageWindRecomp/pull/1218) by Boy0000; we neither ship nor download it).

### Wider and taller screens

- **The Divine Beasts' hologram** by the minimap and on their 3D map are no longer squeezed on ultrawide windows, and
  the world map's stamps are cut at its frame instead of drawn on the side bars
  ([#1552](https://github.com/Revivedx/SavageWindRecomp/issues/1552)).
- **Map and fast travel** on ultrawide: the map no longer squeezes while it zooms, place names fade without a stretched
  copy, and no squeezed frame around fast travel ([#1243](https://github.com/Revivedx/SavageWindRecomp/issues/1243)).
- **The pause menu** keeps its blurred background after the map
  ([#1551](https://github.com/Revivedx/SavageWindRecomp/issues/1551)); on 16:10 and 4:3 its pages, frames and panels
  reach the window's edges, and the System page keeps its corners on ultrawide.
- **The stamina wheel** keeps its rings together over Link, and the extra wheels by the hearts stay beside them, with
  HUD at edges and Wide view ([#1479](https://github.com/Revivedx/SavageWindRecomp/issues/1479),
  [#1552](https://github.com/Revivedx/SavageWindRecomp/issues/1552)).
- **Speech bubbles** and their text stay on their speaker at 21:9 and 32:9
  ([#1479](https://github.com/Revivedx/SavageWindRecomp/issues/1479)); action prompts, the riding controls row, the
  resting clock and the Master Cycle Zero's fuel gauge stay together with HUD at edges
  ([#1355](https://github.com/Revivedx/SavageWindRecomp/issues/1355),
  [#1552](https://github.com/Revivedx/SavageWindRecomp/issues/1552)).
- **The scope and the Camera rune** at 16:9 with bars, and Camera rune pictures keep their shape
  ([#1355](https://github.com/Revivedx/SavageWindRecomp/issues/1355),
  [#1251](https://github.com/Revivedx/SavageWindRecomp/issues/1251),
  [#1563](https://github.com/Revivedx/SavageWindRecomp/issues/1563)); the rune wheel's background no longer shows the
  scene stretched with the HUD twice ([#1305](https://github.com/Revivedx/SavageWindRecomp/issues/1305)).
- **Grass near Link** no longer appears and vanishes as the camera turns on 32:9
  ([#1537](https://github.com/Revivedx/SavageWindRecomp/issues/1537)). Minimap stamps keep their place on any window
  shape and HUD size ([#1423](https://github.com/Revivedx/SavageWindRecomp/pull/1423) by bahcooper).

### Graphics

- **Ray tracing on AMD:** GPU faults and device lost right after loading a save
  ([#1262](https://github.com/Revivedx/SavageWindRecomp/issues/1262),
  [#1277](https://github.com/Revivedx/SavageWindRecomp/issues/1277),
  [#1290](https://github.com/Revivedx/SavageWindRecomp/issues/1290),
  [#1291](https://github.com/Revivedx/SavageWindRecomp/issues/1291)), and the flashes of the game's own shadows when its
  mesh table filled up at high frame rates or draw distances
  ([#1338](https://github.com/Revivedx/SavageWindRecomp/issues/1338)). Thanks to unleed-l for the tests. Dry wood, stone
  and ground keep their soft reflection ([#1244](https://github.com/Revivedx/SavageWindRecomp/issues/1244)), and a
  character's shadow reaches its feet ([#1240](https://github.com/Revivedx/SavageWindRecomp/issues/1240)).
- **Shadows:** no grid of dots over large shadows, and no sunlit slopes in shadow
  ([#1246](https://github.com/Revivedx/SavageWindRecomp/issues/1246),
  [#1282](https://github.com/Revivedx/SavageWindRecomp/issues/1282)).
- **Rain:** no white specks on wet stone with Texture sharpness and anisotropic filtering, and no ripples crawling over
  wet planks ([#1335](https://github.com/Revivedx/SavageWindRecomp/issues/1335)). Link's lighting no longer changes with
  the camera ([#1357](https://github.com/Revivedx/SavageWindRecomp/issues/1357)).
- **Trees close by after a load** are drawn whole at once
  ([#1369](https://github.com/Revivedx/SavageWindRecomp/issues/1369)); hit effects no longer flash across the sky for a
  frame ([#1346](https://github.com/Revivedx/SavageWindRecomp/issues/1346)); brighter stars
  ([#1457](https://github.com/Revivedx/SavageWindRecomp/issues/1457)); no white water after cutscenes
  ([#1476](https://github.com/Revivedx/SavageWindRecomp/issues/1476)); partial hearts without a seam
  ([#1317](https://github.com/Revivedx/SavageWindRecomp/issues/1317)).
- **Intel:** beach sand, pinwheels and waterfalls on Intel's Windows driver
  ([#1307](https://github.com/Revivedx/SavageWindRecomp/issues/1307)); no orange seams on the A770
  ([#1421](https://github.com/Revivedx/SavageWindRecomp/issues/1421)); Arc and Core Ultra graphics on Linux at full
  speed instead of 1-2 fps ([#1375](https://github.com/Revivedx/SavageWindRecomp/issues/1375)); integrated graphics no
  longer lose frames to extra scene copies ([#1489](https://github.com/Revivedx/SavageWindRecomp/issues/1489)); a crash
  in `igvk64.dll` on Intel UHD while preparing shaders
  ([#1502](https://github.com/Revivedx/SavageWindRecomp/issues/1502),
  [#589](https://github.com/Revivedx/SavageWindRecomp/issues/589)).
- **AMD Polaris (RX 570/580):** no dark patches for footprints in snow, no ghost of the bank over water
  ([#1398](https://github.com/Revivedx/SavageWindRecomp/issues/1398)).
- **Linux:** the game's models read from video memory on dedicated GPUs, as on Windows
  ([#1327](https://github.com/Revivedx/SavageWindRecomp/issues/1327)).
- **DLSS:** no FSR 1 frames when the game lowers its resolution
  ([#1346](https://github.com/Revivedx/SavageWindRecomp/issues/1346)), and safer remakes
  ([#1471](https://github.com/Revivedx/SavageWindRecomp/issues/1471)).

### Fixes

- **Setup:** the second DLC chosen on its own no longer replaces the first
  ([#1565](https://github.com/Revivedx/SavageWindRecomp/issues/1565)); after a graphics driver crash during setup, the
  pipeline it died in is left out next time and setup no longer loops
  ([#1307](https://github.com/Revivedx/SavageWindRecomp/issues/1307),
  [#1554](https://github.com/Revivedx/SavageWindRecomp/issues/1554)); the pipelines are prepared again after an update,
  so the first start no longer dips at the "You got" box
  ([#1510](https://github.com/Revivedx/SavageWindRecomp/issues/1510)).
- **Crashes and freezes:** the Final Trial ([#1362](https://github.com/Revivedx/SavageWindRecomp/issues/1362)); mod
  armour with a missing texture (Zelda's Ballad, Linkle); Quit to Start Screen with the HDPacks.com v1.1 pack
  ([#1531](https://github.com/Revivedx/SavageWindRecomp/issues/1531)); a freeze when a load took over 90 s
  ([#1514](https://github.com/Revivedx/SavageWindRecomp/issues/1514)); shrines loading forever after their mods were
  removed ([#1547](https://github.com/Revivedx/SavageWindRecomp/issues/1547)); a freeze after hours with a texture pack
  on Linux ([#1538](https://github.com/Revivedx/SavageWindRecomp/issues/1538)); scrolling the old options screen
  ([#1299](https://github.com/Revivedx/SavageWindRecomp/issues/1299)); closing the window with MangoHud
  ([#1353](https://github.com/Revivedx/SavageWindRecomp/pull/1353) by llitz).
- **Gameplay:** Master Mode's New Game starts a game again
  ([#1259](https://github.com/Revivedx/SavageWindRecomp/issues/1259)); every Korok seed found for the collectible hints
  ([#1248](https://github.com/Revivedx/SavageWindRecomp/issues/1248),
  [#1292](https://github.com/Revivedx/SavageWindRecomp/issues/1292),
  [#1478](https://github.com/Revivedx/SavageWindRecomp/issues/1478)); Stamina drain below 100 % exhausts Link again
  ([#1530](https://github.com/Revivedx/SavageWindRecomp/issues/1530)); the item pickup multiplier counts plants, fish
  and caught things ([#1278](https://github.com/Revivedx/SavageWindRecomp/issues/1278)); the Sheikah Slate camera
  recognises things with Lens flare off ([#1397](https://github.com/Revivedx/SavageWindRecomp/issues/1397)); Kay Noh's
  metal balls no longer jump out of the water after a pause with frame generation
  ([#425](https://github.com/Revivedx/SavageWindRecomp/issues/425)); the benchmark leaves your autosaves, camera and
  health alone ([#1330](https://github.com/Revivedx/SavageWindRecomp/issues/1330),
  [#1410](https://github.com/Revivedx/SavageWindRecomp/pull/1410) by jfpaardoo); Korok pinwheels
  ([#1245](https://github.com/Revivedx/SavageWindRecomp/pull/1245) by bahcooper).
- **Achievement rewards** follow your save, aren't given again each session and appear in their chests
  ([#1272](https://github.com/Revivedx/SavageWindRecomp/issues/1272),
  [#1323](https://github.com/Revivedx/SavageWindRecomp/issues/1323),
  [#1336](https://github.com/Revivedx/SavageWindRecomp/issues/1336)).
- **Controls:** Toggle sprint follows Sprint wherever it's bound
  ([#1251](https://github.com/Revivedx/SavageWindRecomp/issues/1251)); Sprint on L3 no longer jumps with Swap jump and
  cancel, and puts the weapon away instead of crouching
  ([#1468](https://github.com/Revivedx/SavageWindRecomp/issues/1468)); the developer console's frame recording moved to
  Ctrl+F12, off Steam's screenshot key ([#1468](https://github.com/Revivedx/SavageWindRecomp/issues/1468)); bindings
  follow the game's Swap jump and cancel ([#1492](https://github.com/Revivedx/SavageWindRecomp/issues/1492)); slow
  aiming with the mouse ([#1256](https://github.com/Revivedx/SavageWindRecomp/issues/1256)); the console opens on its
  own keys only ([#1402](https://github.com/Revivedx/SavageWindRecomp/issues/1402)); right stick rebounds in menus
  ([#1235](https://github.com/Revivedx/SavageWindRecomp/pull/1235)) and the Controls page's rows
  ([#1221](https://github.com/Revivedx/SavageWindRecomp/pull/1221)) by machinewrapped.
- **Controllers and motion:** controllers behind Steam Input keep their gyro
  ([#1406](https://github.com/Revivedx/SavageWindRecomp/issues/1406),
  [#1289](https://github.com/Revivedx/SavageWindRecomp/pull/1289) by FanDoster); a Steam Controller 2026 whose sensors
  never streamed ([#1273](https://github.com/Revivedx/SavageWindRecomp/pull/1273) by llitz); a Switch Pro Controller
  whose aim drifted diagonally ([#1365](https://github.com/Revivedx/SavageWindRecomp/issues/1365)); Motion source saved
  again ([#1501](https://github.com/Revivedx/SavageWindRecomp/issues/1501)); 8BitDo controllers get Xbox icons
  ([#1297](https://github.com/Revivedx/SavageWindRecomp/issues/1297)); the Flydigi Vader 5 Pro rumbles on Linux
  ([#1555](https://github.com/Revivedx/SavageWindRecomp/issues/1555)).
- **Text:** Chinese, Japanese and Korean letters no longer overlap
  ([#1264](https://github.com/Revivedx/SavageWindRecomp/pull/1264),
  [#1343](https://github.com/Revivedx/SavageWindRecomp/pull/1343) by Pototoooo); opening a menu with Sharper text no
  longer stalls a frame ([#1350](https://github.com/Revivedx/SavageWindRecomp/pull/1350) by devall96); Discord shows
  place names in your game's language ([#1328](https://github.com/Revivedx/SavageWindRecomp/issues/1328)); Linux finds a
  system font through fontconfig ([#1443](https://github.com/Revivedx/SavageWindRecomp/issues/1443)).
- **macOS:** RecompLauncher sets up the Mac build ([#1265](https://github.com/Revivedx/SavageWindRecomp/pull/1265) by
  devall96); frame generation is off, where it ran at about 2 fps
  ([#1432](https://github.com/Revivedx/SavageWindRecomp/issues/1432)).
- **Logs:** `savagewind.log` stops at 256 MB ([#1533](https://github.com/Revivedx/SavageWindRecomp/issues/1533)), and
  says who closed the game and where start stopped ([#1271](https://github.com/Revivedx/SavageWindRecomp/issues/1271),
  [#1281](https://github.com/Revivedx/SavageWindRecomp/issues/1281)).

## Beta 1 (0.7.0-beta.1) - 2026-11-27

The first beta: faster and lighter on memory, mods, achievements with rewards, every setting in one menu, Intel XeSS,
and many fixes and options from the community. **Updating:** Savage Wind Configuration offers it in one click. On the
first start the game code is built again for this version (a few minutes); your game files, saves and settings stay.

### Highlights

- **Faster.** At 1080p with the Original preset (RTX 3060, Ryzen 5 5600X) the test routes went from the Great Plateau
  142, Hyrule Castle 135, Rito Village 108 and Hateno 153 fps to 182, 162, 133 and 181 over the Beta 1 performance
  work: the runtime's profile-guided build trained again on Beta 1's code, the CPU option mask for the render thread
  ([#989](https://github.com/Revivedx/SavageWindRecomp/pull/989) by Fayberr), faster constant buffer copies and vertex
  binds, and an upload counter that no longer drains the copies. The game code is now built with `-O2` (the game's own
  code does 6 to 8 % less work; 2 to 4 % more fps where it weighs). Achievements no longer cause a hitch every half
  second.
- **Mods:** Settings > Mods in Savage Wind Configuration: mod folders in `mods/` next to Savage Wind, each on or off,
  in a load order where the higher one wins a file both change, with their conflicts shown (by CozyM3dia). Mods that
  [SWMM+](https://github.com/Revivedx/SWMMPlus) deploys load too, Configuration can install SWMM+, and the log and the
  title screen name the mods a run loads. A bug a mod causes goes to SWMM+'s issues.
- **Achievements** ([#236](https://github.com/Revivedx/SavageWindRecomp/pull/236) by byluki): 85 achievements read from
  your save as you play, in F1 > Achievements, with a notice when one unlocks, in every menu language. Many give a
  reward: the items only amiibo figures drop, once per playthrough, in a chest in front of Link when the pouch is
  full. Nothing of a figure is included. The Legendary Shield gives the Hero's Shield
  ([#1205](https://github.com/Revivedx/SavageWindRecomp/pull/1205) by jfpaardoo).
- **A new look:** Savage Wind Configuration and the F1 menu in SWMM+'s style, with the game's Options opening the F1
  menu (below).
- **Intel XeSS** in Video > Upscaler, Native mode included. Like DLSS, its library is downloaded on your PC, where an
  Intel graphics card is. **DLSS DLAA** (by Quorthon13), and the render scale goes up to 100% with every upscaler.
- **macOS on Apple Silicon** runs on the Vulkan renderer through MoltenVK (by devall96, tested on an M4 at 60 fps). We
  don't test macOS ourselves.

### Gameplay, controls and accessibility

- **Assists for every player** on F1 > Gameplay > Accessibility: God mode, Health regeneration
  ([#1193](https://github.com/Revivedx/SavageWindRecomp/pull/1193) by jfpaardoo), No fall damage
  ([#1198](https://github.com/Revivedx/SavageWindRecomp/pull/1198) by rydof), Link health on screen
  ([#1194](https://github.com/Revivedx/SavageWindRecomp/pull/1194) by jfpaardoo), damage taken and dealt, Infinite
  stamina, Stamina drain from 25 to 400 % ([#968](https://github.com/Revivedx/SavageWindRecomp/issues/968)), One-hit
  kill, Weapon wear down to 0.125x, Infinite arrows, and Game speed from 50 to 200 % in play
  ([#1199](https://github.com/Revivedx/SavageWindRecomp/pull/1199) by rydof). All off by default. **Dialogue text
  size** from 85 to 150 %: conversation and sign windows with their text
  ([#1206](https://github.com/Revivedx/SavageWindRecomp/pull/1206) by jfpaardoo).
- **Controls:** a second key or button for each action; prompts that follow your bindings (by SeveX); ZL and ZR as
  toggles; Swap A and B sets the Xbox layout ([#934](https://github.com/Revivedx/SavageWindRecomp/issues/934)); the
  console opens with the key below Esc, so F12 is free for Steam's screenshots
  ([#1202](https://github.com/Revivedx/SavageWindRecomp/issues/1202),
  [#1203](https://github.com/Revivedx/SavageWindRecomp/pull/1203) by jfpaardoo); **Crouch while guarding** and
  **Scope while guarding** (F1 > Controls: on, off, or a 300 ms hold), so a stick click while dodging with ZL
  held doesn't crouch or open the scope ([#1208](https://github.com/Revivedx/SavageWindRecomp/pull/1208) by
  machinewrapped).
- **Dynamic HUD:** the HUD hidden until it matters (damage, aiming, the Camera rune). F1 remembers where you were
  ([#959](https://github.com/Revivedx/SavageWindRecomp/issues/959)), and its text size can change. Every HUD option
  (HUD size, Dynamic HUD, HUD at edges, Hide HUD elements) is on the Gameplay page now, not under Video.
- **The game's music on a slider of its own** ([#1083](https://github.com/Revivedx/SavageWindRecomp/issues/1083), by
  Ruan Shannon); the length of day and night; crouching kept after the Camera rune; tilt shrines by dragging the
  mouse.

### Graphics

- **Video > Advanced options:** grass, lens flare, light shafts, lamp and torch light, and tone mapper switches (the tone mapper:
  [#1207](https://github.com/Revivedx/SavageWindRecomp/pull/1207) by jfpaardoo), Stars, Scene copies (by devall96), and the sun
  shadow's cascade cuts dithered instead of a hard line. **Fixed high LOD**
  ([#1197](https://github.com/Revivedx/SavageWindRecomp/pull/1197) by rydof): the most detailed models further out,
  off by default.
- **Graphics presets with ray tracing:** Console RT, High RT and Savage RT are Original, High and Savage with ray
  tracing (the cheapest of it, about half, all of it), offered on graphics cards that have it. Potato turns every effect
  off (bloom, depth of field, ambient occlusion, grass, lens flare, light shafts, lamp and torch light, tone mapper);
  the other presets turn them on. Savage keeps the most detailed models further out (Fixed high LOD) and renders at
  the window's size instead of 150 %.
- **An estimate of video memory** under the graphics options, and higher levels for them
  ([#1006](https://github.com/Revivedx/SavageWindRecomp/pull/1006)).
- **Sharper text** redrawn from the outlines of the game's own glyphs, button icons and Chinese, Japanese and Korean
  text included (by Quorthon13).
- **HUD at edges** works on every window wider than 16:9, 21:9 and 32:9 included
  ([#706](https://github.com/Revivedx/SavageWindRecomp/pull/706)).

### Tools

- **The free camera's keyframe paths** for videos ([#1017](https://github.com/Revivedx/SavageWindRecomp/pull/1017)):
  `K` adds a keyframe, `P` plays the path.
- **`savagewind <command>`** for scripts and other launchers: set up, status, precompile, run (by CyrixJD115;
  [docs/cli.md](docs/cli.md)).
- **A read-only companion socket** for map and tracker apps (by devall96).
- **The console's `take`** removes an unequipped armour piece
  ([#1190](https://github.com/Revivedx/SavageWindRecomp/pull/1190) by ThatFlav).

### Fixes

- **A freeze when the cuccos swarm Link** at high frame rates (a tester's report): a thread waiting in a loop kept
  its core from a more urgent one of the same core, which on the console takes the core at once. The game's loops now
  give their core up the same way (the game code is built again once). A freeze's log now also says which thread holds
  each core and where in the game each one is.
- **The crash in the old man's cutscene before the paraglider** comes from a damaged game file that goes around
  ([#1025](https://github.com/Revivedx/SavageWindRecomp/issues/1025), [#368](https://github.com/Revivedx/SavageWindRecomp/issues/368)):
  the log now names `Event/Demo154_2.sbeventpack` at start when it is that copy, and the crash says to dump the game
  again ([FAQ](docs/FAQ.md#it-crashes-in-the-old-mans-cutscene-on-top-of-the-temple-of-time)).
- **Linux: the AppImage refused to start** ("needs a CPU with SSE4.2", on a Steam Deck too): the CPU check read the
  x86-64 levels through the compiler's runtime, which the Linux build's never fills in. It reads CPUID itself now.
- **Gameplay > Text speed did nothing** ([#921](https://github.com/Revivedx/SavageWindRecomp/issues/921)): it pressed A
  and held B for you, and neither finishes a line on the console. Now it presses B while a line types, which does:
  Instant shows each line whole at once, Fast after a quarter second. Only in conversations and other events, never
  while you play, and the answers to choose from work as before.
- **The scope on taller screens** (16:10, the Steam Deck; [#1189](https://github.com/Revivedx/SavageWindRecomp/issues/1189)):
  its frame covers the 16:9 band only, and the world showed above and below it. While the scope is up the picture
  stays at 16:9 with black bars, frame and HUD in their 16:9 places.
- **Minutes of loading at start from a hard disk** ([#1224](https://github.com/Revivedx/SavageWindRecomp/issues/1224)):
  listing the 41,000 game files looked at each file by itself (108 s on the reporter's hard disk). On Windows the
  folder's own listing is used now; on an SSD it went from 2.4 s to 0.1 s.
- **Crashes:** the game's video decoder signalled its events while holding a lock
  ([#870](https://github.com/Revivedx/SavageWindRecomp/issues/870), by Artur); stale actors
  ([#766](https://github.com/Revivedx/SavageWindRecomp/issues/766)); a damaged game code file is built again instead of
  stopping Play ([#1084](https://github.com/Revivedx/SavageWindRecomp/issues/1084)); a compile that crashes with no
  message is tried again ([#1023](https://github.com/Revivedx/SavageWindRecomp/issues/1023)); hangs while the upscaler
  or frame generation was made again ([#952](https://github.com/Revivedx/SavageWindRecomp/issues/952),
  [#953](https://github.com/Revivedx/SavageWindRecomp/issues/953)).
- **Graphics:** vertex data the GPU writes and the game rewrites, a new image drawn into ([#923](https://github.com/Revivedx/SavageWindRecomp/issues/923)), half-size buffers at lower
  resolutions ([#942](https://github.com/Revivedx/SavageWindRecomp/issues/942)), signs and message boxes on taller
  windows ([#947](https://github.com/Revivedx/SavageWindRecomp/issues/947),
  [#1093](https://github.com/Revivedx/SavageWindRecomp/issues/1093)), a full constant buffer table
  ([#815](https://github.com/Revivedx/SavageWindRecomp/issues/815)), DLSS found on more NVIDIA drivers
  ([#892](https://github.com/Revivedx/SavageWindRecomp/issues/892)).
- **Ultrawide:** enemy marks, health bars, lock-on and the stamina wheel stay on their targets with Fill wide screens
  ([#1173](https://github.com/Revivedx/SavageWindRecomp/issues/1173),
  [#1192](https://github.com/Revivedx/SavageWindRecomp/pull/1192) by jfpaardoo).
- **Controls:** lock-on follows Guard when it's rebound ([#1016](https://github.com/Revivedx/SavageWindRecomp/issues/1016),
  [#1103](https://github.com/Revivedx/SavageWindRecomp/issues/1103)), custom keyboard bindings
  ([#967](https://github.com/Revivedx/SavageWindRecomp/issues/967)), tips' button marks
  ([#1091](https://github.com/Revivedx/SavageWindRecomp/issues/1091)), a connected controller's prompts from the start
  and the four face buttons' layout with each icon set ([#1201](https://github.com/Revivedx/SavageWindRecomp/pull/1201)
  by rydof); the F1 menu no longer opens again each time Back closes it after System > Options opened it with a
  controller: the press that opened it no longer reaches the game afterwards
  ([#1230](https://github.com/Revivedx/SavageWindRecomp/pull/1230) by machinewrapped).
- **Saves:** the start's backup takes the active save profile
  ([#1114](https://github.com/Revivedx/SavageWindRecomp/issues/1114)).
- **The log when SWMM+ starts the game:** `savagewind.log` is written as with Play; the output went where SWMM+'s
  window sent it, nowhere, and a problem met there left no log. **Opening SWMM+ from Configuration** sets it up for
  this Savage Wind: one set up for another folder, moved or deleted since, said "Savage Wind isn't set up" or gave
  that folder the mods.
- **Hybrid processors** (Intel 12th generation and later) told apart better; thread priority raised only on them
  ([#883](https://github.com/Revivedx/SavageWindRecomp/issues/883),
  [#891](https://github.com/Revivedx/SavageWindRecomp/issues/891)).

Thanks to everyone who sent code for this release: jfpaardoo, Quorthon13, devall96, Dathinel, Fayberr, Zarigis,
ashe27, Kevin Peters, rydof, sabeliam, machinewrapped, sw190, B0D0PAD, jiangyangyang, gshlok, SeveX, Ninjune,
CozyM3dia, byluki, Yiozolm, ShizukaJiku, jyy2luck, ThatFlav, Artur, CyrixJD115, DefinitelyNotSpammy, FictionHub,
generalpooria, abdillahagil5, lorenzo-zurini, Ruan Shannon, Demetter and Matthew-Doe.

### More in Beta 1

- **Ray tracing (work in progress, off by default):** Video > Advanced options > Ray tracing, for graphics cards with
  ray tracing (greyed elsewhere). Its rows: traced sun shadows; traced reflections in water, wet ground and polished
  surfaces; reflections on shiny materials the game gives none; indirect light, the light nearby surfaces send back
  into the shade; reflections of what is off screen; samples (1, 2, 4, 8 rays a pixel); resolution (half or full);
  distance from the camera (100 m, 300 m or all the view, past it the game's own shadows and reflections). Heavy:
  with the defaults, a lake scene at 1440p on an RTX 3060 went from 94 to 38 fps. While the traced meshes are made
  again (walking into new areas), the frames that lack many of the sun's shadow casters keep the game's own shadows:
  every shadow went for a frame or two.
- **The game's Options opens the F1 menu:** Pause > System > Options and the title menu's Options open the F1 menu on
  a new Gameplay page. It has every setting of the game's own Options screen (camera inversion and sensitivity, jump
  and cancel swap, motion aiming, minimap fixed to north, HUD mode, message window, amiibo, furigana) next to Savage
  Wind's. The launch option `SAVAGEWIND_GAME_OPTIONS_SCREEN=1` brings back the game's own screen.
- **Frame generation with Windows HDR on:** Video > Frame generation did nothing while Windows HDR was on. It now
  works: the picture keeps the SDR tone mapping and is shown in HDR10.
- **Dynamic HUD while aiming:** with Dynamic HUD on, the bow's reticle and the Camera rune's viewfinder show while you
  aim.
- **Button icons follow the keyboard:** with Button icons set to one controller, the icons still change to keys while
  you use the keyboard.
- **A Sheikah-style mouse pointer** in place of the Windows arrow, in the F1 menu, with a free mouse in play and in
  Savage Wind Configuration.
- **Toggle sprint** ([#1102](https://github.com/Revivedx/SavageWindRecomp/issues/1102)): F1 > Controls > Toggle
  sprint. One press, and Link sprints until he stops.
- **F5 caps the frame rate at 30** until you press it again, with a note at the top of the screen, for the physics
  puzzles that still misbehave at high frame rates ([#994](https://github.com/Revivedx/SavageWindRecomp/issues/994),
  [#425](https://github.com/Revivedx/SavageWindRecomp/issues/425)). It is not saved.
- **PlayStation d-pad icons** are four arrow buttons ([#937](https://github.com/Revivedx/SavageWindRecomp/issues/937)).
- **Less haze than the menu allows:** `haze_low = <0-74>` in `savagewind.ini` sets the haze below the menu's lowest
  level of 75 % ([#915](https://github.com/Revivedx/SavageWindRecomp/issues/915)).
- **Saving with achievements on** no longer slows down the game's saving thread: the save is checked on a thread of
  its own ([#1022](https://github.com/Revivedx/SavageWindRecomp/issues/1022)).
- **More memory for HD textures** ([#1135](https://github.com/Revivedx/SavageWindRecomp/pull/1135) by Zarigis): Mods >
  HD texture packs gives the game 6 GB of memory instead of its own 3 GB, so big HD texture packs load. It uses about
  3 GB more RAM, so it is off by default and needs 16 GB of RAM. Converting a texture pack made for 1.6.0 is SWMM+'s job.
- **The world map at your screen's resolution** ([#1137](https://github.com/Revivedx/SavageWindRecomp/pull/1137) by
  Zarigis): the map's terrain was always drawn at 1080 lines and stretched, so at 4K it was a 1080p picture.
- **Collectible hints on light ground** ([#1131](https://github.com/Revivedx/SavageWindRecomp/pull/1131) by
  Quorthon13): the circles stand out on Eldin's rock, lava and snow, where they all but vanished.
- **Texture filtering** ([#1118](https://github.com/Revivedx/SavageWindRecomp/pull/1118) by Dathinel): when the game
  changed a texture's filter within a frame, a later draw could keep the old one (blocky instead of smooth).
- **NVIDIA DLSS frame generation** ([#345](https://github.com/Revivedx/SavageWindRecomp/pull/345) by Yiozolm): Video >
  Frame generation is now Off, AMD FSR 3 or NVIDIA DLSS, on NVIDIA RTX 40 or newer graphics cards on Windows. Video >
  Frame generation multiplier gives 3x and 4x on RTX 50 cards. Savage Wind Configuration downloads NVIDIA's frame
  generation library with the DLSS one. Where DLSS can't run it is greyed out, and a settings file asking for it gets
  AMD FSR 3.
- **Shaders precompiled when they're missing or out of date:** with Precompile all shaders on, a start whose
  precompiled shaders don't match this PC (a new graphics driver, the data folder from another PC, game files set up
  without the start screen) precompiles them first on the progress bar (Esc or B skips it), then goes into the game.
  Before, the game started anyway and stuttered while they compiled; only Game Files said why.
  `savagewind --precompile-shaders-if-needed` does the same from a terminal: nothing when they are up to date.
- **Lower requirements:** 8 GB of RAM with a dedicated graphics card instead of 16 GB. The game asks Windows for about
  2.5 GB less memory (RTX 3060, 1080p: 8.3 -> 5.9 GB) and no longer grows by hundreds of megabytes as you travel.
- **Vulkan 1.2 drivers** are taken when they have dynamic rendering, synchronization2 and extended dynamic state 1 and
  2 as extensions (without FSR 3, FSR 4 or frame generation). Not confirmed on such a card yet.
- **Cheats: Chinese item names are found by pinyin.** The items are listed under the name your game's text language
  gives them, but the search is typed on the on-screen keyboard a controller drives, which has no input method, so a
  Chinese name could not be searched for at all. `luyu` now finds 鲈鱼, `kaoluyu` 烤鲈鱼, `bingleng` the frozen fish,
  and `yu` every name with 鱼 in it, on a controller or a keyboard. The readings are the Unicode Han Database's, not
  the game's (`runtime/pinyin.c`); the console's `give` command reads them the same way.
- **Crash with Stasis at high frame rates** ([#1011](https://github.com/Revivedx/SavageWindRecomp/issues/1011), [#1184](https://github.com/Revivedx/SavageWindRecomp/pull/1184) by jfpaardoo): the last loads of
  an actor's link in the check of its flags are guarded, as the others already were.
- **Crash in Sharo Lun Shrine** ([#1130](https://github.com/Revivedx/SavageWindRecomp/issues/1130), [#1156](https://github.com/Revivedx/SavageWindRecomp/pull/1156) by jfpaardoo): a message sent to an enemy that
  was already gone crashed the game (`accessing 0x5f0`).
- **An incomplete DLC no longer crashes the start screen** ([#1180](https://github.com/Revivedx/SavageWindRecomp/issues/1180)): a DLC set up without its data is left
  out, the game runs as without it, and the log says what is missing.
- **More memory for HD textures, fixed** ([#1177](https://github.com/Revivedx/SavageWindRecomp/pull/1177) by Quorthon13, [#1188](https://github.com/Revivedx/SavageWindRecomp/pull/1188) by Zarigis): on NVIDIA the
  horse's gallop wind and other particles drew as long lines, and with an HD texture pack the game crashed 12 to 60
  minutes into a session. The game's heaps now take the HD texture pack's own sizes.
- **No half-second stall opening a quick menu at 4K with ReShade** ([#1176](https://github.com/Revivedx/SavageWindRecomp/pull/1176) by ShizukaJiku).
- **Rupee cheats stay after buying something** ([#1160](https://github.com/Revivedx/SavageWindRecomp/pull/1160) by jyy2luck).
- **Button prompts stay on the controller** when you take a screenshot with Win+Shift+S or Print Screen
  ([#1174](https://github.com/Revivedx/SavageWindRecomp/issues/1174), [#1185](https://github.com/Revivedx/SavageWindRecomp/pull/1185) by jfpaardoo).
- **HUD at edges:** shop names and prices stay on the shop's panel ([#1126](https://github.com/Revivedx/SavageWindRecomp/issues/1126), [#1151](https://github.com/Revivedx/SavageWindRecomp/pull/1151) by jfpaardoo),
  and the Camera rune's Save and Delete buttons stay together on 16:10 screens ([#895](https://github.com/Revivedx/SavageWindRecomp/issues/895), [#1157](https://github.com/Revivedx/SavageWindRecomp/pull/1157) by
  jfpaardoo).
- **The minimap at your screen's resolution** ([#1142](https://github.com/Revivedx/SavageWindRecomp/pull/1142) by Zarigis).
- **Video > Cutscenes at 16:9** ([#838](https://github.com/Revivedx/SavageWindRecomp/issues/838), [#1159](https://github.com/Revivedx/SavageWindRecomp/pull/1159) by jfpaardoo): off by default; on, the game's own
  cutscenes keep 16:9 with bars on wider or taller screens, while play and conversations fill them.
- **Windbomb gliding at high frame rates** ([#1183](https://github.com/Revivedx/SavageWindRecomp/pull/1183) by Ninjune): the paraglider no longer loses a windbomb's
  speed faster above 30 fps ([#425](https://github.com/Revivedx/SavageWindRecomp/issues/425)).
- **Braking on horseback with the keyboard** ([#1154](https://github.com/Revivedx/SavageWindRecomp/issues/1154), [#1164](https://github.com/Revivedx/SavageWindRecomp/pull/1164) by jfpaardoo): S with A or D brakes.
- **Video > Map zoom blur** ([#1143](https://github.com/Revivedx/SavageWindRecomp/pull/1143) by Zarigis): off, the world map is sharp the whole time.
- **Video > Advanced options: Ground cover and Ambient occlusion** ([#1161](https://github.com/Revivedx/SavageWindRecomp/pull/1161), [#1162](https://github.com/Revivedx/SavageWindRecomp/pull/1162) by
  jfpaardoo): the distant grass layer and the soft contact shadows, each on its own switch.
- **Gameplay > Show the map completion rate** before the game is cleared ([#1179](https://github.com/Revivedx/SavageWindRecomp/pull/1179) by ashe27).
- **Gameplay > Hide HUD elements** ([#1169](https://github.com/Revivedx/SavageWindRecomp/issues/1169), [#1186](https://github.com/Revivedx/SavageWindRecomp/pull/1186) by jfpaardoo): hearts, stamina, champion
  abilities, minimap, sensors, enemy health bars and prompts, each on its own switch.
- **Cheats > Improved horse controls** ([#1172](https://github.com/Revivedx/SavageWindRecomp/pull/1172) by Quorthon13) takes the place of Sure-footed horse: the horse
  follows the stick at once and keeps its speed in sharp turns.
- **F1 > Benchmark** ([#1163](https://github.com/Revivedx/SavageWindRecomp/pull/1163) by jfpaardoo): the performance routes, run from the menu.

## Alpha 6 (0.6.0-alpha.6) - 2026-11-15

The upscaler update: NVIDIA DLSS, FSR 3 and FSR 4 that gain frames, a faster build, a new gyro, and many fixes and
options from the community. **Updating:** Savage Wind Configuration offers it in one click. On the first start the
game code is built again for this version (a few minutes); your game files, saves and settings stay.

### Upscalers and graphics

- **NVIDIA DLSS** in Video > Upscaler, on RTX graphics cards on Windows ([#602](https://github.com/Revivedx/SavageWindRecomp/pull/602) by Yiozolm). Savage Wind doesn't
  ship NVIDIA's library: Savage Wind Configuration downloads it from NVIDIA's own repository on your PC (offline:
  copy `nvngx_dlss.dll` next to `savagewind.exe`). RTX 20 and 30 cards get DLSS's CNN model and RTX 40 and later its
  transformer model: left to NVIDIA's choice, the transformer cost an RTX 3060 more than DLSS saved. RTX 3060, 4K,
  Savage preset at 100%: 94 fps without an upscaler, 123 with DLSS Performance. `SAVAGEWIND_DLSS_PRESET=<n>` picks
  another model.
- **Native mode** for FSR 3 and FSR 4: their anti-aliasing at the window's resolution ([#820](https://github.com/Revivedx/SavageWindRecomp/pull/820) by jfpaardoo).
- **Render scale** changes only the 3D scene: the HUD and menus stay sharp at any scale, and above 100% the menus no
  longer shrink inside black bands ([#835](https://github.com/Revivedx/SavageWindRecomp/pull/835) by jfpaardoo, [#764](https://github.com/Revivedx/SavageWindRecomp/issues/764), [#746](https://github.com/Revivedx/SavageWindRecomp/issues/746)).
- **HDR options** have a page of their own under Video > Advanced options, with a RenoDX extended tone mapper,
  PsychoV, live presets and an Advanced fold ([#572](https://github.com/Revivedx/SavageWindRecomp/pull/572) by EthanBlazkowicz).
- **Ultrawide:** the pause menu, the loading screen and the start screen keep their 16:9 layout ([#805](https://github.com/Revivedx/SavageWindRecomp/issues/805)).
- **Gerudo Desert terrain** no longer comes out as huge spikes or dark patches around Molduga and Molduking
  ([#855](https://github.com/Revivedx/SavageWindRecomp/issues/855), [#872](https://github.com/Revivedx/SavageWindRecomp/issues/872), [#797](https://github.com/Revivedx/SavageWindRecomp/issues/797), [#816](https://github.com/Revivedx/SavageWindRecomp/issues/816)).
- **Waterfall bases** on GPUs without attachment feedback loops (older NVIDIA, Intel, older AMD) ([#848](https://github.com/Revivedx/SavageWindRecomp/issues/848), [#868](https://github.com/Revivedx/SavageWindRecomp/pull/868)
  by jfpaardoo).
- **Frame generation while riding:** the horse and the Master Cycle Zero no longer go back and forth in the
  generated frames.
- **The performance overlay (F10)** names DLSS when it is the upscaler.

### Performance

- **A faster build:** the release runtime is built with profile-guided optimisation and ThinLTO ([#801](https://github.com/Revivedx/SavageWindRecomp/pull/801) by
  Fayberr). RTX 3060 and a Ryzen 5 5600X, 1080p: Kakariko with FSR 3 Quality from 106 to 118 fps, the Central tower
  from 174 to 187.
- **FSR 3 and DLSS cost fewer frames where the CPU is the limit:** draws without motion of their own send less to the
  GPU, and DLSS and FSR 3 frame generation are recorded on the recorder thread ([#825](https://github.com/Revivedx/SavageWindRecomp/pull/825) by jfpaardoo). Playing at
  1080p (camera turning), FSR 3 and DLSS now match or beat no upscaler: Kakariko 112 / 111 fps against 110.
- **Fewer first-time stutters:** 11,615 pipelines are prepared before you play (Alpha 5: 3,993), from tours of every
  region with every graphics option. Problem reports now carry your pipeline list, so the next versions can prepare
  the ones you met too.
- **Frame drops after long sessions or fast travel** that came with 0.5.3's particle fix ([#815](https://github.com/Revivedx/SavageWindRecomp/issues/815)).
- **Less video memory held:** blocks of 64 MB instead of 256 MB, about 230 MB less in a short session (on AMD's
  Windows driver and integrated GPUs this is RAM too). `SAVAGEWIND_VRAM_BLOCK_MB=<n>` sets another size.
- **A pass's opening clear** is folded into how the pass starts ([#803](https://github.com/Revivedx/SavageWindRecomp/pull/803) by Dgmtnz).
- **AMD FSR 3 and FSR 4 upscaling are back** in Video > Upscaler. They were held back in Alpha 5 because they ran
  slower than native where the CPU was the limit; with the changes below they gain. RTX 3060 and a Ryzen 5 5600X,
  1440p, Savage preset at 100% render scale, FSR 3 Quality over native: Great Plateau 106 / 102 fps, Kakariko
  106 / 88, Korok Forest 67 / 40. `SAVAGEWIND_FSR3=0` hides them.
- **FSR 3, FSR 4 and TAA cost the CPU much less:** their motion vectors are worked out on a thread of their own
  instead of the thread that translates the game's drawing, every scene draw uses one motion program, and FSR 3 is
  dispatched by the recorder thread. RTX 3060 and a Ryzen 5 5600X, Great Plateau, uncapped, 1440p, where the CPU is
  the limit: FSR 3 Quality went from 101 to 119 fps (native 130). CPUs with fewer than 6 logical processors keep
  the work on the translating thread.
- **TAA is a single pass:** about 0.5 ms of GPU time at 1440p instead of 2.5 ms (same PC: 104 to 122 fps at 1440p;
  with the Savage preset, 150% render scale, 54 to 71 fps, SMAA 77). The image is a little softer in motion than
  before; `SAVAGEWIND_TAA=full` brings the old seven passes back.
- **Frame generation with no frame limit** no longer lowers the frame rate: its two presents per game frame are
  paced on a thread of their own instead of holding the thread that translates the game's drawing. Same PC, Savage
  preset at 100% render scale, 1440p, presented frames per second without frame generation / with it before / with it
  now: Great Plateau 102 / 47 / 125, Kakariko 88 / 48 / 116, Korok Forest 40 / 29 / 66.
- **Shadow resolution follows FSR 3, FSR 4 and DLSS:** with one of them on, shadow maps above the console's size are
  made smaller by the upscaler mode's factor (Savage at Quality: 5440 instead of 8192), the same shadow detail per
  rendered pixel. Where shadows were most of the frame the upscaler gained nothing (Korok Forest, FSR 3 Quality:
  41 to 67 fps, native 40). `SAVAGEWIND_SHADOW_FOLLOW=0` keeps the setting's size.
- **Ultra Performance with FSR 3, FSR 4 or DLSS needs a 4K window:** below that it rendered a third of the window on
  each side (853 x 480 at 1440p) and the whole image came out blurred. It is greyed there, and a stored Ultra
  Performance runs as Performance. FSR 1 keeps it at any size.

### Options and menus

- **Cheats tab:** items by category from a dropdown (critters and fairies included, [#834](https://github.com/Revivedx/SavageWindRecomp/pull/834) by jfpaardoo), and an
  exact rupee count ([#821](https://github.com/Revivedx/SavageWindRecomp/pull/821) by jfpaardoo). Weather is a dropdown too.
- **Dialogue text speed** ([#678](https://github.com/Revivedx/SavageWindRecomp/pull/678) by jfpaardoo) and **menu cursor speed** ([#833](https://github.com/Revivedx/SavageWindRecomp/pull/833) by jfpaardoo) options.
- **HUD size Off** hides the HUD, hearts included, while you play ([#804](https://github.com/Revivedx/SavageWindRecomp/pull/804) by jfpaardoo).
- **Menus wrap around** with the controller ([#742](https://github.com/Revivedx/SavageWindRecomp/pull/742) by SeveX).
- **A custom save folder** in the settings and the start screen ([#673](https://github.com/Revivedx/SavageWindRecomp/pull/673) by generalpooria).
- **Discord Rich Presence** (Options > Gameplay, off by default): where you are in Hyrule on your Discord profile, with
  place names read from your own game files ([#680](https://github.com/Revivedx/SavageWindRecomp/pull/680) by Eyeffect).
- **Xbox controller page:** callout lines end on their buttons, and a button swaps A and B ([#795](https://github.com/Revivedx/SavageWindRecomp/pull/795) by gangg111).
- **Turkish** letters in the start screen and menus ([#827](https://github.com/Revivedx/SavageWindRecomp/pull/827) by jfpaardoo).
- **Voice language** plays the overlay folder's files of the chosen language ([#819](https://github.com/Revivedx/SavageWindRecomp/pull/819) by leonardo-spy).
- **RecompLauncher:** Savage Wind can be set up from it ([#736](https://github.com/Revivedx/SavageWindRecomp/pull/736) by Xarishark).
- **New guides:** [Cheats and assists](docs/cheats-and-assists.md) (assists, cheats, the teleport and the amiibo
  reader) and [Teleport places](docs/teleport-places.md), every place `tp` knows.

### Gyro

The gyro reports are gathered on [#136](https://github.com/Revivedx/SavageWindRecomp/issues/136); please test your
controller and post there.

- **Sensitivity and inversion turn the aim, however the controller is held:** they act on left / right about gravity
  and on up / down, not on the controller's own axes. Held upright (a handheld, the Steam Deck), "Invert left and
  right" did nothing, "Invert up and down" flipped both, and the sensitivity only changed up and down.
- **Vertical motion sensitivity** and **Lean to turn** (tilting the controller like a steering wheel also turns the
  aim) in Options > Controls.
- **Shrine tilt puzzles** follow the controller as it is held, whatever the sensitivity and inversion.
- **Controllers polled faster than their sensor** (a DualSense at 1000-8000 Hz, some that pass for one): each repeated
  report turned the aim again, so it ran off on its own ([#759](https://github.com/Revivedx/SavageWindRecomp/issues/759)).
- **The same controller seen twice** (DS4Windows, DSX or Handheld Companion beside the real one): the gyro stays on
  the real controller instead of following whichever of the two was pressed last.
- **Steam Input:** the controller it hides behind its virtual gamepad (DualSense, DualShock 4, Switch Pro...) is opened
  for its gyro, so motion works with Steam Input on. Valve's own controllers stay with Steam (the Deck already reads
  its own sensors); `SAVAGEWIND_STEAM_SENSORS=0` turns this off.
- **DSU servers on Windows too** (DS4Windows, BetterJoy, Handheld Companion for the ROG Ally, Legion Go and others,
  SteamControllerDSU): at 127.0.0.1:26760 when the controller has no gyro, nothing to set up. `motion_dsu_axes` in
  `savagewind.ini` sets right a server that sends its axes in another order or sign ("pitch roll -yaw"). A DSU server
  that answers also comes before the sensor SDL lends a handheld's gamepad with no data rate, which stalls on the ROG
  Ally ([#860](https://github.com/Revivedx/SavageWindRecomp/pull/860) by uzuki-P).
- **PC handhelds' own sensors** when Windows shows them (through SDL), if nothing else gives motion.
- **Linux handhelds under InputPlumber** (its virtual Steam Deck controller) read like the Deck.
- **Options > Controls > Motion source:** Automatic, Controller, DSU server or Off; its description says where the
  motion comes from right now, or why there is none.
- **The sticks tilt a shrine apparatus with any controller** once pushed past half way (a gyro lying still, a handheld
  on its dock); R3 gives it back to the gyro.

### Accessibility

- **Colour vision for colour-blind players**, the first rows of Options > Accessibility: Protanopia, Deuteranopia or
  Tritanopia shifts the colours of the whole picture, HUD and menus included, so colours that look alike come apart
  (a red Chuchu from a green one, the stamina wheel running out). Correction strength goes from 10% to 100%. It
  works in HDR too, costs no extra pass, and leaves the Savage Wind menu and the camera rune's photos as they are.
  More in [Cheats and assists](docs/cheats-and-assists.md#colour-vision).

### Fixes

- **Crash using the Sheikah Slate** in Zora's Domain and elsewhere: a stale actor is checked before it's read
  ([#873](https://github.com/Revivedx/SavageWindRecomp/issues/873), [#874](https://github.com/Revivedx/SavageWindRecomp/pull/874) by jfpaardoo).
- **Black or missing sky on AMD cards** ([#359](https://github.com/Revivedx/SavageWindRecomp/issues/359), [#665](https://github.com/Revivedx/SavageWindRecomp/issues/665)).
- **The opening cutscene's walk** keeps the console's pace at high frame rates ([#364](https://github.com/Revivedx/SavageWindRecomp/issues/364)).
- **Particles stretched across the screen** for a frame with the GPU overlap ([#629](https://github.com/Revivedx/SavageWindRecomp/issues/629)).
- **1366x768 and similar sizes** render 1:1 instead of being resampled ([#770](https://github.com/Revivedx/SavageWindRecomp/issues/770), [#802](https://github.com/Revivedx/SavageWindRecomp/pull/802) by jfpaardoo).
- **Rebinding a menu row** no longer moves gameplay actions ([#608](https://github.com/Revivedx/SavageWindRecomp/issues/608), [#642](https://github.com/Revivedx/SavageWindRecomp/pull/642) by jfpaardoo), and keyboard Jump and
  Sprint keep their keys when the game's jump controls are swapped ([#798](https://github.com/Revivedx/SavageWindRecomp/issues/798), [#822](https://github.com/Revivedx/SavageWindRecomp/pull/822) by jfpaardoo).
- **SW Update** leaves launcher installs and other programs' AppImages alone ([#677](https://github.com/Revivedx/SavageWindRecomp/pull/677) by devall96).
- **Water** drawn transparent where a new image was read before its clear finished
  ([#649](https://github.com/Revivedx/SavageWindRecomp/issues/649), by jfpaardoo).
- **Bluetooth controllers** (DualSense on Windows): vibration no longer stalls input; it runs on a thread of its own
  ([#730](https://github.com/Revivedx/SavageWindRecomp/issues/730), by jfpaardoo).
- **Game files folder** on Linux without a working file dialog: the error is shown and the path can be typed in
  ([#724](https://github.com/Revivedx/SavageWindRecomp/issues/724), by jfpaardoo).
- **Stutter** while pipelines were linked ([#591](https://github.com/Revivedx/SavageWindRecomp/issues/591), by jfpaardoo).
- **Hybrid CPUs** (Intel 12th gen and later): every logical processor is kept, and the game's critical threads run at a
  higher priority ([#639](https://github.com/Revivedx/SavageWindRecomp/issues/639), by jfpaardoo).
- **Refresh rate:** the monitor's real refresh rate is detected, and higher-Hz display modes are picked
  ([#623](https://github.com/Revivedx/SavageWindRecomp/issues/623), by jfpaardoo).
- **Video > Haze** keeps to 75 % or more: lower values turned the picture teal (by devall96).
- **Taller windows** (16:10 and others) with Fill wide screens: the HUD, dialogue, pause menu, title screen and world map
  keep their layout (by sabeliam).
- **Keyboard on horseback:** W with A or D steers without speeding forward
  ([#290](https://github.com/Revivedx/SavageWindRecomp/issues/290), by rvsting).
- **Chinese and Korean text** showed Japanese glyphs, blank boxes or `?`: the game's Chinese and Korean shared fonts
  were filled with the Japanese Standard font, which has no hanzi or hangul. They now load a CJK font —
  `SAVAGEWIND_CJK_FONT`, or a TrueType one installed on the system (Microsoft YaHei / SimSun for Chinese, Malgun
  Gothic for Korean, PingFang, WenQuanYi…) — and the menus' CJK fallback also accepts `SAVAGEWIND_CJK_FONT`, a font
  in the data folder's `fonts/`, and more system paths (`fonts/README.md`).

## 0.5.3 (0.5.3-alpha.5) - 2026-11-12

A quick fix update. **Updating:** Savage Wind Configuration offers it in one click (from 0.5.1 on). Your game files,
saves and settings stay.

### Fixes

- **Setup stuck at 99%** while precompiling shaders, on AMD cards with Windows after updating to 0.5.2 (21502 of 21503
  pipelines), where Esc could not stop it either ([#359](https://github.com/Revivedx/SavageWindRecomp/issues/359)): a
  shader compile the graphics driver never finishes no longer holds setup up. After 3 minutes without progress, or
  when you press Esc, setup goes on without it, and `savagewind.log` names the shader.
- **Rain and torch particles** stretched across the screen for a frame
  ([#620](https://github.com/Revivedx/SavageWindRecomp/issues/620),
  [#629](https://github.com/Revivedx/SavageWindRecomp/issues/629),
  [#683](https://github.com/Revivedx/SavageWindRecomp/issues/683),
  [#717](https://github.com/Revivedx/SavageWindRecomp/issues/717)): the vertex data the game rewrites every frame is
  now copied before the graphics card reads it. If you set `SAVAGEWIND_GPU_OVERLAP=0` for this, remove it: it costs a
  lot of frame rate (150 -> 95 fps in heavy rain on an RTX 3060), and the fix costs about 1%.

## 0.5.2 (0.5.2-alpha.5) - 2026-11-12

A bug-fix update. **Updating:** Savage Wind Configuration offers it in one click (from 0.5.1 on). This update changes
the game code, so it is built again once after updating, which takes a few minutes; your game files, saves and settings
stay.

### Fixes

- **High frame rates:** leaving the Shrine of Resurrection, Link no longer stops short of the cliff above about
  100 fps ([#364](https://github.com/Revivedx/SavageWindRecomp/issues/364)), and physics objects no longer fall asleep
  mid-move above 60 fps, such as the ball in Ree Dahee Shrine
  ([#398](https://github.com/Revivedx/SavageWindRecomp/issues/398), by leohsm).
- **Crash** when the video of the Ganon cutscene was skipped
  ([#702](https://github.com/Revivedx/SavageWindRecomp/issues/702), by jfpaardoo).
- **Sky on AMD with Windows:** black, dark or wrong sky on cards that use AMD's own shader compiler (RX 6000 and
  older, Vega) ([#359](https://github.com/Revivedx/SavageWindRecomp/issues/359),
  [#665](https://github.com/Revivedx/SavageWindRecomp/issues/665)).
- **Shrine sensor volume** now works, and applies as soon as the slider moves
  ([#449](https://github.com/Revivedx/SavageWindRecomp/issues/449), with jfpaardoo).
- **Controls:** with Jump (or another action) on Interact's button, picking things up, talking or closing a new item's
  message no longer jumps or swim-dashes (by SeveX).
- **HUD:** no seam down the middle of partial hearts above 1080p (by thebigredder).
- **HUD at edges** on 4:3 and 16:10: shop panels, merchants' lists and their selection box stay whole
  ([#599](https://github.com/Revivedx/SavageWindRecomp/issues/599)).
- **Windows:** pressing Shift five times no longer opens the Sticky Keys prompt while you play (nor the Filter Keys and
  Toggle Keys shortcuts); they work as usual outside the game, and players who use these features keep them.
- **Intel integrated graphics:** the sparse heap is automatic only where shared memory is short, which avoids crashes
  a few minutes in on GPUs with memory to spare ([#596](https://github.com/Revivedx/SavageWindRecomp/issues/596),
  [#619](https://github.com/Revivedx/SavageWindRecomp/issues/619),
  [#695](https://github.com/Revivedx/SavageWindRecomp/issues/695)).
- **Linux AppImage:** an update could take another program's AppImage for Savage Wind's when started from a launcher
  that passes its own `$APPIMAGE` on (by devall96).

### Changed

- **Handheld PCs** with a faster screen are offered 90, 120 and 144 fps up to its refresh rate, besides 30, 40, 45 and
  60 ([#712](https://github.com/Revivedx/SavageWindRecomp/issues/712)).

## 0.5.1 (0.5.1-alpha.5) - 2026-11-11

**One-click updates.** From this version on, Savage Wind updates itself: Savage Wind Configuration says when a new
version is out, and its Update entry downloads it, checks its signature, installs it over the same folder (or replaces
the AppImage under the same name), builds the game code again only if the new version needs it, and precompiles the
shaders again. If anything goes wrong, the previous version is put back.

**Updating to 0.5.1:** this time only, by hand: extract the zip over your Alpha 5 folder (Windows) or use the new
AppImage (Linux). Your game files, saves and settings stay, and the rest happens by itself the first time you open it.

### New

- **Updates in one click** on Windows and in the Linux AppImages, x86_64 and aarch64, with detailed messages when
  something stands in the way (no internet, a full disk, the game still open, an antivirus holding a file, a RomFS of
  another version...). Releases are signed, and nothing unsigned is ever installed. On AMD on Windows the driver's own
  Vulkan shader cache is emptied once per update too.
- **Savage Wind Configuration opens first** when you start Savage Wind, where updates are offered. Game Files > Open
  this screen first turns that off.
- **Add to Steam** (Game Files): adds "Savage Wind", which goes straight into the game, and "Savage Wind Configuration"
  to your Steam library, on Windows and Linux (from Desktop Mode on a Steam Deck).
- **Background** (Game Files): the start screen and the loading picture show one of your own screenshots by default,
  or the picture of your latest save, or Savage Wind's art. **Loading picture** can be turned off.
- 1600x900 in the window and fullscreen sizes ([#587](https://github.com/Revivedx/SavageWindRecomp/issues/587)).

### Fixes

- **Long sessions:** the frame rate no longer falls after two or three hours of play: the table of compute programs
  grows ([#639](https://github.com/Revivedx/SavageWindRecomp/issues/639)), and draws waiting for their programs no longer sleep a millisecond each ([#707](https://github.com/Revivedx/SavageWindRecomp/issues/707)).
- **Crashes and device lost:** a constant buffer outside the game's memory after two hours ([#640](https://github.com/Revivedx/SavageWindRecomp/issues/640)), a shader whose loop never
  ended, and FSR 1 with zero or NaN weights ([#628](https://github.com/Revivedx/SavageWindRecomp/issues/628)).
- **RADV:** wall corruption on the ROG Ally and ground shimmer on the Steam Machine ([#385](https://github.com/Revivedx/SavageWindRecomp/issues/385), [#614](https://github.com/Revivedx/SavageWindRecomp/issues/614), [#684](https://github.com/Revivedx/SavageWindRecomp/issues/684)).
- **After loading screens:** several seconds of low frame rate on GPUs at their limit ([#639](https://github.com/Revivedx/SavageWindRecomp/issues/639)).
- **Menus:** the first menu opened no longer takes a third of a second, opening menus with keyboard icons no longer
  stutters, and Sharper menus keep the HUD's prompts for the device in use ([#613](https://github.com/Revivedx/SavageWindRecomp/issues/613)).
- **Frame rate:** Match display uses the monitor's real refresh rate ([#589](https://github.com/Revivedx/SavageWindRecomp/issues/589), [#661](https://github.com/Revivedx/SavageWindRecomp/issues/661)).
- **HUD at edges** on 16:10 and 4:3: quick-select frames and talk boxes stay whole ([#696](https://github.com/Revivedx/SavageWindRecomp/issues/696)).
- **Fonts:** item and amiibo glyphs in the fallback font ([#611](https://github.com/Revivedx/SavageWindRecomp/issues/611), [#626](https://github.com/Revivedx/SavageWindRecomp/issues/626)).
- **2 GB graphics cards:** the heap copy stays under the texture trim point.
- **Setup:** choosing Savage Wind's own copy of the game no longer says "No game files found" ([#590](https://github.com/Revivedx/SavageWindRecomp/issues/590)).
- **Intel's older integrated GPUs on Windows:** a likely cause of a driver crash is off ([#596](https://github.com/Revivedx/SavageWindRecomp/issues/596), [#622](https://github.com/Revivedx/SavageWindRecomp/issues/622)).
- **Cheats:** the One-Hit Obliterator can no longer be added: it left saves stuck ([#652](https://github.com/Revivedx/SavageWindRecomp/issues/652)).
- **aarch64:** the grass blade patch builds on ARM ([#612](https://github.com/Revivedx/SavageWindRecomp/issues/612)).

### Changed

- **Game version 1.8.2 is no longer supported:** setup refuses it and asks for 1.9.0.
- FSR 3 and FSR 4 stay held back until their motion vectors are redesigned.

## Alpha 5 (0.5.0-alpha.5) - 2026-11-08

**The Potato Edition.** Alpha 5 brings the game to weaker PCs with options below the console's settings, runs faster
on every CPU, fixes most of what players reported on Alpha 4, and adds a long list of options, many from the community.

**Updating:** extract it over your Alpha 4 folder (Windows) or use the new AppImage (Linux). Your game files, saves and
settings stay. The start screen asks you to build the game code again (Set up game files) once, and to run Precompile
shaders again. Don't merge the DLC into `romfs`: keep it in `aoc1/` and `aoc2/` ([#438](https://github.com/Revivedx/SavageWindRecomp/issues/438), [#570](https://github.com/Revivedx/SavageWindRecomp/issues/570)).

### Performance

- **Faster on every CPU:** recompiled code keeps each function's most used registers and flags in C locals, about 8%
  less main-thread time and 26% less on 4 cores, and a smaller game library (227 MB instead of 263 MB).
- **Lighter locks and waits:** the game's locks and waits spin briefly and then sleep ([#431](https://github.com/Revivedx/SavageWindRecomp/issues/431), [#432](https://github.com/Revivedx/SavageWindRecomp/issues/432)). Kakariko on an
  RTX 3060 and a Ryzen 5 5600X, uncapped: 148 to 181 fps.
- **Render thread:** cheaper draws, batched descriptor sets and presents made by the recorder ([#489](https://github.com/Revivedx/SavageWindRecomp/issues/489), [#492](https://github.com/Revivedx/SavageWindRecomp/issues/492)). With 4
  cores at 720p, Rito went from 85 to 106 fps and the castle from 129 to 154 fps.
- **CPUs without FMA:** a Fast math option, on by default, runs the compatible build at the speed of the normal build
  (4 cores, 720p: Kakariko 130 to 151 fps).
- **Less first-play stutter:** a shipped pipeline list builds the pipelines of a full playthrough ahead of time, and
  shader caches survive rebuilds, updates and device changes.
- **Audio threads** wait for their wake-ups instead of polling, and Windows sleeps under 1 ms correctly.

### Weaker PCs and handhelds

- **Graphics presets:** Potato, Original, High and Savage, plus an Advanced options page with bloom, depth of field,
  dynamic resolution, haze and more.
- **Potato steps** for draw distance and shadow resolution, below the console's.
- **Render scale:** 50% to 200%, supersampling included ([#544](https://github.com/Revivedx/SavageWindRecomp/issues/544)).
- **PC handhelds** are recognised by maker and model, with a PC Handheld preset, the screen's own size and frame
  rates of 30, 40, 45 and 60.
- **Older GPUs ([#332](https://github.com/Revivedx/SavageWindRecomp/issues/332)):** RADV white world on Mesa before 26.2 ([#291](https://github.com/Revivedx/SavageWindRecomp/issues/291)), feedback snapshots once a frame where loops are
  missing (an RTX 3060 forced into that path went from 65 to 133 fps at the castle), gather rounding on AMD and Intel,
  video memory trimmed when it goes over budget, sparse guest heap for Intel integrated GPUs ([#197](https://github.com/Revivedx/SavageWindRecomp/issues/197)), and hybrid laptops
  asking for the dedicated GPU.
- **Intel integrated GPUs** draw with target copies, without the flicker and shredded menu text ([#342](https://github.com/Revivedx/SavageWindRecomp/issues/342), [#352](https://github.com/Revivedx/SavageWindRecomp/issues/352), [#399](https://github.com/Revivedx/SavageWindRecomp/issues/399)).
- **Adreno / Turnip on ARM:** three fixes for the black picture, and the game code builds without a workaround
  ([#287](https://github.com/Revivedx/SavageWindRecomp/issues/287), [#413](https://github.com/Revivedx/SavageWindRecomp/issues/413)). Not tested on ARM hardware by us.

### New options

- **Accessibility:** God mode, One-hit kill, damage taken and dealt, Infinite arrows and stamina, and Weapon wear from
  Fairy (never breaks) to "Dude, are you ok?" (3x) ([#374](https://github.com/Revivedx/SavageWindRecomp/issues/374), [#534](https://github.com/Revivedx/SavageWindRecomp/issues/534)).
- **Savage Wind overlay:** F1 opens it during play (on a controller, Back + Start or Home / Guide).
- **Overlay Cheats:** Infinite rupees, Weather, and any of the game's items into the pouch, also as console commands
  ([#423](https://github.com/Revivedx/SavageWindRecomp/issues/423), [#535](https://github.com/Revivedx/SavageWindRecomp/issues/535), [#545](https://github.com/Revivedx/SavageWindRecomp/issues/545)).
- **Overlay amiibo:** a virtual reader for your own figure dumps. Nothing of a figure or a key is included ([#422](https://github.com/Revivedx/SavageWindRecomp/issues/422)).
- **Free camera and photo mode:** Home or both stick clicks, with filters, the hour of the day and F7 for a picture
  ([#318](https://github.com/Revivedx/SavageWindRecomp/issues/318), [#487](https://github.com/Revivedx/SavageWindRecomp/issues/487), [#554](https://github.com/Revivedx/SavageWindRecomp/issues/554)).
- **Upscaling and image:** AMD FSR 4 and FSR 3.1.6 on Windows, opt-in ([#308](https://github.com/Revivedx/SavageWindRecomp/issues/308)), anti-aliasing as Off / FXAA / SMAA / TAA,
  texture sharpness ([#564](https://github.com/Revivedx/SavageWindRecomp/issues/564)), wet grass fix ([#531](https://github.com/Revivedx/SavageWindRecomp/issues/531)), sharper text and menus ([#325](https://github.com/Revivedx/SavageWindRecomp/issues/325), [#543](https://github.com/Revivedx/SavageWindRecomp/issues/543)).
- **Frame rate:** 144, 165, 240 and 360 fps ([#323](https://github.com/Revivedx/SavageWindRecomp/issues/323)), and Match display ([#538](https://github.com/Revivedx/SavageWindRecomp/issues/538)).
- **Screen:** smaller HUD ([#420](https://github.com/Revivedx/SavageWindRecomp/issues/420)), HUD at edges for screens taller than 16:9 ([#558](https://github.com/Revivedx/SavageWindRecomp/issues/558)), 16:10, 4:3 and more 21:9 sizes
  ([#396](https://github.com/Revivedx/SavageWindRecomp/issues/396), [#303](https://github.com/Revivedx/SavageWindRecomp/issues/303)).
- **Controls:** key bindings with a keyboard key and a controller button per action ([#329](https://github.com/Revivedx/SavageWindRecomp/issues/329)), every connected controller
  open with the last one used shown in the prompts ([#469](https://github.com/Revivedx/SavageWindRecomp/issues/469)), Steam Deck icons, controller camera speed ([#540](https://github.com/Revivedx/SavageWindRecomp/issues/540)), mouse bow
  aiming ([#546](https://github.com/Revivedx/SavageWindRecomp/issues/546)), vibration strength ([#563](https://github.com/Revivedx/SavageWindRecomp/issues/563)), rumble toggle ([#395](https://github.com/Revivedx/SavageWindRecomp/issues/395)), HUD button layout ([#574](https://github.com/Revivedx/SavageWindRecomp/issues/574)) and quick inventory sort and
  drop ([#502](https://github.com/Revivedx/SavageWindRecomp/issues/502), [#580](https://github.com/Revivedx/SavageWindRecomp/issues/580)).
- **Audio:** Surround 5.1 and 3D Headphones ([#576](https://github.com/Revivedx/SavageWindRecomp/issues/576); 5.1 not tested on real speakers), shrine sensor volume ([#571](https://github.com/Revivedx/SavageWindRecomp/issues/571)), and
  mute in background ([#548](https://github.com/Revivedx/SavageWindRecomp/issues/548)).
- **Saves:** profiles, complete sets of saves to switch between in Settings > Saves ([#521](https://github.com/Revivedx/SavageWindRecomp/issues/521)), a backup at each start
  with the last 5 kept ([#537](https://github.com/Revivedx/SavageWindRecomp/issues/537)), export to Wii U / Cemu ([#549](https://github.com/Revivedx/SavageWindRecomp/issues/549)).
- **Start screen and setup:** an editable list of launch options ([#520](https://github.com/Revivedx/SavageWindRecomp/issues/520), [docs/launch-options.md](docs/launch-options.md)),
  a DLC check in Game Files ([#550](https://github.com/Revivedx/SavageWindRecomp/issues/550)), a picture from the first moment ([#552](https://github.com/Revivedx/SavageWindRecomp/issues/552)), Start at Continue ([#536](https://github.com/Revivedx/SavageWindRecomp/issues/536)), and an update
  rebuilds only the game code that changed ([#553](https://github.com/Revivedx/SavageWindRecomp/issues/553)).
- **Menus:** Hebrew drawn right to left ([#273](https://github.com/Revivedx/SavageWindRecomp/issues/273)), and language packs read from `lang/<language>.txt` ([#557](https://github.com/Revivedx/SavageWindRecomp/issues/557)).
- **Reports:** Options > Problem report makes one zip with the logs and settings to attach to an issue ([#556](https://github.com/Revivedx/SavageWindRecomp/issues/556)), F6
  starts a profiler capture ([#309](https://github.com/Revivedx/SavageWindRecomp/issues/309)), and PrintScreen saves a screenshot ([#562](https://github.com/Revivedx/SavageWindRecomp/issues/562)).

### Fixes

- **Crashes:** Gerudo desert model loader ([#524](https://github.com/Revivedx/SavageWindRecomp/issues/524)), crash while saving when OneDrive or an antivirus holds a save file
  ([#567](https://github.com/Revivedx/SavageWindRecomp/issues/567), [#568](https://github.com/Revivedx/SavageWindRecomp/issues/568)), a render thread that looped forever after about 3 hours ([#565](https://github.com/Revivedx/SavageWindRecomp/issues/565)), magnesis and camera targets ([#391](https://github.com/Revivedx/SavageWindRecomp/issues/391),
  [#393](https://github.com/Revivedx/SavageWindRecomp/issues/393)), and RADV on Mesa 27 ([#354](https://github.com/Revivedx/SavageWindRecomp/issues/354), [#406](https://github.com/Revivedx/SavageWindRecomp/issues/406)).
- **White water:** lakes and puddles no longer stay milky white until the next load ([#362](https://github.com/Revivedx/SavageWindRecomp/issues/362), [#332](https://github.com/Revivedx/SavageWindRecomp/issues/332)).
- **High frame rates:** Magnesis doors open again above 60 fps ([#349](https://github.com/Revivedx/SavageWindRecomp/issues/349), [#388](https://github.com/Revivedx/SavageWindRecomp/issues/388), [#566](https://github.com/Revivedx/SavageWindRecomp/issues/566)), and Master Kohga's entrance no longer
  freezes ([#196](https://github.com/Revivedx/SavageWindRecomp/issues/196), [#455](https://github.com/Revivedx/SavageWindRecomp/issues/455), [#533](https://github.com/Revivedx/SavageWindRecomp/issues/533)).
- **Gyro:** Steam Deck uses its own gyroscope in Gaming mode with no DSU server ([#136](https://github.com/Revivedx/SavageWindRecomp/issues/136)), and aiming is no longer
  inverted and doesn't depend on the frame rate ([#381](https://github.com/Revivedx/SavageWindRecomp/issues/381)).
- **Draw distance:** High keeps its range without losing rock edges, statues, and the bridge near Rito ([#384](https://github.com/Revivedx/SavageWindRecomp/issues/384), [#453](https://github.com/Revivedx/SavageWindRecomp/issues/453)).
- **Map:** stamps stay in place on wide windows ([#514](https://github.com/Revivedx/SavageWindRecomp/issues/514)), parallax on taller displays ([#483](https://github.com/Revivedx/SavageWindRecomp/issues/483)), the Hero's Path line
  ([#441](https://github.com/Revivedx/SavageWindRecomp/issues/441)), the Divine Beast map with the mouse ([#511](https://github.com/Revivedx/SavageWindRecomp/issues/511)), and wheel zoom on the point under the pointer ([#506](https://github.com/Revivedx/SavageWindRecomp/issues/506)).
- **Mouse:** inventory tabs and prompts ([#346](https://github.com/Revivedx/SavageWindRecomp/issues/346), [#360](https://github.com/Revivedx/SavageWindRecomp/issues/360), [#372](https://github.com/Revivedx/SavageWindRecomp/issues/372)), Adventure Log scrolling ([#370](https://github.com/Revivedx/SavageWindRecomp/issues/370)), and many small menu fixes
  ([#376](https://github.com/Revivedx/SavageWindRecomp/issues/376), [#451](https://github.com/Revivedx/SavageWindRecomp/issues/451), [#473](https://github.com/Revivedx/SavageWindRecomp/issues/473), [#486](https://github.com/Revivedx/SavageWindRecomp/issues/486), [#499](https://github.com/Revivedx/SavageWindRecomp/issues/499), [#500](https://github.com/Revivedx/SavageWindRecomp/issues/500)).
- **Linux:** settings are read again, the recorder thread starts ([#397](https://github.com/Revivedx/SavageWindRecomp/issues/397)), `savagewind.log` is written from a terminal
  too ([#527](https://github.com/Revivedx/SavageWindRecomp/issues/527)), HDR white level ([#369](https://github.com/Revivedx/SavageWindRecomp/issues/369)), and Steam's LD_PRELOAD no longer reaches the setup ([#413](https://github.com/Revivedx/SavageWindRecomp/issues/413)).
- **Setup:** every RomFS file and byte is checked ([#472](https://github.com/Revivedx/SavageWindRecomp/issues/472)), and a copy cut short fails instead of being kept ([#390](https://github.com/Revivedx/SavageWindRecomp/issues/390)).
- **Graphics:** quick menu background ([#475](https://github.com/Revivedx/SavageWindRecomp/issues/475)), bloom at high resolutions ([#478](https://github.com/Revivedx/SavageWindRecomp/issues/478)), HUD icons ([#452](https://github.com/Revivedx/SavageWindRecomp/issues/452), [#476](https://github.com/Revivedx/SavageWindRecomp/issues/476)), and FSR motion
  vectors for instanced draws ([#493](https://github.com/Revivedx/SavageWindRecomp/issues/493)).

## Alpha 4.1 (0.4.1-alpha.4) - 2026-11-01

**A quick fix update for Alpha 4.** Extract it over your Alpha 4 folder (Windows) or use the new AppImage (Linux): your
game files, the game code built at setup, saves and settings stay, with no new setup.

On Windows with an AMD card, if the window stays black after updating, reset AMD's shader cache once (AMD Software:
Adrenalin Edition > Gaming > Graphics > Advanced > Reset Shader Cache), or rename the Savage Wind folder. AMD's
driver can keep a damaged cache from an older version ([#339](https://github.com/Revivedx/SavageWindRecomp/issues/339), [#356](https://github.com/Revivedx/SavageWindRecomp/issues/356)).

- **AMD graphics on Windows:** no more "GPU page fault" and device lost at boot or in the first cutscene on AMD's
  26.10 drivers (RX 9070 XT, RX 9060 XT, RX 7000 cards). AMD's shader compiler misread the game's memory past 2 GB in
  one kind of shader; Savage Wind now hands it the memory in two parts, each under 2 GB. Everything stays on, the GPU
  overlap included, so `SAVAGEWIND_GPU_OVERLAP=0` is no longer needed ([#331](https://github.com/Revivedx/SavageWindRecomp/issues/331), [#334](https://github.com/Revivedx/SavageWindRecomp/issues/334),
  [#340](https://github.com/Revivedx/SavageWindRecomp/issues/340), [#339](https://github.com/Revivedx/SavageWindRecomp/issues/339); by conongnang). AMD players rebuild their shader cache once.
- **Crash with the mouse in menus:** opening the inventory, switching Adventure Log tabs or changing weapons with the
  mouse could crash with `c0000005 accessing 0xfff00000001` in the graphics driver. The pointer's highlight box was
  drawn while the frame was still being recorded on another thread ([#333](https://github.com/Revivedx/SavageWindRecomp/issues/333), [#350](https://github.com/Revivedx/SavageWindRecomp/issues/350)).
- **Controller on the map:** the controller takes map navigation back from the mouse as soon as you use it, and
  opening the map with the controller no longer starts it under a still mouse ([#336](https://github.com/Revivedx/SavageWindRecomp/pull/336); by YmirxUwu).
- **Quick weapon selector:** with the mouse, the selector now uses only the wheel, so moving or clicking the mouse no
  longer picks a different item ([#344](https://github.com/Revivedx/SavageWindRecomp/pull/344); by YmirxUwu).
- **Game Over screen:** the mouse now works on Continue and Quit, and on Quit's confirmation
  ([#347](https://github.com/Revivedx/SavageWindRecomp/pull/347); by YmirxUwu).

## Alpha 4 (0.4.0-alpha.4) - 2026-10-31

**The biggest update so far.** Alpha 4 adds the two DLC, runs much faster on discrete GPUs, brings a draw distance
setting, colour grading, HDR10 and AMD FSR 3 frame generation, imports Wii U / Cemu saves, and fixes most of what
players reported on Alpha 3, including the memory that grew over long sessions.

> [!IMPORTANT]
> **No game files are included.** You need your own legally obtained copy of the game, extracted from **your own**
> Nintendo Switch. Savage Wind provides no game files, keys, firmware, dumping or decryption tools, or instructions to
> obtain any of them. The game code is recompiled on your machine, from your files, for your own use only: don't
> share it. This is a fan project, not affiliated with or endorsed by Nintendo.

### Highlights

- **Downloadable content:** The Master Trials and The Champions' Ballad, from your own DLC files. Both are optional.
- **Faster on discrete GPUs:** the game's geometry is kept in video memory instead of being read over PCIe on every
  draw. On an RTX 3060 at 1440p, 72 to 105 fps standing and 70 to 108 fps turning; at 1080p, 81 to 124 fps. 4-6 GB
  cards get it too, in chunks (about +40-50 % on a simulated 4 GB card).
- **CPU and GPU work in parallel**, the driver calls run on a thread of their own, and the game copies about 13 times
  less constant data to the GPU every frame.
- **Draw distance** (Video > Draw distance: Original, Medium, High): trees, rocks, buildings, enemies and grass appear
  further out, and the distant trees fade in as smoothly as at Original.
- **Colour grading** (Options > Colour): presets, exposure, contrast, saturation, temperature and LUTs, with Savage
  Wind's own look offered at setup.
- **HDR10 output**, **AMD FSR 3 frame generation** (Windows) and **TAA**.
- **Import Wii U / Cemu saves** from the new Settings > Saves tab. It backs up your current saves first and asks
  before it replaces them.

### Added

- **Shrine tilt puzzles without a gyro** ([#235](https://github.com/Revivedx/SavageWindRecomp/issues/235), [#272](https://github.com/Revivedx/SavageWindRecomp/issues/272)): while you control a tilt apparatus, tilt it with I/K, J/L and
  U/O (P recentres), drag it with the mouse, or use both sticks on a pad without motion sensors (R3/L3 recentre).
  Switches in Options > Controls; the keys can be rebound.
- **In-game console** ([#284](https://github.com/Revivedx/SavageWindRecomp/issues/284), [#285](https://github.com/Revivedx/SavageWindRecomp/issues/285)): F12 or the key left of 1. `report` and `pos` copy your version, hardware,
  settings and exact place to the clipboard, ready to paste into an issue. Developer commands (teleport, time, input,
  measurements) need `SAVAGEWIND_DEV=1` or a local control socket ([#286](https://github.com/Revivedx/SavageWindRecomp/issues/286)); see `docs/CONTROL.md`.
- **Steam Deck gyro** in the Linux AppImage through SteamDeckGyroDSU, for bow aiming and motion puzzles ([#281](https://github.com/Revivedx/SavageWindRecomp/issues/281)).
- Video > Monitor and Video > Fullscreen mode (borderless or exclusive).
- Window size dropdown, 16:10 fill, and smaller window sizes.
- **Mouse pointer in the menus** ([#234](https://github.com/Revivedx/SavageWindRecomp/issues/234)): the game's own cursor follows the mouse in the pause menu, inventory, map
  and Options. Click to confirm, right-click to go back, drag to turn Link, edge-scroll the map, and click shop
  counts, dialog choices and the Q / E tabs. Options > Controls has a switch for it.
- Native mouse camera, with 1:1 mouse look instead of stick emulation.
- Keys 1-4 for the quick menus. Unbound arrow keys and Enter work in the title, pause and map menus.
- The performance overlay shows the active upscaler and Link's coordinates, and works on any GPU.
- `savagewind.log` starts with the Savage Wind version and source, names each cutscene as it starts, and notes where
  Link is every 30 seconds while he moves, so a log attached to an issue says where the bug happened.
- The game data is read from the romfs folder: no second 15 GB copy at setup.

### Fixed

- **Memory over long sessions ([#237](https://github.com/Revivedx/SavageWindRecomp/issues/237)):** memory the game frees goes back to the system, and finished game threads,
  their timers and closed files are released. Before, every death and area reload left memory and handles behind, and
  long sessions could run out.
- **Crashes:**
  - GTX 10-series (Pascal) at startup ([#36](https://github.com/Revivedx/SavageWindRecomp/issues/36));
  - Intel graphics on a render pass with nothing to draw into ([#132](https://github.com/Revivedx/SavageWindRecomp/issues/132), [#302](https://github.com/Revivedx/SavageWindRecomp/issues/302));
  - the sampler limit ([#239](https://github.com/Revivedx/SavageWindRecomp/issues/239));
  - the Steam Deck on Continue;
  - Adreno on startup ([#207](https://github.com/Revivedx/SavageWindRecomp/issues/207)).
- **Freezes:**
  - the King Rhoam cutscene in exclusive fullscreen ([#224](https://github.com/Revivedx/SavageWindRecomp/issues/224));
  - Master Kohga's entrance at high frame rates ([#196](https://github.com/Revivedx/SavageWindRecomp/issues/196));
  - the start screen's Settings and Game Files ([#276](https://github.com/Revivedx/SavageWindRecomp/issues/276)).
- **AMD and Intel on Windows** are back on the full Vulkan setup ([#85](https://github.com/Revivedx/SavageWindRecomp/issues/85)); RADV fixes on Linux ([#90](https://github.com/Revivedx/SavageWindRecomp/issues/90), [#228](https://github.com/Revivedx/SavageWindRecomp/issues/228)).
- **Rendering:**
  - FOV shadows ([#148](https://github.com/Revivedx/SavageWindRecomp/issues/148), [#162](https://github.com/Revivedx/SavageWindRecomp/issues/162), [#168](https://github.com/Revivedx/SavageWindRecomp/issues/168), [#203](https://github.com/Revivedx/SavageWindRecomp/issues/203), [#264](https://github.com/Revivedx/SavageWindRecomp/issues/264));
  - beach sprites ([#147](https://github.com/Revivedx/SavageWindRecomp/issues/147));
  - NPC speech bubbles ([#84](https://github.com/Revivedx/SavageWindRecomp/issues/84));
  - particle halos and leaf glow ([#129](https://github.com/Revivedx/SavageWindRecomp/issues/129), [#219](https://github.com/Revivedx/SavageWindRecomp/issues/219));
  - frame generation flicker;
  - the black flicker when selecting weapons ([#173](https://github.com/Revivedx/SavageWindRecomp/issues/173));
  - purple specks on the Steam Deck;
  - compressed render targets on integrated GPUs.
- **Wide screens:**
  - the pause menu stays centred at 16:9 ([#238](https://github.com/Revivedx/SavageWindRecomp/issues/238));
  - the world map's picture isn't stretched ([#282](https://github.com/Revivedx/SavageWindRecomp/issues/282), [#253](https://github.com/Revivedx/SavageWindRecomp/issues/253));
  - loading screens keep 16:9 ([#98](https://github.com/Revivedx/SavageWindRecomp/issues/98)).
- **Gameplay:**
  - arrows fly the same at any frame rate ([#144](https://github.com/Revivedx/SavageWindRecomp/issues/144));
  - cucco jumps above 60 fps ([#161](https://github.com/Revivedx/SavageWindRecomp/issues/161));
  - gyro aiming past 90° ([#164](https://github.com/Revivedx/SavageWindRecomp/issues/164)) and motion aiming ([#220](https://github.com/Revivedx/SavageWindRecomp/issues/220));
  - horse names at stables ([#271](https://github.com/Revivedx/SavageWindRecomp/issues/271));
  - Japanese voices with other subtitle languages ([#169](https://github.com/Revivedx/SavageWindRecomp/issues/169));
  - battle music ([#145](https://github.com/Revivedx/SavageWindRecomp/issues/145));
  - the DLC-merged RomFS ([#188](https://github.com/Revivedx/SavageWindRecomp/issues/188)).
- **Controllers** no longer act in the game while its window is in the background ([#301](https://github.com/Revivedx/SavageWindRecomp/issues/301)).
- **Capture software:** OBS's Game Capture no longer shows black or broken frames ([#293](https://github.com/Revivedx/SavageWindRecomp/issues/293)): frames are presented on the
  game's own queue (the same or 1-3 fps more on an RTX 3060).
- **Moving platforms** at high frame rates: Vah Medoh's floor, lifts and gates no longer jolt ([#209](https://github.com/Revivedx/SavageWindRecomp/issues/209)), and shield-surf
  jumps keep their boost at 120 fps ([#305](https://github.com/Revivedx/SavageWindRecomp/issues/305)).
- **HUD text** no longer jumps for a frame above 60 fps ([#263](https://github.com/Revivedx/SavageWindRecomp/issues/263)).
- **Linux:** the overlay's GPU numbers come from the GPU that renders, on PCs with two ([#315](https://github.com/Revivedx/SavageWindRecomp/issues/315)); RADV on GCN chips
  (Vega, Renoir, Polaris) copies render targets instead of feedback loops it drew wrong ([#90](https://github.com/Revivedx/SavageWindRecomp/issues/90), likely [#291](https://github.com/Revivedx/SavageWindRecomp/issues/291)).
- **Setup:**
  - a failed game code build says why ([#113](https://github.com/Revivedx/SavageWindRecomp/issues/113), [#123](https://github.com/Revivedx/SavageWindRecomp/issues/123));
  - mod modules are skipped;
  - the Control Flow Guard crash of the code generator on recent Windows 11: it now starts with CFG off for that
    process only ([#113](https://github.com/Revivedx/SavageWindRecomp/issues/113), [#266](https://github.com/Revivedx/SavageWindRecomp/issues/266));
  - game files without their cutscene videos (the Movie folder) are reported incomplete instead of crashing at the
    first cutscene ([#292](https://github.com/Revivedx/SavageWindRecomp/issues/292));
  - "out of GPU memory" explains itself ([#117](https://github.com/Revivedx/SavageWindRecomp/issues/117)).

### Known

- **Draw distance:** bushes can still pop in at High. Actors stop at 1.15x (Medium) and 1.3x (High) because the
  game leaves some out past that in dense places.
- **AMD's legacy Windows driver** (RX 400/500, Vega) still copies render targets instead of using feedback loops, so
  it's slower ([#261](https://github.com/Revivedx/SavageWindRecomp/issues/261)).
- **Memory:** some small texture objects are still never freed, about 1-2 MB per reload.
- **FSR 3 upscaling** stays hidden: on today's code it costs more than it saves.
- **Stutter the first time a place is seen:** the setup precompiles the shaders, but each new combination of shaders
  and drawing state is put together the first time the game draws it. They're saved and load at the next start, so
  it fades as you play.
- **Linux:** the geometry copy in video memory is Windows-only for now.

### Updating

Replace the files of your Alpha 3 folder with the zip's (Windows), or use the new AppImage (Linux). Your game files,
saves and settings stay. The start screen asks you to build the game code again (Set up game files) once, and the
shader cache is rebuilt as you play.

Thanks to everyone who sent pull requests, reports and logs: Adrià Franch, Benjamin Todd, Boyce Yi, Cainã Costa,
conongnang, Demetter, Fayber, fgabe, Igorms27, Marllon Menezes, Matthew Doe, Moroni Granja, Phosquitos, Preetish
Choudhary, sabeliam, Tchaika1, Tempus3214, wuruoye, Wuawydu, xiaoxue508, YmirxUwu, and more.

## Alpha 3 hotfix (0.3.1-alpha.3, Windows) - 2026-10-25

**For AMD and Intel graphics on Windows.** Since Alpha 3, AMD's and Intel's Windows drivers showed only a black window,
the start screen included, where Alpha 2 drew ([#85](https://github.com/Revivedx/SavageWindRecomp/issues/85)). On
those drivers Savage Wind goes back to Alpha 2's Vulkan setup: three newer features Alpha 3 turned on there
(maintenance5, graphics pipeline libraries and attachment feedback loops) stay off.

- **Nothing else changes.** NVIDIA on Windows and everything on Linux run exactly as in 0.3.0; Linux keeps the 0.3.0
  AppImages.
- **Updating:** replace the files of your 0.3.0 folder with the zip's. Your game files, the game code built at setup,
  saves and settings stay: no new setup.
- **Help us find the cause:** we have no Windows PC with AMD graphics. Each of the three features can be turned back on
  for a test (`set SAVAGEWIND_VK_M5=1`, `set SAVAGEWIND_VK_GPL=1` or `set SAVAGEWIND_VK_FEEDBACK_LOOP=1` in a command
  prompt, then start `savagewind.exe` from it). Tell us in #85 which one brings the black window back, with the
  `savagewind.log`; the other two make the game faster and can then come back on for your GPU.

## Alpha 3 (0.3.0-alpha.3) - 2026-10-24

**The first release for Linux, with a highly experimental build for ARM.** Alpha 3 supports game version 1.9.0. It
adds ultrawide, a field of view slider, motion controls and shader precompilation, builds the game code about five
times faster, and fixes the bugs players reported on Alpha 2.

> [!IMPORTANT]
> **No game files are included.** You need your own legally obtained copy of the game, extracted from **your own**
> Nintendo Switch. Savage Wind provides no game files, keys, firmware, dumping or decryption tools, or instructions to
> obtain any of them, and it never decrypts anything. The game code is recompiled on your machine, from your files, for
> your own use only: don't share it. This is a fan project, not affiliated with or endorsed by Nintendo.

### Downloads

| Build | For | Status |
|---|---|---|
| Windows (zip) | Windows 10 or later, x86-64 | Supported |
| Linux x86-64 (AppImage) | glibc 2.35 or newer (Ubuntu 22.04, Debian 12, Fedora 36, Arch, SteamOS...) | Supported; tested on desktop Linux and the Steam Deck |
| Linux aarch64 (AppImage) | ARM64 Linux with a Vulkan 1.3 driver (Asahi Linux, Snapdragon laptops, Raspberry Pi 5 and other boards) | **Highly experimental** |

> [!WARNING]
> **The aarch64 AppImage is highly experimental.** It is cross-compiled on x86-64 and has never been run on real ARM
> hardware, only its start screen under emulation. It may not set up, start or run at all, and Android isn't
> supported. If you try it, please report what happened, including the details listed in
> [docs/linux.md](docs/linux.md) ("Testing on ARM").

### Game version

- **1.9.0 is the supported version**, the latest one. 1.8.2 still sets up and runs, but a bug is only fixed if it
  also happens on 1.9.0.
- Thai is offered as a text language with 1.9.0.
- The setup checks that the RomFS matches the ExeFS's version.

### New

- **Ultrawide** (#65): with Video > Fill wide screens (on by default), a window or screen wider than 16:9 (21:9,
  32:9) shows more of the world to the sides instead of black bars.
  - The HUD stays 16:9 in the middle. Fades, the loading screen and the menus' backgrounds fill the window.
  - The pause menu, the map and the start screen are shown 16:9, as they are laid out for it.
  - Narrower shapes (16:10, 4:3) keep the 16:9 picture with bars.
- **Field of view**: Video > Field of view, 70% to 150% of the game's own, in play only. Cutscenes and conversations
  keep their framing.
- **Motion controls**: the game's motion aiming and tilt puzzles from the controller's gyroscope (DualSense,
  DualShock 4, Switch controllers, Steam Deck), or from the mouse while holding T. Sensitivity and inversion are in
  Options > Controls. The gyroscope's drift at rest is learnt and removed.
- **Shader precompilation**: the setup can translate and compile all of the game's ~14,000 shaders ahead of time, so
  new places and effects don't stutter. It uses at most about 4 GB of memory while it runs (#56).
- **Button icons for your device**: the game's button prompts, including the HUD's action prompt, gliding and the
  d-pad, show your bound keys and mouse buttons, or Xbox, PlayStation or Nintendo buttons. They switch with the device
  you use.
- **Stick dead zone** for each stick (Options > Controls, 10% by default). It fixes the map's and menus' sticks and
  stick drift (#27).
- **Video options**:
  - VSync (On, Fast, Adaptive, Off) for G-SYNC and FreeSync displays;
  - anisotropic filtering;
  - AMD CAS sharpening;
  - shadow resolution up to 8192.
- **Window size**: your display's own size is listed first, marked "native", and the list wraps around at both ends
  (#59).
- **CPUs without AVX2 / FMA** (#9, #63): on such a CPU the setup builds the game code in a compatible mode, which runs
  slower. The minimum is now a CPU with SSE4.2 (2008 or newer).

### Faster

- **Game code build in about 6 minutes instead of 30** on a 12-thread CPU (#43).
- **Shaders translate and compile about 3x faster** (#38, #48, #49).
- **Steadier frames**: the open world holds 60 fps. Command lists and presents run on a thread of their own.
- **Menus, cutscenes and conversations run at the chosen frame rate**, as with Cemu's FPS++. The menus' cursor and
  animations keep their speed at any frame rate.
- **Pre-rendered movies** play at their own speed while the game keeps its frame rate.

### Fixed

- Trees no longer explode or show a cut ring (#16, #44).
- The pre-rendered cutscenes (the towers' and others) play, with the right picture, instead of crashing (#6, #62).
- Blocky glow on the teleport streaks, glowing weapons and Sheikah lights.
- A crash with the horse whistle (#22).
- Voices in another language than the text (#2).
- The second save's black thumbnail, the black pause and weapon-wheel backgrounds, the flat image after Continue, and
  the sun's missing glare.
- Simplified and Traditional Chinese showed Japanese (#69).
- Command record memory grew with every load (#74, #76).
- The setup now finds the game files in folders with accents or other scripts, and in RomFS folders with other names
  (#66).
- A lost GPU now says what it means and what to try, instead of "sr failed: -4" (#68).
- Denormals with flush-to-zero set were kept instead of flushed (#34).
- `savagewind.ini` edited with Notepad (CRLF line ends) or with trailing spaces is read correctly.
- The Downloadable Content entry is gone from the title menu until DLC is supported (#19).

### Linux and the Steam Deck

- Savage Wind builds on Linux with the SDKs distributions ship: VMA bundled, SDL3 3.2 and older Vulkan headers (#10).
- On AMD's RADV driver, a GPU hang is fixed, feedback loops work, and the game's memory is shared with the GPU as a
  dma-buf.
- On the Steam Deck the Great Plateau went from 15 to a steady 30 fps.

### Known issues

- **Played so far:** the Shrine of Resurrection, the Great Plateau, and a walk through every region on a 100% save
  file. The main quests and the Divine Beasts aren't tested yet, so expect bugs there.
- **Ultrawide is new**: BOTW has many screens and effects we haven't seen at 21:9 or 32:9 yet. If something is cut
  off, misplaced or stretched, please open an issue with a screenshot.
- At high frame rates some cutscenes and conversations end a little sooner than on the console, because a few of
  their waits count frames.
- The faint Y / A / B letters around the gliding prompt don't follow the device yet (Alpha 4).
- GTX 1050 laptops with an Intel GPU next to it (Optimus) can crash at startup; we're still investigating (#36).
  Lower-end GPUs such as the MX130 are too slow for now.
- Magenta patches on some AMD GPUs on Windows aren't confirmed fixed (#26, #59).
- The compatible mode for CPUs without AVX2 hasn't been tested on such a CPU yet.
- DLC isn't supported.

### Coming from Alpha 2

Extract Alpha 3 to a new folder and set the game files up again with your 1.9.0 files: the game code has to be built
again. To keep your progress, copy your `save` folder over.

### Thanks

Thanks to everyone who reported bugs, and to the contributors whose work is in this release:

- **@fgabe**: menus and cutscenes at any frame rate, pre-rendered movies, the stick dead zone, the gyroscope's bias,
  the blocky glow fix and Linux testing.
- **@adriadam10**: the faster game code build, the faster shader translation and the precompilation's memory budget
  (#43, #38, #48, #49, #56).
- **@Igorms27**: game code for CPUs without AVX2 / FMA (#63).
- **@xiaoxue508**: the Chinese language codes and the command record memory investigation (#69, #76).
- **@moronigranja**: building with the SDKs Linux distributions ship (#10).

## Alpha 2 (0.2.0-alpha.2) - 2026-10-21

- The open world: the Great Plateau with its terrain, water, blue sky, shadows and HUD.
- 60 fps by default, or 30, 90, 120 or no limit, with the game at the same speed.
- Native resolution up to 4K or AMD FSR 1; window sizes your display supports, windowed, borderless or exclusive
  fullscreen.
- Settings inside the game's own Options screen; Quit asks with the game's own dialog.
- `savagewind.exe` starts the game once it's set up; Savage Wind Configuration has the setup and the settings.
- A shader and pipeline cache, so places you've already seen don't stutter again.

## Alpha 1 (0.1.0-alpha.1) - 2026-10-17

- The title screen and the opening in the Shrine of Resurrection, lit, with sound, voices and saves, at 30 fps.
- Text and voices in different languages.
- Menus in the game's 11 languages.
- Keyboard and mouse with remappable keys and a mouse camera, and any controller SDL knows.
- An overlay menu and a performance overlay (F10).
