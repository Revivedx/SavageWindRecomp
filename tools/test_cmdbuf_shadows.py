#!/usr/bin/env python3
"""Check the intrusive red-black tree and sorted list in runtime/nvn/cmdbuf.c.

The real rb_*, live_*, shadow_switch, shadow_claim and cmdbuf_pool_gone functions are extracted from cmdbuf.c and
driven with 50,000 randomized switch / claim / pool-finalization operations against a plain sorted-array oracle.
Required after operations that kill or mutate live shadows:
  - exact match of live count, sorted doubly-linked list order, lo/hi/win/free_to and kill sequence,
  - full red-black tree invariants (root black, no red-red edge, uniform black height, valid parent pointers, BST order).

    python tools/test_cmdbuf_shadows.py
"""
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent

FIXTURE = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint8_t *mem; uint64_t size; uint64_t frame; } HBlock;
@SHADOW_STRUCT@

static Shadow *g_live_root, *g_live_head;
static int g_nlive;
static int g_shadow_lock;

static void kmutex_lock(int *m) { (void)m; }
static void kmutex_unlock(int *m) { (void)m; }

static Shadow *kills_rb[4096];
static int nkills_rb;

static void shadow_kill(Shadow *sh) {
    assert(!sh->dead);
    sh->dead = true;
    assert(nkills_rb < (int)(sizeof kills_rb / sizeof *kills_rb));
    kills_rb[nkills_rb++] = sh;
}

static void shadow_unuse(Shadow *sh) {
    assert(sh->users > 0);
    sh->users--;
}

@FUNCS@

typedef struct {
    uint64_t lo, hi, win, free_to;
    int users;
    bool dead;
    Shadow *sh;
} Ref;

static Ref *ref_arr[4096];
static int nref;
static Shadow *kills_ref[4096];
static int nkills_ref;

static int ref_idx(uint64_t lo) {
    int a = 0, b = nref;
    while (a < b) {
        int m = (a + b) / 2;
        if (ref_arr[m]->hi <= lo && ref_arr[m]->lo < lo) a = m + 1;
        else b = m;
    }
    return a;
}

static Ref *ref_find(Shadow *sh) {
    for (int i = 0; i < nref; i++)
        if (ref_arr[i]->sh == sh) return ref_arr[i];
    return NULL;
}

static int check_rb(Shadow *n, Shadow *parent, int *out_count) {
    if (!n) return 1;
    assert(n->rb_p == parent);
    assert(n->in_live && !n->dead);
    if (n->rb_red) assert(parent && !parent->rb_red);
    if (n->rb_l) assert(n->rb_l->lo <= n->lo);
    if (n->rb_r) assert(n->rb_r->lo >= n->lo);
    (*out_count)++;
    int bh_l = check_rb(n->rb_l, n, out_count);
    int bh_r = check_rb(n->rb_r, n, out_count);
    assert(bh_l == bh_r);
    return bh_l + (n->rb_red ? 0 : 1);
}

static void verify_all(void) {
    assert(g_nlive == nref);
    if (g_live_root) assert(!g_live_root->rb_red);
    int cnt = 0;
    check_rb(g_live_root, NULL, &cnt);
    assert(cnt == g_nlive);
    Shadow *p = NULL, *cur = g_live_head;
    for (int i = 0; i < nref; i++) {
        assert(cur != NULL);
        assert(cur->prev == p);
        assert(cur == ref_arr[i]->sh);
        assert(cur->lo == ref_arr[i]->lo && cur->hi == ref_arr[i]->hi);
        assert(cur->win == ref_arr[i]->win && cur->free_to == ref_arr[i]->free_to);
        assert(cur->users == ref_arr[i]->users);
        p = cur;
        cur = cur->next;
    }
    assert(cur == NULL);
    assert(nkills_rb == nkills_ref);
    for (int i = 0; i < nkills_rb; i++) assert(kills_rb[i] == kills_ref[i]);
}

static uint64_t rng = 0x123456789abcdef0ull;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

#define MAX_SHADOWS 60000
static Ref ref_pool[MAX_SHADOWS];
static Shadow *all_shadows[MAX_SHADOWS];
static int ncreated;

static Ref *ref_switch(Ref *old, uint64_t used, bool recording, uint64_t lo, uint64_t hi, Shadow *got) {
    if (old && !old->dead && old->lo < old->hi && old->lo + used < old->hi) old->hi = old->lo + used;
    Ref *rf = NULL;
    if (lo < hi) {
        int a = ref_idx(lo);
        Ref *same = a < nref && ref_arr[a]->lo == lo && ref_arr[a]->win == hi ? ref_arr[a] : NULL;
        if (same && (same->users == (same == old)) && !(recording && same == old)) {
            rf = same;
            assert(got == rf->sh);
        } else {
            int end = a;
            while (end < nref && ref_arr[end]->lo <= lo) end++;
            for (int i = a; i < end; i++) {
                ref_arr[i]->dead = true;
                kills_ref[nkills_ref++] = ref_arr[i]->sh;
            }
            memmove(ref_arr + a + 1, ref_arr + end, (size_t)(nref - end) * sizeof *ref_arr);
            nref += 1 - (end - a);
            rf = &ref_pool[ncreated++];
            *rf = (Ref){lo, lo, hi, 0, 0, false, got};
            ref_arr[a] = rf;
            rf->free_to = a + 1 < nref && ref_arr[a + 1]->lo < hi ? ref_arr[a + 1]->lo : hi;
            if (a > 0 && ref_arr[a - 1]->free_to > lo) ref_arr[a - 1]->free_to = lo;
        }
    } else {
        rf = &ref_pool[ncreated++];
        *rf = (Ref){0, 0, 0, 0, 0, false, got};
    }
    rf->users++;
    if (old) {
        assert(old->users > 0);
        old->users--;
    }
    return rf;
}

