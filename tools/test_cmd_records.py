#!/usr/bin/env python3
"""Check the command bytes produced by runtime/nvn/cmdbuf.c, including a guest callback and a block change.

    python tools/test_cmd_records.py
"""
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent

FIXTURE = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nvn/nvn.h"
#include "benchopt.h"

int g_opt[OPT_COUNT];
typedef struct Shadow { int unused; } Shadow;
typedef struct { uint8_t *mem; uint64_t size; uint64_t frame; } HBlock;
static _Alignas(16) uint8_t first[1024], second[1024], data[256];
static Shadow shadow;
static NvnCmdBuf cb, *handle = &cb;
static int calls, jumps, checked;
static uint64_t claimed;

static HBlock shadow_block(Shadow *sh, int i, uint64_t want) {
    assert(sh == &shadow && i == 1 && want <= sizeof second);
    jumps++;
    return (HBlock){second, sizeof second, 0};
}
static void shadow_claim(Shadow *sh, uint64_t end) { assert(sh == &shadow); claimed = end; }
static void use_guest_chunk(NvnCmdBuf *buf, uint64_t addr, uint64_t size) { abort(); }
void guest_call(Cpu *c, uint64_t addr) {
    assert(addr == 55 && c->x[0] == 99 && c->x[3] == 13);
    calls++;
    // A memory callback may overwrite both integer and floating-point arguments.
    memset(c->x, 0x8d, sizeof c->x);
    memset(c->v, 0x6c, sizeof c->v);
}

@RECORDERS@

static void check(uint32_t op, uint32_t n, bool cross, bool callback, bool blank) {
    memset(first, 0xa5, sizeof first);
    memset(second, 0xb7, sizeof second);
    cb = (NvnCmdBuf){.shadow = &shadow, .gmem = 32, .gsize = callback ? 0 : 8192, .recording = true, .guest = 99,
                     .mem = (uintptr_t)first, .size = cross ? 96 : sizeof first, .used = 16,
                     .callback = callback ? 55 : 0, .callback_data = 13};
    Cpu c = {0};
    c.x[0] = (uintptr_t)&handle;
    for (int i = 1; i < 8; i++) c.x[i] = 0x1020304050607ull * i;
    c.x[2] = (uintptr_t)data;
    for (int i = 0; i < 4; i++) {
        float f = 17.625f + i;
        memcpy(&c.v[i], &f, sizeof f);
    }
    bool compact = g_cmd_short_ok && g_opt[OPT_SHORT_CMDS] && short_x[op];
    uint32_t hdr = compact ? 8u * short_x[op] : sizeof(CmdRec);
    uint32_t size = (hdr + n + 7) & ~7u;
    CmdRec expected = {.op = op, .hdr = hdr, .size = size};
    if (!blank) {
        memcpy(expected.x, c.x + 1, sizeof expected.x);
        for (int i = 0; i < 4; i++) memcpy(&expected.f[i], &c.v[i], sizeof(float));
    }
    int before = calls, blocks = jumps;
    claimed = 0;
    CmdRec *r = blank ? rec_cost(&c, &cb, op, 0, 0, NULL) : record_copy(&c, op, 2, n);
    assert(calls - before == (callback ? 2 : 0) && jumps - blocks == cross);
    assert(cb.gused == (blank ? 0 : 8 + ((n + 3) & ~3u)) && claimed == cb.gmem + cb.gused);
    if (cross) {
        CmdRec jump = {.op = CMD_JUMP, .hdr = sizeof jump, .size = sizeof jump, .x = {(uintptr_t)second}};
        assert(!memcmp(first + 16, &jump, sizeof jump));
    }
    assert((uint8_t *)r == (cross ? second : first + 16));
    assert(cb.used == (cross ? 0 : 16) + size);
    assert(!memcmp(r, &expected, hdr));
    assert(!memcmp(REC_DATA(r), data, n));
    // Neither a full snapshot nor a clear may run past the short header and copied data.
    for (int i = 0; i < 8; i++) assert(((uint8_t *)r)[hdr + n + i] == (cross ? 0xb7 : 0xa5));
    checked++;
}

int main(void) {
    for (unsigned i = 0; i < sizeof data; i++) data[i] = 3 * i + 51;
    const unsigned lengths[] = {0, 1, 4, 7, 8, 16, 23, 32, 40, 56, 64, 96, 134, 255};
    for (int mask = 0; mask < 8; mask++) {
        g_cmd_short_ok = (mask & 1) != 0;
        g_opt[OPT_SHORT_CMDS] = (mask & 2) != 0;
        bool cross = (mask & 4) != 0;
        check(CMD_UI_SCOPE, 0, cross, false, true);
        check(CMD_BARRIER, 0, cross, false, true);
        check(CMD_END, 0, cross, false, true);
        for (unsigned op = 0; op < CMD_COUNT; op++)
            for (unsigned j = 0; j < sizeof lengths / sizeof *lengths; j++) {
                check(op, lengths[j], cross, false, false);
                check(op, lengths[j], cross, true, false);
            }
    }
    printf("%d command kinds, %d records, %d callback invocations, %d jumps OK\n", CMD_COUNT, checked, calls, jumps);
    return 0;
}
'''


def recorders(source):
    # Use the real short-header table and recording functions with stand-ins for the memory pool and guest.
    parts = [source[source.index('#define JUMP_RESERVE'):source.index('static inline uint32_t hdr_size')],
             re.search(r'typedef struct \{[^\n]*\} Snap;', source).group()]
    for name in ('hdr_size', 'cmd_cost', 'cb_of', 'raw_rec', 'use_block', 'host_rec', 'rec_cost', 'snap', 'record', 'record_copy'):
        match = re.search(r'^static [^\n{]+\b' + name + r'\([^\n]*\) \{', source, re.M)
        if not match:
            raise ValueError(f'cannot find {name} in cmdbuf.c')
        end, depth = match.end(), 1
        while depth:
            depth += (source[end] == '{') - (source[end] == '}')
            end += 1
        parts.append(source[match.start():end])
    return '\n'.join(parts)


def main():
    source = (ROOT / 'runtime/nvn/cmdbuf.c').read_text(encoding='utf-8')
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / 'records.c'
        exe = path.with_suffix('.exe' if os.name == 'nt' else '')
        path.write_text(FIXTURE.replace('@RECORDERS@', recorders(source)), encoding='utf-8')
        subprocess.run([os.environ.get('CC', 'clang'), '-O2', '-DSW_RUNTIME', '-fno-strict-aliasing',
                        '-Iruntime', '-Iruntime/nvn', str(path), '-o', str(exe)], cwd=ROOT, check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    main()
