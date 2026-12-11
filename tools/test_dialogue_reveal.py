"""Exercise the generated dialogue reveal patch on synthetic guest objects."""
import os
import struct
import subprocess
import tempfile
from pathlib import Path
from types import SimpleNamespace
import patches

words = [0x34000014, 0x395e2a69, 0x7100113f, 0x395e2668, 0x7a400900, 0x1a9f17e8, 0x7100153f]
gen = SimpleNamespace(base=0, nso=SimpleNamespace(image=struct.pack('<7I', *words)),
                      lift=lambda _: SimpleNamespace(target=0x100))
patch = patches._dialogue_reveal(gen, 0)
source = r'''
#include <assert.h>
#include <stdint.h>
#include <string.h>
typedef struct { uint64_t x[31]; } Cpu;
static int instant;
int rt_dialogue_instant(void) { return instant; }
static uint64_t ld64(uint64_t a) { uint64_t v; memcpy(&v, (void *)(uintptr_t)a, 8); return v; }
#define LD64(a) ld64(a)
#define LD8(a) (*(uint8_t *)(uintptr_t)(a))
#define ST8(a,v) (*(uint8_t *)(uintptr_t)(a) = (v))
static int run(Cpu *c) {
    PATCH
    return 1;
L_100: return 0;
}
int main(void) {
    uint8_t dialogue[0x800] = {0}, text[0x80] = {0}, other[0x80] = {0};
    uint64_t other_ptr = (uintptr_t)other;
    memcpy(dialogue + 0x320, &other_ptr, 8);
    Cpu c = {0}; c.x[0] = (uintptr_t)text; c.x[19] = (uintptr_t)dialogue;
    dialogue[0x786] = 7;
    instant = 0; assert(run(&c) == 0 && text[0x60] == 0 && other[0x60] == 0);
    instant = 1; assert(run(&c) == 0 && text[0x60] == 2 && other[0x60] == 2);
    assert(dialogue[0x786] == 7);
    text[0x60] = other[0x60] = 0;
    dialogue[0x78a] = 5; assert(run(&c) == 0 && !text[0x60]);
    dialogue[0x78a] = 4; assert(run(&c) == 0 && !text[0x60]);
    dialogue[0x789] = 1; assert(run(&c) == 0 && text[0x60] == 2);
    text[0x60] = 0; dialogue[0x788] = 1; assert(run(&c) == 0 && !text[0x60]);
    c.x[20] = 1; assert(run(&c) == 1 && !text[0x60]);
    return 0;
}
'''.replace('PATCH', patch)
with tempfile.TemporaryDirectory(prefix='dialogue-reveal-') as d:
    c = Path(d) / 'test.c'
    exe = Path(d) / ('test.exe' if os.name == 'nt' else 'test')
    c.write_text(source, encoding='utf-8')
    subprocess.run([os.environ.get('CC', 'clang'), '-std=c11', '-Wall', '-Werror', str(c), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print('PASS: reveal modes, native input branch and protected dialogue guards')