int main(void) {
    Shadow *cur_sh = NULL;
    Ref *cur_rf = NULL;
    for (int step = 0; step < 50000; step++) {
        nkills_rb = nkills_ref = 0;
        int op = (int)(rnd() % 10);
        if (op < 5 || nref == 0) {
            uint64_t lo = (rnd() % 500) * 16;
            uint64_t hi = lo + 16 + (rnd() % 200) * 16;
            bool rec = (rnd() & 1) != 0;
            uint64_t used = cur_rf && cur_rf->lo < cur_rf->hi ? rnd() % (cur_rf->hi - cur_rf->lo + 16) : 0;
            int before = ncreated;
            Shadow *got = shadow_switch(cur_sh, used, rec, lo, hi);
            Ref *rgot = ref_switch(cur_rf, used, rec, lo, hi, got);
            if (ncreated > before) all_shadows[before] = got;
            cur_sh = got;
            cur_rf = rgot;
        } else if (op < 8) {
            int idx = (int)(rnd() % (uint64_t)nref);
            Ref *rf = ref_arr[idx];
            Shadow *sh = rf->sh;
            uint64_t end = rf->lo + (rnd() % (rf->win - rf->lo + 16));
            if (end > rf->win) end = rf->win;
            shadow_claim(sh, end);
            if (end > rf->hi && !rf->dead) {
                if (end <= rf->free_to) {
                    rf->hi = end;
                } else {
                    int ri = ref_idx(rf->lo);
                    while (ri < nref && ref_arr[ri] != rf) ri++;
                    assert(ri < nref);
                    int last = ri + 1;
                    while (last < nref && ref_arr[last]->lo < end) last++;
                    for (int k = ri + 1; k < last; k++) {
                        ref_arr[k]->dead = true;
                        kills_ref[nkills_ref++] = ref_arr[k]->sh;
                    }
                    memmove(ref_arr + ri + 1, ref_arr + last, (size_t)(nref - last) * sizeof *ref_arr);
                    nref -= last - (ri + 1);
                    rf->hi = end;
                    rf->free_to = ri + 1 < nref && ref_arr[ri + 1]->lo < rf->win ? ref_arr[ri + 1]->lo : rf->win;
                }
            }
        } else {
            uint64_t lo = (rnd() % 500) * 16;
            uint64_t hi = lo + (rnd() % 300) * 16;
            cmdbuf_pool_gone(lo, hi);
            int ra = ref_idx(lo), rend = ra;
            while (rend < nref && ref_arr[rend]->lo < hi) rend++;
            for (int i = ra; i < rend; i++) {
                ref_arr[i]->dead = true;
                kills_ref[nkills_ref++] = ref_arr[i]->sh;
            }
            memmove(ref_arr + ra, ref_arr + rend, (size_t)(nref - rend) * sizeof *ref_arr);
            nref -= rend - ra;
        }
        if (cur_rf && !cur_rf->dead && cur_rf->lo < cur_rf->hi) assert(ref_find(cur_sh) == cur_rf);
        if (step % 50 == 0 || step < 500 || nkills_rb > 0) verify_all();
    }
    verify_all();
    for (int i = 0; i < ncreated; i++) free(all_shadows[i]);
    printf("cmdbuf shadows RB-tree: 50000 ops passed (final live=%d, created=%d)\n", g_nlive, ncreated);
    return 0;
}
'''


def extract_func(source, name):
    match = re.search(r'^(?:static )?[^\n{;]+\b' + re.escape(name) + r'\([^\n]*\) \{', source, re.M)
    if not match:
        raise ValueError(f'cannot find {name} in cmdbuf.c')
    end, depth = match.end(), 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[match.start():end]


def main():
    source = (ROOT / 'runtime/nvn/cmdbuf.c').read_text(encoding='utf-8')
    shadow_struct = re.search(r'typedef struct Shadow \{.*?\} Shadow;', source, re.S).group()
    names = (
        'rb_rotate_left',
        'rb_rotate_right',
        'rb_insert_fixup',
        'rb_swap_nodes',
        'rb_delete_fixup',
        'live_lower_bound',
        'live_insert',
        'live_erase',
        'shadow_switch',
        'shadow_claim',
        'cmdbuf_pool_gone',
    )
    funcs = '\n\n'.join(extract_func(source, n) for n in names)
    code = FIXTURE.replace('@SHADOW_STRUCT@', shadow_struct).replace('@FUNCS@', funcs)
    cc = os.environ.get('CC', 'clang')
    with tempfile.TemporaryDirectory() as tmp:
        c_path = Path(tmp) / 'test_cmdbuf_shadows.c'
        exe_path = Path(tmp) / ('test_cmdbuf_shadows.exe' if os.name == 'nt' else 'test_cmdbuf_shadows')
        c_path.write_text(code, encoding='utf-8')
        subprocess.run([cc, '-O2', '-Wall', '-Wextra', '-Werror', str(c_path), '-o', str(exe_path)], check=True)
        subprocess.run([str(exe_path)], check=True)


if __name__ == '__main__':
    main()
