# Runtime profile for `PGO=use`

`runtime.profdata` is the profile that `make PGO=use` reads (change it with `PGO_PROFILE=<file>`). It only covers the
runtime (`runtime/`), never the generated game library, and holds execution counters keyed by function names
(`file.c:function`): no game data, no paths.

Made with clang 23.1.3 (MSYS2 UCRT64; the `compiler-rt` and `llvm-tools` packages give `PGO=gen` and `llvm-profdata`)
on Beta 1's `main` with the CPU option mask of PR #989 at its default 3312 (2026-11-25), with `train.py`'s full run: 11 boots, the `play` config (the Original
preset, anti-aliasing off, console shadows, 2560x1440) at all seven `perf_routes.py` places and `taa1080` at four, each
boot through day, a pan, a fly-around, the pause menu and the map, dusk, night, rain, a thunderstorm, snow and dawn.
The file is about 1 MB; its size follows the number of counters in the code, not the play time.

Refreshed because the profile of November 18 had gone stale: 116 runtime commits since, and 19 files (the achievements
among them) had no profile data at all. Measured on a 5600X + RTX 3060 (`PGO=use LTO=thin` both, the same code,
1920x1080, Original preset, the two profiles interleaved over two rounds):

| Route | Old profile | New profile | Change |
| --- | ---: | ---: | ---: |
| Plateau | 150.3 fps | 164.7 fps | +9.6% |
| Castle | 141.5 fps | 154.1 fps | +8.9% |
| Rito Village | 113.5 fps | 126.2 fps | +11.2% |
| Hateno | 154.8 fps | 175.6 fps | +13.4% |

Then retrained the same way once PR #989 was in (its edits had taken the data of `draw_`, `stage_set` and others away):
against `main` before it with the profile above, each build with its own profile, interleaved, Plateau 166.6 -> 175.2
fps (+5.2%), Castle 151.8 -> 159.4 (+5.0%), Hateno 171.6 -> 180.4 (+5.1%), Rito Village 125.4 -> 127.7 (+1.8%).

Retrained again for Beta 1's release (2026-11-27, the same full `train.py` run with `original.ini`): the PRs and
fixes since November 25 had left the old profile stale, and Beta 1 with it measured below the November 25 build.
Interleaved over two rounds on the 5600X + RTX 3060 at 1920x1080 (the November 25 build with its own profile, then
Beta 1 with the old and the new profile):

| Route | November 25 | Beta 1, old profile | Beta 1, new profile |
| --- | ---: | ---: | ---: |
| Plateau | 167.6 fps | 149.7 fps | 175.9 fps |
| Rito Village | 124.7 fps | 116.0 fps | 128.5 fps |
| Castle | 158.5 fps | 158.2 fps | 160.3 fps |
| Hateno | 170.3 fps | 164.3 fps | 175.8 fps |

