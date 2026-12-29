# Savage Wind Recomp: rules for coding agents

This file is for AI coding tools and the people who run them. Read [CONTRIBUTING.md](CONTRIBUTING.md) too: this file
adds to it. If you are a person using an agent, you are the one who opens the pull request: read the change, run it, and
be able to answer questions about it.

## Before you write code

1. **Fetch the latest `test` and work on top of it.** `main` is an older state.
2. **Check that it isn't done already.** Most rejected pull requests repeat a fix that `test` had, or one the same
   author had already sent. Look in all of these:
   - `git log origin/test --grep='keyword'` (use your remote's name for this repository) and the code itself
   - open and closed pull requests, and the issue's comments
   - [docs/STATUS.md](docs/STATUS.md) and [docs/FAQ.md](docs/FAQ.md), which also list what this project won't do
3. **A new feature starts in
   [Discussions](https://github.com/Revivedx/SavageWindRecomp/discussions)**, not with a pull request. A fix can go
   straight to a pull request.
4. **Fix something you have seen fail.** Don't go through the code looking for things that could fail in theory, and
   don't rewrite, rename or reformat code that works.
5. **One change for each pull request, and only a few open at a time.** One person reviews and tests all of them. If
   yours was closed, don't open it again as a new one: comment on it.

If the task is unclear, or the evidence doesn't support the fix, stop and say so. A good bug report is worth more than
a guess.

## Hard rules

- **No Nintendo files, ever:** no game files, keys, firmware, assets, fonts, shaders, text, generated code
  (`generated/`), disassembly or decompiler output, and no saves. Tests use made-up data.
- **Nothing copied from decompilation projects.** Don't add GPL code. Code or ideas from another project need a
  compatible licence and an entry in [docs/third-party.md](docs/third-party.md).
- **No new library, binary, download or network request** unless it was agreed in the discussion first.
- **Don't touch the player's files.** Work on copies of saves and settings. If a step could overwrite, delete or expose
  game data, keys or saves, stop and ask.
- No personal paths, names or secrets in code, comments, commits or logs you attach.
- Never edit `generated/`: change the generator or the patch that makes it.

## Project map

Savage Wind recompiles the Switch version of the game (1.9.0, the only one supported) into a game code library,
`swgame`, on the player's PC. The program in `runtime/` loads it. Windows and Linux are the main targets. macOS runs
through the same Vulkan renderer (MoltenVK) with the help of contributors; the old Metal backend isn't maintained.

| Where | What |
|---|---|
| `tools/gen.py`, `lifter.py`, `patches.py`, `game_sites.py` | the recompiler, the patches to the game's code, and the addresses they use |
| `runtime/` | what replaces the console: system services, input, sound, settings |
| `runtime/hle/` | replacements of the game's own functions |
| `runtime/nvn/` | graphics: the shader translator (`maxwell/`) and the Vulkan renderer (`vulkan/`) |
| `runtime/ui/` | the menus and their translations (`i18n/`) |
| `tools/test_*`, `tests/`, `make test-*` | tests |

Guides: [Windows build](docs/BUILD-windows.md), [Linux build](docs/linux.md), [control commands](docs/CONTROL.md),
[test routes](docs/PERF-ROUTES.md), [developer notes, in Spanish](docs/SAVAGE-WIND.md).

## Traps we have fallen into

**Game code patches**

- The code is lifted in two ways: portable C on x86-64, native instructions on ARM (Macs, ARM Linux). A helper such as
  `fp_op_s` exists only in the first, and using it directly in a patch stops the setup on every Mac. Use the wrappers in
  `runtime/cpu.h` (`rt_fsub_s`, `rt_fdiv_s`) and run `python3 tools/test_patches_arm.py`.
- Find addresses with patterns in `tools/game_sites.py`, check the instructions you replace in `tools/patches.py`, and
  use `g_site` in the runtime. `_surf_contact` in `patches.py` is a good example.
- A change to the files in the Makefile's `GAMELIB_SRCS` (the generator, the patches, `runtime/cpu.h`...) makes every
  player build the game code again. One in `TRANSLATOR_SRCS` makes them build all their shaders again. Say so in the
  pull request, and avoid it if the runtime can do the same.

**Frame rate**

- The game was made for 30 fps. Game steps, presented frames and generated frames are three different things: use the
  right one, and never count frames where you mean time. Check timing changes at 30, 60 and 120 fps.

**Input**

- Players move their buttons. Test with the default layout, with an Xbox layout ("Swap A and B") and with one single
  action moved, and with "Prompts follow action bindings" on and off.

**Vulkan**

- Read the synchronisation notes in `runtime/nvn/vulkan/vk.h`. Resources a frame may still use go through
  `vk_defer_image` / `vk_defer_view`.
- The game's thread and the render thread both reach some of these functions. Say which threads call yours.
- No undefined GLSL, such as `smoothstep` with its edges reversed: it works on your card and breaks on another.
- `post_image` slots are shared by number: take one that is free on the latest `test`.
- Think of HDR, upscalers, frame generation, ultrawide and ray tracing, and say which ones you tried.

**State**

- The game can restart without closing the program. State of one run is reset with `RT_ON_RESET` (`runtime/hle.h`), and
  no pointer into the game's memory is kept across it.

**Numbers and flags**

- Keep floating-point behaviour and compiler flags as they are, unless the change is about them.

## Adding an option

It must be **off by default, and with it off nothing may change**: no extra work, no key, no prompt. A key that shows
or hides something doesn't change the saved setting. Something that makes the game easier goes in Accessibility or
Cheats.

1. The field in `runtime/settings.h`, and its default, reading and writing in `runtime/settings.c`.
2. Its range and names in `runtime/control_settings.c`; `python3 tools/test_setting_names.py clang` checks them.
3. The row in **both** menus: `runtime/ui/game_options.mm` (Options and Configuration) and `runtime/ui/menu.mm` (F1).
4. Its text in every table in `runtime/ui/i18n/`, next to related texts and not at the end, where every other pull
   request adds its own and conflicts. Then `python3 tools/i18n_check.py`.
5. A line in the guide that covers it, in `docs/`.

A new `SAVAGEWIND_*` variable needs `python3 tools/gen_launch_flags.py`, and is for testing: players get options.

## Style

Follow the code around you: its naming, its error handling and how much it comments. Comments say why, not what the
next line does. Don't write a story of your changes in the comments, and don't leave test code, logs or unused helpers
behind.

## Build and test

The tools need Python with `lz4`, `capstone` and `unicorn` (`tools/venv`). On Windows use the MSYS2 UCRT64 shell and
`tools/venv/Scripts/python.exe`.

```sh
make -j8            # the program, and the game code if generated/ exists (use -j4 if memory runs out)
make gen            # after a change to the generator, a patch or a site; then make again
make runtime-objs   # only compile, without game files
```

Run the tests of what you touched, and these when they apply:

```sh
python3 tools/test_game_sites.py      # patches and addresses
python3 tools/test_patches_arm.py     # patches on ARM
python3 tools/test_layout.py          # the generator
python3 tools/test_simd.py --jobs 8   # floating point and SIMD
python3 tools/i18n_check.py           # any text a player reads
python3 tools/gen_launch_flags.py --check
python3 tools/check_local_decls.py    # any .c file of runtime/
make check-hot-profile                # a function that runs for every draw (needs clang and llvm-profdata)
git diff --check
```

If you add a call to a function in another file, the small tests that compile that file may need a stub for it: build
them. A test must fail without your fix. Don't change a test to make it pass.

**Then play it.** A build and a passing test don't show that a fix works. Use copies of the save and the settings:

- Linux: `tools/linux/test_run.sh`.
- Windows: `SAVAGEWIND_SAVE_DIR` and `SAVAGEWIND_SETTINGS` pointing at the copies, and `SAVAGEWIND_NO_LAUNCHER=1`.
- Without a window: add `SAVAGEWIND_HIDDEN=1`, `SAVAGEWIND_TEST_WARP=plateau` and
  `SAVAGEWIND_INPUT="900:A:8,1400:A:8,1900:A:8"`, which presses Continue. Without that, the run stays on the title
  screen. The draw counts in the log's `[vk] t=` lines show whether it reached the world.

If the program refuses the game code library, it is from another build: run `make gen` and `make` again. Don't edit its
`.id` file.

**Performance:** give frame times before and after, on the same scene, in turns and more than once, with the GPU, driver,
resolution and settings. Say how much two equal runs differ. Fewer calls or copies isn't a gain by itself: if the frame
time didn't change, say that. What helps one setup and changes the picture for others goes behind an option.

## The pull request

- Against `test`, with the template filled in. Follow its checklist honestly: tick only what you did.
- **Write only what you saw.** Say what you tested, where in the game and on which GPU, and list what you didn't test.
  Never invent a run, a number or a cause. "Read in the code, not tried" is a fine sentence.
- For anything that can be seen, add a picture before and after.
- Short and in plain words: what was wrong, why, what changes. No long reports, no copied logs.
- Read the text once it is posted. Shells break backslashes and backticks: pass it from a file (`gh pr create
  --body-file`).
- Keep the authors of work you build on. Don't close, merge or answer other people's issues and pull requests, and
  don't push to `test` or `main`.

What happens next: the maintainer applies the change on a local branch, tests it, and publishes it to `test` in one
commit with a `Co-authored-by` line for each author. The pull request then shows as closed, not merged. That is normal,
and you keep the credit.
