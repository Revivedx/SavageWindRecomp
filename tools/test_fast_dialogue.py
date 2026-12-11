"""Exercise the generated Fast dialogue text tick on synthetic CPU state."""
import os
import struct
import subprocess
import tempfile
from pathlib import Path
from types import SimpleNamespace
import patches
from lifter import Lifter

ROOT = Path(__file__).resolve().parent.parent
gen = SimpleNamespace(base=0, nso=SimpleNamespace(image=struct.pack('<I', 0x1f000820)),
                      lifter=Lifter(0, simd='c'))
patch = patches._dialogue_fast_tick(gen, 0)
source = r'''
#include <assert.h>
#include <math.h>
#include "cpu.h"
#include "simd.h"
int simd_fma_unfused;
static int enabled;
int rt_dialogue_fast(uint64_t text) { return enabled && text == 42; }
static void tick(Cpu *c) { PATCH }
static float simulate(int fps, int fast) {
    Cpu cpu = {0}; cpu.x[19] = 42; enabled = fast;
    cpu.v[1] = (u128)fb_s(0.125f) | ((u128)1 << 90);
    u128 saved = cpu.v[1];
    float progress = 0;
    for (int i = 0; i < fps; i++) {
        cpu.v[0] = fb_s(30.0f / fps);
        cpu.v[2] = fb_s(progress);
        tick(&cpu);
        assert(cpu.v[1] == saved);
        progress = fv_s((uint32_t)cpu.v[0]);
    }
    return progress;
}
int main(void) {
    for (int fps = 30; fps <= 120; fps += 30) {
        float normal = simulate(fps, 0), fast = simulate(fps, 1);
        assert(fabsf(normal - 3.75f) < 0.0001f);
        assert(fabsf(fast - 7.5f) < 0.0002f);
    }
    Cpu cpu = {0}; cpu.x[19] = 43; enabled = 1;
    cpu.v[0] = fb_s(1.0f); cpu.v[1] = fb_s(0.125f); cpu.v[2] = fb_s(0.5f);
    tick(&cpu); assert(fv_s((uint32_t)cpu.v[0]) == 0.625f);
    return 0;
}
'''.replace('PATCH', patch)
with tempfile.TemporaryDirectory(prefix='fast-dialogue-') as d:
    c = Path(d) / 'test.c'
    exe = Path(d) / ('test.exe' if os.name == 'nt' else 'test')
    c.write_text(source, encoding='utf-8')
    subprocess.run([os.environ.get('CC', 'clang'), '-std=c11', '-O2', '-I', str(ROOT / 'runtime'),
                    str(c), '-o', str(exe), '-lm'], check=True)
    subprocess.run([str(exe)], check=True)
# The default AArch64 generator uses SIMD inline assembly, not simd.h.
# Compile its emitted hook for an AArch64 target without requiring a sysroot.
lifter = Lifter(0, simd='asm')
gen = SimpleNamespace(base=0, nso=SimpleNamespace(image=struct.pack('<I', 0x1f000820)),
                      lifter=lifter, lift=lambda a: lifter.lift(0x1f000820, a))
arm_patch = patches._dialogue_fast_tick(gen, 0)
arm_source = r"""
typedef unsigned long long uint64_t;
typedef struct { uint64_t x[32]; char pad[256]; __uint128_t v[32]; } Cpu;
_Static_assert(__builtin_offsetof(Cpu, v) == 512, "vector offset");
void tick(Cpu *c) { PATCH }
""".replace('PATCH', arm_patch)
with tempfile.TemporaryDirectory(prefix='fast-dialogue-arm-') as d:
    c = Path(d) / 'test.c'
    obj = Path(d) / 'test.o'
    c.write_text(arm_source, encoding='utf-8')
    subprocess.run([os.environ.get('CC', 'clang'), '--target=aarch64-none-elf', '-std=c11',
                    '-O2', '-ffreestanding', '-c', str(c), '-o', str(obj)], check=True)
print('PASS: text progress at 30/60/90/120 updates and AArch64 hook compilation')
