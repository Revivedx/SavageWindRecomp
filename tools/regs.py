"""Function-local general registers for tools/gen.py (gen.py --locals).

Ported from TotK Recomp's recomp/regs.py (https://github.com/valentderah/totk-pc-recomp, commit f469c5a),
Copyright (c) 2026 Valiantsin Dzerakh, MIT License: third_party/totk-pc-recomp/LICENSE.

The lifter reads and writes the guest's X0-X30 and SP in the Cpu (c->x[n], c->sp), so every guest instruction loads
and stores memory, and clang cannot keep a register in a host register across a guest store: guest stores go through
pointers that may alias the Cpu. A generated function instead copies the registers it uses most into locals at its
entry (xN, sp_), works on those, and syncs with the Cpu only where something else reads or writes them: before a
call, an SVC, a trap, a patch site, a return or a tail exit it stores the registers it changed since the last sync
(spill), and after an SVC or a patch site it loads them all again (reload). The other registers stay in the Cpu.

After a call it reloads only X0-X18 and X30: AAPCS64 has the callee preserve X19-X29 and SP, so their locals still
hold what the Cpu holds. In Breath of the Wild what could break that is checked in docs/RECOMP-LOCALS.md: the only
runtime code that writes X19-X29 of a running thread's Cpu is the HLE longjmp (runtime/hle/setjmp.c), which never
returns to its caller, and the function it lands in reloads every register after its setjmp (gen.py setjmp_call).
Runtime code that saves and restores the whole Cpu around a guest call (runtime/pc_cursor.c, runtime/hle/nvn_boot.c)
puts back what it found. gen.py --no-callee-saved-trust reloads those registers too.

Only plain assignments write registers in the lifted C (`c->x[n] = ...`, `c->sp = ...`), and no lifted code takes a
register's address, so the rewrite is textual. Code that must see the Cpu itself (a patch site's hand-written C,
which calls into the runtime with c) is wrapped in OPAQUE ... END: its register accesses stay on the Cpu, and gen.py
spills before it and reloads after it. A register counts as dirty from a write until the next spill on some path:
plan() runs that forward over the function's control flow, so a call spills only what changed since the previous call
or the entry. Spilling a register that is not dirty is harmless (the local equals the Cpu), so where a case is
unclear the plan errs on spilling more.
"""
import re
from collections import Counter

REG = re.compile(r'c->x\[(\d+)\]|c->sp\b')
# (compound assignments too: hand-written C has `c->sp -= 0x30`; the lifter itself only writes `=`)
WRITE = re.compile(r'c->(?:x\[(\d+)\]|(sp))\s*(?:[-+*/%&|^]|<<|>>)?=(?!=)|(?:\+\+|--)\s*c->(?:x\[(\d+)\]|(sp))\b'
                   r'|c->(?:x\[(\d+)\]|(sp))\s*(?:\+\+|--)')
# Lifted instructions that hand the Cpu to the runtime: SVCs return, BRK and undefined words do not.
ESCAPE = re.compile(r'\brt_(?:svc|brk|udf)\(c\b')
SP = 31   # index of SP in the register sets
# Markers gen.py puts where the Cpu must be current, resolved by Plan.resolve(): spill before; reload all, or reload
# what a call may change, after. OPAQUE..END: text whose registers stay on the Cpu.
SPILL, RELOAD, RELOAD_CALL, OPAQUE, END = '\x00S', '\x00R', '\x00C', '\x00O', '\x00E'
CALLEE_SAVED = frozenset(range(19, 30)) | {SP}
# gen.py --regabi (runtime/cpu.h GFN_PARAMS): the registers a game function's five argument slots carry, in order.
SLOTS = (0, 1, 2, SP, 19)
# A direct call or tail call names its callee in a marker (\x00F<hex>\x00, \x00T<hex>\x00), resolved with the
# registers that callee takes from its slots (Plan.wants_of): the call itself, so the registers it passes do not show
# in the text the plan counts uses in.
CALL, TAIL = '\x00F', '\x00T'
# An indirect call or tail exit through rt_dispatch_r (runtime/cpu.h) hands every slot as the function has it.
DISP, DISP_TAIL = '\x00D\x00', '\x00d\x00'
CALLM = re.compile('\x00([FTDd])([0-9a-f]*)\x00')
# Locals per function: the most used registers. More cost more than they save, as clang then spills them to the stack
# and the syncs stay (TotK Recomp measured 300 hot functions: fewest instructions and memory operands at 4-6).
LOCALS = 6


