"""Generate C for a whole NSO module.

Usage: gen.py <name> <nso> <layout.txt> <outdir> [--hle hle_symbols.txt] [--chunk N] [--simd asm|c]
       gen.py layout <exefs> <outdir>
       gen.py all <exefs> <outdir> [--hle hle_symbols.txt] [--simd asm|c]
       gen.py mod <nso> <base> <outdir> [--hle hle_symbols.txt] [--simd asm|c]

The module's guest address comes from layout.txt, which `gen.py layout` writes (with layout.c) from the exefs
(tools/layout.py). `all` does that and then generates every module into <outdir>/<name>, with --hle for all of them
but main (`make gen`).

`mod` generates a code mod's module (runtime/codemods.c) at a guest address, with its own layout.c, for a library of
its own.

The main module has to be a game version Savage Wind supports (tools/game_sites.py VERSIONS): its sites are looked
up there, for tools/patches.py and for the runtime (layout.c). --any-version takes any main module whose sites the
patterns all find (bringing up a new version); --no-sites generates without sites or patches (the made-up modules
of tools/test_layout.py).

--simd: FP/SIMD/CRC32 as AArch64 inline asm (default on arm64 hosts) or portable C (default elsewhere).

--locals: each function keeps its most used registers (tools/regs.py) and its flags (tools/flags.py) in C locals
instead of the Cpu, so clang can hold them in host registers (docs/RECOMP-LOCALS.md). --reg-locals N: how many
registers (default 6); --no-callee-saved-trust: reload X19-X29 and SP after every call too. The Makefile's
RECOMP_LOCALS=1 (the default) passes --locals, and the start screen's build (runtime/gamebuild.c) the same.
"""
import argparse
import bisect
import faulthandler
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


def setjmp_call(t, ret):
    """A call to the guest setjmp. The recompiled code can't resume in the middle of a function, where the guest
    longjmp returns to, so the call gets a host setjmp in the C function of the caller (runtime/hle/setjmp.c):
    the guest longjmp (HLE) restores the registers the guest setjmp saved and jumps back here with x0 set."""
    return (f'{{ jmp_buf *hb_ = rt_setjmp_slot(c, c->x[0]); '
            f'if (!setjmp(*hb_)) {{ c->x[30] = {hx(ret)}; {fname(t)}(c); }} }}')


def sanitize(sym):
    return 'hle_' + re.sub(r'[^A-Za-z0-9_]', '_', sym)


