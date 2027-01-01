"""Generate C for a whole NSO module.

Usage: gen.py <name> <nso> <layout.txt> <outdir> [--hle hle_symbols.txt] [--chunk N] [--simd asm|c]
       gen.py layout <exefs> <outdir>
       gen.py all <exefs> <outdir> [--hle hle_symbols.txt] [--simd asm|c]
       gen.py mod <nso> <base> <outdir> [--hle hle_symbols.txt] [--simd asm|c]

The module's guest address comes from layout.txt, which `gen.py layout` writes (with layout.c) from the exefs
(tools/layout.py). `all` does that and then generates every module into <outdir>/<name>, with --hle for all of them
but main (`make gen`).

`mod` generates a code mod's module (runtime/codemods.c) at a guest address, with its own layout.c, for a library of
its own. `patch` generates the functions of a game module that a mod's code patches change (--changes), the same way.

The main module has to be a game version Savage Wind supports (tools/game_sites.py VERSIONS): its sites are looked
up there, for tools/patches.py and for the runtime (layout.c). --any-version takes any main module whose sites the
patterns all find (bringing up a new version); --no-sites generates without sites or patches (the made-up modules
of tools/test_layout.py).

--simd: FP/SIMD/CRC32 as AArch64 inline asm (default on arm64 hosts) or portable C (default elsewhere).

--locals: each function keeps its most used registers (tools/regs.py) and its flags (tools/flags.py) in C locals
instead of the Cpu, so clang can hold them in host registers (docs/RECOMP-LOCALS.md). --reg-locals N: how many
registers (default 6); --no-callee-saved-trust: reload X19-X29 and SP after every call too. The Makefile's
RECOMP_LOCALS=1 (the default) passes --locals, and the start screen's build (runtime/gamebuild.c) the same.

--regabi (with --locals; the Makefile's GENREGABI=1, compiled with -DSW_REGABI=1): every function is
uint64_t f(Cpu *c, GFN_PARAMS) (runtime/cpu.h): five slots carry X0, X1, X2, SP and X19 (regs.SLOTS) in host registers
and X0 comes back as the return value. A first pass over the module finds the registers each function keeps in locals
(Module.wants); a direct call or tail call hands its callee those in the slots instead of storing them to the Cpu,
and the callee starts its locals from them instead of loading them. --no-reg-ret: a caller loads X0 from the Cpu
after a call as before (the callee still returns it). --wants-out DIR: only that first pass, written to
DIR/<module>.wants; --wants-in DIR: the first pass's results of every module, read back (gen_only.py runs the modules
that way, so a call into another module knows what its callee takes).

--plt-direct (with --regabi: and --wants-in): a PLT stub (adrp x16; ldr x17, [x16, #o]; add x16, x16, #o; br x17) whose import the
loader binds to a function of the game code (runtime/loader.c resolve: the module's own symbol, else the first
module in load order that defines it) calls that function directly instead of through rt_dispatch, and takes what it
takes. It checks that the slot holds that address (a runtime that replaces the function with a host one binds it
elsewhere: HLE_FUNC, and hle_override re-points the slot) and goes through rt_dispatch otherwise. --plt-hle FILE: names the runtime replaces (HLE_FUNC), left to
rt_dispatch without the check.
"""
import argparse
import bisect
import faulthandler
import functools
import hashlib
import json
import multiprocessing as mp
import os
import platform
import re
import shutil
import struct
import sys
import time
from collections import Counter

TOOLS_DIR = os.path.dirname(os.path.abspath(__file__))
if TOOLS_DIR not in sys.path:
    sys.path.insert(0, TOOLS_DIR)

import flags  # noqa: E402
import game_sites  # noqa: E402
import jumptables  # noqa: E402
import layout  # noqa: E402
import patches  # noqa: E402
import regs  # noqa: E402
from analyze import eh_frame_extents, eh_frame_functions  # noqa: E402
from lifter import Insn, Lifter, Unsupported, emit_asm_batch, hx, sext  # noqa: E402
from nso import Nso, R_AARCH64_JUMP_SLOT, R_AARCH64_RELATIVE, header  # noqa: E402

# An instruction's C reads the flags (Module._reads_flags; from PR #324 by Hiorac)
FLAG_READ = re.compile(r'\b(?:COND_|FLAG_)|\b(?:adc|sbc|adcs|sbcs)\d+\(|c->nzcv(?! =)')


def sext26(w):
    v = w & 0x03FFFFFF
    return v - 0x04000000 if v & 0x02000000 else v


def fname(a):
    return f'f_{a:x}'


SETJMP_SYMS = ('setjmp', '_setjmp', '__setjmp')
# A lifted instruction that works on the FP/SIMD registers (simd_c.py's helpers and accessors)
CPU_OWN_USES = 9000
# A function whose normal path is the all-instruction fallback (an unresolved jump table: a label on every instruction
# and a switch over all of them) is a nest of thousands of loops to LLVM, and its LICM scalar promotion takes minutes
# from a few thousand instructions on. In 1.9.0 two are that big, 3,964 and ~5,400 instructions: 6 and 22 minutes with
# the setup's zig on a Steam Deck, while its build sat at 95% (#1771); the next, 1,941, takes 23 s. A file holding one
# starts with NO_PROMOTION and is compiled without that promotion (runtime/gamebuild.c, Makefile GENFLAGS_NOPROMO).
NO_PROMOTION = '// swgen: no-licm-promotion\n'
NO_PROMOTION_INSNS = 3000
FP_OP = re.compile(r'c->v\[|\bV[A-Z]*[0-9]*\(|\b(?:fp|sl|rt_v)\w*\(')


@functools.lru_cache(maxsize=1 << 18)
def is_fp_op(code):  # (most lines of the game's code come up many times)
    return FP_OP.search(code) is not None


def setjmp_call(t, ret, regabi=False):
    """A call to the guest setjmp. The recompiled code can't resume in the middle of a function, where the guest
    longjmp returns to, so the call gets a host setjmp in the C function of the caller (runtime/hle/setjmp.c):
    the guest longjmp (HLE) restores the registers the guest setjmp saved and jumps back here with x0 set."""
    call = f'{fname(t)}(c, REGABI_CPU(c))' if regabi else f'{fname(t)}(c)'
    return (f'{{ jmp_buf *hb_ = rt_setjmp_slot(c, c->x[0]); '
            f'if (!setjmp(*hb_)) {{ c->x[30] = {hx(ret)}; {call}; }} }}')


def regabi_patch(text):
    """A patch site's C (tools/patches.py, written for void f(Cpu *c)) for --regabi: the guest functions it calls
    and declares, rt_dispatch and its returns in the calling convention of the functions around it. It runs on the
    Cpu, so the slots carry the Cpu's values and X0 is returned from it."""
    text = re.sub(r'extern void (f_[0-9a-f]+)\(Cpu \*\);', r'extern uint64_t \1(Cpu *, GFN_PARAMS);', text)
    text = re.sub(r'\b(f_[0-9a-f]+)\(c\)', r'\1(c, REGABI_CPU(c))', text)
    # (a hook that takes the native function: the call may follow other statements, as tools/patches.py _replace_call's
    # store of x30 does)
    text = re.sub(r'(\(Cpu \*, void \(\*\)\(Cpu \*\)\); [^{}]*?\(c, )(f_[0-9a-f]+)\)', r'\1(void (*)(Cpu *))\2)', text)
    text = text.replace('rt_dispatch(c)', 'rt_dispatch(c, REGABI_CPU(c))')
    return re.sub(r'\breturn;', 'return c->x[0];', text)


def sanitize(sym):
    return 'hle_' + re.sub(r'[^A-Za-z0-9_]', '_', sym)


class Locals:
    """gen.py --locals: registers per function in locals (tools/regs.py), and the registers a call leaves alone."""

    def __init__(self, n=regs.LOCALS, callee_saved=True, v=0):
        self.n = n
        self.v = v
        self.kept = regs.CALLEE_SAVED if callee_saved else frozenset()