def name(r):
    return 'sp_' if r == SP else f'x{r}'


def cpu(r):
    return 'c->sp' if r == SP else f'c->x[{r}]'


def visible(text):
    """text without its OPAQUE..END parts."""
    return re.sub('\x00O.*?\x00E', '', text, flags=re.S)


def refs(text):
    """Registers text reads or writes (outside opaque parts), once per occurrence."""
    return [SP if m.group(0) == 'c->sp' else int(m.group(1)) for m in REG.finditer(visible(text))]


def written(text):
    out = set()
    for m in WRITE.finditer(visible(text)):
        g = m.groups()
        for k in (0, 2, 4):
            if g[k] is not None:
                out.add(int(g[k]))
            if g[k + 1] is not None:
                out.add(SP)
    return out


def reads(text):
    """Registers text reads: every use that is not the target of a plain assignment (`c->x[1] = c->x[1] + 4` and
    `c->sp -= 0x30` read; `c->x[8] = v` does not). Opaque parts count as written."""
    text = strip(text)
    n = Counter(SP if m.group(0) == 'c->sp' else int(m.group(1)) for m in REG.finditer(text))
    plain = Counter(SP if m.group(2) else int(m.group(1))
                    for m in re.finditer(r'c->(?:x\[(\d+)\]|(sp))\s*=(?!=)', text))
    return {r for r, k in n.items() if k > plain.get(r, 0)}


def live_in(texts, succ, extra_reads, exit_live):
    """Backward liveness of a function's instructions: the registers live on entry to each. extra_reads[i]: what
    instruction i reads besides its text (a call's callee); exit_live[i]: what is live after an exit (a return, a
    tail call), as a set or None."""
    n = len(texts)
    rd = [reads(t) | extra_reads.get(i, set()) for i, t in enumerate(texts)]
    wr = [written(strip(t)) for t in texts]
    live = [set() for _ in range(n)]
    changed = True
    while changed:
        changed = False
        for i in range(n - 1, -1, -1):
            out = set(exit_live.get(i, set()))
            for s in succ[i]:
                out |= live[s]
            new = rd[i] | (out - wr[i])
            if new != live[i]:
                live[i] = new
                changed = True
    return live