class Locals:
    """gen.py --locals: registers per function in locals (tools/regs.py), and the registers a call leaves alone."""

    def __init__(self, n=regs.LOCALS, callee_saved=True):
        self.n = n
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
        if entry in hle:
            self._refs = set()
            return [f'void {fname(entry)}(Cpu *c) {{', f'    {sanitize(hle[entry])}(c);', '}']
        # Jump tables are emulated (jump_table), so their cases are known; one whose emulation missed some still
        # reaches the right instruction through the all-instruction fallback: a label on every instruction and a
        # switch over all of them. With an unresolved table ('all') that is the function's normal path. Otherwise
        # it lives in a cold copy of the function (<name>_r), entered on a miss only: in the function itself it
        # split every instruction into its own block and made LLVM's register coalescer take minutes per function.
        refs = set()
        if not tables or 'all' in tables.values():
            out = self._emit_body(entry, end, labels, tables, refs, 'plain')
        else:
            out = [f'static void {fname(entry)}_r(Cpu *c);']
            out += self._emit_body(entry, end, labels, tables, refs, 'fast')
            out += self._emit_body(entry, end, labels, tables, refs, 'resume')
        self._refs = refs
        return out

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
            head = f'__attribute__((cold, noinline, optnone)) static void {fname(entry)}_r(Cpu *c) {{'
            out = [head, '    goto L_dispatch;']
        else:
            out = [f'void {fname(entry)}(Cpu *c) {{', f'    FN_ENTER({hx(entry)});']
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
                return f'{publish(i)}{spill}c->pc = {hx(t)}; __attribute__((musttail)) return rt_dispatch(c);'
            refs.add(t)
            return f'{publish(i)}{spill}__attribute__((musttail)) return {fname(t)}(c);'

        if all_labels:
            labels = set(range(entry, end, 4))
        miss = f'__attribute__((musttail)) return {fname(entry)}_r(c);' if mode == 'fast' else 'goto L_dispatch;'
        last = None
        for i, a in enumerate(range(entry, end, 4)):
            ins = self.lift(a)
            if a in labels:
                flush()
                emit(None, f'L_{a:x}:;')
            if a in self.patches:  # hand-written replacement for one instruction (tools/patches.py)
                flush()
                text = self.patches[a](self, a)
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
                    emit(i, f'    {spill}{opaque}{setjmp_call(t, a + 4)}{end_opaque}{reload}{fload(i)}')
                elif self.in_text(t):
                    refs.add(t)
                    emit(i, f'    c->x[30] = {hx(a + 4)}; {publish(i)}{spill}{fname(t)}(c);{reload_call}{fload(i)}')
                else:
                    emit(i, f'    c->x[30] = {hx(a + 4)}; {spill}c->pc = {hx(t)}; rt_dispatch(c);{reload_call}'
                            f'{fload(i)}')
            elif k == 'blr':
                emit(i, f'    c->pc = {ins.target}; c->x[30] = {hx(a + 4)}; {spill}rt_dispatch(c);{reload_call}'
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
                emit(i, f'    {publish(i)}{spill}c->pc = {ins.target}; __attribute__((musttail)) return rt_dispatch(c);')
            elif k == 'ret':
                emit(i, f'    {spill}return;')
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
            rp = regs.plan(texts, succ, clean, self.locals.n, self.locals.kept)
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
            out += [line if i is None else rp.resolve(i, line) for i, line in body]
        else:
            out += [line for _, line in body]
        if all_labels:
            out.append('L_dispatch:')
            cases = ' '.join(f'case {hx(t)}: goto L_{t:x};' for t in range(entry, end, 4))
            out.append(f'    switch (c->pc) {{ {cases} default: break; }}')
            out.append('    __attribute__((musttail)) return rt_dispatch(c);')
        out.append('}')
        return out


def single_with_locals(code, loc=None):
    """C body of a function made of one lifted instruction's C (code) and a tail exit, with the registers and flags
    in locals as gen.py --locals makes them (tools/test_lift.py, tools/test_simd.py --locals). The exit publishes the
    flags and spills the registers, so the Cpu after it is what the instruction alone leaves."""
    loc = loc or Locals()
    fp = flags.plan([flags.effect(code), (False, None)], [[1], []], set(), {1})
    body = fp.rewrite(0, code) if fp.used else code
    clean = set()
    if regs.ESCAPE.search(body):
        body = f'{regs.SPILL}{body}{regs.RELOAD}'
        clean.add(0)
    tail = (fp.publish(1) if fp.used else '') + regs.SPILL
    rp = regs.plan([body, tail], [[1], []], clean, loc.n, loc.kept)
    decl = (fp.decl() + ' ' if fp.used else '') + (rp.decl() + ' ' if rp.regs else '')
    return f'{decl}{rp.resolve(0, body)} {rp.resolve(1, tail)}'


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
    'flags.py', 'patches.py', 'regs.py', 'simd_c.py', 'nso.py',
)


def _sha256_bytes(b):
    return hashlib.sha256(b).hexdigest()


def _sha256_json(obj):
    return _sha256_bytes(json.dumps(obj, sort_keys=True, separators=(',', ':')).encode('utf-8'))


def generator_key(gen_opts):
    """Digest of generator sources and codegen options that shape lifted C."""
    files = {}
    for fn in GENERATOR_FILES:
        p = os.path.join(TOOLS_DIR, fn)
        try:
            with open(p, 'rb') as f:
                files[fn] = _sha256_bytes(f.read())
        except OSError:
            files[fn] = None
    return _sha256_json({'v': CACHE_VERSION, 'files': files, 'opts': gen_opts})


