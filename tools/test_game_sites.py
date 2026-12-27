"""tools/game_sites.py without game files: the lists agree, and patterns find made-up code wherever it moves.

- VERSIONS == runtime/game_versions.h (the configuration screen's list), the runtime's sites (runtime/game_sites.h)
  and tools/patches.py's are all in SITES, and every supported version's KNOWN table lists every site;
- patterns: the masks keep an instruction's own bits and drop what moves (branch offsets, ADRP pages, the low 12
  bits an ADD / LDR / STR adds to a page in the pattern); the same code at another address, with other targets, is
  found again, and code / call / ref / got / data / end give the right addresses;
- resolve(): a known build's table is the self-check (another address is an error) and the fallback (a pattern that
  finds nothing or several places), a new build needs every pattern to find one place.

Usage: test_game_sites.py
"""
import os
import re
import struct
import sys
from types import SimpleNamespace

import game_sites as gs
import patches

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..')
BASE = gs.MAIN_BASE
checks = 0


def check(cond, what):
    global checks
    if not cond:
        sys.exit(f'FAIL: {what}')
    checks += 1


# ---- instructions (made up, not the game's)
def adrp(rd, pc, to):
    imm = ((to & ~0xFFF) - (pc & ~0xFFF)) >> 12
    return 0x90000000 | ((imm & 3) << 29) | (((imm >> 2) & 0x7FFFF) << 5) | rd


def add_lo12(rd, rn, to): return 0x91000000 | ((to & 0xFFF) << 10) | (rn << 5) | rd
def ldr_x(rt, rn, off): return 0xF9400000 | ((off >> 3) << 10) | (rn << 5) | rt  # ldr xt, [xn, #off]
def ldr_s(rt, rn, off): return 0xBD400000 | ((off >> 2) << 10) | (rn << 5) | rt  # ldr st, [xn, #off]
def str_w(rt, rn, off): return 0xB9000000 | ((off >> 2) << 10) | (rn << 5) | rt  # str wt, [xn, #off]
def bl(pc, to): return 0x94000000 | (((to - pc) >> 2) & 0x3FFFFFF)
def cbz(rt, pc, to): return 0xB4000000 | ((((to - pc) >> 2) & 0x7FFFF) << 5) | rt


NOP, RET = 0xD503201F, 0xD65F03C0
STP, MOV_FP = 0xA9BF7BFD, 0x910003FD  # stp x29, x30, [sp, #-0x10]! / mov x29, sp
LDP = 0xA8C17BFD


def body(pc, data, got, callee):
    """A made-up function at pc: (words, {what: (instruction offset, kind, expected address)})"""
    w = [STP, MOV_FP,
         adrp(8, pc + 8, data), add_lo12(8, 8, data),        # x8 = data
         str_w(9, 8, 0x10),                                   # (a struct offset: kept)
         bl(pc + 20, callee),
         adrp(10, pc + 24, got), ldr_x(10, 10, got & 0xFFF),  # x10 = [got]
         ldr_s(0, 10, 0),
         cbz(0, pc + 36, pc + 48),
         0x52800541,  # mov w1, #42
         LDP, RET]
    return w, {'code': (0, 'code', pc), 'call': (5, 'call', callee), 'ref': (3, 'ref', data),
               'page': (2, 'ref', data & ~0xFFF), 'got': (7, 'got', None)}