Retrained for 0.7.2 (2026-12-14, the same full `train.py` run, 12 boots, with #1579's ideas of a 1920x1200 Iris Xe
player's settings as the base ini): the old profile had 123 out-of-date warnings and none for the functions #1214 /
#1216 moved, and the code before it measured below 0.7.0 at Hateno (155-160 fps against 184-187). With this one, 2
warnings. Against the official 0.7.0 zip on the 5600X + RTX 3060 at 1920x1200, interleaved over two rounds, each place
visited twice a round (fps, the mean of four):

| Place | 0.7.0 | This profile |
| --- | ---: | ---: |
| Kakariko | 187.6 | 186.7 |
| Hateno | 182.9 | 178.8 |
| Korok Forest | 189.2 | 186.7 |
| Plateau | 238.5 | 236.9 |

Retrained with 0.7.2's code frozen (2026-12-15, `test` 5ea9bbe6, the same full `train.py` run and base ini, 11 boots): the
Steam Deck changes (#1285-#1288) edit hot functions, and the profile above gave 34 out-of-date warnings and 5 of no
data with them; this one, 2. On the 5600X + RTX 3060 at 1920x1200, hidden, a 240 fps limit (Plateau is at it), the
builds interleaved, Kakariko and Hateno visited twice a round (fps, the mean; rounds):

| Place | 0.7.1 official (2) | Before the Deck changes (2) | 5ea9bbe6, profile above (2) | 5ea9bbe6, this profile (4) |
| --- | ---: | ---: | ---: | ---: |
| Kakariko | 178.6 | 193.9 | 192.8 | 186.8 |
| Hateno | 165.8 | 182.2 | 182.3 | 198.2 |
| Korok Forest | 192.1 | 188.6 | 194.4 | 198.9 |
| Plateau | 238.5 | 236.0 | 239.7 | 239.8 |

Kakariko varies too much to tell the last three apart: one build's visits went from 173 to 217 fps.

Retrained again before the 0.7.2 release (2026-12-20, `test` 007696b1, same run, 11 boots): 17 commits since had changed
27 files of `runtime/nvn/vulkan`, and the profile above gave 33 out-of-date warnings and 2 of no data; this one, 2 and 0.
Same machine and method, three rounds:

| Place | 0.7.1 official | 007696b1, profile above | 007696b1, this profile |
| --- | ---: | ---: | ---: |
| Kakariko | 184.7 | 189.2 | 191.2 |
| Hateno | 170.7 | 190.4 | 199.5 |
| Korok Forest | 187.3 | 197.8 | 197.4 |
| Plateau | 239.4 | 239.8 | 239.6 |

Retrained for 0.7.3 (2026-12-26, `073-next` bc92aeb5, same run, 11 boots, just under two hours with the waits): 437 of the
runtime's 8,168 functions had changed since the profile above, `draw_`, `record` and `stage_set_prepare_in` among them.
With this one the release build gives 2 out-of-date warnings (3 functions) and none of no data. Same machine, three
interleaved rounds, now with the time of day held at noon, so these figures don't compare with the tables above (fps, the
mean; in brackets the lowest and the highest visit):

| Place | 0.7.2 official | bc92aeb5, profile above | bc92aeb5, this profile |
| --- | ---: | ---: | ---: |
| Kakariko | 176.3 (161-188) | 172.4 (164-180) | 182.8 (173-192) |
| Hateno | 164.3 (159-169) | 148.3 (139-153) | 162.2 (158-167) |
| Korok Forest | 156.2 (154-158) | 157.9 (156-159) | 157.5 (156-158) |
| Plateau | 213.7 (213-214) | 212.6 (212-215) | 214.2 (213-217) |

Retrained for 0.8.0 (2026-12-27, `080-next` 49cd49fd, same run, 11 boots): 207 of the runtime's 8,303 functions had
changed since the profile above, `draw_` and `scene_post` among them, and with it that code measured 8% below 0.7.3 at
Hateno. The new one alone left it about 4% below: clang had dropped the counts of `draw_` (the function declared in its
body, "Limits"). With that declaration gone nothing is below 0.7.3. The counter that belonged to it, always 0, was taken
out of the training's data by a script (`draw_`: 1288 counters -> 1287, the same hash); nothing was trained again for
it. The release build gives 2 out-of-date warnings, for the 3 functions that write the profile in the instrumented build
and are empty in this one. Same machine, all in one folder, four interleaved rounds (fps, the mean; in brackets the
lowest and the highest visit):

| Place | 0.7.3 official | This profile, before `draw_` was put right (two rounds) | This profile |
| --- | ---: | ---: | ---: |
| Kakariko | 187.3 (181-194) | 185.0 (182-191) | 190.8 (183-195) |
| Hateno | 172.1 (164-177) | 165.4 (161-170) | 173.8 (166-182) |
| Korok Forest (two rounds) | 189.8 (188-191) | - | 192.6 (190-195) |
| Plateau (two rounds, at the 240 fps limit) | 239.6 (239-240) | - | 239.8 (240-240) |

Earlier profiles, for comparison: the November 18 one (trained on `main` at b948239f with `perf_routes.py` over five
routes, TAA) gave plateau +6.9% and castle +7.3% over the Alpha 6 one it replaced (PR #889, Fayberr's finding). The one
before it (from `test` at 04aa642) measured on a 5700X3D + 3080 Ti against the plain build: with `PGO=use LTO=thin`
plateau 1080p +33%, castle 1080p +23%, plateau 1440p +27%, castle 1440p +19%; PGO alone +28 / +18 / +21 / +17%. A merge
of an old and a new profile was worse than the new one alone: regenerate instead of merging.

## Limits

- A profile only fits the compiler that wrote it. With another clang, `PGO=use` can fail with an "unsupported
  instrumentation profile format version" error: make a new one (below).
- It goes stale as the runtime changes. A function that was edited since loses its data and is built as usual; everything else keeps working. Regenerating every so often keeps the gain. After a change to a hot function (anything in `runtime/nvn/vulkan/` that runs per
  draw), check the `PGO=use` build log for "profile data may be out of date" and retrain if it names more than a few functions.
- That log gives a number, not names. `make check-hot-profile` names the functions that run for every draw and no longer
  fit the profile, in a few seconds and without a build: run it before a change to one is merged. One branch more in
  `draw_` took its profile away, and a nightly in the making measured 8 to 11% slower at Kakariko and Hateno. Put what is
  new in a function of its own and call it without a condition. The ones from before are in `hot_profile_known.txt`.
- The instrumented build must have the same function structure as the normal one: the profile is keyed by a hash of the
  control flow, so `#ifdef SW_PGO_GENERATE` must not add or remove branches or loops in a function that is also profiled
  (`present_locked` calls `pgo_frame()` unconditionally for this reason; both builds have the same statements).

- No function may be declared inside another function's body (`extern uint64_t vk_frame_counter(void);` in the middle of
  `draw_`). When it is defined in another file, clang (21.1.8 and 23.1.3 were tried) gives the declaration a counter that
  nothing adds to, and with `PGO=use` reads it as the count of the function around it: that function is built as one that
  never runs, and no warning says so. `draw_` lost 4% at Hateno that way. Include the header, or declare the function at
  the top of the file; a variable declared in a body does no harm. `tools/check_local_decls.py` finds new ones, and every
  build but a release runs it before it links. The ones from before are in `local_decls_known.txt`.
- **Before the next full training:** move the declarations out of the 15 functions that run often (the first part of
  `local_decls_known.txt`: `texture_info`, `scene_post`, `fg_draw`, `exec_list`...), and take the three out of
  `hot_profile_known.txt`. Not sooner: moved alone, they lose their profile. Already measured with the counts put right
  to match, four rounds against `draw_` alone (2026-12-28): Hateno 173.8 -> 176.2 fps with 5 of 8 pairs up, Kakariko
  190.8 -> 190.8, so no gain was shown and it needs no measuring again.

## Making a new profile

```
make PGO=gen B=build-gen RELEASE=1 build-gen/savagewind.exe       # (copy swgame.dll, swgame.dll.id and nvngx_dlss.dll next to the exe)
LLVM_PROFILE_FILE=<dir>/rt-%p.profraw python tools/pgo/train.py --exe build-gen/savagewind.exe --tree . \
    --data-root <own set-up data root> --save <folder with save_0> --ini <savagewind.ini> --out <runs dir> --profiles <dir> \
    --env SAVAGEWIND_VK_CPU_OPTS=<the mask the game is played with, if any>
llvm-profdata merge -o tools/pgo/runtime.profdata <dir>/*.profraw   # skip the near-empty files of a re-exec parent
make PGO=use B=build-pgo RELEASE=1 build-pgo/savagewind.exe                # read the log for "out of date" warnings
```

`train.py` boots the instrumented runtime once per place and config, plays a list of scenes over the control socket (day,
a camera pan, a fly-around that streams in new ground, the pause menu and the map, dusk, night, rain, a thunderstorm,
snow, dawn), and ends each boot with `exit`, which makes the runtime write its profile (`runtime/control.c` `pgo_dump`).
Two configs: `play` (the player's own settings at the main monitor's size, all `perf_routes.py` places) and `taa1080` (TAA at
1080p, high shadows, four places). A full run is about 65 minutes; `--quick` is a smoke test (a few seconds per scene,
`--routes plateau --configs play` for one boot).

The runtime appends a snapshot of the counters every 3000 presented frames and at the end, and resets them after each
write, so the snapshots add up to the run (without the reset, the early frames were counted again in every later
snapshot). On Windows a boot can re-exec itself when the guest address space is taken: the parent leaves a near-empty
profraw (skip it when merging) and `train.py` retries a boot once. Use a data root of its own (the
first boot compiles shaders for about two minutes, so give `--boot` 420) and a scratch copy of a save, never the player's.

For a quick profile without `train.py`, run `perf_routes.py` over the routes with the same `LLVM_PROFILE_FILE`:
`python tools/perf_routes.py run --exe build-gen/savagewind.exe --routes kakariko field hateno korok rito ...`. Regenerate
instead of merging a new profile with an old one: a merge of the two was worse than the new one alone.

## Linux (`runtime-linux.profdata`)

`tools/linux/package.sh` builds the x86_64 AppImage's runtime with `PGO=use LTO=thin` and this profile
(`SW_NO_PGO=1` builds it plain). Made with clang 21.1.8 (the build container's version) on a Steam Deck OLED
(SteamOS 3.9.5, RADV), from four instrumented runs of about two minutes each, native 1280x800, High shadows, the
upscaler off, the game code built with the default flags: starts into Hyrule Castle, Kakariko, Hateno and Rito,
scripted walking and camera turns at a 90 and a 45 frame cap, and one `goto` to another place in each (loading,
first draws). The switches of `runtime/benchopt.h` at their defaults. Trained on `test` 639bdbb with the Steam Deck
changes on top (2026-12-08).

Measured on that Deck at 15 W against the plain build of the same source (no profile, no LTO), Hyrule Castle,
uncapped, two starts each (with the profile made the same way on the base before, 381b85c): 76.0 -> 80.2 fps (+5.5%), the render thread's CPU time a frame 12.5 -> 9.8 ms (-21%),
all threads 48.9 -> 46.9 ms.

Retrained on the same Deck for 0.7.2 (2026-12-20, `test` 007696b1), as one `tools/pgo/train.py --configs play` run
with the window at 1280x800 (seven places, a boot each, about 7 minutes a boot): the profile above had gone stale for 236 of
4,419 functions, this one 2. Against the profile above, same code, `SAVAGEWIND_HANDHELD=0` (no handheld frame cap),
render scale 150, three interleaved rounds: Hyrule Castle 63.2 -> 63.5 fps, Kakariko 68.0 -> 68.8, Hateno 69.7 -> 69.2,
Plateau 80.3 -> 79.8 (within the noise: at that scale the GPU sets the pace).

Retrained the same way for 0.7.3 (2026-12-26, 7e0e96f6; seven boots of about 7 minutes, 48 in all): the profile above had
gone stale for 261 of 5,176 functions and had no data for 20 files, this one 3 and 0. Against the profile above, same
code, method and settings, three interleaved rounds (fps, the mean):

| Place | Profile above | This profile |
| --- | ---: | ---: |
| Hyrule Castle | 61.6 | 63.2 |
| Kakariko | 65.1 | 67.4 |
| Hateno | 67.5 | 68.9 |
| Plateau | 79.0 | 79.2 |

The rounds of one place differ by up to 5.4 fps with the profile above and by up to 2.4 with this one.

To make it again, inside the build container (which has `libclang-rt-21-dev` for the instrumented link):

```
make PGO=gen B=build/linux/x86_64/pgogen DEPS=$PWD/build/linux/x86_64/deps ARCH=x86_64 build/linux/x86_64/pgogen/savagewind
# run it with LLVM_PROFILE_FILE=<dir>/rt-%p.profraw and SAVAGEWIND_EXIT_AT=<script frame>, or play 3000 frames or more
llvm-profdata-21 merge -o tools/pgo/runtime-linux.profdata <dir>/*.profraw
```