class Module:
    def __init__(self, name, path, base, simd='asm', locals_=None):
        self.name = name
        self.nso = Nso(path)
        self.base = base
        n = self.nso
        self.image = n.image
        self.lo = base + n.text[0]
        self.hi = base + n.text[0] + n.text[1]
        self.words = struct.unpack(f'<{n.text[1] // 4}I', bytes(n.image[n.text[0]:n.text[0] + n.text[1]]))
        self.lifter = Lifter(base, simd)
        self.cache = {}
        self.stats = Counter()
        # the functions as compiled: discovery may split one into several C functions, a jump table spans all of it
        self.fdes = sorted((base + a, base + b) for a, b in eh_frame_extents(n) if b > a)
        self.fde_starts = [a for a, _ in self.fdes]
        self.jt_cache = {}
        self.setjmps = self.setjmp_targets()
        self.sites, self.patches = {}, {}  # (main: tools/game_sites.py, tools/patches.py)
        self.locals = locals_  # Locals, or None: registers and flags stay in the Cpu
        self.entry_flags = {}  # (_entry_flags)
        self.regabi = False    # --regabi: the register-passing calling convention (runtime/cpu.h GFN_PARAMS)
        self.reg_ret = True    # (--regabi) a caller takes X0 from the call's return value
        self.wants = {}        # (--regabi) function -> the registers it takes from its slots (the first pass)
        self.pass1 = False     # (--regabi) the first pass: emit_function only fills wants
        self.measure_liveness = False   # (--regabi first pass) _liveness
        self.disp_fwd = False  # (--regabi) indirect calls through rt_dispatch_r with the slots
        self.live_after, self.reads_scratch = Counter(), []
        self.plt = {}          # (--plt-direct) PLT stub -> (GOT slot, the function the loader binds it to)

    def in_text(self, a):
        return self.lo <= a < self.hi and a % 4 == 0

    def in_image(self, a, n=1):
        img = getattr(self, 'image', None)
        return img is not None and self.base <= a and a + n <= self.base + len(img)

    def read(self, a, size, signed=False):
        return int.from_bytes(self.image[a - self.base:a - self.base + size], 'little', signed=signed)

    def fde(self, a):
        """(start, end) of the eh_frame function holding a, or None (code without unwind info)."""
        i = bisect.bisect_right(self.fde_starts, a) - 1
        if i >= 0 and a < self.fdes[i][1]:
            return self.fdes[i]
        return None

    def word(self, a):
        return self.words[(a - self.lo) // 4]

    def setjmp_targets(self):
        """Addresses whose call is a call to setjmp: the function itself (a module defining it) and the PLT stubs
        bound to it (adrp x16; ldr x17, [x16, #o]; add x16, x16, #o; br x17 through a JUMP_SLOT slot of it)."""
        n, b = self.nso, self.base
        out = {b + v for s, info, shndx, v, size in n.syms if shndx and s in SETJMP_SYMS}
        slots = {b + off for off, typ, si, add in n.relocs
                 if typ == R_AARCH64_JUMP_SLOT and si < len(n.syms) and n.syms[si][0] in SETJMP_SYMS}
        if not slots:
            return out
        for a in range(self.lo, self.hi - 12, 4):
            w = self.word(a)
            if (w & 0x9F00001F) != 0x90000010 or self.word(a + 12) != 0xD61F0220:  # adrp x16 ... br x17
                continue
            ld = self.word(a + 4)
            if (ld & 0xFFC003FF) != 0xF9400211:  # ldr x17, [x16, #imm]
                continue
            page = sext(((w >> 29) & 3) | ((w >> 5) & 0x7FFFF) << 2, 21) << 12
            if (a & ~0xFFF) + page + ((ld >> 10) & 0xFFF) * 8 in slots:
                out.add(a)
        return out

    def plt_stubs(self):
        """PLT stubs of this module: address -> (its GOT slot, the JUMP_SLOT relocation's symbol index)."""
        n, b = self.nso, self.base
        slots = {b + off: si for off, typ, si, add in n.relocs if typ == R_AARCH64_JUMP_SLOT and si < len(n.syms)}
        out = {}
        for a in range(self.lo, self.hi - 12, 4):
            w = self.word(a)
            if (w & 0x9F00001F) != 0x90000010 or self.word(a + 12) != 0xD61F0220:  # adrp x16 ... br x17
                continue
            ld, add = self.word(a + 4), self.word(a + 8)
            if (ld & 0xFFC003FF) != 0xF9400211 or (add & 0xFFC003FF) != 0x91000210:  # ldr x17, [x16, #o]; add x16, x16, #o
                continue
            page = sext(((w >> 29) & 3) | ((w >> 5) & 0x7FFFF) << 2, 21) << 12
            slot = (a & ~0xFFF) + page + ((ld >> 10) & 0xFFF) * 8
            if slot in slots and slot == (a & ~0xFFF) + page + ((add >> 10) & 0xFFF):
                out[a] = (slot, slots[slot])
        return out

    def lift(self, a):
        ins = self.cache.get(a)
        if ins is None:
            try:
                ins = self.lifter.lift(self.word(a), a)
            except Unsupported as e:
                self.stats['unsupported'] += 1
                ins = Insn('trap', f'rt_udf(c, {hx(a)}); /* {e} */')
            self.cache[a] = ins
        return ins

    def boundaries(self):
        n, b = self.nso, self.base
        starts = set()
        for a in eh_frame_functions(n):
            starts.add(b + a)
        starts.update(b + n.dyn[tag] for tag in (12, 13) if tag in n.dyn)  # DT_INIT, DT_FINI
        for name, info, shndx, value, size in n.syms:
            if shndx and (info & 0xF) == 2:
                starts.add(b + value)
        for off, typ, sym, add in n.relocs:
            if typ == R_AARCH64_RELATIVE:
                starts.add(b + add)
        starts = sorted(a for a in starts if self.in_text(a))
        return starts

    # ------------------------------------------------------------ jump tables

    def jump_table(self, br_pc, entry, end):
        """Resolve `br xN` targets from a bounds-checked jump table, or None. The table's base, its index
        math and its targets can be anywhere in the function the br belongs to (its eh_frame range), also
        outside the piece entry..end that discovery made of it; code without an FDE is just entry..end."""
        lo, hi = self.fde(br_pc) or (entry, end)
        key = (br_pc, lo, hi)
        if key not in self.jt_cache:  # (discovery scans a piece again each time it is split)
            self.jt_cache[key] = jumptables.resolve(self, br_pc, lo, hi)
        return self.jt_cache[key]

    def _sets_flags(self, a):
        ins = self.lift(a)
        if ins.kind == 'asm':
            return ins.asm.flags
        return ins.kind == 'op' and re.search(r'\b(adds|subs|adcs|sbcs|logic)\d+\(|nzcv', ins.code) is not None

    # Whether code reads the flags it is entered with (from PR #324 by Hiorac, "Recompiled code: flags in a local where
    # only the function can see them"). gen.py --locals uses it to publish the flags before a call only to a callee
    # that reads them, and at a tail exit only when the code jumped to may read them before it sets them.
    def _reads_flags(self, a):
        ins = self.lift(a)
        text = ins.cond if ins.kind == 'bcond' else ins.code if ins.kind == 'op' else ''
        return FLAG_READ.search(text) is not None

    def _entry_flags(self, a, unknown, depth=4):
        """Does the code at a read the flags before setting them? A call or a return ends the search with no: the
        AArch64 calling convention keeps no flags across them. unknown: the answer where the code can't be followed."""
        key = a, unknown, depth
        if key not in self.entry_flags:
            self.entry_flags[key] = self._find_flag_use(a, unknown, depth)
        return self.entry_flags[key]

    def _find_flag_use(self, a, unknown, depth):
        for _ in range(32):
            if not self.in_text(a) or a in self.patches:
                return unknown
            if self._reads_flags(a):
                return True
            if self._sets_flags(a):
                return False
            ins = self.lift(a)
            if ins.kind in ('bl', 'blr', 'ret', 'trap'):
                return False
            if ins.kind == 'br' or ins.kind == 'asm':
                return unknown
            if ins.kind == 'b':
                a = ins.target
                continue
            if ins.kind == 'bcond':  # (cbz, tbz: a flag test is a read, above)
                if depth == 0 or self._entry_flags(ins.target, unknown, depth - 1):
                    return True if depth else unknown
            a += 4
        return unknown

    # ------------------------------------------------------------ functions

    def computed_target(self, br_pc, entry):
        """True if the br register comes from address arithmetic (a table) rather than a load."""
        return jumptables.is_computed(self, br_pc, entry)

    def scan(self, entry, end):
        """Collect labels and external entries referenced by a function."""
        labels, ext, tables = {entry}, set(), {}
        terminated = False
        for a in range(entry, end, 4):
            ins = self.lift(a)
            if ins.kind in ('b', 'bcond'):
                t = ins.target
                if entry <= t < end:
                    labels.add(t)
                elif self.in_text(t):
                    ext.add(t)
            elif ins.kind == 'bl':
                if self.in_text(ins.target):
                    ext.add(ins.target)
            elif ins.kind == 'br':
                jt = self.jump_table(a, entry, end)
                if jt:
                    tables[a] = jt
                    # (a target outside this piece of a split function is a boundary, reached by a tail call)
                    for t in jt:
                        (labels if entry <= t < end else ext).add(t)
                elif self.computed_target(a, (self.fde(a) or (entry,))[0]):
                    # unresolved table jump: allow jumping to any instruction of the function
                    tables[a] = 'all'
            terminated = ins.kind in ('b', 'br', 'ret', 'trap')
        if not terminated and end < self.hi:
            ext.add(end)
        return labels, ext, tables

    def render_single(self, ins, a, jump, refs):
        """C for one lifted instruction (no batching); used for patch variants."""
        k = ins.kind
        if k == 'asm':
            return [emit_asm_batch([ins.asm])]
        if k in ('op', 'trap'):
            return [ins.code]
        if k == 'b':
            return [jump(ins.target)]
        if k == 'bcond':
            return [f'if ({ins.cond}) {{ {jump(ins.target)} }}']
        if k == 'bl':
            t = ins.target
            if t in self.setjmps:
                refs.add(t)
                return [setjmp_call(t, a + 4)]
            if self.in_text(t):
                refs.add(t)
                return [f'c->x[30] = {hx(a + 4)}; {fname(t)}(c);']
            return [f'c->x[30] = {hx(a + 4)}; c->pc = {hx(t)}; rt_dispatch(c);']
        if k == 'blr':
            return [f'c->pc = {ins.target}; c->x[30] = {hx(a + 4)}; rt_dispatch(c);']
        if k == 'br':
            return [f'c->pc = {ins.target}; __attribute__((musttail)) return rt_dispatch(c);']
        if k == 'ret':
            return ['return;']
        raise Unsupported(k)

    def emit_function(self, entry, end, labels, tables, hle):
        self._no_promotion = False
        if entry in self.plt and end - entry == 16 and not self.pass1:
            return self._emit_plt(entry)
        if entry in hle:
            self._refs = set()
            if self.regabi:
                return [f'uint64_t {fname(entry)}(CPU_ARG, GFN_PARAMS) {{', f'    {sanitize(hle[entry])}(c);',
                        '    return c->x[0];', '}']
            return [f'void {fname(entry)}(CPU_ARG) {{', f'    {sanitize(hle[entry])}(c);', '}']
        # Jump tables are emulated (jump_table), so their cases are known; one whose emulation missed some still
        # reaches the right instruction through the all-instruction fallback: a label on every instruction and a
        # switch over all of them. With an unresolved table ('all') that is the function's normal path. Otherwise
        # it lives in a cold copy of the function (<name>_r), entered on a miss only: in the function itself it
        # split every instruction into its own block and made LLVM's register coalescer take minutes per function.
        refs = set()
        if not tables or 'all' in tables.values():
            out = self._emit_body(entry, end, labels, tables, refs, 'plain')
            self._no_promotion = bool(tables) and (end - entry) // 4 >= NO_PROMOTION_INSNS
        elif self.pass1:
            out = self._emit_body(entry, end, labels, tables, refs, 'fast')
        else:
            out = [f'static uint64_t {fname(entry)}_r(CPU_ARG, GFN_PARAMS);' if self.regabi else
                   f'static void {fname(entry)}_r(CPU_ARG);']
            out += self._emit_body(entry, end, labels, tables, refs, 'fast')
            out += self._emit_body(entry, end, labels, tables, refs, 'resume')
        self._refs = refs
        return out

    def _emit_plt(self, entry):
        """A PLT stub bound to a function of the game code (--plt-direct): x16 and x17 as the stub sets them, then a
        tail call of that function with the slots as they came (it takes what its callee takes: generate()), or
        rt_dispatch where the slot holds another address, after storing what the callers did not."""
        slot, t = self.plt[entry]
        self._refs = {t}
        w, wt = self.wants.get(entry, set()), self.wants.get(t, set())
        if self.regabi:
            head = f'uint64_t {fname(entry)}(CPU_ARG, GFN_PARAMS) {{'
            # (what the callee takes: from the stub's own slots, or from the Cpu should the two ever differ)
            args = ', '.join(f'a{k}_' if r in w else regs.cpu(r) if r in wt else 'REGABI_J' for k, r in enumerate(regs.SLOTS))
            call = f'{fname(t)}(c, {args})'
            store = ''.join(f'{regs.cpu(r)} = a{k}_; ' for k, r in enumerate(regs.SLOTS) if r in w)
            disp = 'rt_dispatch(c, REGABI_JUNK)'
        else:
            head, call, store, disp = f'void {fname(entry)}(CPU_ARG) {{', f'{fname(t)}(c)', '', 'rt_dispatch(c)'
        self.stats['plt_direct'] += 1
        return [head, f'    FN_ENTER({hx(entry)});',
                f'    uint64_t t_ = LD64({hx(slot)});',
                f'    c->x[16] = {hx(slot)}; c->x[17] = t_;',
                # (a better thread waiting for this one's core: rt_dispatch hands it over, as at every call it makes)
                f'    if (__builtin_expect(t_ == {hx(t)} && !c->preempt, 1)) '
                f'{{ __attribute__((musttail)) return {call}; }}',
                f'    {store}c->pc = t_; __attribute__((musttail)) return {disp};', '}']

    def _flow(self, entry, end, tables):
        """Successors of each instruction of entry..end inside it (gen.py --locals). Index n = (end - entry) / 4 stands
        for falling through into the next function and has none. A patch site goes on to the next instruction and to
        the labels its C jumps to."""
        def idx(t):
            return [(t - entry) // 4] if entry <= t < end else []

        succ = []
        for i, a in enumerate(range(entry, end, 4)):
            ins = self.lift(a)
            k = ins.kind
            if a in self.patches:
                text = self.patches[a](self, a)
                succ.append([i + 1] + [t for g in re.findall(r'goto L_([0-9a-f]+);', text) for t in idx(int(g, 16))])
            elif k in ('op', 'asm', 'bl', 'blr'):
                succ.append([i + 1])
            elif k == 'b':
                succ.append(idx(ins.target))
            elif k == 'bcond':
                succ.append(idx(ins.target) + [i + 1])
            elif k == 'br':
                jt = tables.get(a)
                succ.append([t for x in jt for t in idx(x)] if jt and jt != 'all' else [])
            else:  # ret, trap
                succ.append([])
        succ.append([])
        return succ

    RET_LIVE = frozenset({0, 1} | set(range(19, 30)) | {regs.SP})
    ANALYZED = frozenset(set(range(1, 19)) | {30})

    def _liveness(self, entry, end, tables, body):
        """(--regabi, first pass) which registers a caller reads after each of this function's calls before it
        writes them, under two models of what a call itself reads (nothing, or X0-X7): self.live_after[model] counts
        call sites per register; self.reads_scratch: functions that read X9-X18 on entry (not AAPCS64)."""
        n = (end - entry) // 4
        texts = [''] * (n + 1)
        for i, line in body:
            if i is not None:
                texts[i] += line
        succ = self._flow(entry, end, tables)
        every = set(range(31)) | {regs.SP}
        calls, exits, svc = [], {}, set()
        for i, a in enumerate(range(entry, end, 4)):
            ins = self.lift(a)
            k = ins.kind
            if a in self.patches:
                exits[i] = self.RET_LIVE | set(range(8))
            elif k in ('bl', 'blr'):
                calls.append(i)
            elif k == 'ret':
                exits[i] = self.RET_LIVE
            elif k in ('b', 'bcond') and not entry <= ins.target < end:
                exits[i] = self.RET_LIVE | set(range(9))
            elif k == 'br':
                exits[i] = every if tables.get(a) == 'all' else self.RET_LIVE | set(range(9))
            elif k == 'op' and regs.ESCAPE.search(ins.code or ''):
                svc.add(i)
        exits[n] = self.RET_LIVE | set(range(9))
        for model, cr in (('none', set()), ('args', set(range(8)))):
            extra = {i: cr for i in calls}
            extra.update({i: set(range(8)) for i in svc})
            live = regs.live_in(texts, succ, extra, exits)
            for i in calls:
                ind = self.lift(entry + 4 * i).kind == 'blr' or not self.in_text(self.lift(entry + 4 * i).target)
                for r in (live[i + 1] if i + 1 <= n else set()) & self.ANALYZED:
                    self.live_after[(model, r)] += 1
                    if ind:
                        self.live_after[(model + '-indirect', r)] += 1
            if model == 'none':
                scr = live[0] & set(range(9, 19))
                if scr:
                    self.reads_scratch.append((entry, sorted(scr)))
        self.stats['liveness_calls'] += len(calls)

    def _flag_plan(self, entry, end, tables, succ):
        """tools/flags.py plan of entry..end over the flow succ (_flow)."""
        n = (end - entry) // 4
        # (a fall into the next function, or a tail branch, publishes only if the code there can read them first)
        mems, effects, exits = set(), [], {n} if end >= self.hi or self._entry_flags(end, True) else set()
        for i, a in enumerate(range(entry, end, 4)):
            ins = self.lift(a)
            k = ins.kind
            if a in self.patches:
                mems.add(i)
                exits.add(i)   # (its C sees the Cpu's flags: they are published before it)
                effects.append((False, None))
                continue
            if k in ('bl', 'blr'):
                mems.add(i)
                if k == 'bl' and self._entry_flags(ins.target, False):
                    exits.add(i)   # (a callee that reads the flags it is handed: none in BOTW 1.9.0, AAPCS64 has none)
            elif k in ('b', 'bcond') and not entry <= ins.target < end:
                if not self.in_text(ins.target) or self._entry_flags(ins.target, True):
                    exits.add(i)
            elif k == 'br':
                exits.add(i)   # through rt_dispatch, a table's miss or its cases outside the function
            effects.append(flags.effect(ins.cond if k == 'bcond' else ins.code or ''))
        effects.append((False, None))
        return flags.plan(effects, succ, mems, exits)

    def _emit_body(self, entry, end, labels, tables, refs, mode):
        """One C function for entry..end. mode: 'plain' (the all-instruction fallback inside when it has tables),
        'fast' (a table miss goes on in <name>_r) or 'resume' (<name>_r: from c->pc, through that fallback)."""
        if mode == 'resume':
            # (optnone: optimized, its switch made the copy as slow to build as the function used to be, and it is
            # never run in practice. Unoptimized, its frame can reach ~250 KB: guest threads have 256 MB host stacks)
            head = (f'__attribute__((cold, noinline, optnone)) static uint64_t {fname(entry)}_r(CPU_ARG, GFN_PARAMS) {{'
                    if self.regabi else
                    f'__attribute__((cold, noinline, optnone)) static void {fname(entry)}_r(CPU_ARG) {{')
            out = [head, '    goto L_dispatch;']
        else:
            # (CPU_OWN, cpu.h: c is the only way to the Cpu while the function runs. Not where a patch site or a
            # setjmp calls into the runtime without c, nor around FP/SIMD inline asm, which works on the Cpu)
            own = not any(a in self.patches or self.lift(a).kind == 'asm'
                          or (self.lift(a).kind == 'bl' and self.lift(a).target in self.setjmps)
                          for a in range(entry, end, 4))
            # (CPU_OWN_FP: FP/SIMD-heavy functions, where clang keeps the SIMD registers' values live in host
            # registers instead of reloading them from the Cpu and spills them to the stack: their own switch)
            if own:
                codes = [self.lift(a).code or '' for a in range(entry, end, 4)]
                if sum(map(is_fp_op, codes)) * 5 > len(codes):
                    own = 'fp'
            kind = 'CPU_OWN_FP' if own == 'fp' else 'CPU_OWN' if own else 'CPU_ARG'
            out = [f'uint64_t {fname(entry)}({kind}, GFN_PARAMS) {{' if self.regabi else f'void {fname(entry)}({kind}) {{',
                   f'    FN_ENTER({hx(entry)});']
        all_labels = mode == 'resume' or (mode == 'plain' and bool(tables))
        # Registers and flags in locals (tools/regs.py, tools/flags.py; gen.py --locals): not where the all-instruction
        # fallback switches on c->pc to any instruction, nor around FP/SIMD inline asm, which works on the Cpu.
        local = (self.locals is not None and not all_labels
                 and not any(self.lift(a).kind == 'asm' for a in range(entry, end, 4)))
        spill, reload, reload_call = (regs.SPILL, regs.RELOAD, regs.RELOAD_CALL) if local else ('', '', '')
        opaque, end_opaque = (regs.OPAQUE, regs.END) if local else ('', '')
        succ = self._flow(entry, end, tables) if local else None
        fp = self._flag_plan(entry, end, tables, succ) if local else None
        fl = fp is not None and fp.used

        def fx(i, code):
            return fp.rewrite(i, code) if fl else code

        def publish(i):
            return fp.publish(i) if fl else ''

        def fload(i):
            return fp.reload(i) if fl else ''

        body = []  # (instruction index, or None for a label or an asm batch, line)
        batch = []

        def emit(i, line):
            body.append((i, line))

        def flush():
            if batch:
                emit(None, '    ' + emit_asm_batch(batch))
                batch.clear()

        rab = self.regabi
        disp = 'rt_dispatch(c, REGABI_JUNK)' if rab else 'rt_dispatch(c)'
        # (--regabi: indirect calls and exits hand rt_dispatch_r the slots as the function has them, X0 comes back)
        dcall = regs.DISP if rab and self.disp_fwd else disp + ';'
        dtail = regs.DISP_TAIL if rab and self.disp_fwd else f'__attribute__((musttail)) return {disp};'
        passed = {}   # (--regabi) instruction -> registers its call or tail calls hand over in the slots

        def tail(t, i):
            """A tail call of the function at t from instruction i."""
            if not rab:
                return f'__attribute__((musttail)) return {fname(t)}(c);'
            w = self.wants.get(t, set())
            passed[i] = passed[i] & w if i in passed else set(w)
            return f'{regs.TAIL}{t:x}\x00'

        def jump(t, i):
            if entry <= t < end:
                back = t <= entry + 4 * i
                # A backward branch closes a loop, and a loop is where a thread can run without a syscall or an
                # indirect call, the two places it gave its core to a better thread (runtime/kernel.c "cores"). On the
                # console a better thread takes the core at once, so a spin wait on a worse thread for a better one
                # of the same core ends; here it could spin forever. The flag is set only while a better thread
                # waits for this one's core.
                pre = 'if (__builtin_expect(c->preempt, 0)) rt_loop_preempt(c); ' if back else ''
                if local and back:
                    # Guest spin waits poll memory with plain loads (`ldr w8, [x9]; cmp w8, #1; b.eq`), which the
                    # hardware keeps fresh but C does not: with the registers in locals nothing in such a loop stores
                    # any more, and clang hoists the load and spins forever. Without locals the loop's own stores to
                    # the Cpu kept the load inside. The barrier keeps every load in its loop; locals are not memory,
                    # so they stay in registers.
                    return f'__asm__ volatile("" ::: "memory"); {pre}goto L_{t:x};'
                return f'{pre}goto L_{t:x};'
            if not self.in_text(t):
                return f'{publish(i)}{spill}c->pc = {hx(t)}; {dtail}'
            refs.add(t)
            return f'{publish(i)}{spill}{tail(t, i)}'

        if all_labels:
            labels = set(range(entry, end, 4))
        miss = (f'__attribute__((musttail)) return {fname(entry)}_r(c{", REGABI_JUNK" if rab else ""});'
                if mode == 'fast' else 'goto L_dispatch;')
        last = None
        for i, a in enumerate(range(entry, end, 4)):
            ins = self.lift(a)
            if a in labels:
                flush()
                emit(None, f'L_{a:x}:;')
            if a in self.patches:  # hand-written replacement for one instruction (tools/patches.py)
                flush()
                text = self.patches[a](self, a)
                if rab:
                    text = regabi_patch(text)
                if local:
                    # it calls into the runtime with c, which may read and write any register: it runs on the Cpu,
                    # after a spill and with the flags published, and every register is loaded again after it,
                    # also where it jumps to a label
                    text = re.sub(r'goto (L_[0-9a-f]+);', lambda g: f'{{{reload}{fload(i)} goto {g.group(1)}; }}', text)
                    text = f'{spill}{publish(i)}{opaque}{text}{end_opaque}{reload}{fload(i)}'
                else:
                    # a patch may name the guest sp's local (sp_); without locals (RECOMP_LOCALS=0, or a function
                    # with FP/SIMD inline asm, as on Arm hosts) it is the Cpu's own
                    text = re.sub(r'\bsp_\b', 'c->sp', text)
                emit(i, '    ' + text)
                last = 'op'
                continue
            k = ins.kind
            if k == 'asm':
                if len(batch) >= 24:
                    flush()
                batch.append(ins.asm)
                try:
                    emit_asm_batch(batch)
                except Unsupported:
                    batch.pop()
                    flush()
                    batch.append(ins.asm)
                last = k
                continue
            flush()
            if k == 'op':
                code = fx(i, ins.code)
                emit(i, f'    {spill}{code}{reload}' if local and regs.ESCAPE.search(code) else '    ' + code)
            elif k == 'trap':
                emit(i, f'    {spill}{ins.code}')
            elif k == 'b':
                emit(i, '    ' + jump(ins.target, i))
            elif k == 'bcond':
                emit(i, f'    if ({fx(i, ins.cond)}) {{ {jump(ins.target, i)} }}')
            elif k == 'bl':
                t = ins.target
                if t in self.setjmps:
                    refs.add(t)
                    # (the longjmp lands in it with the registers the setjmp saved in the Cpu: all are loaded again)
                    emit(i, f'    {spill}{opaque}{setjmp_call(t, a + 4, rab)}{end_opaque}{reload}{fload(i)}')
                elif self.in_text(t):
                    refs.add(t)
                    if rab:
                        passed[i] = set(self.wants.get(t, set()))
                        call = f'{regs.CALL}{t:x}\x00'
                    else:
                        call = f'{fname(t)}(c);'
                    emit(i, f'    c->x[30] = {hx(a + 4)}; {publish(i)}{spill}{call}{reload_call}{fload(i)}')
                else:
                    emit(i, f'    c->x[30] = {hx(a + 4)}; {spill}c->pc = {hx(t)}; {dcall}{reload_call}'
                            f'{fload(i)}')
            elif k == 'blr':
                emit(i, f'    c->pc = {ins.target}; c->x[30] = {hx(a + 4)}; {spill}{dcall}{reload_call}'
                        f'{fload(i)}')
            elif k == 'br':
                jt = tables.get(a)
                if jt == 'all':
                    emit(i, f'    c->pc = {ins.target}; goto L_dispatch;')
                    continue
                if jt:
                    cases = ' '.join(f'case {hx(t)}: {jump(t, i)}' for t in jt)
                    emit(i, f'    switch ({ins.target}) {{ {cases} default: break; }}')
                    emit(i, f'    {publish(i)}{spill}c->pc = {ins.target}; {miss}')
                    continue
                emit(i, f'    {publish(i)}{spill}c->pc = {ins.target}; {dtail}')
            elif k == 'ret':
                emit(i, f'    {spill}return c->x[0];' if rab else f'    {spill}return;')
            last = k
        flush()
        n = (end - entry) // 4
        if last not in ('b', 'br', 'ret', 'trap'):
            emit(n, '    ' + jump(end, n) if end < self.hi else f'    {spill}rt_udf(c, {hx(end)});')
        if local:
            texts = [''] * (n + 1)
            for i, line in body:
                if i is not None:
                    texts[i] += line
            clean = {i for i, a in enumerate(range(entry, end, 4))
                     if a in self.patches or self.lift(a).kind in ('bl', 'blr') or regs.RELOAD in texts[i]}
            wants_of = (lambda h: self.wants.get(int(h, 16), set())) if rab else None
            rp = regs.plan(texts, succ, clean, self.locals.n, self.locals.kept,
                           self.wants.get(entry, ()) if rab else None, passed, wants_of, rab and self.reg_ret, self.locals.v)
            if self.pass1:
                # (--regabi, first pass: what this function will take from its slots, for its callers' calls)
                w = set(rp.regs) & set(regs.SLOTS)
                if w:
                    self.wants[entry] = w
                if self.measure_liveness:
                    self._liveness(entry, end, tables, body)
                return []
            if fl:
                out.append('    ' + fp.decl())
                self.stats['local_flag_functions'] += 1
                self.stats['flag_reads_direct'] += sum(1 for k in fp.reader if k and k != 'nz')
                self.stats['flag_reads_packed'] += sum(1 for k in fp.reader if k == 'nz')
                self.stats['flag_reads_after_call'] += fp.after_call
                self.stats['flag_publishing_exits'] += sum(1 for k in fp.exit if k)
                self.stats['flag_loads_after_call'] += sum(fp.load)
            if rp.regs:
                out.append('    ' + rp.decl())
                self.stats['local_reg_functions'] += 1
                self.stats['reg_spills'] += sum(len(s) for s in rp.spill)
                self.stats['reg_args'] += len(rp.args)
            out += [line if i is None else rp.resolve(i, line) for i, line in body]
            if rab:
                self.stats['reg_args_passed'] += sum(len(v) for v in passed.values())
        elif self.pass1:
            if self.measure_liveness:
                self._liveness(entry, end, tables, body)
            return []
        elif rab:
            # (no locals: the calls' slots carry the Cpu's values)
            np = regs.Plan([], [set()] * (n + 1), frozenset(), (), lambda h: self.wants.get(int(h, 16), set()))
            out += [line if i is None else np.resolve(i, line) for i, line in body]
        else:
            out += [line for _, line in body]
        if all_labels:
            out.append('L_dispatch:')
            cases = ' '.join(f'case {hx(t)}: goto L_{t:x};' for t in range(entry, end, 4))
            out.append(f'    switch (c->pc) {{ {cases} default: break; }}')
            out.append(f'    __attribute__((musttail)) return {disp};')
        out.append('}')
        if mode != 'resume':
            # Not CPU_OWN where the function reaches the Cpu more than CPU_OWN_USES times: clang's capture tracking
            # has to walk every use, and one cold function of ~10,000 kept it busy for over ten minutes.
            if '(CPU_OWN' in out[0]:
                if sum(l.count('c->') + l.count('(c)') + l.count('(c,') for l in out) > CPU_OWN_USES:
                    out[0] = out[0].replace('(CPU_OWN_FP', '(CPU_ARG').replace('(CPU_OWN', '(CPU_ARG')
            self.stats[re.split('[,)]', out[0][out[0].index('(') + 1:])[0].lower() + '_functions'] += 1
        return out


def single_with_locals(code, loc=None):
    """C body of a function made of one lifted instruction's C (code) and a tail exit, with the registers and flags
    in locals as gen.py --locals makes them (tools/test_lift.py, tools/test_simd.py --locals). The exit publishes the
    flags and spills the registers, so the Cpu after it is what the instruction alone leaves."""
    loc = loc or Locals(v=regs.VLOCALS)
    fp = flags.plan([flags.effect(code), (False, None)], [[1], []], set(), {1})
    body = fp.rewrite(0, code) if fp.used else code
    clean = set()
    if regs.ESCAPE.search(body):
        body = f'{regs.SPILL}{body}{regs.RELOAD}'
        clean.add(0)
    tail = (fp.publish(1) if fp.used else '') + regs.SPILL
    rp = regs.plan([body, tail], [[1], []], clean, loc.n, loc.kept, v_locals=loc.v)
    decl = (fp.decl() + ' ' if fp.used else '') + (rp.decl() + ' ' if rp.regs else '')
    return f'{decl}{rp.resolve(0, body)} {rp.resolve(1, tail)}'


def read_wants(path):
    """A --wants-out file: function address -> the registers it takes from its slots."""
    out = {}
    for line in open(path):
        a, mask = line.split()
        out[int(a, 16)] = {r for k, r in enumerate(regs.SLOTS) if int(mask) >> k & 1}
    return out


def plt_targets(m, name, nso_path, opts, wants_all):
    """--plt-direct: m's PLT stubs whose import the loader binds to a game function (runtime/loader.c resolve) ->
    (GOT slot, that function). wants_all: every module's functions (--wants-in), which the target must be one of; without
    them (no --regabi) it must be a function symbol, which every module starts a function at (boundaries)."""
    hle_names = set()
    if getattr(opts, 'plt_hle', None):
        hle_names = {l.strip() for l in open(opts.plt_hle) if l.strip() and not l.startswith('#')}
    exefs = os.path.dirname(nso_path)
    defs, syms = [], set()   # (module, {symbol: address}) in load order; the function symbols' addresses
    for n, b in opts.layout_mods:
        nn = m.nso if n == name else Nso(os.path.join(exefs, n))
        defs.append((n, {sym: b + v for sym, info, shndx, v, size in nn.syms if shndx and sym}))
        if not wants_all:
            lo, size = b + nn.text[0], nn.text[1]
            syms |= {b + v for sym, info, shndx, v, _ in nn.syms
                     if shndx and (info & 0xF) == 2 and lo <= b + v < lo + size and not v & 3}
    funcs = set().union(*wants_all.values()) if wants_all else syms
    out = {}
    for stub, (slot, si) in m.plt_stubs().items():
        sym, info, shndx, value, size = m.nso.syms[si]
        if shndx:
            t = m.base + value
        elif sym in hle_names or not sym:
            continue
        else:
            t = next((d[sym] for _, d in defs if sym in d), None)
        if t is None or t not in funcs:
            continue
        out[stub] = (slot, t)
    return out


def write_if_changed(path, text):
    """Leaves unchanged chunks untouched so make only recompiles what a patch affected."""
    data = text.encode('utf-8')
    try:
        with open(path, 'rb') as f:
            if f.read() == data:
                return False
    except FileNotFoundError:
        pass
    tmp = f'{path}.{os.getpid()}.tmp'
    with open(tmp, 'wb') as f:
        f.write(data)
    os.replace(tmp, path)
    return True


CACHE_FILE = 'lift_cache.json'
CACHE_VERSION = 1
GENERATOR_FILES = (
    'gen.py', 'jumptables.py', 'lifter.py', 'analyze.py',
    'flags.py', 'patches.py', 'regs.py', 'simd_c.py', 'nso.py', 'game_sites.py', 'layout.py',
)


def _sha256_bytes(b):
    return hashlib.sha256(b).hexdigest()


def _sha256_json(obj):
    return _sha256_bytes(json.dumps(obj, sort_keys=True, separators=(',', ':')).encode('utf-8'))


def generator_key(gen_opts):
    """Digest of generator sources and codegen options that shape lifted C. A source that can't be read (the packed
    helper has none beside it) gives a key of its own each time: nothing is reused."""
    files = {}
    for fn in GENERATOR_FILES:
        p = os.path.join(TOOLS_DIR, fn)
        try:
            with open(p, 'rb') as f:
                files[fn] = _sha256_bytes(f.read())
        except OSError:
            files[fn] = os.urandom(16).hex()
    return _sha256_json({'v': CACHE_VERSION, 'files': files, 'opts': gen_opts})


def module_key(gen_key, name, nso_obj, base, order, hle, sites, wants=None, plt=None):
    return _sha256_json({
        'gen': gen_key,
        'name': name,
        'build_id': nso_obj.build_id,
        'size': nso_obj.size,
        'base': base,
        'order': order,
        'hle': sorted(hle.items()),
        'sites': sorted(sites.items()) if sites else [],
        # (--regabi) a call is written for what its callee takes, so every chunk depends on all of these
        'wants': sorted([a, sorted(w)] for a, w in (wants or {}).items()),
        'plt': sorted([a, list(v)] for a, v in (plt or {}).items()),
    })


def chunk_key(mkey, chunk_num, chunk_fns, entries, patched_addrs):
    chunk_lo = chunk_fns[0]
    chunk_hi = entries[chunk_fns[-1]][0]
    fn_specs = []
    for a in chunk_fns:
        end, labels, tables = entries[a]
        tspec = sorted((k, v if v == 'all' else list(v)) for k, v in tables.items())
        fn_specs.append([a, end, sorted(labels), tspec])
    pspec = [a for a in patched_addrs if chunk_lo <= a < chunk_hi]
    return _sha256_json({'mod': mkey, 'num': chunk_num, 'fns': fn_specs, 'patches': pspec})


def load_cache(outdir):
    p = os.path.join(outdir, CACHE_FILE)
    try:
        with open(p, 'r', encoding='utf-8') as f:
            data = json.load(f)
        if data.get('version') != CACHE_VERSION or not isinstance(data.get('chunks'), dict):
            return {}
        return data['chunks']
    except (OSError, ValueError):
        return {}


def save_cache(outdir, name, entries_by_file):
    p = os.path.join(outdir, CACHE_FILE)
    tmp = f'{p}.{os.getpid()}.tmp'
    payload = json.dumps({'module': name, 'version': CACHE_VERSION, 'chunks': entries_by_file},
                         separators=(',', ':')) + '\n'
    with open(tmp, 'w', encoding='utf-8', newline='\n') as f:
        f.write(payload)
    os.replace(tmp, p)


def try_reuse(path, expected_key, cache):
    ent = cache.get(os.path.basename(path))
    if not ent or ent.get('key') != expected_key:
        return None
    try:
        st = os.stat(path)
        if st.st_size != ent.get('size') or st.st_mtime_ns != ent.get('mtime_ns'):
            return None
        with open(path, 'rb') as f:
            sha = _sha256_bytes(f.read())
        if sha != ent.get('sha256'):
            return None
        return ent
    except OSError:
        return None


def estimate_sizes(m, order, entries):
    """Cheap per-function emitted C byte estimate matching the prior single-pass chunking budget."""
    per_insn = 80 if m.locals else 65
    return {a: ((entries[a][0] - a) // 4) * per_insn + 64 for a in order}


def partition(order, est, max_fns, max_bytes, big_fn):
    """Partition sorted function starts into [(chunk_num, [fn, ...])] matching single-pass chunk rules."""
    chunks = []
    fns, size = [], 0
    for a in order:
        n = est[a]
        if n > big_fn and fns:
            chunks.append((len(chunks), fns))
            fns, size = [], 0
        if len(fns) >= max_fns or (size >= max_bytes and fns):
            chunks.append((len(chunks), fns))
            fns, size = [], 0
        fns.append(a)
        size += n
        if n > big_fn:
            chunks.append((len(chunks), fns))
            fns, size = [], 0
    if fns:
        chunks.append((len(chunks), fns))
    return chunks


_W = {}


def _worker_init(name, nso_path, base, simd, loc_args, sites, hle, state):
    loc = Locals(*loc_args) if loc_args is not None else None
    m = Module(name, nso_path, base, simd, loc)
    if name == 'main' and sites:
        m.sites = sites
        m.patches = patches.table(sites)
    for k, v in state.items():  # (set on the parent's Module after it was made: --regabi, its first pass, --plt-direct)
        setattr(m, k, v)
    _W['m'] = m
    _W['hle'] = hle


def _emit_chunk_with(m, hle, task):
    chunk_num, path, chunk_fns, fn_entries, key = task
    before = Counter(m.stats)
    body, refs, nopromo = [], set(), False
    for a in chunk_fns:
        end, labels, tables = fn_entries[a]
        lines = m.emit_function(a, end, labels, tables, hle)
        if m._no_promotion:
            nopromo = True
            print(f'{m.name}: {fname(a)}, {(end - a) // 4} instructions behind an all-instruction fallback: '
                  f'{os.path.basename(path)} without LICM promotion', file=sys.stderr)
        r = getattr(m, '_refs', set())
        m._refs = set()
        body += lines
        refs |= r
    text = [(NO_PROMOTION if nopromo else '') + '#include "cpu.h"\n' + ('#include "simd.h"\n' if m.lifter.sc else '')]
    if any('rt_setjmp_slot(' in l for l in body):
        text += ['#include <setjmp.h>\njmp_buf *rt_setjmp_slot(Cpu *c, uint64_t gbuf);\n']
    text += [f'uint64_t {fname(r)}(CPU_ARG, GFN_PARAMS);\n' if m.regabi else f'void {fname(r)}(CPU_ARG);\n'
             for r in sorted(refs)]
    text += [f'void {sanitize(hle[a])}(CPU_ARG);\n' for a in sorted(set(hle) & set(chunk_fns))]
    text += ['\n'.join(body), '\n']
    full_text = ''.join(text)
    written = write_if_changed(path, full_text)
    st = os.stat(path)
    sha = _sha256_bytes(full_text.encode('utf-8'))
    delta = m.stats - before
    return chunk_num, len(chunk_fns), key, st.st_size, st.st_mtime_ns, sha, dict(delta), written


def _emit_chunk(task):
    return _emit_chunk_with(_W['m'], _W['hle'], task)


def _pick_jobs(requested, pending_count):
    if requested and requested > 0:
        return min(requested, max(1, pending_count))
    env = os.environ.get('SAVAGEWIND_LIFT_JOBS', '').strip()
    if env:
        try:
            v = int(env)
            if v >= 1:
                return min(v, max(1, pending_count))
        except ValueError:
            pass
    cpus = os.cpu_count() or 4
    return min(cpus, 8, max(1, pending_count))


def discover(m, starts):
    """Partition text into functions: address -> (end, labels, jump tables). Returns (entries, rounds)."""
    # Partition text into functions; any branch/call target outside its function becomes a new
    # boundary (splitting the containing function) until a fixpoint is reached.
    start_set = set(starts)
    for i, w in enumerate(m.words):
        if (w & 0xFC000000) == 0x94000000:
            t = m.lo + i * 4 + sext26(w) * 4
            if m.in_text(t):
                start_set.add(t)
    # Code addresses materialized in registers (callbacks, vtables built at runtime): ADR, or
    # ADRP followed shortly by ADD on the same register. One inside the function that takes it is a label
    # there instead, a jump table's base: as a boundary it would split the function away from its table.
    def own_label(pc, t):
        f = m.fde(pc)
        if f is None and m.name == 'mod':  # no unwind info: a switch, based on what follows its `br`
            return pc < t <= pc + 32 and (m.word(t - 4) & 0xFFFFFC1F) == 0xD61F0000
        return f is not None and f[0] < t < f[1]

    adrp_regs = {}
    for i, w in enumerate(m.words):
        pc = m.lo + i * 4
        if (w & 0x9F000000) == 0x10000000:  # ADR
            imm = ((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3)
            if imm & (1 << 20):
                imm -= 1 << 21
            if m.in_text(pc + imm) and not own_label(pc, pc + imm):
                start_set.add(pc + imm)
        elif (w & 0x9F000000) == 0x90000000:  # ADRP
            imm = ((w >> 5) & 0x7FFFF) << 2 | ((w >> 29) & 3)
            if imm & (1 << 20):
                imm -= 1 << 21
            adrp_regs[w & 31] = ((pc & ~0xFFF) + (imm << 12), i)
        elif (w & 0xFFC00000) == 0x91000000:  # ADD (imm, 64-bit, no shift)
            rn, rd = (w >> 5) & 31, w & 31
            if rn in adrp_regs and i - adrp_regs[rn][1] <= 8:
                t = adrp_regs[rn][0] + ((w >> 10) & 0xFFF)
                if m.in_text(t) and not own_label(pc, t):
                    start_set.add(t)
    scanned = {}
    rounds = 0
    while True:
        rounds += 1
        order = sorted(start_set)
        new = set()
        for i, a in enumerate(order):
            end = order[i + 1] if i + 1 < len(order) else m.hi
            key = (a, end)
            if key not in scanned:
                scanned[key] = m.scan(a, end)
            new |= scanned[key][1] - start_set
        if not new:
            break
        start_set |= new
    entries = {}
    for i, a in enumerate(order):
        end = order[i + 1] if i + 1 < len(order) else m.hi
        labels, ext, tables = scanned[(a, end)]
        entries[a] = (end, labels, tables)
        # indirect branches of the final functions: jump tables resolved, all-labels fallback, plain dispatch
        for t in tables.values():
            m.stats['br_all_labels' if t == 'all' else 'jumptables'] += 1
        m.stats['br_dispatch'] += sum(m.lift(x).kind == 'br' for x in range(a, end, 4)) - len(tables)
    return entries, rounds


def main_sites(nso, base, opts):
    """(version, sites) of a main module (tools/game_sites.py); none with --no-sites"""
    if opts.no_sites:
        return '', {}
    return game_sites.for_module(nso, base, opts.any_version, lambda s: print(s, file=sys.stderr))


def generate(name, nso, base, outdir, opts, sites=None):
    t0 = time.time()
    loc_args = (opts.reg_locals, not opts.no_callee_saved_trust, opts.v_locals) if opts.locals and opts.reg_locals >= 0 else None
    loc = Locals(*loc_args) if loc_args is not None else None
    m = Module(name, nso, base, opts.simd, loc)
    neutral = getattr(opts, 'regabi_neutral', False)
    m.regabi = bool((getattr(opts, 'regabi', False) or neutral) and loc)
    m.reg_ret = not getattr(opts, 'no_reg_ret', False) and not neutral
    m.measure_liveness = bool(getattr(opts, 'measure_liveness', False))
    m.disp_fwd = m.regabi and not neutral and not getattr(opts, 'no_disp_fwd', False)
    if name == 'main':
        m.sites = sites if sites is not None else main_sites(m.nso, base, opts)[1]
        m.patches = patches.table(m.sites) if m.sites else {}
    starts = m.boundaries()
    hle = {}
    if opts.hle and os.path.exists(opts.hle):
        want = {l.strip() for l in open(opts.hle) if l.strip() and not l.startswith('#')}
        for sym, info, shndx, value, size in m.nso.syms:
            if shndx and sym in want:
                hle[base + value] = sym

    entries, rounds = discover(m, starts)
    print(f'{name}: {len(starts)} boundaries, {len(entries)} functions, {rounds} rounds, {dict(m.stats)}, '
          f'{time.time() - t0:.0f}s', file=sys.stderr)

    os.makedirs(outdir, exist_ok=True)
    order = sorted(entries)
    if opts.limit:
        order = order[:opts.limit]
    wants_all = {}   # (--wants-in) module -> its functions -> what they take
    if m.regabi and getattr(opts, 'wants_in', None):
        m.wants = {}
        for n, _ in opts.layout_mods:   # (addresses are the guest's: one dict for every module)
            wa = read_wants(os.path.join(opts.wants_in, f'{n}.wants'))
            wants_all[n] = set(wa)
            m.wants.update({a: w for a, w in wa.items() if w})
    elif m.regabi and not neutral:
        # (--regabi) first pass: the registers every function takes from its slots, before any call to it is written
        t1 = time.time()
        saved = Counter(m.stats)
        m.pass1 = True
        for a in order:
            end, labels, tables = entries[a]
            m.emit_function(a, end, labels, tables, hle)
        m.pass1 = False
        if m.measure_liveness:
            for model in ('none', 'args', 'none-indirect'):
                print(f'{name}: live after a call ({model}): ' + ', '.join(
                    f'{regs.name(r)} {m.live_after[(model, r)]}' for r in sorted(m.ANALYZED) if m.live_after[(model, r)]),
                    file=sys.stderr)
            print(f'{name}: {len(m.reads_scratch)} functions read X9-X18 on entry: '
                  + ' '.join(f'{a:x}{v}' for a, v in m.reads_scratch[:12]), file=sys.stderr)
            print(f'{name}: {m.stats["liveness_calls"]} call sites', file=sys.stderr)
        m.stats = saved
        w = Counter(r for v in m.wants.values() for r in v)
        print(f'{name}: regabi: {len(m.wants)} functions take registers from their slots '
              f'({", ".join(f"{regs.name(r)} {n}" for r, n in sorted(w.items()))}), {time.time() - t1:.0f}s',
              file=sys.stderr, flush=True)
        if getattr(opts, 'wants_out', None):
            os.makedirs(opts.wants_out, exist_ok=True)
            with open(os.path.join(opts.wants_out, f'{name}.wants'), 'w') as f:
                for a in order:
                    w = m.wants.get(a, set())
                    f.write(f'{a:x} {sum(1 << k for k, r in enumerate(regs.SLOTS) if r in w)}\n')
            print(f'{name}: wrote {opts.wants_out}/{name}.wants', file=sys.stderr)
            return
    if getattr(opts, 'plt_direct', False) and (wants_all or not m.regabi):
        m.plt = plt_targets(m, name, nso, opts, wants_all)
        for stub, (slot, t) in m.plt.items():   # (a bound stub takes what its callee takes)
            if m.wants.get(t):
                m.wants[stub] = set(m.wants[t])
            else:
                m.wants.pop(stub, None)
        print(f'{name}: plt-direct: {len(m.plt)} stubs bound to game functions', file=sys.stderr, flush=True)
    est = estimate_sizes(m, order, entries)
    chunks = partition(order, est, opts.chunk, opts.chunk_bytes, opts.big_fn)
    nchunks = len(chunks)

    no_cache = getattr(opts, 'no_cache', False) or os.environ.get('SAVAGEWIND_LIFT_CACHE', '').strip() == '0'
    gen_opts = {
        'simd': opts.simd,
        'locals': bool(loc),
        'reg_locals': loc.n if loc else None,
        'callee_saved': (not opts.no_callee_saved_trust) if loc else None,
        'v_locals': loc.v if loc else None,
        'regabi': m.regabi,
        'reg_ret': m.reg_ret,
        'disp_fwd': m.disp_fwd,
    }
    mkey = module_key(generator_key(gen_opts), name, m.nso, base, order, hle, m.sites, m.wants, m.plt)
    patched_addrs = sorted(m.patches)
    old_cache = {} if no_cache else load_cache(outdir)

    completed = set()
    ready_prefix = 0
    done_fns = 0
    reused = 0
    pending = []
    cache_out = {}

    for chunk_num, chunk_fns in chunks:
        path = os.path.join(outdir, f'{name}_{chunk_num:03d}.c')
        key = chunk_key(mkey, chunk_num, chunk_fns, entries, patched_addrs)
        hit = None if no_cache else try_reuse(path, key, old_cache)
        if hit is not None:
            reused += 1
            done_fns += len(chunk_fns)
            completed.add(chunk_num)
            m.stats.update(hit.get('stats', {}))
            cache_out[os.path.basename(path)] = hit
        else:
            fn_entries = {a: entries[a] for a in chunk_fns}
            pending.append((chunk_num, path, chunk_fns, fn_entries, key))

    while ready_prefix in completed:
        ready_prefix += 1
    if reused or not chunks:
        # (the start screen's setup reads these for its progress bar: runtime/gamebuild.c)
        print(f'{name}: progress {done_fns}/{len(order)} files {ready_prefix}', file=sys.stderr, flush=True)

    jobs = _pick_jobs(getattr(opts, 'jobs', 0), len(pending))
    if pending:
        # In order: a setup compiles the files while this goes on, and takes them only up to the first one missing. With the
        # largest first its compilers stood still for minutes (578 s for a whole setup, not 400).
        if jobs <= 1 or len(pending) <= 1:
            for task in pending:
                res = _emit_chunk_with(m, hle, task)
                cnum, nfns, key, size, mtime_ns, sha, delta, _ = res
                done_fns += nfns
                completed.add(cnum)
                while ready_prefix in completed:
                    ready_prefix += 1
                fname_c = f'{name}_{cnum:03d}.c'
                cache_out[fname_c] = {
                    'key': key, 'size': size, 'mtime_ns': mtime_ns, 'sha256': sha, 'stats': delta,
                }
                print(f'{name}: progress {done_fns}/{len(order)} files {ready_prefix}', file=sys.stderr, flush=True)
        else:
            ctx = mp.get_context('spawn')
            state = {k: getattr(m, k) for k in ('regabi', 'reg_ret', 'disp_fwd', 'wants', 'plt')}
            initargs = (name, nso, base, opts.simd, loc_args, m.sites, hle, state)
            with ctx.Pool(jobs, initializer=_worker_init, initargs=initargs) as pool:
                for res in pool.imap_unordered(_emit_chunk, pending, chunksize=1):
                    cnum, nfns, key, size, mtime_ns, sha, delta, _ = res
                    done_fns += nfns
                    completed.add(cnum)
                    m.stats.update(delta)
                    while ready_prefix in completed:
                        ready_prefix += 1
                    fname_c = f'{name}_{cnum:03d}.c'
                    cache_out[fname_c] = {
                        'key': key, 'size': size, 'mtime_ns': mtime_ns, 'sha256': sha, 'stats': delta,
                    }
                    print(f'{name}: progress {done_fns}/{len(order)} files {ready_prefix}', file=sys.stderr, flush=True)

    for fn in os.listdir(outdir):  # an earlier run's extra chunks
        mm = re.fullmatch(re.escape(name) + r'_(\d{3})\.c', fn)
        if mm and int(mm.group(1)) >= nchunks:
            os.remove(os.path.join(outdir, fn))
    save_cache(outdir, name, cache_out)
    import io
    with io.StringIO() as f:
        f.write('#include "cpu.h"\n')
        for a in order:
            f.write(f'uint64_t {fname(a)}(Cpu *c, GFN_PARAMS);\n' if m.regabi else f'void {fname(a)}(Cpu *c);\n')
        # (a module without functions still gets its arrays: C has no empty initializer)
        f.write(f'const uint64_t {name}_fn_addrs[] = {{\n')
        f.write(',\n'.join(hx(a) for a in order) or '0')
        f.write('};\n')
        f.write(f'const GuestFn {name}_fn_ptrs[] = {{\n')
        f.write(',\n'.join(f'(GuestFn){fname(a)}' if m.regabi else fname(a) for a in order) or '0')
        f.write('};\n')
        f.write(f'const uint64_t {name}_fn_count = {len(order)};\n')
        write_if_changed(os.path.join(outdir, f'{name}_table.c'), f.getvalue())
    if loc:
        st = {k: v for k, v in sorted(m.stats.items()) if k.startswith(('local_', 'flag_', 'reg_'))}
        print(f'{name}: locals {st}', file=sys.stderr)
    print(f'{name}: wrote {nchunks} chunks ({reused} reused), {time.time() - t0:.0f}s total', file=sys.stderr)


def read_changes(path):
    """{offset in the image: byte} from a list of `<offset> <bytes>` lines (hex; runtime/codemods.c writes it)"""
    out = {}
    with open(path) as f:
        for line in f:
            off, data = line.split()
            out.update((int(off, 16) + i, b) for i, b in enumerate(bytes.fromhex(data)))
    return out


def generate_patched(name, nso, base, outdir, opts):
    """The functions of a game module that a mod's code patches change (--changes), as they are with the changes, for
    a library of their own that the runtime runs in their place. --entries: every function of the game code library. The
    pieces are the same as there, so what these jump to is there too; a place only a change jumps to is added. All
    calls go through rt_dispatch: the library has nothing else of the game's code, and a hook or another patched
    function is found that way."""
    loc = Locals(opts.reg_locals, not opts.no_callee_saved_trust, opts.v_locals) if opts.locals and opts.reg_locals >= 0 else None
    m = Module(name, nso, base, opts.simd, loc)
    m.regabi = bool((opts.regabi or opts.regabi_neutral) and loc)
    m.reg_ret = not opts.no_reg_ret and not opts.regabi_neutral
    if name == 'main':  # (looked up in the game's own code, before the changes)
        m.sites = main_sites(m.nso, base, opts)[1]
        m.patches = patches.table(m.sites) if m.sites else {}
    changes = read_changes(opts.changes)
    # (Savage Wind's own Arabic text does nothing without its pack: a mod with an Arabic text of its own, which hooks the
    # same places, goes first: SWMMPlus#35)
    arabic = [a for k, a in m.sites.items() if k.startswith('arabic_')]
    if any(a - base + k in changes for a in arabic for k in range(4)):
        print(f"{name}: a mod brings its own Arabic text, Savage Wind's is left out there", file=sys.stderr)
        for a in arabic:
            m.patches.pop(a, None)
    for a in sorted(m.patches):
        if any(a - base + k in changes for k in range(4)):
            print(f'{name}: {a:#x} is changed by Savage Wind too: its own change stays', file=sys.stderr)
            for k in range(4):
                changes.pop(a - base + k, None)
    for off, b in changes.items():
        m.nso.image[off] = b
    n = m.nso
    # (code a mod puts in the empty rest of the last page of the code, for a change to jump to: SWMMPlus#35)
    end = m.hi
    room = sorted({off & ~3 for off in changes if end - base <= off < n.rodata[0]})
    if room:
        m.hi = base + ((room[-1] + 4 + 0xFFF) & ~0xFFF)
    m.words = struct.unpack(f'<{(m.hi - m.lo) // 4}I', bytes(n.image[n.text[0]:m.hi - base]))
    with open(opts.entries) as f:
        starts = sorted(int(l, 16) for l in f)
    known = set(starts)
    splits = []
    if opts.splits:  # (hooks in the middle of a function: what is behind them becomes a function of its own)
        with open(opts.splits) as f:
            splits = [int(l, 16) for l in f]
        starts = sorted(known | set(splits))
    if room:  # (each run of changes there: a function, besides those the changes jump to)
        starts = sorted(set(starts) | {end} | {base + off for off in room if off - 4 not in room})

    def piece(a):  # the function a is in
        i = bisect.bisect_right(starts, a) - 1
        return (starts[i], starts[i + 1] if i + 1 < len(starts) else m.hi) if i >= 0 else None

    at = [base + (off & ~3) for off in changes] + splits + [a - 4 for a in splits]
    todo = sorted({p for p in (piece(a) for a in at if m.in_text(a)) if p})
    entries = {}
    while todo:
        a, end = todo.pop()
        if a in entries:
            continue
        labels, ext, tables = m.scan(a, end)
        entries[a] = end, labels, tables
        todo += [(t, piece(t)[1]) for t in ext if t not in known]
    m.in_text = lambda a: False  # (from here on nothing outside a function is called directly)
    body, order, nopromo = [], sorted(entries), False
    for a in order:
        # (no FN_ENTER in one of the game's functions: the game's own has it, and brought us here)
        body += [l for l in m.emit_function(a, *entries[a], {}) if a not in known or not l.startswith('    FN_ENTER(')]
        if m._no_promotion:
            print(f'{name}: {fname(a)}: mod_000.c without LICM promotion', file=sys.stderr)
        nopromo |= m._no_promotion
    text = '\n'.join(body)
    fn = (lambda f: f'uint64_t {f}(CPU_ARG, GFN_PARAMS)') if m.regabi else (lambda f: f'void {f}(CPU_ARG)')
    head = [(NO_PROMOTION if nopromo else '') + '#include "cpu.h"\n' + ('#include "simd.h"\n' if m.lifter.sc else '')]
    if 'rt_setjmp_slot(' in text:
        head += ['#include <setjmp.h>\njmp_buf *rt_setjmp_slot(Cpu *c, uint64_t gbuf);\n']
    # (game functions that tools/patches.py calls by name, and setjmp)
    for f in sorted(set(re.findall(r'\bf_[0-9a-f]+\b', text)) - {fname(a) for a in order}):
        head += [f'{fn(f)} {{ c->pc = 0x{f[2:]}ull; ' +
                 ('return rt_dispatch(c, REGABI_JUNK); }\n' if m.regabi else 'rt_dispatch(c); }\n')]
    head += [fn(fname(a)) + ';\n' for a in order]
    write_if_changed(os.path.join(outdir, 'mod_000.c'), ''.join(head) + text + '\n')
    table = ['#include "cpu.h"\n'] + [fn(fname(a)).replace('CPU_ARG', 'Cpu *c') + ';\n' for a in order]
    table += ['const uint64_t mod_fn_addrs[] = {', ', '.join(hx(a) for a in order) or '0', '};\n',
              'const GuestFn mod_fn_ptrs[] = {', ', '.join(f'(GuestFn){fname(a)}' for a in order) or '0', '};\n',
              f'const uint64_t mod_fn_count = {len(order)};\n']
    write_if_changed(os.path.join(outdir, 'mod_table.c'), ''.join(table))
    print(f'{name}: {len(changes)} bytes changed in {len(order)} functions', file=sys.stderr)


def main():
    # A crash in native code leaves the Python stack in the log instead of nothing (the setup copies the end of this
    # log into savagewind.log: runtime/gamebuild.c). Not on Windows: 3.14's C stack, without symbols, would push it out
    # of the lines the setup keeps.
    if sys.platform != 'win32':
        try:  # (only the Python stack: 3.14's C stack, without symbols, would push it out of the lines the setup keeps)
            faulthandler.enable(**({'c_stack': False} if sys.version_info >= (3, 14) else {}))
        except (AttributeError, RuntimeError, ValueError, OSError):  # (no stderr to write to)
            pass
    ap = argparse.ArgumentParser(usage=__doc__)
    ap.add_argument('name')  # a module (main, subsdk0..9, sdk), or layout / all
    ap.add_argument('input')  # its NSO; layout / all: the exefs folder
    ap.add_argument('paths', nargs='+')  # <layout.txt> <outdir>; layout / all: <outdir>
    ap.add_argument('--hle')
    ap.add_argument('--chunk', type=int, default=1500)  # functions per file at most
    ap.add_argument('--chunk-bytes', type=int, default=1500000)  # and about this much C (even compile times)
    ap.add_argument('--big-fn', type=int, default=100000)  # bytes of C from which a function gets its own file
    ap.add_argument('--limit', type=int, default=0)
    ap.add_argument('--any-version', action='store_true')  # (a main module of a version not supported yet)
    ap.add_argument('--no-sites', action='store_true')  # (made-up modules, tools/test_layout.py: no sites, no patches)
    ap.add_argument('--simd', choices=('asm', 'c'),
                    default='asm' if platform.machine().lower() in ('arm64', 'aarch64') else 'c')
    ap.add_argument('--locals', action='store_true')  # registers and flags in C locals (tools/regs.py, tools/flags.py)
    ap.add_argument('--reg-locals', type=int, default=regs.LOCALS)  # (with --locals) registers per function
    ap.add_argument('--v-locals', type=int, default=0)  # (with --locals) V registers per function (tools/regs.py)
    ap.add_argument('--no-callee-saved-trust', action='store_true')  # (with --locals) reload X19-X29, SP after calls
    ap.add_argument('--jobs', type=int, default=0)  # emit worker processes (0: auto)
    ap.add_argument('--no-cache', action='store_true')  # ignore lift_cache.json reuse
    ap.add_argument('--regabi', action='store_true')  # (with --locals) X0-X2, SP, X19 in host registers (cpu.h GFN_PARAMS)
    ap.add_argument('--no-reg-ret', action='store_true')  # (with --regabi) callers load X0 from the Cpu after a call
    # (bench) the convention's signatures and returns, nothing in the slots: the other library of an A/B against --regabi
    ap.add_argument('--regabi-neutral', action='store_true')
    ap.add_argument('--wants-out')   # (with --regabi) the first pass only, to DIR/<module>.wants
    ap.add_argument('--measure-liveness', action='store_true')   # (with --regabi) registers read after calls
    ap.add_argument('--no-disp-fwd', action='store_true')   # (with --regabi) indirect calls through rt_dispatch
    ap.add_argument('--wants-in')    # (with --regabi) every module's first pass from DIR
    ap.add_argument('--plt-direct', action='store_true')   # PLT stubs call their game function
    ap.add_argument('--plt-hle')     # (with --plt-direct) names the runtime replaces: left to rt_dispatch
    ap.add_argument('--module', default='main')  # (patch) which of the game's modules the NSO is
    ap.add_argument('--changes')     # (patch) the bytes the mods change: lines of <offset in the image> <bytes>
    ap.add_argument('--splits')      # (patch) addresses to start a function at, one a line
    ap.add_argument('--entries')     # (patch) the addresses of the game code library's functions, one a line
    args = ap.parse_args()
    if len(args.paths) != (1 if args.name in ('layout', 'all') else 2):
        ap.error('wrong number of arguments')

    try:
        if args.name in ('layout', 'all'):
            exefs, outdir = args.input, args.paths[0]
            lay = layout.checked(exefs)
            layout.show(lay)
            main_base = next(b for n, b, *_ in lay if n == 'main')
            version, sites = main_sites(Nso(os.path.join(exefs, 'main')), main_base, args)
            print(f'  game version {version}, {len(sites)} sites')
            layout.write(lay, outdir, (version, sites))
            if args.name == 'all':
                present = {n for n, *_ in lay}
                for n in layout.LOAD_ORDER:  # a module gone from the exefs: its old C would still be built in
                    if n not in present and os.path.isdir(os.path.join(outdir, n)):
                        shutil.rmtree(os.path.join(outdir, n))
                hle = args.hle
                args.layout_mods = [(n, b) for n, b, *_ in lay]
                if args.regabi and args.plt_direct and not args.wants_in:
                    # (every module's first pass before any module is written: --wants-out, then --wants-in)
                    args.wants_out = os.path.join(outdir, 'wants')
                    plt, args.plt_direct = args.plt_direct, False
                    for n, base, size, build_id in lay:
                        args.hle = hle if n != 'main' else None
                        generate(n, os.path.join(exefs, n), base, os.path.join(outdir, n), args,
                                 sites if n == 'main' else None)
                    args.wants_in, args.wants_out, args.plt_direct = args.wants_out, None, plt
                for n, base, size, build_id in lay:
                    args.hle = hle if n != 'main' else None
                    generate(n, os.path.join(exefs, n), base, os.path.join(outdir, n), args,
                             sites if n == 'main' else None)
            return
        if args.name == 'patch':
            h, base, outdir = header(args.input), int(args.paths[0], 16), args.paths[1]
            layout.write([('mod', base, layout.image_size(h), h['build_id'])], outdir)
            generate_patched(args.module, args.input, base, outdir, args)
            return
        if args.name == 'mod':
            h, base, outdir = header(args.input), int(args.paths[0], 16), args.paths[1]
            layout.write([('mod', base, layout.image_size(h), h['build_id'])], outdir)
            args.layout_mods = [('mod', base)]
            generate('mod', args.input, base, outdir, args)
            return
        args.layout_mods = [(n, b) for n, b, s, i in layout.read(args.paths[0])]
        lay = {n: (b, i) for n, b, s, i in layout.read(args.paths[0])}
        if args.name not in lay:
            raise layout.LayoutError(f'{args.paths[0]} has no module {args.name}')
        base, build_id = lay[args.name]
        if header(args.input)['build_id'] != build_id:
            raise layout.LayoutError(f'{args.input} is not the {args.name} that {args.paths[0]} was made from')
        generate(args.name, args.input, base, args.paths[1], args)
    except (layout.LayoutError, game_sites.SiteError) as e:
        sys.exit(f'gen.py: {e}')


if __name__ == '__main__':
    mp.freeze_support()
    main()