def image(fn_at, data, got, callee, got_value, filler=0x40):
    """An NSO-like main module: .text (filler, the function, filler), .data holding the GOT entry"""
    text_size = 0x1000
    words = [NOP] * (text_size // 4)
    fw, sites = body(BASE + fn_at, data, got, callee)
    words[fn_at // 4:fn_at // 4 + len(fw)] = fw
    for i in range(filler // 4):  # (something else that looks a bit alike: the pattern must not stop there)
        words[i] = STP if i % 7 == 0 else MOV_FP if i % 7 == 1 else NOP
    data_off, size = 0x2000, 0x4000
    img = bytearray(size)
    struct.pack_into(f'<{len(words)}I', img, 0, *words)
    struct.pack_into('<Q', img, got - BASE, got_value)  # (module-relative, as before relocation)
    nso = SimpleNamespace(image=bytes(img), text=(0, text_size), data=(data_off, 0x1000), size=size,
                          build_id='00' * 16)
    return gs.Main(nso), sites


def main():
    # ---- the lists agree
    h = open(os.path.join(ROOT, 'runtime', 'game_versions.h'), encoding='utf-8').read()
    hv = re.findall(r'X\("([^"]*)", "([0-9a-f]*)", ([01]), \d+, \d+(?:ull)?\)', h)  # (the RomFS counts: the setup's alone)
    check(hv == [(v.name, v.build_id, str(int(v.supported))) for v in gs.VERSIONS],
          f'runtime/game_versions.h {hv} == game_sites.VERSIONS')
    names = {s.name for s in gs.SITES}
    check(len(names) == len(gs.SITES), 'site names are unique')
    rt = re.findall(r'X\((\w+)\)', open(os.path.join(ROOT, 'runtime', 'game_sites.h'), encoding='utf-8').read())
    check(rt and set(rt) <= names, f'the runtime\'s sites are in SITES: {set(rt) - names}')
    check(set(patches.PATCHES) <= names, f'tools/patches.py\'s sites are in SITES: {set(patches.PATCHES) - names}')
    for v in gs.VERSIONS:
        if v.supported:
            listed = set(gs.KNOWN.get(v.name, {}))
            check(names - gs.OPTIONAL <= listed <= names, f'{v.name}: KNOWN lists every site (optional ones may be left '
                  f'out): {names - gs.OPTIONAL - listed or listed - names}')
    check(gs.OPTIONAL <= names, f'optional sites are in SITES: {gs.OPTIONAL - names}')
    header = open(os.path.join(ROOT, 'runtime', 'game_sites.h'), encoding='utf-8').read()
    optional_runtime = set(re.findall(r'X\((\w+)\)', header.split('#define GAME_SITES_OPTIONAL(X)')[1].split('typedef struct')[0]))
    check(optional_runtime <= gs.OPTIONAL, 'optional runtime helpers belong to optional pattern groups')
    check(all(gs.compile_pattern(p) for s in gs.SITES if s.pattern
              for p in ([q for q, _ in s.pattern] if isinstance(s.pattern, list) else [s.pattern])),
          'every pattern compiles')

    # ---- masks
    check(gs.make_pattern([bl(0x1000, 0x5000)]) == '94000000/fc000000', 'bl: only the opcode')
    check(gs.make_pattern([adrp(3, 0x1000, 0x123456000), add_lo12(3, 3, 0x123456789), ldr_x(4, 3, 0x18)]) ==
          '90000003/9f00001f 91000063/ffc003ff f9400c64', 'adrp + add: page and low bits masked; then a struct offset')
    check(gs.make_pattern([ldr_x(4, 3, 0x18)]) == 'f9400c64', 'ldr without an adrp in the pattern: kept')
    check(gs.make_pattern([cbz(1, 0, 0x40)]) == 'b4000001/ff00001f', 'cbz: register kept, offset masked')

    # ---- the same code elsewhere, with other targets
    a, sa = image(0x400, 0x7000002468, 0x7000002a10, 0x7000000040, 0x3abc)
    b, sb = image(0x800, 0x7000002f30, 0x7000002b08, 0x7000000100, 0x3ff0)
    pat = gs.make_pattern(a.text_words(BASE + 0x400, 13))
    check(gs.make_pattern(b.text_words(BASE + 0x800, 13)) == pat, 'moved code: the same pattern')
    for m, s, at in ((a, sa, 0x400), (b, sb, 0x800)):
        check(m.find(pat) == [BASE + at], f'found at {at:#x} only ({[hex(x) for x in m.find(pat)]})')
        for what, (k, kind, want) in s.items():
            got = m.target(kind, BASE + at + 4 * k)
            if kind == 'got':
                want = BASE + struct.unpack_from('<Q', m.nso.image, (0x2a10 if m is a else 0x2b08))[0]
            check(got == want, f'{what} at {at:#x}: {got:#x} (want {want:#x})')
    found, n = b.locate(gs.Site('x', 'data', '', 0))
    check((found, n) == (BASE + 0x2000, 1), 'data: where .data starts')
    check(b.locate(gs.Site('x', 'end', '', 0))[0] == BASE + 0x4000, 'end: where the image ends')
    a.fdes = []  # (no unwind info: a window around the instruction)
    p, back = a.pattern_for(BASE + 0x400 + 4 * 7, 'got')
    check(back >= 1 and a.find(p) == [BASE + 0x400 + 4 * 7 - 4 * back], 'pattern_for: starts at its ADRP or above')

    # ---- resolve(): the table checks and falls back
    sites = [gs.Site('fn', 'code', pat, 0), gs.Site('callee', 'call', pat, 5), gs.Site('data', 'ref', pat, 3)]
    saved = gs.SITES
    try:
        gs.SITES = sites
        r = gs.resolve(b)
        check(r == {'fn': BASE + 0x800, 'callee': 0x7000000100, 'data': 0x7000002f30}, f'new build by pattern: {r}')
        try:
            gs.resolve(b, {'fn': BASE + 0x804})
            check(False, 'a table that disagrees with the pattern is refused')
        except gs.SiteError:
            check(True, '')
        gs.SITES = [gs.Site('fn', 'call', [('d503201f 12345678', 0), (pat, 5)], 0)]  # (a version's own pattern)
        check(gs.resolve(b) == {'fn': 0x7000000100}, 'a list of patterns: the first that finds one place')
        gs.SITES = [gs.Site('fn', 'code', 'd503201f d503201f', 0)]  # (several places)
        logs = []
        check(gs.resolve(b, {'fn': BASE + 0x800}, logs.append) == {'fn': BASE + 0x800} and logs,
              'several places: the table, with a warning')
        try:
            gs.resolve(b)
            check(False, 'several places and no table: refused')
        except gs.SiteError as e:
            check('matches 2 places or more' in str(e), str(e))
        saved_groups, saved_optional = gs.OPTIONAL_GROUPS, gs.OPTIONAL
        try:
            gs.OPTIONAL_GROUPS = [('fn', 'gone')]
            gs.OPTIONAL = {'fn', 'gone'}
            gs.SITES = [gs.Site('fn', 'code', pat, 0), gs.Site('gone', 'code', 'd503201f 12345678', 0),
                        gs.Site('data', 'ref', pat, 3)]
            logs = []
            check(gs.resolve(b, None, logs.append) == {'data': 0x7000002f30} and logs,
                  'an optional site not found: its whole group left out, with a note')
            gs.SITES = [gs.Site('fn', 'code', pat, 0), gs.Site('gone', 'code', pat, 1)]
            check(gs.resolve(b) == {'fn': BASE + 0x800, 'gone': BASE + 0x804}, 'an optional group found: kept')
        finally:
            gs.OPTIONAL_GROUPS, gs.OPTIONAL = saved_groups, saved_optional
    finally:
        gs.SITES = saved

    # ---- versions
    check(gs.supported_version('cd57b23fa4bbad65' + '0' * 48).name == '1.9.0', '1.9.0 by build id')
    check(gs.supported_version('de0b6ac4efc1dda7f80f6d7598ec7a7d' + '0' * 32) is None, '1.8.2 is no longer known')
    check(gs.supported_version('ff' * 32) is None, 'an unknown build')
    try:
        gs.for_module(b.nso, BASE)
        check(False, 'an unknown main module is refused')
    except gs.SiteError as e:
        check('not a version Savage Wind knows' in str(e), str(e))
    # Entry hooks must retain the original guest stack/register effects on the
    # unhandled path, and refuse a mismatched instruction rather than corrupt it.
    for name, word, stack in [('pc_map_focus', 0xa9be7bfd, 0x20),
                              ('pc_map_focus_target', 0xd100c3ff, 0x30),
                              ('pc_map_focus_now', 0xd100c3ff, 0x30)]:
        g = SimpleNamespace(base=BASE, nso=SimpleNamespace(image=struct.pack('<I', word)))
        code = patches.PATCHES[name](g, BASE)
        check(f'c->sp -= {stack:#x};' in code and 'return;' in code, f'{name}: guarded original stack effect')
        if stack == 0x20:
            check('ST64(c->sp, c->x[29])' in code and 'ST64(c->sp + 8, c->x[30])' in code,
                  'map focus STP preserves guest FP and LR')
        g.nso.image = struct.pack('<I', NOP)
        try:
            patches.PATCHES[name](g, BASE)
            check(False, f'{name}: mismatched opcode accepted')
        except AssertionError:
            check(True, f'{name}: mismatched opcode refused')
    # The reveal hook must preserve the native button branch and reject a
    # changed guard sequence; its own writes are limited to text objects.
    reveal_words = [0x34000014, 0x395e2a69, 0x7100113f, 0x395e2668,
                    0x7a400900, 0x1a9f17e8, 0x7100153f]
    g = SimpleNamespace(base=BASE, nso=SimpleNamespace(image=struct.pack('<7I', *reveal_words)),
                        lift=lambda _: SimpleNamespace(target=BASE + 0x100))
    code = patches.PATCHES['dialogue_reveal'](g, BASE)
    check('if (!(uint32_t)c->x[20]) goto L_' in code, 'reveal preserves native input branch')
    check('ST8(c->x[0] + 0x60, 2)' in code and 'ST8(other + 0x60, 2)' in code and
          'ST8(d + 0x786' not in code, 'reveal changes text modes, not the conversation skip flag')
    reveal_words[2] = NOP
    g.nso.image = struct.pack('<7I', *reveal_words)
    try:
        patches.PATCHES['dialogue_reveal'](g, BASE)
        check(False, 'reveal: changed native guards accepted')
    except AssertionError:
        check(True, 'reveal: changed native guards refused')
    # Master Mode's regeneration: the game's own branch to the heal unless the option is on
    g = SimpleNamespace(base=BASE, nso=SimpleNamespace(image=struct.pack('<I', 0x54000249)),
                        lift=lambda _: SimpleNamespace(target=BASE + 0x48))
    code = patches.PATCHES['enemy_regen'](g, BASE)
    check('COND_LS(c) && !rt_no_enemy_regen()' in code and 'goto L_7000000048;' in code,
          'enemy regeneration: the heal only with the option off')
    g.nso.image = struct.pack('<I', 0x54000248)  # b.hi
    try:
        patches.PATCHES['enemy_regen'](g, BASE)
        check(False, 'enemy regeneration: a changed branch accepted')
    except AssertionError:
        check(True, 'enemy regeneration: a changed branch refused')
    # The cooking assist keeps the game's own comparison when off, and must refuse anything but the b.gt it replaces
    g = SimpleNamespace(base=BASE, nso=SimpleNamespace(image=struct.pack('<I', 0x5400010c)),
                        lift=lambda _: SimpleNamespace(target=BASE + 0x100))
    code = patches.PATCHES['cook_great_success'](g, BASE)
    check('rt_cook_great_success() || COND_GT(c)' in code and 'goto L_7000000100;' in code,
          'cooking: option or the game\'s own comparison, to the bonus')
    g.nso.image = struct.pack('<I', 0x5400010d)  # b.ne
    try:
        patches.PATCHES['cook_great_success'](g, BASE)
        check(False, 'cooking: a changed branch accepted')
    except AssertionError:
        check(True, 'cooking: a changed branch refused')
    # Bow Lift Smuggle Slide: Link's own group when off, as the game has it, and nothing but that mov x3, x0 is replaced
    g.nso.image = struct.pack('<I', 0xaa0003e3)
    check('c->x[3] = rt_blss() ? 0ull : c->x[0];' in patches.PATCHES['blss_step_ray'](g, BASE),
          'blss: no group, or the game\'s own')
    g.nso.image = struct.pack('<I', 0xaa1f03e3)  # mov x3, xzr
    try:
        patches.PATCHES['blss_step_ray'](g, BASE)
        check(False, 'blss: a changed instruction accepted')
    except AssertionError:
        check(True, 'blss: a changed instruction refused')
    # The UTF-16 wrappers and their byte-string counterparts look alike. Require a unique
    # signature for every member, even on the known build, and reject a changed instruction.
    known = gs.KNOWN['1.9.0']
    words = dict(arabic_reader=0xf9400009, arabic_layouter=0xf900b2c8, arabic_print=0x94000030,
                 arabic_lines=0x9400000e, arabic_glyph=0x94000451, arabic_begin=0x97ffb9d0, arabic_end=0x97ffb9ab)
    check(set(words) == set(gs.ARABIC_SITES), 'all Arabic sites guarded')
    for name, word in words.items():
        g = SimpleNamespace(base=BASE, nso=SimpleNamespace(image=struct.pack('<I', word)),
                            lift=lambda _: SimpleNamespace(target=BASE + 0x100))
        code = patches.PATCHES[name](g, BASE)
        check('arabic' in code, f'{name} routes through the Arabic option')
        g.nso.image = struct.pack('<I', word ^ 1)
        try:
            patches.PATCHES[name](g, BASE)
            check(False, f'{name} accepted a changed word')
        except AssertionError:
            check(True, f'{name} refused a changed word')
    saved = gs.SITES
    try:
        gs.SITES = [site for site in saved if site.name in words]
        mock = SimpleNamespace(locate=lambda site: (known[site.name], 1))
        check(set(gs.resolve(mock, known)) == set(words), 'verified Arabic group')
        check(not gs.resolve(mock), 'no inferred writer layout on unknown builds')
        mock.locate = lambda site: (None, 2) if site.name == 'arabic_glyph' else (known[site.name], 1)
        check(not gs.resolve(mock, known), 'ambiguous glyph site disables the entire Arabic group')
    finally:
        gs.SITES = saved
    # Two sites at one address: their SHARED patch, never one silently in place of the other (the UI layouts and the
    # quick replacement, 2026-11-27); any other pair stops the generator
    for v, known in gs.KNOWN.items():
        t = patches.table(known)
        for names, fn in patches.SHARED.items():
            addrs = {known[n] for n in names if n in known}
            if len(addrs) == 1 and len(names & set(known)) == len(names):
                check(t[addrs.pop()] is fn, f'{v}: {", ".join(sorted(names))} share one patch')
    try:
        patches.table({'ui_layout_pane': 0x1000, 'arrow_fall_gravity': 0x1000})
        check(False, 'an unlisted shared address accepted')
    except AssertionError:
        check(True, 'an unlisted shared address refused')
    print(f'ok: {checks} checks')


if __name__ == '__main__':
    main()