class Plan:
    def __init__(self, regs, spill, kept, args=(), wants_of=None, ret=False):
        self.regs = regs     # sorted registers the function keeps in locals
        self.local = set(regs)
        self.spill = spill   # per instruction: registers to store at its sync points
        self.kept = kept     # registers a call leaves as they were (CALLEE_SAVED, or none)
        self.args = set(args)       # (--regabi) registers this function takes from its slots
        self.wants_of = wants_of    # (--regabi) callee address -> the registers it takes from its slots
        self.ret = ret              # (--regabi) a call's X0 is the value it returns, not loaded from the Cpu

    def decl(self):
        """Locals at the top of the function, loaded from the Cpu or (--regabi) taken from their slots. A register
        the function takes from a slot but does not keep in a local (none, as gen.py makes them) goes to the Cpu."""
        slot = {r: k for k, r in enumerate(SLOTS)}
        d = 'uint64_t ' + ', '.join(f'{name(r)} = ' + (f'a{slot[r]}_' if r in self.args else cpu(r))
                                    for r in self.regs) + ';' if self.regs else ''
        return d + ''.join(f' {cpu(r)} = a{slot[r]}_;' for r in sorted(self.args - self.local))

    def call(self, kind, target):
        """C of a call (kind F) or tail call (kind T) of the function at target, or (D, d) of rt_dispatch_r (--regabi)."""
        if kind in 'Dd':
            args = ', '.join(name(r) if r in self.local else cpu(r) for r in SLOTS)
            if kind == 'd':
                return f'__attribute__((musttail)) return rt_dispatch_r(c, {args});'
            return f'{"x0 = " if self.ret and 0 in self.local else ""}rt_dispatch_r(c, {args});'
        want = self.wants_of(target)
        args = ', '.join((name(r) if r in self.local else cpu(r)) if r in want else 'REGABI_J' for r in SLOTS)
        if kind == 'T':
            return f'__attribute__((musttail)) return f_{target}(c, {args});'
        return f'{"x0 = " if self.ret and 0 in self.local else ""}f_{target}(c, {args});'

    def resolve(self, i, text):
        """text of instruction i with its registers on the locals and its sync markers expanded."""
        def local(m):
            r = SP if m.group(0) == 'c->sp' else int(m.group(1))
            return name(r) if r in self.local else m.group(0)

        parts = re.split('(\x00O.*?\x00E)', text, flags=re.S)
        text = ''.join(p[2:-2] if p.startswith(OPAQUE) else REG.sub(local, p) for p in parts)
        spill = ''.join(f'{cpu(r)} = {name(r)}; ' for r in sorted(self.spill[i]))
        reload = ''.join(f' {name(r)} = {cpu(r)};' for r in self.regs)
        # (--regabi: after a direct call that returns X0 into its local, X0 is not loaded again)
        took0 = self.ret and (CALL in text or DISP in text)
        reload_call = ''.join(f' {name(r)} = {cpu(r)};' for r in self.regs
                              if r not in self.kept and not (took0 and r == 0))
        text = CALLM.sub(lambda m: self.call(m.group(1), m.group(2)), text)
        return text.replace(SPILL, spill).replace(RELOAD, reload).replace(RELOAD_CALL, reload_call)


def strip(text):
    """text with the markers removed and opaque parts unwrapped: what the function is without locals."""
    for m in (SPILL, RELOAD, RELOAD_CALL, OPAQUE, END):
        text = text.replace(m, '')
    return text


def plan(texts, succ, clean, n_locals=LOCALS, kept=CALLEE_SAVED, args=None, passed=None, wants_of=None, ret=False):
    """texts[i]: instruction i's C with markers; succ[i]: successor indices inside the function; clean: instructions
    after which every local equals the Cpu (a call, an SVC or a patch site, which spill and reload on every path
    through them); n_locals: how many registers to keep in locals; kept: registers a call does not reload.
    --regabi: args: the registers the function takes from its slots (their locals start out newer than the Cpu);
    passed[i]: registers instruction i hands a callee in its slots (a call or tail call), which it does not store
    first, and which stay newer than the Cpu after a call where the callee keeps them (kept); wants_of, ret: Plan."""
    n = len(texts)
    uses = Counter(r for t in texts for r in refs(t))
    regs = {r for r, _ in sorted(uses.items(), key=lambda kv: (-kv[1], kv[0]))[:n_locals]}
    writes = [written(t) & regs for t in texts]
    passed = passed or {}
    entry = set(args or ()) & regs
    dirty = [set() for _ in range(n)]
    seen = [False] * n
    work = [0] if n else []
    if n:
        seen[0] = True
        dirty[0] |= entry
    while work:
        i = work.pop()
        out = (dirty[i] | writes[i]) & passed.get(i, set()) & kept if i in clean else dirty[i] | writes[i]
        for s in succ[i]:
            if not seen[s] or not out <= dirty[s]:
                seen[s] = True
                dirty[s] |= out
                work.append(s)
    every = set().union(entry, *writes)
    for i in range(n):
        if not seen[i]:   # not reached from the entry in the plan's flow: anything may be dirty
            dirty[i] = every
    # A sync point stores what was dirty on entry to its instruction and what the instruction wrote before it
    # (c->x[30] of a call): all the instruction's writes, which is at most a little more.
    return Plan(sorted(regs), [(dirty[i] | writes[i]) - passed.get(i, set()) if SPILL in texts[i] else set()
                               for i in range(n)], kept, entry, wants_of, ret)
