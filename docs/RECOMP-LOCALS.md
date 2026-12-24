# Registers and flags in C locals (`gen.py --locals`)

`make RECOMP_LOCALS=1` (the generator's `--locals`; the default since Alpha 5, `RECOMP_LOCALS=0` turns it off) turns on two passes ported from
[TotK Recomp](https://github.com/valentderah/totk-pc-recomp) (MIT, commit f469c5a; `third_party/totk-pc-recomp/LICENSE`):

- `tools/regs.py`: each generated function copies its 6 most used X registers (or SP) into C locals at its entry and
  works on those. It stores the ones it changed (a forward "dirty" plan over the function's flow) before a call, an
  SVC, a trap, a patch site, a return or a tail exit, and loads them again after: after a call only X0-X18 and X30
  (AAPCS64: the callee keeps X19-X29 and SP), after an SVC, a patch site or a setjmp all of them.
- `tools/flags.py`: NZCV lives in a local `Flags F` (`runtime/cpu.h`). A compare of a known kind keeps its operands, so
  `cmp; b.lt` becomes one C compare; the packed form is computed only where something needs it.

Without the passes every guest instruction loads and stores the Cpu, and clang can keep nothing in host registers,
since every guest store may alias the Cpu. The switch is part of `GAMELIB_ID` (Makefile) and reaches the start
screen's build of the game code (`runtime/gamebuild.c`, `GAMELIB_GENARGS`): a library built one way is never loaded
for the other, and players set up again when it changes.

## Where Breath of the Wild differs from TotK, and what the passes do there

- **setjmp / longjmp.** `main` imports both; libjpeg and libpng in `sdk` use them. A call to the guest setjmp
  (`gen.py setjmp_call`) runs on the Cpu: every dirty register is stored before it, its C (the host setjmp, the guest
  setjmp call) is left on the Cpu, and every local is loaded again after it, on both returns. The HLE longjmp
  (`runtime/hle/setjmp.c`) writes X19-X30 and SP and never returns to its caller, so the trust below never sees it.
  The flags after a setjmp are a call's: read from `c->nzcv` if anything reads them.
- **Patch sites** (`tools/patches.py`). Their hand-written C calls the runtime with `c`, reads and writes any register
  (`c->sp -= 0x30`, `c->x[0] = ...`), returns, calls guest functions and jumps to labels. It runs on the Cpu: dirty
  registers are stored and the flags published before it, its text is left as it is (`regs.OPAQUE`), and every
  register and `F.nz` are loaded again after it and before each of its `goto`s.
- **Other runtime calls with `c`.** SVCs store before and reload everything after. BRK and undefined words store
  before (they do not return). `rt_dispatch` (blr, br, jump table misses, calls outside the module) is a call or a
  tail exit. The cold `<name>_r` copy and functions with an unresolved computed `br` (all-instruction fallback) keep
  everything in the Cpu, as do functions with FP/SIMD inline asm (`--simd asm`, arm64 hosts).
- **Callee-saved trust.** Runtime writes to a running thread's X19-X29/SP: `hle_longjmp` (above); full-Cpu save and
  restore around a guest call (`runtime/pc_cursor.c`, `runtime/hle/nvn_boot.c`), which puts back what it found;
  `runtime/hle/movie.c` and `runtime/nvn/cmdbuf.c` restore X0-X7 only. Kernel threads each have their own Cpu, there
  are no guest fibers, and `ExitThread` / the unwind at shutdown leave by longjmp without returning. `sdk`'s C++
  unwinder (`_Unwind_*`, `__cxa_throw`) has no callers in `main`. So the trust is on; `--no-callee-saved-trust`
  reloads X19-X29 and SP after every call too.
- **Flags after a call.** Unlike TotK Recomp's, a read that can see a callee's (or a patch site's) flags reads them
  from `c->nzcv` (`flags.Plan.load`): what the function does stays the same as without the passes there. A callee
  still does not publish its flags when it returns, so code that reads a callee's flags (no AAPCS64 code does) would
  see the older ones.
- **Spin waits.** Guest code polls memory with plain loads in a loop (`ldr; cmp; b.eq` back to the load) and counts on
  the hardware to see the other core's store. Without locals the loop's own stores to the Cpu kept clang from moving
  the load out of it; with locals the loop stores nothing, clang hoisted the load, and the game hung at boot in
  `f_7000ef62dc` (found by bisecting main's functions). Every backward branch now carries a compiler barrier
  (`asm volatile("" ::: "memory")`), which keeps loads inside loops and leaves the locals in registers.
- **Diagnostics.** The hang watch and crash dumps (`runtime/kernel.c`, `runtime/dispatch.c`) read other threads'
  registers from the Cpu, which can now be older than the locals.

## Registers passed in host registers (`--regabi`, `--plt-direct`; the Makefile's `GENREGABI=1`)

With locals alone a call still goes through memory: the caller stores the registers it changed to the Cpu, the
callee loads the ones it keeps in locals, stores them again when it returns, and the caller loads X0 back. With
`--regabi` every generated function is `uint64_t f(Cpu *c, GFN_PARAMS)` (`runtime/cpu.h`): five slots carry X0, X1,
X2, SP and X19 (`regs.SLOTS`; c plus five is what x86-64 System V passes in registers) and X0 is the return value.
Windows x64 passes only four arguments in registers, so there the runtime uses three slots (X0-X2) and `GENREGABI=1`
is refused.

- **What a function takes.** A first pass over the module plans every function as before and records the slot
  registers it keeps in locals (`Module.wants`; how locals are chosen does not change, since a call's arguments are a
  marker the plan does not count). A direct call or tail call hands the callee exactly those, from the caller's
  locals or its Cpu, and does not store them first (`regs.plan` `passed`); a callee-saved one (SP, X19) the caller
  had changed stays changed after the call. The callee starts those locals from its slots, as changed (`args`). The
  other slots carry whatever is in the register (an empty `asm volatile` output: no instruction).
- **What stays as it was.** A function still stores X0 to the Cpu when it returns, so everything that reads
  `c->x[0]` after a call works unchanged: the runtime, a call through `rt_dispatch`, a library of the other kind.
  `rt_dispatch` hands every slot the Cpu's value (its callers stored everything), calls host (HLE) functions and
  returns their X0, and is a tail call with the same signature at every step. The runtime always calls game code
  this way (`-DSW_RUNTIME`, `GUEST_CALL`, `RT_DISPATCH`), which a library of the older kind (`void f(Cpu *c)`)
  ignores, so one runtime runs both; a patch site's C is rewritten for the convention (`gen.regabi_patch`).
- **Direct PLT calls (`--plt-direct`).** 15% of all calls in the game's own profile are PLT stubs (main calling
  `memcmp` or the TLS getter in sdk), each a trip through `rt_dispatch`. The generator binds each import as
  `runtime/loader.c` does (the module's own symbol, else the first module in load order that defines it; the
  runtime's `HLE_FUNC` names, `--plt-hle`, stay with `rt_dispatch`), and the stub calls that function directly with
  its slots, as the callee takes them (every module's first pass is written first: `--wants-out`, `--wants-in`;
  `gen.py all` does both). The stub checks that its GOT slot holds that address and goes through `rt_dispatch`
  otherwise. Every `rt_dispatch` is also where a thread hands its core to a better one waiting for it
  (`kernel_preempt`); without it the frame rate fell by up to 1.3% although the main thread had 3% less to do. The
  kernel keeps that test in the thread's own Cpu (`preempt`, which generated loops check too), and a direct stub goes
  through `rt_dispatch` when a better thread waits.
- **Indirect calls** (virtual functions, `blr`, calls outside the module) still store every changed register first,
  the target being unknown, but hand the slots as they are to `rt_dispatch_r`, which passes them on instead of loading
  them from the Cpu, and take X0 from its return value (`--no-disp-fwd`: through `rt_dispatch` as before). Measured
  in one start against the same code without it: main thread instructions -0.7%, cycles -0.1 / -0.4 / -0.6%
  (Kakariko, castle, Hateno), fps within noise. `rt_dispatch` reads the core hand-over test from the Cpu too
  (benchopt `dispatch_hand`): instructions -1.6%, cycles -0.1 / -0.6%.
- **Not done: the stores of X2-X18 and X30 at a return** (about one a call, weighted by the game's own profile),
  though AAPCS64 callers never read those registers after a call. `gen.py --measure-liveness` (first pass) finds
  which registers a caller reads after a call before it writes them: in main, X9-X18 and X30 after 4-233 of 442,000
  call sites, also after indirect ones, and 36 functions (9 in subsdk0, 79 in sdk) read X9-X18 on entry, the mark of
  code that does not follow AAPCS64. Leaving those stores out safely would need, per function, every caller known
  (also every indirect one), which the generator cannot see.

Measured on the Steam Deck, native 1280x800, cap 90, both libraries in one start (`GAMELIB_AB`, 8 rounds of 4 s),
against a `--regabi-neutral` build of the same code (the signatures, nothing in the slots; within half a percent of
the old convention), main thread / fps:

| | Kakariko | Hyrule Castle | Hateno |
|---|---|---|---|
| `--regabi` (2026-11-20) | cycles -0.4%, fps +1.1% | -0.3%, +0.2% | -0.7%, +0.4% |
| `--regabi --plt-direct`, hand-over in the stub | cycles -1.3%, instructions -2.8%, fps +0.9% | -1.7%, -2.5%, +0.4% | -2.2%, -3.9%, +1.3% |

A scripted walk with a fixed step ends every leg where the old code does.

## FP/SIMD registers (`--v-locals N`)

The N FP/SIMD registers a function uses most can be locals too (`GENVLOCALS`, 0, none, by default; the
idea is [TotK Recomp](https://github.com/valentderah/totk-pc-recomp)'s, MIT, written anew for this generator). They go
through the same plan as the X registers, as numbers from 100 on: `tools/regs.py` finds them in the C through the macros
that name them (`VREG`, `VW`, `FP_SET`, ...), and each has a form for a local (`VLREG`, `VLW`, `FPL_SET`, ...). A register
that a function also uses in any other form stays in the Cpu. The helpers that take register numbers (structure loads and
stores, `sv_*`) work on the Cpu: what changed is stored before them, and all are loaded after. A call does not load
V8-V15 again: AAPCS64 has the callee keep their low halves, and nobody may count on the high ones.

On AArch64 the FP/SIMD code is inline assembly on the Cpu (`--simd asm`), so nothing changes there.

Off by default: it gains nothing that can be measured. With 8, on a Ryzen 5 5600X and an RTX 3060 at 1280x720, one build of the
runtime gave 136.2 fps and 25.3 ms of processor time a frame in Kakariko, against 135.8 and 25.8 without; at Hyrule Castle 139.3
and 29.6 against 139.9 and 29.8 (four runs each).

## Tests

- `tools/test_locals.py`: random hand-assembled functions (compares and their readers, stack loads and stores, a
  loop, calls, blr, SVCs, patch sites with a `goto`, setjmp/longjmp, tail exits through b, b.cond and br) generated
  through `gen.py` with and without `--locals`, compiled and run against Unicorn (`--regabi`: also with the
  register-passing convention, with and without the return value used; `--v-locals N`: with FP/SIMD instructions too). `--no-callee-saved-trust` and
  `--reg-locals N` test the variants.
- `tools/test_lift.py <nso> <base> [count] [seed] --locals` and `tools/test_simd.py --locals`: every instruction as a
  one-instruction function with locals (`gen.single_with_locals`), against Unicorn.

## Measured (2026-11-01, Ryzen 5 5600X, RTX 3060, 1080p, tools/perf_routes.py, six routes)

- **Main thread:** 4-16% less busy per frame on the full CPU and 13-32% less on 4 cores / 4 threads.
- **CPU per frame:** 5-14% less on the full CPU and 3-17% less on 4 cores / 4 threads.
- **fps:** up 3-10% on the views the GPU or the render thread does not cap (field, castle, Hateno). The render thread
  is runtime code and does not change.
- **Code:** the library is 14% smaller (228 vs 264 MB) and compiles 12% faster.
- **Setup:** generation takes 3.5x as long in Python (main 179 s vs 49 s).

## Against PR #324 (flags only in a local, by Hiorac)

Measured 2026-11-01 on the same base and machine, interleaved, six routes at 1080p.

| | #324 | --locals |
|---|---|---|
| main-thread busy, full CPU | -3.5% | -8.2% |
| main-thread busy, 4 cores / 4 threads | -11% | -26% |
| CPU per frame, full CPU | -4.6% | -8.4% |
| CPU per frame, 4 cores / 4 threads | -6% | -10% |
| library | 241.5 MB | 227.6 MB |
| -O1 instructions, first 400 functions of main | -14% | -23% |

- Both flag passes reach about the same 57,000 functions.
- #324's one idea we lacked, that a jump out of a function stores the flags only when the code it goes to can read
  them, is in `gen.py` (`_entry_flags`).
