# Credits and third-party licenses

[Back to the README](../README.md)

- **[LAS Recomp](https://github.com/peiikai/LASRecomp)** by peiikai - the recompiler, the runtime and most of what
  this project is built on (MIT).
- [Ryujinx](https://github.com/Ryujinx/Ryujinx) (MIT) - its shader decoder was the reference for instruction field
  layouts.
- [TotK Recomp](https://github.com/valentderah/totk-pc-recomp) by Valiantsin Dzerakh (MIT) - the generator passes that
  keep registers and flags in C locals (`tools/regs.py`, `tools/flags.py`, the flag helpers in `runtime/cpu.h`), the
  resolver of the game code's jump tables (`tools/jumptables.py`), and
  the rule for skipping a draw whose pipeline is still building and linking ready stages inline (`TOTK_PIPE_SKIP`;
  `runtime/nvn/vulkan/exec.c` one_shot_target, link_now; `third_party/totk-pc-recomp/LICENSE`).
- [RenoDX](https://github.com/clshortfuse/renodx) (MIT) - the HDR tonemap approach and the ported MacLeod-Boynton,
  PsychoV test17 and Neutwo shader code: game mod by souperman9, tonemapper by Musa, RenoDX by ShortFuse (Carlos
  Lopez Jr.), RenoVK fork by Ritsu, and the TotK port by ProSep ([totk-pc-recomp#281](https://github.com/valentderah/totk-pc-recomp/pull/281));
  see `docs/hdr.md`.
- HeshamRTL by Hesham ([7akeem0](https://github.com/7akeem0)) - Arabic letter shaping and right-to-left layout for the
  game's text (`runtime/arabic.cpp`, `runtime/arabic.h`, their tests). HeshamRTL itself is not MIT; its author licenses
  this adaptation under this project's MIT License. The joining table (`runtime/arabic_tables.inc`,
  `tools/arabic_tables.py`) comes from Unicode's character names ([Arabic text packs](ARABIC.md)).
- The Recomp Achievements channel's public specification, version 1: `runtime/launcher_channel.c` is our own, written
  from it, without that project's library ([Reporting achievements](LAUNCHER-ACHIEVEMENTS.md)).
- The NUP container format's specification, version 1 (MIT): the reader (`runtime/nup.c`) and the writer (`runtime/nup_write.c`) are our
  own, written from it.
- [rx580-SavageWindRecomp](https://github.com/Pedro-Cesar-Rocha/rx580-SavageWindRecomp) by Pedro Cesar Rocha (MIT) -
  DualSense Bluetooth 3 kHz HID output report `0x32` framing (`bt_crc_step`, `bt_s8`, `bt_build_report` in
  `runtime/hle/dualsense_haptics.c`) adapted from its `dualsense.c`. The underlying hardware byte layout was documented by
  [SAxense](https://apps.sdore.me/SAxense) ([egormanga/SAxense](https://github.com/egormanga/SAxense)) and
  [ds5-bt-haptics](https://github.com/yyusvf/ds5-bt-haptics) / [DS5Dongle](https://github.com/awalol/DS5Dongle) (no
  MPL-2.0 source code copied).
- [envytools](https://github.com/envytools/envytools) - NVIDIA GPU documentation used for the shader translator.
- The Switch homebrew community's documentation ([Switchbrew](https://switchbrew.org)).
- [Ghidra](https://github.com/NationalSecurityAgency/ghidra) and the
  [Switch Loader](https://github.com/Adubbz/Ghidra-Switch-Loader) - used for reverse engineering (not bundled).
- Libraries: [SDL 3](https://libsdl.org) (zlib), [FFmpeg](https://ffmpeg.org) (LGPL),
  [Dear ImGui](https://github.com/ocornut/imgui) (MIT),
  [NVIDIA DLSS](https://github.com/NVIDIA/DLSS) (NVIDIA's own license; neither shipped nor linked: on Windows and Linux
  x86-64 PCs with an NVIDIA driver the setup downloads NVIDIA's libraries and `LICENSE.txt`),
  [Intel XeSS](https://github.com/intel/xess) (Intel Simplified Software License; neither shipped nor linked: on Windows
  PCs with an Intel graphics card the setup downloads Intel's DLL and `LICENSE.txt`; the API headers in
  `third_party/xess` are MIT),
  [Vulkan Memory Allocator](https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator) (MIT),
  [SMAA](https://github.com/iryoku/smaa) (MIT), [AMD FidelityFX Super Resolution 1](https://github.com/GPUOpen-Effects/FidelityFX-FSR)
  (MIT), [AMD FidelityFX CAS](https://github.com/GPUOpen-Effects/FidelityFX-CAS) (MIT),
  [AMD FidelityFX SDK 1.1.4](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/v1.1.4) (MIT: FSR 3 frame
  generation),
  [Fira Sans](https://github.com/mozilla/Fira) (SIL OFL 1.1), [Noto Sans Thai](https://github.com/notofonts/thai)
  (SIL OFL 1.1), [Noto Sans Hebrew](https://github.com/notofonts/hebrew) (SIL OFL 1.1),
  [Font Awesome Free 6](https://fontawesome.com) (font: SIL OFL 1.1; icons: CC BY 4.0), [stb_image / stb_image_write](https://github.com/nothings/stb)
  (public domain / MIT), [shaderc](https://github.com/google/shaderc)
  (Apache 2.0), [Zstandard](https://github.com/facebook/zstd) 1.5.7 (used under its BSD license, not the GPL one it also offers; `third_party/zstd`), [Zig](https://ziglang.org) (MIT), [Capstone](https://www.capstone-engine.org) (BSD),
  [Unicorn](https://www.unicorn-engine.org) (GPL 2.0), [python-lz4](https://github.com/python-lz4/python-lz4) (BSD).
- [Unicode Han Database (Unihan)](https://www.unicode.org/Public/UCD/latest/ucd/Unihan.zip) - the readings behind the
  menus' pinyin search, `kMandarin` of `Unihan_Readings.txt` (`runtime/pinyin_data.inc`, `tools/gen_pinyin_table.py`;
  Unicode License v3, `third_party/unihan/LICENSE.txt`).
- Colour LUTs from [FreshLUTs](https://freshluts.com), CC0 1.0, renamed: "Savage Wind" is
  [CINEMA 3](https://freshluts.com/luts/219) and "Dormant" is [CARIBE](https://freshluts.com/luts/217), both
  uploaded by Andy; "Ember" is [powerful cold](https://freshluts.com/luts/107), uploaded by sagi hershkovich
  (`third_party/luts/README.md`).
- Clarity (Video > Colour > Clarity) is the Clarity graphic pack of Cemu, remade for this project: the looks' names and
  numbers are the pack's own presets, from
  [Cemu's graphic packs](https://github.com/cemu-project/cemu_graphic_packs) (CC0 1.0), by Jamie and Kiri with Crementif;
  the presets by Serfrost, Bruz, CellHunter, Jamie, t3nka, The Complaining Gamer, Visk, Silentverge, Godot, Hexaae, MaranBr,
  YeMaoWuXin and Cobalt. Their LumaSharpen, Levels, Curves and Vibrance passes are ports of
  [SweetFX](https://github.com/CeeJayDK/SweetFX) by CeeJay.dk (MIT, `third_party/sweetfx/LICENSE`); the other passes are this
  project's own. [Clear Skies](https://github.com/devall96/ClearSkies) by devall96 (MIT), which brings Clarity to the
  recompilation as a Vulkan layer, was the inspiration for having it built in and what we compared our pictures with; none
  of its code is used.

## What the Windows release bundles

The Windows release zip also bundles, unchanged unless noted, under their own licenses:

- FFmpeg 9.0.2 (libavcodec, libavformat, libavutil, libswscale), LGPL 2.1 or later: built from the official
  [source](https://ffmpeg.org/releases/ffmpeg-9.0.2.tar.xz) as LGPL only, without GPL or nonfree parts, by
  [tools/build_deps_windows.sh](../tools/build_deps_windows.sh). They are separate DLLs: you can replace them with your
  own build of the same version.
- From [MSYS2](https://packages.msys2.org) (UCRT64, sources there): SDL 3.4.18 (zlib), shaderc 2026.4 (Apache 2.0),
  libiconv 1.19 (LGPL 2.1 or later), the GCC 16.2 runtime (libgcc, libstdc++: GPL 3 with the GCC Runtime Library
  Exception) and winpthreads (MIT and BSD).
- Zig 0.17.0 (MIT; its bundled LLVM, Clang and LLD: Apache 2.0 with LLVM Exceptions; the MinGW-w64 headers and
  runtime: their own permissive licenses), trimmed to what the game code build uses.
- `swgen/`, this project's generator frozen with PyInstaller 6.22 (GPL 2.0 with the bootloader exception): Python
  3.14 (PSF License) and python-lz4 4.4.5 (BSD). Capstone and Unicorn are only used by our own tests and tools.
- AMD FidelityFX SDK 1.1.4 (MIT, `FidelityFX-LICENSE.txt`), compiled into savagewind.exe: FSR 3 frame interpolation,
  optical flow and the Vulkan backend, from [its source](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/v1.1.4)
  with two alignment fixes (`third_party/FidelityFX/README.md`) and shaders compiled by `tools/ffx_shaders.py`.
- Zstandard 1.5.7 (under its BSD license, `Zstandard-LICENSE.txt`), compiled into savagewind.exe: it reads and writes NUP
  files. `zstddeclib.c` is the decoder and `zstdcomplib.c` the compressor, each joined into one file from the sources of the
  v1.5.7 release, unchanged.
- The Fira Sans font, Medium and SemiBold (SIL OFL 1.1, `FiraSans-OFL.txt`), and the Noto Sans Thai and Noto Sans
  Hebrew fonts, Medium, for the menus in Thai and Hebrew (SIL OFL 1.1, `NotoSansThai-OFL.txt`,
  `NotoSansHebrew-OFL.txt`).
- Font Awesome Free's solid icons (`fa-solid-900.ttf`, by Fonticons, Inc.; the font under SIL OFL 1.1, the icons
  under CC BY 4.0: `FontAwesome-LICENSE.txt`), the same icons as SWMM+, for the menus' sidebar and buttons.
- Four passes ported from SweetFX (MIT, `SweetFX-LICENSE.txt`), in Video > Colour's looks.
- Three colour LUTs in `colour-luts/` (CC0 1.0, from FreshLUTs: see "Credits" and `colour-luts/README.md`).
