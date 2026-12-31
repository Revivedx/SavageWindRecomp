"""The C of every patch (tools/patches.py) compiles in both FP/SIMD lifts, without game files.

A Mac and an ARM Linux PC build the game code with gen.py's --simd asm, where runtime/simd.h is not included: a patch
that calls one of its helpers (fp_op_s) builds on x86-64 and stops the setup there (#413, #612, #1867). So each patch is
run on the instructions its own site's pattern has (tools/game_sites.py), and clang checks what it gives (-fsyntax-only)
for x86-64 with --simd c and for AArch64, Linux and macOS, with --simd asm.

The patterns leave some instructions out (branch targets, code around the site), so the patches run without their
asserts: test_game_sites.py and the generator look after those.

Usage: test_patches_arm.py [clang]
"""
import os
import re
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace

import game_sites as gs
from lifter import Lifter

TOOLS = os.path.dirname(os.path.abspath(__file__))
RUNTIME = os.path.join(TOOLS, '..', 'runtime')
TARGETS = [('x86_64-linux-gnu', 'c', ['-march=x86-64-v3']), ('aarch64-linux-gnu', 'asm', []),
           ('arm64-apple-macosx14.0', 'asm', [])]
# What the C library's headers give the generated code, so that no target needs its own installed
STRING_H = '''#pragma once
#include <stddef.h>
void *memcpy(void *, const void *, size_t);
void *memmove(void *, const void *, size_t);
void *memset(void *, int, size_t);
int memcmp(const void *, const void *, size_t);
int strcmp(const char *, const char *);
size_t strlen(const char *);
'''
MATH_H = '#pragma once\n' + ''.join(f'float {f}f(float); double {f}(double);\n' for f in (
    'sqrt', 'fabs', 'floor', 'ceil', 'trunc', 'rint', 'nearbyint', 'round', 'roundeven')) + \
    'float fmaf(float, float, float); double fma(double, double, double);\n#define NAN __builtin_nanf("")\n#define INFINITY __builtin_inff()\n'
FENV_H = '''#pragma once
int feclearexcept(int), fetestexcept(int), fesetround(int), fegetround(void);
#define FE_INVALID 1
#define FE_DIVBYZERO 4
#define FE_OVERFLOW 8
#define FE_UNDERFLOW 16
#define FE_INEXACT 32
#define FE_ALL_EXCEPT 61
#define FE_TONEAREST 0
#define FE_DOWNWARD 0x400
#define FE_UPWARD 0x800
#define FE_TOWARDZERO 0xc00
'''
# Variables one patch declares for another further down the same game function; here each patch is a function
SHARED = 'static uint64_t qr_chest_ai, qr_query, qr_toast;\nstatic unsigned qr_chest_mode;\nstatic int qr_toast_saved;\n'
# Patches that read more of the game's code than the patterns have. A new one has to be looked at by hand
NOT_COVERED = {'arabic_print', 'arabic_lines', 'stale_actor_target', 'stale_actor_flag', 'stale_actor_flag2',
               'stale_actor_flag3', 'stale_actor_flag4', 'malice_draw'}


def load_patches():
    """tools/patches.py without its asserts"""
    path = os.path.join(TOOLS, 'patches.py')
    env = {'__name__': 'patches'}
    with open(path, encoding='utf-8') as f:
        exec(compile(f.read(), path, 'exec', optimize=1), env)
    return SimpleNamespace(**env)


def image(known):
    """A main module with nothing but the instructions of the sites' patterns, each where the site is"""
    size = max(known.values()) - gs.MAIN_BASE + 0x10000
    img = bytearray(size & ~3)
    for s in gs.SITES:
        if s.name not in known or not s.pattern or s.kind != 'code':
            continue
        pattern, at = s.pattern[0] if isinstance(s.pattern, list) else (s.pattern, s.at)
        start = known[s.name] - gs.MAIN_BASE - 4 * at
        for i, (value, mask) in enumerate(gs.parse_pattern(pattern)):
            old = struct.unpack_from('<I', img, start + 4 * i)[0]
            struct.pack_into('<I', img, start + 4 * i, old & ~mask | value)
    return img


def emit(patches, known, img, simd):
    """(the C of the patches: a function each, the sites whose patch needs more than the patterns have)"""
    lifter = Lifter(gs.MAIN_BASE, simd)
    gen = SimpleNamespace(base=gs.MAIN_BASE, nso=SimpleNamespace(image=bytes(img)), sites=known, lifter=lifter)
    gen.lift = lambda a: lifter.lift(struct.unpack_from('<I', gen.nso.image, a - gs.MAIN_BASE)[0], a)
    names = {}
    for n in patches.PATCHES:
        if n in known:
            names.setdefault(known[n], n)
    out, left = ['#include "cpu.h"\n' + ('#include "simd.h"\n' if lifter.sc else '') + SHARED], []
    for a, patch in sorted(patches.table(known).items()):
        try:
            c = re.sub(r'\bsp_\b', 'c->sp', patch(gen, a))  # (gen.py does it where sp has no local)
        except Exception as e:
            left.append((names[a], f'{type(e).__name__}: {e}'))
            continue
        labels = sorted(set(re.findall(r'\bgoto (\w+)', c)) - set(re.findall(r'\b(\w+):(?!:)', c)))
        guest = sorted(set(re.findall(r'\bf_[0-9a-f]+\b', c)))
        out.append(''.join(f'void {f}(CPU_ARG);\n' for f in guest) +
                   f'#line 1 "{names[a]}"\nvoid patch_{names[a]}(CPU_ARG) {{\n{c}\n' +
                   ''.join(f'{l}: ;\n' for l in labels) + '}\n')
    return out, left


def main():
    clang = sys.argv[1] if len(sys.argv) > 1 else os.environ.get('CLANG', 'clang')
    patches, failed = load_patches(), False
    with tempfile.TemporaryDirectory() as d:
        for name, text in (('string.h', STRING_H), ('math.h', MATH_H), ('fenv.h', FENV_H)):
            with open(os.path.join(d, name), 'w') as f:
                f.write(text)
        for version, known in gs.KNOWN.items():
            img = image(known)
            for target, simd, flags in TARGETS:
                funcs, left = emit(patches, known, img, simd)
                path = os.path.join(d, 'patches.c')
                with open(path, 'w', encoding='utf-8') as f:
                    f.write(''.join(funcs))
                r = subprocess.run([clang, f'--target={target}', *flags, '-ffreestanding', '-nostdlibinc', '-fsyntax-only',
                                    '-ferror-limit=0', '-Werror=implicit-function-declaration', '-Wno-return-type',
                                    '-isystem', d, '-I', RUNTIME, path], capture_output=True, text=True)
                new = [(n, why) for n, why in left if n not in NOT_COVERED]
                print(f'{version} {target} --simd {simd}: {len(funcs) - 1} patches, '
                      f'{"PASS" if not r.returncode and not new else "FAIL"}; not covered: {", ".join(n for n, _ in left) or "none"}')
                if r.returncode or new:
                    failed = True
                    print(r.stderr[-8000:], *new, sep='\n')
    sys.exit(failed)


if __name__ == '__main__':
    main()