def module_key(gen_key, name, nso_obj, base, order, hle, sites):
    return _sha256_json({
        'gen': gen_key,
        'name': name,
        'build_id': nso_obj.build_id,
        'size': nso_obj.size,
        'base': base,
        'order': order,
        'hle': sorted(hle.items()),
        'sites': sorted(sites.items()) if sites else [],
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


def _worker_init(name, nso_path, base, simd, loc_args, sites, hle):
    loc = Locals(*loc_args) if loc_args is not None else None
    m = Module(name, nso_path, base, simd, loc)
    if name == 'main' and sites:
        m.sites = sites
        m.patches = patches.table(sites)
    _W['m'] = m
    _W['hle'] = hle


def _emit_chunk_with(m, hle, task):
    chunk_num, path, chunk_fns, fn_entries, key = task
    before = Counter(m.stats)
    body, refs = [], set()
    for a in chunk_fns:
        end, labels, tables = fn_entries[a]
        lines = m.emit_function(a, end, labels, tables, hle)
        r = getattr(m, '_refs', set())
        m._refs = set()
        body += lines
        refs |= r
    text = ['#include "cpu.h"\n' + ('#include "simd.h"\n' if m.lifter.sc else '')]
    if any('rt_setjmp_slot(' in l for l in body):
        text += ['#include <setjmp.h>\njmp_buf *rt_setjmp_slot(Cpu *c, uint64_t gbuf);\n']
    text += [f'void {fname(r)}(Cpu *c);\n' for r in sorted(refs)]
    text += [f'void {sanitize(hle[a])}(Cpu *c);\n' for a in sorted(set(hle) & set(chunk_fns))]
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
    loc_args = (opts.reg_locals, not opts.no_callee_saved_trust) if opts.locals and opts.reg_locals >= 0 else None
    loc = Locals(*loc_args) if loc_args is not None else None
    m = Module(name, nso, base, opts.simd, loc)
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

    est = estimate_sizes(m, order, entries)
    chunks = partition(order, est, opts.chunk, opts.chunk_bytes, opts.big_fn)
    nchunks = len(chunks)

    no_cache = getattr(opts, 'no_cache', False) or os.environ.get('SAVAGEWIND_LIFT_CACHE', '').strip() == '0'
    gen_opts = {
        'simd': opts.simd,
        'locals': bool(loc),
        'reg_locals': loc.n if loc else None,
        'callee_saved': (not opts.no_callee_saved_trust) if loc else None,
    }
    mkey = module_key(generator_key(gen_opts), name, m.nso, base, order, hle, m.sites)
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
        # Largest chunks first so a parallel pool does not finish on one huge function.
        pending.sort(key=lambda t: -sum(est[a] for a in t[2]))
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
            initargs = (name, nso, base, opts.simd, loc_args, m.sites, hle)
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
            f.write(f'void {fname(a)}(Cpu *c);\n')
        # (a module without functions still gets its arrays: C has no empty initializer)
        f.write(f'const uint64_t {name}_fn_addrs[] = {{\n')
        f.write(',\n'.join(hx(a) for a in order) or '0')
        f.write('};\n')
        f.write(f'const GuestFn {name}_fn_ptrs[] = {{\n')
        f.write(',\n'.join(fname(a) for a in order) or '0')
        f.write('};\n')
        f.write(f'const uint64_t {name}_fn_count = {len(order)};\n')
        write_if_changed(os.path.join(outdir, f'{name}_table.c'), f.getvalue())
    if loc:
        st = {k: v for k, v in sorted(m.stats.items()) if k.startswith(('local_', 'flag_', 'reg_'))}
        print(f'{name}: locals {st}', file=sys.stderr)
    print(f'{name}: wrote {nchunks} chunks ({reused} reused), {time.time() - t0:.0f}s total', file=sys.stderr)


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
    ap.add_argument('--no-callee-saved-trust', action='store_true')  # (with --locals) reload X19-X29, SP after calls
    ap.add_argument('--jobs', type=int, default=0)  # emit worker processes (0: auto)
    ap.add_argument('--no-cache', action='store_true')  # ignore lift_cache.json reuse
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
                for n, base, size, build_id in lay:
                    args.hle = hle if n != 'main' else None
                    generate(n, os.path.join(exefs, n), base, os.path.join(outdir, n), args,
                             sites if n == 'main' else None)
            return
        if args.name == 'mod':
            h, base, outdir = header(args.input), int(args.paths[0], 16), args.paths[1]
            layout.write([('mod', base, layout.image_size(h), h['build_id'])], outdir)
            generate('mod', args.input, base, outdir, args)
            return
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
