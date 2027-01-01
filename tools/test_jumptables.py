"""Synthetic unit tests for tools/jumptables.py and gen.py import hygiene."""
import os
import struct
import subprocess
import sys
import tempfile

import jumptables
import layout
from test_layout import (
    FUNCS_AT, MOD0_AT, RET, add_lo12, add_lsl2, adr, adrp, align, b_hi, br, cmp_w, eh_frame,
    movz_x0, nso_file,
)


def b_ls(pc, to):
    return 0x54000009 | ((((to - pc) >> 2) & 0x7FFFF) << 5)


def ldrb_uxtw(rt, rn, rm):
    return 0x38604800 | (rm << 16) | (rn << 5) | rt  # ldrb wt, [xn, wm, uxtw]


def and_w0_3():
    return 0x12000400  # and w0, w0, #3


def ldr_x8_x0_8():
    return 0xF9400408  # ldr x8, [x0, #8]


def build_synth_module(items, tables, fdes):
    L, pc = {}, FUNCS_AT
    for item in items:
        if isinstance(item, str):
            L[item] = pc
        else:
            pc += 4
    ro_off = align(pc, 0x1000)
    for k, name in enumerate(tables):
        L[name] = ro_off + 0x20 * k
    text = bytearray(pc)
    struct.pack_into('<II', text, 0, 0x14000002, MOD0_AT)
    pc = FUNCS_AT
    for item in items:
        if not isinstance(item, str):
            struct.pack_into('<I', text, pc, item(pc, L) if callable(item) else item)
            pc += 4
    ro = bytearray(0x1000)
    for name, (fmt, cases, base) in tables.items():
        entries = [(L[lab] + 4 * k - L[base]) // 4 for lab, k in cases]
        struct.pack_into(f'<{len(entries)}{fmt}', ro, L[name] - ro_off, *entries)
    eh_at = ro_off + 0x200
    eh = eh_frame(eh_at, [(L[f], L[f + '_END']) for f in fdes])
    ro[0x200:0x200 + len(eh)] = eh
    data_off = ro_off + len(ro)
    data = bytearray(0x1000)
    mod0 = struct.pack('<4s6i', b'MOD0', data_off - MOD0_AT, data_off + len(data) - MOD0_AT,
                       data_off + len(data) - MOD0_AT, eh_at - MOD0_AT, eh_at + len(eh) - MOD0_AT,
                       data_off + len(data) - MOD0_AT)
    text[MOD0_AT:MOD0_AT + len(mod0)] = mod0
    return nso_file([text, ro, data], 0, 0x31), L


def main():
    checks = 0

    def check(cond, what):
        nonlocal checks
        if not cond:
            sys.exit(f'FAIL: {what}')
        checks += 1

    # 1. Import hygiene: importing gen must not pull in unicorn, capstone, or numpy
    probe = subprocess.run(
        [sys.executable, '-c',
         'import gen, sys; '
         'bad = [m for m in ("unicorn", "capstone", "numpy") if m in sys.modules]; '
         'assert not bad, f"unexpected imports: {bad}"'],
        cwd=os.path.dirname(os.path.abspath(__file__)),
        capture_output=True, text=True,
    )
    check(probe.returncode == 0, f'import hygiene ({probe.stderr.strip()})')

    import gen

    # 2. Synthetic tests for fallthrough, taken, bitmask-bounded, and non-table tail call
    items = [
        # F_FALL: cmp w0, #3; b.hi def; adr x9, base; ldrb (uxtw); add; br x9
        'F_FALL', cmp_w(0, 3), lambda pc, L: b_hi(pc, L['F_FALL_DEF']),
        lambda pc, L: adrp(11, pc, L['T_FALL']), lambda pc, L: add_lo12(11, 11, L['T_FALL']),
        ldrb_uxtw(10, 11, 0), lambda pc, L: adr(9, pc, L['F_FALL_BASE']), add_lsl2(9, 9, 10),
        'F_FALL_BR', br(9),
        'F_FALL_BASE',
        'F_FALL_C0', movz_x0(10), RET,
        'F_FALL_C1', movz_x0(11), RET,
        'F_FALL_DEF', movz_x0(99), RET,
        'F_FALL_END',

        # F_TAKEN: cmp w0, #2; b.ls sw; b def; sw: ... br x9
        'F_TAKEN', cmp_w(0, 2), lambda pc, L: b_ls(pc, L['F_TAKEN_SW']),
        movz_x0(77), RET,
        'F_TAKEN_SW', lambda pc, L: adrp(11, pc, L['T_TAKEN']), lambda pc, L: add_lo12(11, 11, L['T_TAKEN']),
        ldrb_uxtw(10, 11, 0), lambda pc, L: adr(9, pc, L['F_TAKEN_BASE']), add_lsl2(9, 9, 10),
        'F_TAKEN_BR', br(9),
        'F_TAKEN_BASE',
        'F_TAKEN_C0', movz_x0(20), RET,
        'F_TAKEN_C1', movz_x0(21), RET,
        'F_TAKEN_END',

        # F_MASK: no cmp; `and w0, w0, #3` + ldrb [x11, w0, uxtw] + add + br x9
        'F_MASK', and_w0_3(),
        lambda pc, L: adrp(11, pc, L['T_MASK']), lambda pc, L: add_lo12(11, 11, L['T_MASK']),
        ldrb_uxtw(10, 11, 0), lambda pc, L: adr(9, pc, L['F_MASK_BASE']), add_lsl2(9, 9, 10),
        'F_MASK_BR', br(9),
        'F_MASK_BASE',
        'F_MASK_C0', movz_x0(30), RET,
        'F_MASK_C1', movz_x0(31), RET,
        'F_MASK_END',

        # F_TAIL: plain indirect tail call through a loaded pointer (must NOT look like a table)
        'F_TAIL', ldr_x8_x0_8(), 'F_TAIL_BR', br(8), 'F_TAIL_END',
    ]
    tables = {
        'T_FALL': ('B', [('F_FALL_C0', 0), ('F_FALL_C1', 0), ('F_FALL_C0', 0), ('F_FALL_DEF', 0)], 'F_FALL_BASE'),
        'T_TAKEN': ('B', [('F_TAKEN_C0', 0), ('F_TAKEN_C1', 0), ('F_TAKEN_C0', 0)], 'F_TAKEN_BASE'),
        'T_MASK': ('B', [('F_MASK_C0', 0), ('F_MASK_C1', 0), ('F_MASK_C0', 0), ('F_MASK_C1', 0)], 'F_MASK_BASE'),
    }
    raw, L = build_synth_module(items, tables, ['F_FALL', 'F_TAKEN', 'F_MASK', 'F_TAIL'])

    with tempfile.TemporaryDirectory(prefix='sw_jt_') as tmp:
        nso_path = os.path.join(tmp, 'main')
        open(nso_path, 'wb').write(raw)
        base = layout.MODULES_LO
        m = gen.Module('main', nso_path, base, 'c', None)

        jt_fall = m.jump_table(base + L['F_FALL_BR'], base + L['F_FALL'], base + L['F_FALL_END'])
        check(jt_fall == [base + L['F_FALL_C0'], base + L['F_FALL_C1'], base + L['F_FALL_DEF']],
              f'fallthrough switch ({jt_fall})')

        jt_taken = m.jump_table(base + L['F_TAKEN_BR'], base + L['F_TAKEN'], base + L['F_TAKEN_END'])
        check(jt_taken == [base + L['F_TAKEN_C0'], base + L['F_TAKEN_C1']],
              f'taken switch ({jt_taken})')

        jt_mask = m.jump_table(base + L['F_MASK_BR'], base + L['F_MASK'], base + L['F_MASK_END'])
        check(jt_mask == [base + L['F_MASK_C0'], base + L['F_MASK_C1']],
              f'bitmask-bounded switch ({jt_mask})')

        check(not jumptables.is_computed(m, base + L['F_TAIL_BR'], base + L['F_TAIL']),
              'tail pointer load is not computed')
        check(m.jump_table(base + L['F_TAIL_BR'], base + L['F_TAIL'], base + L['F_TAIL_END']) is None,
              'tail pointer load does not resolve as jump table')

    print(f'ok: {checks} checks')


if __name__ == '__main__':
    main()
