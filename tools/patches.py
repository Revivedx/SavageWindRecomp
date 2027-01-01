"""Per-instruction replacements applied by gen.py to the main module (address -> function(gen, addr) returning C).

Each entry replaces the single guest instruction at that address with hand-written C, for example
to redirect a hard-coded aspect-ratio load to the runtime. The addresses differ between game versions:
tools/game_sites.py finds them (and the functions and data the C uses) for the version being generated,
and table() maps them to these functions; gen.sites holds them all. Every patch still checks the
instruction word it expects before replacing it (assert on the decoded word) and fails loudly otherwise.
The 1.8.2 addresses in the comments are for reading along in a disassembly.

The Link's Awakening patches this file held in LASRecomp are kept in the archived copy
(reference/LASRecomp/tools/patches.py) as more examples of the pattern.
"""
import struct

from game_sites import adrp_page, sext
from lifter import emit_asm_batch


def _word(gen, a):
    return struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]


def _sensor_plus_get(gen, a):
    assert _word(gen, a) == 0xf0008368  # adrp x8, flag handles
    page = adrp_page(_word(gen, a), a)
    return ('{ extern _Bool rt_sensor_plus_early(void); '
            'if (rt_sensor_plus_early()) { c->x[0] = 1; return; } '
            f'c->x[8] = {page:#x}ull; }}')


def _korok_radar_begin(gen, a):
    assert _word(gen, a) == 0xb9405c08  # ldr w8, [x0, #0x5c]
    return ('{ extern void rt_korok_radar_restore(uint64_t); rt_korok_radar_restore(c->x[0]); '
            'c->x[8] = LD32(c->x[0] + 0x5c); }')


def _korok_panel_focus(gen, a):
    assert _word(gen, a) == _sub_sp(0x80)
    return ('{ extern void rt_korok_panel_focus(Cpu *); rt_korok_panel_focus(c); c->sp -= 0x80; }')


def _korok_picker_tick(gen, a):
    assert _word(gen, a) == 0xa9be7bfd  # stp x29, x30, [sp, #-0x20]!
    return ('{ extern _Bool rt_korok_picker_tick(Cpu *); if (rt_korok_picker_tick(c)) return; '
            'c->sp -= 0x20; ST64(c->sp, c->x[29]); ST64(c->sp + 8, c->x[30]); }')


def _korok_picker_open(gen, a):
    assert _word(gen, a) == 0xa9be7bfd  # stp x29, x30, [sp, #-0x20]!
    return ('{ extern void rt_korok_picker_open(uint64_t); rt_korok_picker_open(c->x[0]); '
            'c->sp -= 0x20; ST64(c->sp, c->x[29]); ST64(c->sp + 8, c->x[30]); }')


def _korok_guides(gen, a):
    assert _word(gen, a) == 0xf95b3a60  # ldr x0, [x19, #0x3670]
    assert _word(gen, a + 0x1c) == 0x5286d708  # mov w8, #0x36b8: AppHome's guide bar
    return ('{ extern void rt_korok_guides(Cpu *, uint64_t); rt_korok_guides(c, c->x[19] + 0x36b8); '
            'c->x[0] = LD64(c->x[19] + 0x3670); }')


def _korok_radar_update(gen, a):
    assert _word(gen, a) == 0x9400016e
    target = a + 0x16e * 4
    return ('{ extern void rt_korok_radar_update(Cpu *, uint64_t); '
            f'c->x[30] = {a + 4:#x}ull; rt_korok_radar_update(c, {target:#x}ull); }}')


def _korok_search_found(gen, a):
    # These branches set the detection bit but leave the mask's target vector alone.
    assert _word(gen, a) == 0x39012268
    return ('{ extern void rt_korok_search_found(uint64_t, uint64_t); '
            'ST8(c->x[19] + 0x48, c->x[8]); rt_korok_search_found(c->x[19], c->x[21]); }')


def _dialogue_fast_tick(gen, a):
    # fmadd s0, s1, s0, s2 accumulates the text writer's rate times the game
    # update step. Only the active conversation's text gets twice the rate.
    assert _word(gen, a) == 0x1f000820, hex(_word(gen, a))
    if gen.lifter.sc:
        add = 'fp_op_s(c, FOP_ADD, 1, 1, 1);'
        fma = 'fp_fma_s(c, 0, 0, 0, 1, 0, 2);'
    else:
        # The native AArch64 SIMD path has no simd.h helpers. Emit the added
        # fadd and the original fmadd using the same guest-FP machinery.
        doubled = gen.lifter.lift(0x1e212821, a)  # fadd s1, s1, s1
        original = gen.lift(a)
        assert doubled.kind == original.kind == 'asm'
        add = emit_asm_batch([doubled.asm])
        fma = emit_asm_batch([original.asm])
    return ('{ extern int rt_dialogue_fast(uint64_t); __uint128_t saved = c->v[1]; '
            f'if (rt_dialogue_fast(c->x[19])) {{ {add} }} '
            f'{fma} c->v[1] = saved; }}')


def _dialogue_reveal(gen, a):
    # The game reaches this gate only while its MessageDialog text is drawing.
    # Mode 2 on the text object skips reveal delays. Preserve the following
    # scene/skippability checks, but do not set the separate button-skip flag
    # on the conversation: it also participates in later choice handling.
    w = _word(gen, a)
    assert w & 0xff00001f == 0x34000014, hex(w)  # cbz w20, done
    guards = (0x395e2a69, 0x7100113f, 0x395e2668, 0x7a400900, 0x1a9f17e8, 0x7100153f)
    assert tuple(_word(gen, a + 4 + i * 4) for i in range(len(guards))) == guards
    target = gen.lift(a).target
    return (f'{{ extern int rt_dialogue_instant(void); uint64_t d = c->x[19]; '
            'uint32_t kind = LD8(d + 0x78a); '
            'if (rt_dialogue_instant() && kind != 5 && '
            '(kind != 4 || LD8(d + 0x789)) && !LD8(d + 0x788)) { '
            'ST8(c->x[0] + 0x60, 2); uint64_t other = LD64(d + 0x320); '
            'if (other) ST8(other + 0x60, 2); } '
            f'if (!(uint32_t)c->x[20]) goto L_{target:x}; }}')


def _ui_layout_draw(gen, a):
    # A tail thunk is shared by MainScreen, AppMap, context prompts and dialogue layouts.
    # Do not recurse through the thunk: bracket the independently verified native body.
    w = _word(gen, a)
    assert w & 0xfc000000 == 0x14000000, hex(w)
    target = a + sext(w & 0x03ffffff, 26) * 4
    assert target == gen.sites['ui_layout_native'], hex(target)
    gates = (0x39440008, 0x7100011f, 0x39440809, 0x3943f80a,
             0x3943fc0b, 0x7a401920, 0x7a400944, 0x7a421964)
    assert tuple(_word(gen, target + i * 4) for i in range(len(gates))) == gates
    fn = _fn(gen, 'ui_layout_native')
    return (f'{{ extern void {fn}(Cpu *); extern void rt_ui_layout_draw(Cpu *, void (*)(Cpu *)); '
            f'rt_ui_layout_draw(c, {fn}); return; }}')


def _ui_layout_pane(gen, a):
    assert _word(gen, a) == 0x39416008, hex(_word(gen, a))
    fn = _fn(gen, 'ui_layout_pane')
    return (f'{{ extern void {fn}(Cpu *); extern _Bool rt_ui_layout_pane_draw(Cpu *, void (*)(Cpu *)); '
            f'if (rt_ui_layout_pane_draw(c, {fn})) return; c->x[8] = LD8(c->x[0] + 0x58); }}')


def _cjk_font_size(gen, a):
    assert _word(gen, a) == 0x53103d01, hex(_word(gen, a))  # lsl w1, w8, #0x10
    return ('{ extern uint32_t rt_cjk_font_scale(void); '
            'uint32_t scale = rt_cjk_font_scale(); '
            'uint32_t size = (uint32_t)c->x[8] * scale; '
            'c->x[1] = size << 16; }')


def _cjk_font_bin(gen, a):
    assert _word(gen, a) == 0x7d406f81, hex(_word(gen, a))  # ldr h1, [x28, #0x36]
    return ('{ extern uint32_t rt_cjk_font_scale(void); '
            'uint64_t ea = c->x[28] + 0x36ull; '
            'uint32_t scale = rt_cjk_font_scale(); '
            'c->v[1] = (__uint128_t)((uint32_t)LD16(ea) * scale); }')


def _cjk_font_quad(gen, a):
    assert _word(gen, a) == 0x2d42212b, hex(_word(gen, a))  # ldp s11, s8, [x9, #0x10]
    return ('{ extern uint32_t rt_cjk_font_scale(void); '
            'uint64_t ea = c->x[9] + 16; '
            'uint32_t u_s11 = LD32(ea); '
            'uint32_t u_s8 = LD32(ea + 4); '
            'uint32_t scale = rt_cjk_font_scale(); '
            'if (scale > 1) { '
            'float f_s11, f_s8; '
            'memcpy(&f_s11, &u_s11, 4); '
            'memcpy(&f_s8, &u_s8, 4); '
            'f_s11 /= (float)scale; '
            'f_s8 /= (float)scale; '
            'memcpy(&u_s11, &f_s11, 4); '
            'memcpy(&u_s8, &f_s8, 4); '
            '} '
            'c->v[11] = (__uint128_t)u_s11; '
            'c->v[8] = (__uint128_t)u_s8; }')


def _cjk_font_evict_width(gen, a):
    # TextureCache eviction: read texWidth (+0x44, i.e. node_link + 0x34) instead of display width (+0x48),
    # which _cjk_font_quad divides by scale.
    assert _word(gen, a) == 0x79407221, hex(_word(gen, a))  # ldrh w1, [x17, #0x38]
    return '{ c->x[1] = (uint32_t)LD16(c->x[17] + 0x34ull); }'


def _cjk_font_evict_prev(gen, a):
    # TextureCache eviction: read previous live node's texWidth (+0x44, i.e. node_link + 0x34) instead of
    # display width (+0x48), so gap reclamation doesn't shift the new glyph on top of the previous glyph.
    assert _word(gen, a) == 0x79407042, hex(_word(gen, a))  # ldrh w2, [x2, #0x38]
    return '{ c->x[2] = (uint32_t)LD16(c->x[2] + 0x34ull); }'


def _cjk_font_evict_tail(gen, a):
    # TextureCache line-tail cleanup: recalculate line nextX from tail node's texWidth (+0x44, i.e.
    # node_link + 0x34) instead of display width (+0x48), so removing a tail glyph doesn't pull nextX
    # backward onto the right half of the new tail glyph.
    assert _word(gen, a) == 0x79407129, hex(_word(gen, a))  # ldrh w9, [x9, #0x38]
    return '{ c->x[9] = (uint32_t)LD16(c->x[9] + 0x34ull); }'


def _quick_sort_enter(gen, a):
    # Menu::enter: sample held X before the selector initializes its list.
    assert _word(gen, a) == 0xfc1d0fe8, hex(_word(gen, a))  # str d8, [sp, #-0x30]!
    return ('{ extern void rt_quick_inventory_sort_begin(Cpu *); rt_quick_inventory_sort_begin(c); '
            'extern void rt_quick_drop_begin(Cpu *); rt_quick_drop_begin(c); '
            'uint64_t ea = c->sp - 0x30; ST64(ea, (uint64_t)c->v[8]); c->sp = ea; }')


def _quick_sort_menu(gen, a):
    # Menu::execute: sort before native selection/close handling. An entry
    # patch also covers generated direct calls without routing them to dispatch.
    assert _word(gen, a) == 0xa9be7bfd, hex(_word(gen, a))  # stp x29, x30, [sp, #-0x20]!
    return ('{ extern void rt_quick_drop_menu(Cpu *); rt_quick_drop_menu(c); '
            'extern void rt_quick_inventory_sort_menu(Cpu *); rt_quick_inventory_sort_menu(c); '
            'uint64_t ea = c->sp - 0x20; ST64(ea, c->x[29]); ST64(ea + 8, c->x[30]); c->sp = ea; }')


def _quick_drop_tick(gen, a):
    assert _word(gen, a) == _sub_sp(0x60), hex(_word(gen, a))
    return ('{ extern void quick_drop_action_tick(Cpu *); quick_drop_action_tick(c); c->sp -= 0x60; }')


def _quick_drop_actor_call(gen, a):
    assert _word(gen, a) == 0xd63f0100, hex(_word(gen, a))  # blr x8
    return ('{ extern uint64_t rt_quick_drop_actor_begin(uint64_t, uint64_t); '
            'extern void rt_quick_drop_actor_end(uint64_t, uint64_t, uint64_t); '
            'uint64_t actor = c->x[0], method = c->x[8]; '
            'uint64_t token = rt_quick_drop_actor_begin(actor, method); '
            f'c->pc = method; c->x[30] = {a + 4:#x}ull; rt_dispatch(c); '
            'rt_quick_drop_actor_end(token, actor, c->x[0]); }')


# Replacement observes checked native functions rather than redirecting every
# generated direct call. Query/chest/toast have no computed entry paths; their
# invocation locals stay in the generated C frame until the checked exits.
def _replace_call(gen, a, word, hook, target=None):
    assert _word(gen, a) == word, hex(_word(gen, a))
    dest = target if target is not None else gen.lift(a).target
    native = f'f_{dest:x}'
    return (f'{{ extern void {native}(Cpu *); extern void {hook}(Cpu *, void (*)(Cpu *)); '
            f'c->x[30] = {a + 4:#x}ull; {hook}(c, {native}); }}')


def _replace_tick_call(gen, a):
    return _replace_call(gen, a, 0x940004f3, 'rt_quick_replace_tick')


def _replace_fill_call(gen, a):
    return _replace_call(gen, a, 0x97fffdbd, 'rt_quick_replace_fill')


def _replace_full_info_call(gen, a):
    return _replace_call(gen, a, 0x94224eaf, 'rt_quick_replace_full_info')


def _replace_popup(gen, a):
    assert _word(gen, a) == _sub_sp(0x40), hex(_word(gen, a))
    return ('{ extern void rt_quick_replace_popup(Cpu *); rt_quick_replace_popup(c); c->sp -= 0x40; }')


def _replace_item_popup(gen, a):
    assert _word(gen, a) == 0xf9400408, hex(_word(gen, a))
    return ('{ extern void rt_quick_replace_item_popup(Cpu *); rt_quick_replace_item_popup(c); '
            'c->x[8] = LD64(c->x[0] + 8); }')


def _replace_gate(gen, a, word, hook, original):
    assert _word(gen, a) == word, hex(_word(gen, a))
    return f'{{ extern _Bool {hook}(Cpu *); if ({hook}(c)) return; {original} }}'


def _replace_receive(gen, a):
    return _replace_gate(gen, a, _sub_sp(0x1b0), 'rt_quick_replace_receive', 'c->sp -= 0x1b0;')


def _event_flow(gen, a):
    assert _word(gen, a) == 0xa9be7bfd, hex(_word(gen, a))  # stp x29, x30, [sp, #-0x20]!
    return ('{ extern void rt_event_flow(Cpu *); rt_event_flow(c); '
            'ST64(c->sp - 0x20, c->x[29]); ST64(c->sp - 0x18, c->x[30]); c->sp -= 0x20; }')


def _replace_card_close(gen, a):
    return _replace_gate(gen, a, _sub_sp(0x30), 'rt_quick_replace_card_close', 'c->sp -= 0x30;')


def _replace_card_action(gen, a):
    return _replace_gate(gen, a, _sub_sp(0x90), 'rt_quick_replace_card_action', 'c->sp -= 0x90;')


def _replace_target(gen, a):
    return _replace_gate(gen, a, _sub_sp(0x50), 'rt_quick_replace_target', 'c->sp -= 0x50;')


def _replace_pane(gen, a):
    return _replace_gate(gen, a, 0x39416008, 'rt_quick_replace_pane', 'c->x[8] = LD8(c->x[0] + 0x58);')


def _replace_anim(gen, a):
    return _replace_gate(gen, a, 0xbd405001, 'rt_quick_replace_anim',
                         'c->v[1] = LD32(c->x[0] + 0x50);')


def _replace_query(gen, a):
    assert _word(gen, a) == 0xa9bf7bfd, hex(_word(gen, a))
    return ('uint64_t qr_query = c->x[0]; '
            '{ uint64_t ea = c->sp - 0x10; ST64(ea, c->x[29]); ST64(ea + 8, c->x[30]); c->sp = ea; }')


def _replace_query_return(gen, a):
    assert _word(gen, a) == 0xd65f03c0, hex(_word(gen, a))
    return '{ extern void rt_quick_replace_query(Cpu *, uint64_t); rt_quick_replace_query(c, qr_query); return; }'


def _replace_chest(gen, a):
    assert _word(gen, a) == _sub_sp(0x70), hex(_word(gen, a))
    return ('extern unsigned rt_quick_replace_chest_begin(Cpu *); '
            'uint64_t qr_chest_ai = c->x[0]; unsigned qr_chest_mode = rt_quick_replace_chest_begin(c); '
            'if (!qr_chest_mode) return; c->sp -= 0x70;')


def _replace_chest_return(gen, a):
    assert _word(gen, a) == 0xd65f03c0, hex(_word(gen, a))
    return ('{ extern void rt_quick_replace_chest_end(Cpu *, uint64_t, unsigned); '
            'rt_quick_replace_chest_end(c, qr_chest_ai, qr_chest_mode); return; }')


def _replace_toast(gen, a):
    assert _word(gen, a) == 0xa9be7bfd, hex(_word(gen, a))
    return ('extern int rt_quick_replace_toast_begin(Cpu *); '
            'uint64_t qr_toast = c->x[0]; int qr_toast_saved = rt_quick_replace_toast_begin(c); '
            '{ uint64_t ea = c->sp - 0x20; ST64(ea, c->x[29]); ST64(ea + 8, c->x[30]); c->sp = ea; }')


def _replace_toast_exit(gen, a):
    word = _word(gen, a)
    assert word in (0xd65f03c0, 0x17ffffb3, 0x17fffd8f), hex(word)
    native = ''
    if word != 0xd65f03c0:
        dest = gen.lift(a).target
        native = f'extern void f_{dest:x}(Cpu *); f_{dest:x}(c); '
    return ('{ extern void rt_quick_replace_toast_end(uint64_t, int); '+native+
            'rt_quick_replace_toast_end(qr_toast, qr_toast_saved); return; }')


def _replace_ui_draw(gen, a):
    assert _word(gen, a) == 0x17ee0583, hex(_word(gen, a))
    native = f'f_{gen.sites["replace_ui_draw_native"]:x}'
    return (f'{{ extern void {native}(Cpu *); '
            'extern void rt_quick_replace_ui_draw(Cpu *, void (*)(Cpu *)); '
            f'rt_quick_replace_ui_draw(c, {native}); return; }}')


def _fn(gen, site):  # the generated function at a site's address
    return f'f_{gen.sites[site]:x}'


# Savage Wind's own pages in the game's Options screen (runtime/ui/game_options.mm), opened from the title screen menu
# (screen 1, buttons 0x69..0x6f, FUN_7100d4c5e0) or the pause menu's System page (buttons 0x4d..0x53, FUN_7100cbc918).
# The screen builds one row per entry of a static option table every time it opens (the table is read through the
# pointers at opt_table, 1.8.2 0x7001cccd98..0x7001cccdb0), and every row goes through a handful of functions. The
# runtime points the table at a longer copy with its own entries (index >= the game's 14) and these hooks hand its rows
# to the runtime: values, texts and what A does. A page change closes the screen and opens it again with another row
# list, from whichever menu opened it. Quitting asks with the game's own two-button dialog (screen 0x39).

def _sub_sp(n):  # `sub sp, sp, #n`
    return 0xd10003ff | (n << 10)


def _quit_dialog(gen, ret, owner):
    # C: open the game's dialog (screen 0x39) as a two-button question (type 7, vtable +0x4e0) over the screen `owner`
    # (a C expression; its input is off while the question is up); the runtime gives it its texts (_dialog_texts) and
    # reads the answer
    req = _fn(gen, 'screen_open_request')
    return (f'{{ extern void {req}(Cpu *); extern uint64_t rt_quit_dialog_begin(uint64_t); '
            f'uint64_t own = {owner}; c->x[0] = 0x39; c->x[1] = 0; c->x[30] = {ret:#x}ull; {req}(c); '
            'uint64_t dlg = rt_quit_dialog_begin(own); '
            f'if (dlg) {{ c->x[0] = dlg; c->x[1] = 7; c->x[2] = 0; c->x[3] = 0; c->x[30] = {ret:#x}ull; '
            'c->pc = LD64(LD64(dlg) + 0x4e0); rt_dispatch(c); } }')


def _reopen_options(gen, ret):
    # C: open the Options screen as the menus' Options buttons do: open request (screen_open_request, 1.8.2
    # FUN_7100d6fd90, with 0x34), then vtable +0x28 (open: screen_open, FUN_71012d90e0) with 1
    req, op = _fn(gen, 'screen_open_request'), _fn(gen, 'screen_open')
    return (f'{{ extern void {req}(Cpu *); extern void {op}(Cpu *); extern uint64_t rt_opt_screen(void); '
            f'c->x[0] = 0x34; c->x[1] = 0; c->x[30] = {ret:#x}ull; {req}(c); uint64_t scr = rt_opt_screen(); '
            f'if (scr) {{ c->x[0] = scr; c->x[1] = 1; c->x[30] = {ret:#x}ull; {op}(c); }} }}')


def _opt_rows(gen, a):
    # createRows (Options vtable +0x2f0): the runtime installs the row list of the page about to be shown
    assert _word(gen, a) == _sub_sp(0xc0), hex(_word(gen, a))
    return ('{ extern void rt_opt_rows(void); rt_opt_rows(); c->sp -= 0xc0; }'
            f'  /* {a:#x}: sub sp, sp, #0xc0 (Options: build rows) */')


def _opt_flag_type(gen, a):
    # row init: the game data flag type of the entry (x1); 0 bool, 1 s32
    assert _word(gen, a) >> 26 == 0x25, hex(_word(gen, a))  # bl gdt_flag_type
    t, fn = gen.sites['gdt_flag_type'], _fn(gen, 'gdt_flag_type')
    return ('{ extern int rt_opt_flag_type(uint64_t); int t = rt_opt_flag_type(c->x[1]); '
            'if (t >= 0) c->x[0] = (uint32_t)t; '
            f'else {{ extern void {fn}(Cpu *); c->x[30] = {a + 4:#x}ull; {fn}(c); }} }}'
            f'  /* {a:#x}: bl {t:#x} (Options: flag type) */')


def _opt_read(gen, a):
    # row value read (x0 = row): fills +0x54 bool, +0x58 value, +0x5c max, +0x60 min, +0x64 button state
    assert _word(gen, a) == 0xa9bd7bfd, hex(_word(gen, a))  # stp x29, x30, [sp, #-0x30]!
    return ('{ extern int rt_opt_read(uint64_t); if (rt_opt_read(c->x[0])) return; '
            'uint64_t ea = c->sp - 0x30; ST64(ea, c->x[29]); ST64(ea + 8, c->x[30]); c->sp = ea; }'
            f'  /* {a:#x}: stp x29, x30, [sp, #-0x30]! (Options: read value) */')


def _opt_store(gen, a):
    # row value store (x0 = row)
    assert _word(gen, a) & 0x9f00001f == 0x90000008, hex(_word(gen, a))  # adrp x8, <the option table's page>
    page = adrp_page(_word(gen, a), a)
    return (f'{{ extern int rt_opt_store(uint64_t); if (rt_opt_store(c->x[0])) return; c->x[8] = {page:#x}ull; }}'
            f'  /* {a:#x}: adrp x8, {page:#x} (Options: store value) */')


def _opt_reset(gen, a):
    # row reset to the default (x0 = row), from "reset to defaults" (X)
    assert _word(gen, a) == 0xb9406808, hex(_word(gen, a))  # ldr w8, [x0, #0x68]
    return ('{ extern int rt_opt_reset(uint64_t); if (rt_opt_reset(c->x[0])) return; c->x[8] = LD32(c->x[0] + 0x68); }'
            f'  /* {a:#x}: ldr w8, [x0, #0x68] (Options: reset value) */')


def _opt_msg(gen, a):
    # every option text: message w21 of LayoutMsg/OptionWindow_00 into the {char16_t *, u32 length} at x2
    assert _word(gen, a) >> 26 == 0x25, hex(_word(gen, a))  # bl msg_lookup
    t, fn = gen.sites['msg_lookup'], _fn(gen, 'msg_lookup')
    return ('{ extern int rt_opt_msg(uint32_t, uint64_t); if (rt_opt_msg((uint32_t)c->x[21], c->x[2])) c->x[0] = 0; '
            f'else {{ extern void {fn}(Cpu *); c->x[30] = {a + 4:#x}ull; {fn}(c); }} }}'
            f'  /* {a:#x}: bl {t:#x} (Options: message text) */')


def _opt_decide(gen, a):
    # A on a row (x0 = row). 1: close the screen (a page change; the menu that opened it opens it again), 2: done,
    # 3: ask whether to quit
    assert _word(gen, a) == _sub_sp(0x30), hex(_word(gen, a))
    close = _fn(gen, 'screen_close')
    return ('{ extern int rt_opt_decide(uint64_t); int r = rt_opt_decide(c->x[0]); '
            f'if (r == 1) {{ extern void {close}(Cpu *); c->x[0] = LD64(c->x[0]); c->x[1] = 0xffffffffull; '
            f'c->x[30] = {a + 4:#x}ull; {close}(c); return; }} '
            f'if (r == 3) {_quit_dialog(gen, a + 4, "LD64(c->x[0])")} '
            'if (r) return; c->sp -= 0x30; }'
            f'  /* {a:#x}: sub sp, sp, #0x30 (Options: decide) */')


def _opt_tick(gen, a):
    # Options update (x0 = screen): the runtime may ask for one row to be redrawn (a binding changed); 1: skip the
    # update (the quit question is up: the screen's own dialog handling would take its answer)
    assert _word(gen, a) == _sub_sp(0x40), hex(_word(gen, a))
    redraw = _fn(gen, 'opt_row_redraw')
    return ('{ extern uint64_t rt_opt_tick(uint64_t); uint64_t row = rt_opt_tick(c->x[0]); if (row == 1) return; '
            f'if (row) {{ extern void {redraw}(Cpu *); uint64_t s0 = c->x[0], s30 = c->x[30]; '
            f'c->x[0] = row; c->x[1] = 0; c->x[30] = {a + 4:#x}ull; {redraw}(c); c->x[0] = s0; c->x[30] = s30; }} '
            'c->sp -= 0x40; }'
            f'  /* {a:#x}: sub sp, sp, #0x40 (Options: update) */')


# Dual native binding cells: only emitted when the entire strict optional group matched.
def _opt_two_redraw(gen, a):
    assert _word(gen, a) == _sub_sp(0x40)
    return ('{ extern int rt_opt_two_redraw(uint64_t); if (rt_opt_two_redraw(c->x[0])) return; c->sp -= 0x40; }')


def _opt_two_callback(which):
    def patch(gen, a):
        assert _word(gen, a) == 0xb976b008  # ldr w8, [x0, #0x36b0]
        return ('{ extern int rt_opt_two_callback(uint64_t, uint64_t, int); '
                f'if (rt_opt_two_callback(c->x[0], c->x[1], {which})) return; '
                'c->x[8] = LD32(c->x[0] + 0x36b0); }')
    return patch


def _opt_two_row_state(gen, a):
    assert _word(gen, a) & 0x9f00001f == 0x90000008
    page = adrp_page(_word(gen, a), a)
    return ('{ extern int rt_opt_two_row_state(uint64_t); '
            f'if (rt_opt_two_row_state(c->x[0])) return; c->x[8] = {page:#x}ull; }}')


def _opt_two_control(initial):
    def patch(gen, a):
        assert _word(gen, a) == (0xf9400161 if initial else 0xf9400129)
        # x11 / x9 is the original field address; the row stays x20 on initial focus.
        expr = 'c->x[20]' if initial else 'c->x[9] - 0x28'
        reg, field = (1, 11) if initial else (9, 9)
        return ('{ extern uint64_t rt_opt_two_control(uint64_t); '
                f'uint64_t b = rt_opt_two_control({expr}); c->x[{reg}] = b ? b : LD64(c->x[{field}]); }}')
    return patch


def _opt_two_horizontal(gen, a):
    assert _word(gen, a) == 0xb936c268  # str w8, [x19, #0x36c0]
    return ('{ extern void rt_opt_two_horizontal(uint64_t, unsigned); '
            'ST32(c->x[19] + 0x36c0, c->x[8]); rt_opt_two_horizontal(c->x[19], (unsigned)c->x[8]); }')


def _opt_back(gen, a):
    # B on the screen: it closes (after the save); on one of Savage Wind's pages it opens again on the first page
    assert _word(gen, a) >> 26 == 0x25, hex(_word(gen, a))  # bl screen_back
    t, fn = gen.sites['screen_back'], _fn(gen, 'screen_back')
    return (f'{{ extern void rt_opt_back(void); rt_opt_back(); extern void {fn}(Cpu *); '
            f'c->x[30] = {a + 4:#x}ull; {fn}(c); }}'
            f'  /* {a:#x}: bl {t:#x} (Options: back) */')


def _title_tick(gen, a):
    # The title screen menu's update (screen 1, x0 = menu). While its Options button is active ([title_options_state]
    # == 0x6a; 1.8.2 +0x363c) it waits for the Options screen (id 0x34) to go away; after a page change the runtime
    # opens it again first. The quit question's answer is read here too.
    assert _word(gen, a) == 0xa9bb7bfd, hex(_word(gen, a))  # stp x29, x30, [sp, #-0x50]!
    return ('{ extern int rt_opt_title_tick(uint64_t); '
            f'if (rt_opt_title_tick(c->x[0])) {{ uint64_t s0 = c->x[0], s30 = c->x[30]; {_reopen_options(gen, a + 4)} '
            'c->x[0] = s0; c->x[30] = s30; } '
            'uint64_t ea = c->sp - 0x50; ST64(ea, c->x[29]); ST64(ea + 8, c->x[30]); c->sp = ea; }'
            f'  /* {a:#x}: stp x29, x30, [sp, #-0x50]! (title menu: update) */')


def _title_event(gen, a):
    # The title screen menu's button handler (x0 = menu, x1 = button, its id at +0x44): the amiibo settings button
    # (0x6c; Savage Wind has no amiibo support) is Quit, which asks where to (1); Options and Achievements open Savage
    # Wind's menu instead of the Options screen (2: the handler does nothing)
    # 0x6b is Options only in the normal menu: in Master Mode (the handler's first call, bit 0) or with the flag at
    # title_options_state - 3 set it is New Game (#1259: Master Mode's New Game opened Savage Wind's menu). The handler
    # asks the same function first thing, so it is asked here too and the runtime is told.
    assert _word(gen, a) == _sub_sp(0x60), hex(_word(gen, a))
    bl = a + 0x1c
    w = _word(gen, bl)
    assert w >> 26 == 0x25, hex(w)  # bl (the Master Mode check)
    off = w & 0x3ffffff
    t = bl + ((off - (1 << 26)) if off & (1 << 25) else off) * 4
    state = gen.sites['title_options_state']
    return ('{ uint64_t s0 = c->x[0], s1 = c->x[1], s30 = c->x[30]; '
            f'extern void f_{t:x}(Cpu *); c->x[30] = {a:#x}ull; f_{t:x}(c); '
            'int other = (int)(c->x[0] & 1); c->x[0] = s0; c->x[1] = s1; c->x[30] = s30; '
            f'other |= LD8(c->x[0] + {state - 3:#x}) != 0; '
            'extern int rt_title_event(uint32_t, int); int r = rt_title_event(LD32(c->x[1] + 0x44), other); '
            f'if (r == 1) {{ {_quit_dialog(gen, a + 4, "c->x[0]")} return; }} '
            'if (r == 2) return; '
            'c->sp -= 0x60; }'
            f'  /* {a:#x}: sub sp, sp, #0x60 (title menu: button) */')


def _title_msg(gen, a):
    # Message lookup (x0 = message file, x1 = label, x2 = {char16_t *, u32 length}): the title menu's file
    # (LayoutMsg/Title_00, title_msg_file) gives "0003" (amiibo settings) as Quit
    assert _word(gen, a) == _sub_sp(0x40), hex(_word(gen, a))
    title = gen.sites['title_msg_file']
    return ('{ extern int rt_title_msg(uint64_t, uint64_t); '
            'extern _Bool rt_korok_message(Cpu *, uint64_t, uint64_t, uint64_t); '
            f'if ((c->x[0] == {title:#x}ull && rt_title_msg(c->x[1], c->x[2])) || '
            'rt_korok_message(c, c->x[0], c->x[1], c->x[2])) { c->x[0] = 0; return; } '
            'c->sp -= 0x40; }'
            f'  /* {a:#x}: sub sp, sp, #0x40 (message lookup) */')


def _msg_find(gen, a):
    # A message file's search by label (x0 = file, x1 = the label, a C string; x8 = where the {char16_t *, u32 length}
    # it finds goes), which the layouts' texts go through: the pause System page's seventh button (Pa_Btn_06, see
    # _pause_upgrade) reads Achievements
    assert _word(gen, a) == 0xa9bd7bfd, hex(_word(gen, a))  # stp x29, x30, [sp, #-0x30]!
    return ('{ extern int rt_pause_msg(uint64_t, uint64_t); if (rt_pause_msg(c->x[1], c->x[8])) return; '
            'uint64_t ea = c->sp - 0x30; ST64(ea, c->x[29]); ST64(ea + 8, c->x[30]); c->sp = ea; }'
            f'  /* {a:#x}: stp x29, x30, [sp, #-0x30]! (message file: find a label) */')


def _pause_upgrade(flag, value):
    # The pause menu System page's setup adds a seventh button (0x53, Pa_Btn_06, in the gap the layout leaves under Load)
    # when the Nintendo Switch 2 Edition upgrade is offered (+0x280) and not owned (+0x281): with the runtime's
    # Achievements button on, they read as such, and the button is Achievements (_pause_button, _msg_find)
    def patch(gen, a):
        assert _word(gen, a) == 0x394a0268 | (flag & 1) << 10, hex(_word(gen, a))  # ldrb w8, [x19, #flag]
        return ('{ extern int rt_pause_ach_button(void); '
                f'c->x[8] = rt_pause_ach_button() ? {value} : LD8(c->x[19] + {flag:#x}); }}'
                f'  /* {a:#x}: ldrb w8, [x19, #{flag:#x}] (pause System page: the upgrade button) */')
    return patch


def _pause_upgrade_text(gen, a):
    # ... and its text: the code gives it "Nintendo Switch 2 Edition" ({char16_t *, u32 length} at sp, for the call
    # that sets it, after this instruction); the runtime puts Achievements there instead
    assert _word(gen, a) == 0x910003e1, hex(_word(gen, a))  # mov x1, sp
    return ('{ extern void rt_pause_ach_text(uint64_t); rt_pause_ach_text(c->sp); c->x[1] = c->sp; }'
            f'  /* {a:#x}: mov x1, sp (pause System page: the upgrade button text) */')


def _pause_button(gen, a):
    # The pause menu System page's button handler (x0 = page, x1 = button, its id at +0x44; it switches on id - 0x4d):
    # the seventh button (0x53; the Nintendo Switch 2 Edition upgrade, offered through the Nintendo eShop) goes on as
    # Options (0x4f), with the Options screen set to open on its Achievements page (runtime/ui/game_options.mm)
    assert _word(gen, a) == 0xb9404428, hex(_word(gen, a))  # ldr w8, [x1, #0x44]
    return ('{ extern uint32_t rt_pause_button(uint32_t); c->x[8] = rt_pause_button(LD32(c->x[1] + 0x44)); }'
            f'  /* {a:#x}: ldr w8, [x1, #0x44] (pause System page: button) */')


def _native_history_tick(gen, a):
    word = _word(gen, a)
    assert word >> 26 == 0x25 and _word(gen, a - 4) == 0x8b080000, hex(word)
    target = a + sext(word & 0x3ffffff, 26) * 4
    return (f'{{ extern void rt_native_history_tick(Cpu *); extern void f_{target:x}(Cpu *); '
            f'rt_native_history_tick(c); c->x[30] = {a + 4:#x}ull; f_{target:x}(c); }}')


# Gameplay > Minimum loading screen time (runtime/loading_hold.c, D1960): the step list of a stage load isn't run while the screen
# is held. The caller ignores the answer, and the same step comes again in the next frame.

def _load_steps_call(gen, a):
    word = _word(gen, a)
    assert word >> 26 == 0x25 and _word(gen, a - 4) == 0xaa1303e0, hex(word)
    target = a + sext(word & 0x3ffffff, 26) * 4
    return (f'{{ extern int rt_loading_hold(void); extern void f_{target:x}(Cpu *); '
            f'if (!rt_loading_hold()) {{ c->x[30] = {a + 4:#x}ull; f_{target:x}(c); }} }}')


def _native_history_open(gen, a):
    word = _word(gen, a)
    assert word >> 26 == 0x25 and _word(gen, a - 4) == 0xaa1303e0, hex(word)
    target = a + sext(word & 0x3ffffff, 26) * 4
    return (f'{{ extern void rt_native_history_open(uint64_t); extern void f_{target:x}(Cpu *); '
            f'rt_native_history_open(c->x[0]); c->x[30] = {a + 4:#x}ull; f_{target:x}(c); }}')


def _native_history_pick(gen, a):
    word = _word(gen, a)
    assert word >> 26 == 0x25 and _word(gen, a + 4) == 0xf9401e68, hex(word)
    target = a + sext(word & 0x3ffffff, 26) * 4
    return (f'{{ extern void rt_native_history_pick(Cpu *, uint64_t, uint32_t); extern void f_{target:x}(Cpu *); '
            f'uint64_t screen = c->x[0]; uint32_t row = c->x[1]; c->x[30] = {a + 4:#x}ull; f_{target:x}(c); '
            'rt_native_history_pick(c, screen, row); }')


def _native_history_accept(gen, a):
    assert _word(gen, a) == 0xd10103ff, hex(_word(gen, a))
    return ('{ extern _Bool rt_native_history_accept(Cpu *); '
            'if (!rt_native_history_accept(c)) return; c->sp -= 0x40; }')


def _history_confirm(title):
    def patch(gen, a):
        # The title's Load screen updates before its caller polls the result.
        # The pause System page polls that result while its Load screen is open.
        word = _word(gen, a)
        assert word >> 26 == 0x25, hex(word)
        target = a + (((word & 0x3ffffff) ^ 0x2000000) - 0x2000000) * 4
        return (f'{{ extern void rt_history_confirm(Cpu *, int); extern void f_{target:x}(Cpu *); '
                f'rt_history_confirm(c, {int(title)}); c->x[30] = {a + 4:#x}ull; f_{target:x}(c); }}')
    return patch


def _pause_option_state(gen, a):
    # The pause menu System page's Options state update (x0 = page): it leaves the state once the screen reports
    # closed. During a page change it waits instead, then opens it again.
    assert _word(gen, a) == 0xa9be7bfd, hex(_word(gen, a))  # stp x29, x30, [sp, #-0x20]!
    return ('{ extern int rt_opt_pause_tick(void); int r = rt_opt_pause_tick(); '
            f'if (r == 1) {_reopen_options(gen, a + 4)} '
            'if (r) return; '
            'uint64_t ea = c->sp - 0x20; ST64(ea, c->x[29]); ST64(ea + 8, c->x[30]); c->sp = ea; }'
            f'  /* {a:#x}: stp x29, x30, [sp, #-0x20]! (pause System page: Options state) */')


def _dialog_texts(gen, a):
    # The dialog's two-button layout (x0 = dialog, x1 = message, x2 / x3 = left / right button, {char16_t *, u32}
    # each): the quit question's texts
    assert _word(gen, a) == _sub_sp(0x50), hex(_word(gen, a))
    return ('{ extern void rt_quit_dialog_texts(uint64_t, uint64_t, uint64_t); '
            'rt_quit_dialog_texts(c->x[1], c->x[2], c->x[3]); c->sp -= 0x50; }'
            f'  /* {a:#x}: sub sp, sp, #0x50 (dialog: two-button texts) */')


def _dialog_back(gen, a):
    # B on the dialog presses its cancel button (one of the two); the quit question just closes instead (no answer)
    w = _word(gen, a)
    assert w & 0xffc003ff == 0xf9400100, hex(w)  # ldr x0, [x8, #off] (1.8.2 0x33b0, 1.9.0 0x33c8: the screen grew)
    off = ((w >> 10) & 0xfff) * 8
    return ('{ extern int rt_quit_dialog_back(void); '
            f'c->x[0] = rt_quit_dialog_back() ? 0 : LD64(c->x[8] + {off:#x}); }}'
            f'  /* {a:#x}: ldr x0, [x8, #{off:#x}] (dialog: B) */')


# Frame rate (runtime/hle/framepace.c): the runtime paces the frames at the present and sets the game's clock. The frame
# loop's vsync wait (sead framework, 1.8.2 0x7000d811fc, x0 = its display object; only the first frames after start-up
# come here) waits for the display's vsync, then for more vsyncs until interval / 60 s have passed: skipped (the game's
# own runs with SAVAGEWIND_FRAMEPACE=0). ksys::VFR::updateInterval (x19 = VFR) has just set the interval ratio the
# game's time step comes from (interval / 2): the runtime puts the frame's real length there, before the time
# multipliers and the deltas are worked out from it.

# The title screen's version line: main formats System/Version.txt's string, which the game keeps in 16 bytes, into it;
# the whole "Savage Wind 0.6.0" comes from the runtime instead (runtime/services/fs.c rt_title_version_text).
def _title_version_text(reg, word):
    def patch(gen, a):
        assert _word(gen, a) == word, hex(_word(gen, a))  # ldr x2, [x<reg>, #0x108]
        return ('{ extern uint64_t rt_title_version_text(uint64_t); '
                f'c->x[2] = rt_title_version_text(LD64(c->x[{reg}] + 0x108)); }}'
                f'  /* {a:#x}: ldr x2, [x{reg}, #0x108] (the title screen\'s version line) */')
    return patch


def _frame_wait(gen, a):
    assert _word(gen, a) == 0xa9bd7bfd, hex(_word(gen, a))  # stp x29, x30, [sp, #-0x30]!
    return ('{ extern int rt_frame_wait(void); if (rt_frame_wait()) return; '
            'uint64_t ea = c->sp - 0x30; ST64(ea, c->x[29]); ST64(ea + 8, c->x[30]); c->sp = ea; }'
            f'  /* {a:#x}: stp x29, x30, [sp, #-0x30]! (frame wait) */')


def _vfr_ratio(gen, a):
    assert _word(gen, a) == 0xb9407a68, hex(_word(gen, a))  # ldr w8, [x19, #0x78]
    return ('{ extern void rt_vfr_update(uint64_t); rt_vfr_update(c->x[19]); c->x[8] = LD32(c->x[19] + 0x78); }'
            f'  /* {a:#x}: ldr w8, [x19, #0x78] (VFR: interval ratio) */')


def _day_cycle_step(gen, a):
    assert _word(gen, a) == 0xbd40c668, hex(_word(gen, a))  # ldr s8, [x19, #0xc4]
    # Change the local step only. TimeMgr still applies its own frame delta and publishes WM_Time.
    return ('{ extern uint32_t rt_day_cycle_step(uint32_t); '
            'c->v[8] = rt_day_cycle_step((uint32_t)LD32(c->x[19] + 0xc4)); }')


def _weather_forecast(gen, a):
    assert _word(gen, a) == 0x1a88b3f5  # csel w21, wzr, w8, lt
    return ('{ extern int rt_weather_forecast(unsigned, unsigned, unsigned, unsigned, unsigned, int); '
            'int vanilla = (int32_t)c->x[25] < (int32_t)c->x[21] ? 0 : (int)c->x[8]; '
            'c->x[21] = (uint32_t)rt_weather_forecast((uint32_t)c->x[25], (uint32_t)c->x[21], '
            '(uint32_t)c->x[22], (uint32_t)c->x[23], (uint32_t)c->x[0], vanilla); }')


def _weather_forecast_refresh(gen, a):
    assert _word(gen, a) == 0xaa1403e0  # mov x0, x20
    return ('{ extern void rt_weather_forecast_refresh(Cpu *, uint64_t, uint64_t); '
            'rt_weather_forecast_refresh(c, c->x[19], c->x[20]); c->x[0] = c->x[20]; }')


def _weather_forecast_publish(gen, a):
    assert _word(gen, a) == 0x390a2668  # strb w8, [x19, #0x289]
    return ('{ extern void rt_weather_forecast_published(void); '
            'ST8(c->x[19] + 0x289, (uint32_t)c->x[8]); rt_weather_forecast_published(); }')


def _weather_hud_refresh(gen, a):
    w = _word(gen, a)
    assert w & 0xfff8001f == 0x36000000  # tbz w0, #0, <normal weather scroll>
    normal_scroll = a + 4 * sext((w >> 5) & 0x3fff, 14)
    return ('{ extern int rt_weather_hud_take_refresh(void); int refresh = rt_weather_hud_take_refresh(); '
            f'if (!(c->x[0] & 1) && !refresh) goto L_{normal_scroll:x}; }}')


# Wind strength (runtime/wind.c), only of what is seen: the copy of the wind each model's cloth gets, and the strength the
# shaders of grass and trees get. The wind itself stays the game's.
def _wind_cloth(gen, a):
    page = adrp_page(_word(gen, a), a)
    assert _word(gen, a) & 0x9f00001f == 0x90000008  # adrp x8, the frame's length
    assert _word(gen, a + 4) == 0xd10063a1  # sub x1, x29, #0x18: the wind, 3 floats
    return ('{ extern void rt_wind_cloth(uint64_t); rt_wind_cloth(c->x[29] - 0x18); '
            f'c->x[8] = {page:#x}ull; }}')


def _wind_look(gen, a):
    w = _word(gen, a)
    assert w & 0xfffffc1f == 0xbd406800, hex(w)  # ldr s0, [xN, #0x68]
    return ('{ extern uint32_t rt_wind_look(uint32_t); '
            f'c->v[0] = rt_wind_look((uint32_t)LD32(c->x[{w >> 5 & 31}] + 0x68)); }}')


# Arrows (#144): once in their fall, an arrow's velocity is its last direction x its speed plus a gravity vector
# (0, ArrowGravity, 0), added once per update with no time step (1.9.0 0x70005ee668; the straight part before it scales
# by the delta frame). Above 30 fps it fell 2 or 4 times as fast per second and landed short. The load of its Y part
# (the only one the game sets) takes the frame's length in console frames as a factor (runtime/hle/framepace.c
# rt_arrow_gravity: 1 at 30 fps, slow motion left out as on the console).
def _arrow_gravity(gen, a):
    assert _word(gen, a) == 0xbd410a81, hex(_word(gen, a))  # ldr s1, [x20, #0x108]
    return ('{ extern float rt_arrow_gravity(uint64_t, float); union { uint32_t u; float f; } g = { .u = (uint32_t)LD32(c->x[20] + 0x108) }; '
            'g.f = rt_arrow_gravity(c->x[20], g.f); c->v[1] = g.u; }'
            f'  /* {a:#x}: ldr s1, [x20, #0x108] (arrow gravity) */')


# When an arrow's fall starts (#425): the game tests once per update whether the arrow (x0) is past its bow's distance.
# An update of the console's is up to 8 m of flight, so above 30 fps the fall started several metres early. At the test's
# entry, runtime/hle/framepace.c rt_arrow_falls answers for the console's updates (-1: the game's own test, as at 30 fps).
def _arrow_falls(gen, a):
    assert _word(gen, a) == 0xf9403408, hex(_word(gen, a))  # ldr x8, [x0, #0x68]
    return ('{ extern int rt_arrow_falls(uint64_t); int falls = rt_arrow_falls(c->x[0]); '
            'if (falls >= 0) { c->x[0] = (uint32_t)falls; return; } c->x[8] = LD64(c->x[0] + 0x68); }'
            f'  /* {a:#x}: ldr x8, [x0, #0x68] (does the arrow fall?) */')


# Experimental glide decay (runtime/hle/framepace.c rt_glide_overspeed_dec). The paraglider's stick-gated update
# subtracts its OverSpeedDec parameter from velocity +0x181c (0x7000c866f0) or +0x1824 (0x7000c867b4) once per guest
# update with no time step, so above 30 fps a windbomb launch loses its momentum too soon. The two sites hold the same
# fsub word; the store word in their patterns tells them apart. The helper takes s0 (v, v[0]) and s1 (dec, v[1]) as its
# FP arguments and writes the result back into s0; no other register or the stack changes. The fadd mirrors are patched
# separately below, with the same register/store contract.
def _glide_overspeed_dec(gen, a):
    assert _word(gen, a) == 0x1e213800, hex(_word(gen, a))  # fsub s0, s0, s1
    return ('{ extern float rt_glide_overspeed_dec(float, float); '
            'union { uint32_t u; float f; } v = { .u = (uint32_t)c->v[0] }, d = { .u = (uint32_t)c->v[1] }; '
            'v.f = rt_glide_overspeed_dec(v.f, d.f); c->v[0] = v.u; }'
            f'  /* {a:#x}: fsub s0, s0, s1 (glide OverSpeedDec) */')


# The fadd mirrors of the two glide sites (runtime/hle/framepace.c rt_glide_overspeed_add). With a non-positive target
# the guest adds OverSpeedDec rather than subtracting it (1.9.0 0x7000c86718 / 0x7000c867dc). Same s0/s1 contract as
# the fsub patches; only the asserted opcode changes. The shared store after the branch persists c->v[0], untouched.
def _glide_overspeed_add(gen, a):
    assert _word(gen, a) == 0x1e212800, hex(_word(gen, a))  # fadd s0, s0, s1
    return ('{ extern float rt_glide_overspeed_add(float, float); '
            'union { uint32_t u; float f; } v = { .u = (uint32_t)c->v[0] }, d = { .u = (uint32_t)c->v[1] }; '
            'v.f = rt_glide_overspeed_add(v.f, d.f); c->v[0] = v.u; }'
            f'  /* {a:#x}: fadd s0, s0, s1 (glide OverSpeedDec) */')


# Experimental shield-surf takeoff grace (#305), runtime/hle/framepace.c. Preserve the original FP subtraction
# through rt_fsub_s (runtime/cpu.h: fp_op_s on x86-64, a native FSUB on AArch64) when the grace is inactive,
# including the game's FP exception/rounding behavior.
def _surf_contact(gen, a):
    assert _word(gen, a) == 0x3941d2a8  # ldrb w8, [x21, #0x74]
    return ('{ extern void rt_surf_contact(uint64_t, unsigned); '
            'c->x[8] = LD8(c->x[21] + 0x74); rt_surf_contact(c->x[21], (unsigned)c->x[8]); }')


def _surf_boost_remove(gen, a):
    assert _word(gen, a) == 0x1e203820  # fsub s0, s1, s0
    return ('{ extern int rt_surf_takeoff_pending(uint64_t); '
            'if (rt_surf_takeoff_pending(c->x[21])) c->v[0] = (uint32_t)c->v[1]; '
            'else rt_fsub_s(c, 0, 1, 0); }')


# A stale actor (#391, #393): the game's target manager (the Sheikah Slate's magnesis and camera targets) keeps a pointer
# to an actor that is already gone. The helper that asks an actor for its link (1.9.0 0x700120bc40: actor + 0x570, then
# + 0x88) got a freed pointer (#391: a garbage value, a crash in the next load) and one inline copy of it
# (1.9.0 0x7000dea400, the camera target) got an actor whose + 0x570 is null (#393: accessing 0x88). Both now treat
# such an actor as none: the helper answers 0, the inline copy leaves its function by the path of "no target".
def _stale_actor_cbz(gen, a, clear_x0):
    w = _word(gen, a)
    assert w & 0xff00001f == 0xb4000000, hex(w)  # cbz x0, <ret>
    target = a + sext((w >> 5) & 0x7ffff, 19) * 4
    clear = 'c->x[0] = 0; ' if clear_x0 else ''
    return ('{ extern int rt_actor_link_valid(uint64_t); '
            'if (!c->x[0]) goto L_%x; '
            'if (!rt_actor_link_valid(c->x[0])) { %sgoto L_%x; } }'
            % (target, clear, target))


def _stale_actor_helper(gen, a):
    return _stale_actor_cbz(gen, a, True)


def _stale_actor_kind(gen, a):
    return _stale_actor_cbz(gen, a, False)


def _stale_actor_target(gen, a):
    assert _word(gen, a) == 0xf942ba68, hex(_word(gen, a))  # ldr x8, [x19, #0x570]
    # the epilogue of "no target": the function's own early exit (cbz x0 / cbnz x19 above this site)
    exit_at = _stale_target_exit(gen, a)
    return ('{ extern int rt_actor_link_valid(uint64_t); '
            'if (!rt_actor_link_valid(c->x[19])) { goto L_%x; } '
            'c->x[8] = LD64(c->x[19] + 0x570); }' % exit_at)


# The same link read in the check of an actor's flag by name (1.9.0 0x700120c760: actor + 0x570, then + 0x88, then the
# flag's hash): with a stale actor whose + 0x570 is null it read 0x88 (#766, the Steam Deck, right after the helper
# above had ignored that actor). Both loads now answer "no such flag" for an actor that fails the same check, through
# the function's own `mov w0, wzr` path.
def _stale_actor_flag(gen, a):
    assert _word(gen, a) == 0xf942ba68, hex(_word(gen, a))  # ldr x8, [x19, #0x570]
    no = _stale_flag_false(gen, a)
    return ('{ extern int rt_actor_link_valid(uint64_t); '
            'if (!rt_actor_link_valid(c->x[19])) { goto L_%x; } '
            'c->x[8] = LD64(c->x[19] + 0x570); }' % no)


def _stale_flag_false(gen, a):
    # the nearest `mov w0, wzr; b <epilogue>` of the function: its "false" answer
    for d in sorted(range(-0x80, 0x84, 4), key=abs):
        b = a + d
        if _word(gen, b) == 0x2a1f03e0 and _word(gen, b + 4) & 0xfc000000 == 0x14000000:  # mov w0, wzr; b
            return b
    raise AssertionError('stale actor flag: no "mov w0, wzr; b" near %#x' % a)


def _stale_target_exit(gen, a):
    # walk back to the cbnz x19 that jumps to this code: its fall-through (the next word) is the epilogue's first word
    b = a
    while b > a - 0x80:
        b -= 4
        w = _word(gen, b)
        if w & 0xff00001f == 0xb5000013:  # cbnz x19, <this code>
            return b + 4
    raise AssertionError('stale target: no cbnz x19 above %#x' % a)


# The target manager's update (1.9.0 0x7000b33090) stores the aimed actor (+ 0x410) before it asks the helper above for its
# link, and can keep the previous one (+ 0x408) for four 30 fps frames. The helper ignored a stale actor, but its pointer
# stayed stored: the next user made a virtual call on whatever object had taken its memory (#1829: a LinkTagAnd, whose
# table has no such entry). A stale actor is now never stored, as if nothing was aimed at, and never kept.
def _stale_actor_aimed(gen, a):
    assert _word(gen, a) == 0xf9020a60, hex(_word(gen, a))  # str x0, [x19, #0x410]
    w = _word(gen, a + 8)
    assert w & 0xfff8001f == 0x36000000, hex(w)  # tbz w0, #0, <nothing aimed at>
    none = a + 8 + sext((w >> 5) & 0x3fff, 14) * 4
    return ('{ extern int rt_actor_link_valid(uint64_t); '
            'if (!rt_actor_link_valid(c->x[0])) { goto L_%x; } '
            'ST64(c->x[19] + 0x410, c->x[0]); }' % none)


def _stale_actor_last(gen, a):
    assert _word(gen, a) == 0xf9412e68, hex(_word(gen, a))  # ldr x8, [x19, #0x258]
    return ('{ extern int rt_actor_link_valid(uint64_t); uint64_t last = LD64(c->x[19] + 0x408); '
            'if (last && !rt_actor_link_valid(last)) ST64(c->x[19] + 0x408, 0); '
            'c->x[8] = LD64(c->x[19] + 0x258); }')


def _stale_actor_ai_msg(gen, a):
    assert _word(gen, a) == 0xf942f834, hex(_word(gen, a))  # ldr x20, [x1, #0x5f0]
    w = _word(gen, a + 0xc)
    assert w & 0xff00001f == 0xb4000015, hex(w)  # cbz x21, <ret_false>
    ret_false = (a + 0xc) + sext((w >> 5) & 0x7ffff, 19) * 4
    return ('{ if (!c->x[1]) { ST8(c->x[0] + 0x14, 0); goto L_%x; } '
            'c->x[20] = LD64(c->x[1] + 0x5f0); }' % ret_false)


def _surf_jump_request(gen, a):
    w = _word(gen, a)
    assert w & 0xfff8001f == 0x36000000  # tbz w0, #0, <no jump>
    target = a + sext((w >> 5) & 0x3fff, 14) * 4
    return ('{ extern int rt_surf_jump_request(uint64_t); '
            f'if (!(c->x[0] & 1) || !rt_surf_jump_request(c->x[19])) goto L_{target:x}; }}')


# The physics step's solver microsteps (runtime/hle/framepace.c rt_solver_steps, #161): before each Havok step the game
# gives the solver round(delta frame x 6) microsteps (1.9.0 0x700156f930): 6 at 30 fps, 3 at 60, 2 at 120. With fewer
# the solver gives way more to what is in contact with Link: holding a cucco, its body over his head held his jump
# to a third of its height above 90 fps. The runtime gives 6 / sqrt(delta frame) on shorter steps (12 at 120).

def _solver_steps(gen, a):
    assert _word(gen, a) == 0x1e220822, hex(_word(gen, a))  # fmul s2, s1, s2
    return ('{ extern float rt_solver_steps(float, float); union { uint32_t u; float f; } d = { .u = (uint32_t)c->v[1] }, '
            'k = { .u = (uint32_t)c->v[2] }; k.f = rt_solver_steps(d.f, k.f); c->v[2] = k.u; }'
            f'  /* {a:#x}: fmul s2, s1, s2 (solver microsteps: delta frame x 6) */')


# Keyframed bodies' turn (runtime/hle/framepace.c rt_kf_angle, #209): the platforms and parts the game moves (a Divine
# Beast tilting, lifts, gates) get each physics step the angular velocity that takes them to their target, the angle
# of the turn left over the step (1.9.0 0x70012d5598). That angle is 2 acos(|w|) of the turn's quaternion
# (hkQuaternion::getAngle, 0x70000b06d4): below about a milliradian w rounds to 1 in a float, and a turn that small
# reads as none. At 30 fps a tilting Vah Medoh turns its floor about 1.7 mrad a frame; at 120, 0.43: the floor stood
# still for a few steps and then caught up at once (0.08 x sqrt(1, 2, 3, 4) rad/s for a steady 0.05), and Link on it
# hopped. The runtime gives 2 atan2(|xyz|, |w|), the same angle without the rounding.

# A player demo move's arrival (runtime/hle/framepace.c rt_demo_move_arrive, #364): the move that walks Link along a rail
# or to a point in a cutscene (1.9.0 0x7000c70a58, shared by PlayerRailMove and PlayerDestinationMove) ends when the
# distance left (s8) is under the body's speed (s9, in metres per console frame) - one console frame of walking. Its other
# end test already scales by the step (2 x speed x delta frame, s0). Leaving the Shrine of Resurrection, PlayerRailMove's
# point runs about 0.15 m ahead of Link along the rail; above ~100 fps a frame's step is short enough for Link to come
# within 0.185 m of an intermediate point, and the walk ended there for good. The speed is scaled to the step.

def _demo_move_arrive(gen, a):
    assert _word(gen, a) == 0x1e292100, hex(_word(gen, a))  # fcmp s8, s9
    return ('{ extern float rt_demo_move_arrive(float, float); '
            'c->nzcv = rt_fcmp_s(c, rt_vf32(c, 8), rt_demo_move_arrive(rt_vf32(c, 9), rt_vf32(c, 0))); }'
            f'  /* {a:#x}: fcmp s8, s9 (player demo move: arrived within a frame of walking) */')


# A player rail move's point (runtime/hle/framepace.c rt_rail_point_radius, #364): PlayerRailMove's update (1.9.0
# 0x7000c89cec) moves the point Link walks to along the rail by half a radius whenever Link is within the radius of it,
# and the radius is the delta frame the player stored that frame (+0x20f0), in metres. Above 30 fps the point waited for
# Link at a rail node until he was within a fraction of a metre (0.17 at 180 fps), and the move's arrival tests ended the
# walk there. The radius is at least 1, the console's.

def _rail_point_radius(gen, a):
    assert _word(gen, a) == 0xbd60f100, hex(_word(gen, a))  # ldr s0, [x8, #0x20f0]
    return ('{ extern float rt_rail_point_radius(float); union { uint32_t u; float f; } r = { .u = (uint32_t)LD32(c->x[8] + 0x20f0) }; '
            'r.f = rt_rail_point_radius(r.f); c->v[0] = r.u; }'
            f'  /* {a:#x}: ldr s0, [x8, #0x20f0] (player rail move: the radius its point moves on within) */')


def _kf_angle(gen, a):
    assert _word(gen, a) >> 26 == 0x25, hex(_word(gen, a))  # bl (getAngle)
    target = sext(_word(gen, a) & 0x3ffffff, 26) * 4 + a
    return ('{ extern float rt_kf_angle(uint64_t); union { float f; uint32_t u; } r = { rt_kf_angle(c->x[0]) }; '
            f'c->v[0] = r.u; }}  /* {a:#x}: bl {target:#x} (keyframed body: angle of the turn left) */')


# Havok's deactivation at the console's pace (runtime/hle/framepace.c rt_phys_tick, #398): Havok counts its deactivation
# checks in physics steps, and the game takes one step a frame. A body that stays within 2 cm of where it was for 24
# steps (8 cm for 96) puts its island to sleep: 0.8 s at 30 fps, 0.07 s at 360. Ree Dahee Shrine's ball lands rolling
# up the long ramp and stops for a moment before it rolls back down; above ~120 fps it fell asleep there for good.
# The world step's counter (1.9.0 0x70000f5e20, x8 = the hkpWorld; the multithreaded simulation's copy 0x700012644c,
# the same code) and each body's, in the integration of islands without constraints (0x700011f95c, x20 = its hkpMotion,
# the world's hkpSolverInfo at [x29 - 0x78]) and with them (0x70001207cc, x26, at [sp + 0x38]) only count the steps
# that complete a console frame; the others go past the counter's update as the game's steps between two checks do (the
# cbnz after it). rt_phys_tick also scales the solver's slow-body damping and stop to the step's length.

def _cbnz_target(gen, a):
    w = _word(gen, a)
    assert w & 0xff00001f == 0x35000009, hex(w)  # cbnz w9, <target>
    return a + sext((w >> 5) & 0x7ffff, 19) * 4


def _phys_tick(gen, a):
    assert _word(gen, a) == 0x394fbd0a, hex(_word(gen, a))  # ldrb w10, [x8, #0x3ef]
    skip = _cbnz_target(gen, a + 0x3c)  # (past the update: the counter wraps every 16 steps)
    return ('{ extern int rt_phys_tick(uint64_t); '
            f'if (!rt_phys_tick(c->x[8])) goto L_{skip:x}; c->x[10] = LD8(c->x[8] + 0x3ef); }}'
            f'  /* {a:#x}: ldrb w10, [x8, #0x3ef] (world step: deactivation counter) */')


def _phys_motion_tick(gen, a):
    w = _word(gen, a)
    assert w & 0xfffffc1f == 0x39403408, hex(w)  # ldrb w8, [x<motion>, #0xd]
    motion = (w >> 5) & 31
    # the function's own load of the solver info for the check (ldur / ldr x13, [x<base>, #<offset>])
    info = _word(gen, a + 0xc0)
    if info & 0xffe00c1f == 0xf840000d:  # ldur x13, [xn, #simm9]
        base, off = (info >> 5) & 31, sext((info >> 12) & 0x1ff, 9)
    else:
        assert info & 0xffc0001f == 0xf940000d, hex(info)  # ldr x13, [xn, #imm12 x 8]
        base, off = (info >> 5) & 31, ((info >> 10) & 0xfff) * 8
    reg = 'c->sp' if base == 31 else f'c->x[{base}]'
    skip = _cbnz_target(gen, a + 0x10)  # (no check in this step)
    return ('{ extern int rt_phys_ticked(uint64_t); '
            f'if (!rt_phys_ticked(LD64({reg} + ({off}ll)))) goto L_{skip:x}; c->x[8] = LD8(c->x[{motion}] + 0xd); }}'
            f'  /* {a:#x}: ldrb w8, [x{motion}, #0xd] (body: deactivation check counter) */')


# A cutscene's wait for a moment of an animation (runtime/hle/framepace.c rt_as_trigger_wait, #1979, #196): the event
# action WaitForASTriggerEvent (1.9.0 0x700077ca50, x19 = the action, x20 = the actor) asks the actor's animations
# (+0x560) in every update whether they pass a marked frame in that same update, and a mark passed before the wait
# starts never comes again. Without animations the action gives up and the scene goes on: the runtime hands it none
# for a mark that passed before the wait began, and once it has waited longer than any mark is away.

def _as_trigger_wait(gen, a):
    assert _word(gen, a) == 0xf942b280, hex(_word(gen, a))  # ldr x0, [x20, #0x560]
    return ('{ extern uint64_t rt_as_trigger_wait(uint64_t, uint64_t); '
            'c->x[0] = rt_as_trigger_wait(c->x[19], LD64(c->x[20] + 0x560)); }'
            f'  /* {a:#x}: ldr x0, [x20, #0x560] (event action: wait for an animation\'s mark) */')


# The marks themselves (runtime/hle/framepace.c rt_as_mark, #1979): an animation's update adds each mark that it passes
# to a list that lasts until the next update (1.9.0 0x70014a5a0c, x20 = the animation's controller, w21 = the mark's
# kind). The runtime notes the kind that the event action above waits for.

def _as_mark(gen, a):
    assert _word(gen, a) == 0x790002d5, hex(_word(gen, a))  # strh w21, [x22]
    return ('ST16(c->x[22], (uint16_t)c->x[21]); if ((uint32_t)c->x[21] == 0x48) '
            '{ extern void rt_as_mark(uint64_t); rt_as_mark(c->x[20]); }'
            f'  /* {a:#x}: strh w21, [x22] (an animation passes a mark: its kind) */')


# Link's hold on a wall (runtime/hle/framepace.c rt_climb_grip_still, #425): while he climbs, a constraint ties a body of
# his to the wall's point, which follows him a part of the way each frame, and the constraint makes up for the rest: the
# point's sideways offset from him. The game takes an offset under 5 mm as none (1.9.0 0x70011d9f74), so that he hangs
# still. Climbing sideways at 0.72 m/s the offset is 15 mm at 30 fps and 1.9 mm at 240: taken as none, that part of
# every step was lost, and Link crept at a third of his speed or not at all. The 5 mm are scaled to the frame.

def _climb_grip_still(gen, a):
    assert _word(gen, a) == 0xbd49bd23, hex(_word(gen, a))  # ldr s3, [x9, #0x9bc]
    return ('{ extern float rt_climb_grip_still(float); union { uint32_t u; float f; } m = { .u = LD32(c->x[9] + 0x9bc) }; '
            'm.f = rt_climb_grip_still(m.f); c->v[3] = m.u; }'
            f'  /* {a:#x}: ldr s3, [x9, #0x9bc] (climbing: a sideways offset taken as none) */')


# A switch worked by water (runtime/hle/framepace.c rt_water_check_gap, #425): the check asks in every update whether water
# touches its body. The water is drops thrown every few console frames, and the update that falls between two of them
# reads none. The runtime keeps the touch for the rest of a console frame.

def _water_check_gap(gen, a):
    assert _word(gen, a) == 0xbd407d00, hex(_word(gen, a))  # ldr s0, [x8, #0x7c]
    return ('{ extern float rt_water_check_gap(uint64_t, float); union { uint32_t u; float f; } m = { .u = LD32(c->x[8] + 0x7c) }; '
            'm.f = rt_water_check_gap(c->x[19], m.f); c->v[0] = m.u; }'
            f'  /* {a:#x}: ldr s0, [x8, #0x7c] (a chemical check: the water that touches it) */')


# The sound system's frame (runtime/hle/framepace.c rt_snd_frame_floor, #145): once a frame the game hands its sound
# system the delta frame, at least 0.5 (1.9.0 0x7001551004; 1.8.2 0x710143ce64 in the Ghidra project): in console
# frames, with the frame rate (30) it makes the seconds every sound timer and fade steps by. The floor is a 60 fps
# frame, so above 60 fps the sound's clock ran fast: at ~95 fps each field battle music segment started the next one
# when it was 63% through, and the segments played over each other. The floor becomes 0.5 x the frame's length in
# console frames: 0.5 at 30 fps as on the console, and the real frame at any rate (slow motion floored as there).

def _snd_frame_floor(gen, a):
    assert _word(gen, a) == 0x1e2c1001, hex(_word(gen, a))  # fmov s1, #0.5
    return ('{ extern float rt_snd_frame_floor(void); union { uint32_t u; float f; } m = { .f = rt_snd_frame_floor() }; '
            'c->v[1] = m.u; }'
            f'  /* {a:#x}: fmov s1, #0.5 (sound frame: floor of the delta frame) */')


# A sound told to fade out in some seconds (runtime/hle/framepace.c rt_snd_fade_frame, #1812): the game keeps the fade as
# a whole number of frames, seconds / the sound frame's length in seconds (1.9.0 0x7001334c64), and what fades the sound
# reads that number as 30ths of a second. The same at 30 fps, but at 120 every such fade took four times its length, and
# a fast travel's loading screen waits for one. The frame's length is at least the console's 1/30 s for this count only.
# The divide goes through rt_fdiv_s: fp_op_s is not declared in the AArch64 asm lift, so the game code failed to build
# on a Mac.

def _snd_fade_frames(gen, a):
    assert _word(gen, a) == 0x1e201900, hex(_word(gen, a))  # fdiv s0, s8, s0
    return ('{ extern float rt_snd_fade_frame(float); union { uint32_t u; float f; } s = { .u = (uint32_t)c->v[0] }; '
            's.f = rt_snd_fade_frame(s.f); c->v[0] = s.u; } rt_fdiv_s(c, 0, 8, 0);'
            f'  /* {a:#x}: fdiv s0, s8, s0 (a sound fade: seconds to 30ths) */')


# A particle effect's constants (runtime/hle/framepace.c rt_fx_shader_step, #1891): once a frame each emitter writes the
# block its shaders read, with its time at +0x20 and the length of its frame, in console frames, at +0x2c (s0 here; s4 is
# the alpha after it). x1: the emitter, whose resource (+0x98) says at +0x752 what moves the particles: 0 the CPU,
# 1 the vertex shader, 2 a compute pass.
def _fx_shader_step(gen, a):
    assert _word(gen, a) == 0x2d059100, hex(_word(gen, a))  # stp s0, s4, [x8, #0x2c]
    return ('{ extern float rt_fx_shader_step(float, unsigned); union { uint32_t u; float f; } s = { .u = (uint32_t)c->v[0] }; '
            's.f = rt_fx_shader_step(s.f, LD8(LD64(c->x[1] + 0x98) + 0x752)); '
            'ST32(c->x[8] + 0x2c, s.u); ST32(c->x[8] + 0x30, (uint32_t)c->v[4]); }'
            f'  /* {a:#x}: stp s0, s4, [x8, #0x2c] (an emitter\'s frame length for its shaders) */')


# The menus' speed (runtime/hle/framepace.c rt_gui_speed): once a frame the game stores its integer interval x 0.5 as
# the GUI speed (the float at +0xb20 of a UI object; 1.8.2 0x700116d0e8): 1 at 30 fps, 0.5 at 60 and never lower, so
# the menus' cursor and animations ran faster above 60 fps. The runtime gives the frame's real length instead, as Cemu's
# FPS++ does on the Wii U (v208 0x03415afc).

def _gui_speed(gen, a):
    assert _word(gen, a) == 0xbd0b2100, hex(_word(gen, a))  # str s0, [x8, #0xb20]
    return ('{ extern float rt_gui_speed(float); union { uint32_t u; float f; } s = { .u = (uint32_t)c->v[0] }; '
            's.f = rt_gui_speed(s.f); ST32(c->x[8] + 0xb20, s.u); }'
            f'  /* {a:#x}: str s0, [x8, #0xb20] (GUI speed) */')


# MainShortCut's HoldShortCutBg starts P_Capture_00 transparent and has an alpha jump at frame 1. The screen
# corrects that boundary only at frame == 1 (1.9.0 0x7000e26a38). The wall-time GUI
# clock can present fractional opening frames below 1, or skip the exact value: the backdrop briefly turns black
# (#173). Apply the same alpha correction once the animation has started, leaving frame 0 and stopped animations
# alone. Keep the GUI clock unchanged so both the quick selectors and the other menus retain their normal speed.
def _quick_menu_capture_alpha(gen, a):
    w = _word(gen, a)
    assert w & 0xff00001f == 0x54000001, hex(w)  # b.ne <skip alpha correction>
    assert _word(gen, a - 4) == 0x1e212000 and _word(gen, a - 8) == 0x1e2e1001
    target = a + sext((w >> 5) & 0x7ffff, 19) * 4
    return ('{ union { uint32_t u; float f; } frame = { .u = (uint32_t)c->v[0] }; '
            f'if (!(frame.f > 0.0f)) goto L_{target:x}; }} '
            f'/* {a:#x}: b.ne (quick-menu capture alpha after animation starts) */')


# Perspective projections' matrix (sead's PerspectiveProjection, its vtable +0x58; 1.8.2 0x7000da13f4): it reads
# tan(fovy / 2) at +0xac and the aspect ratio at +0xb0 here. The runtime may change both before the matrix is built:
# a 16:9 view widened to the window's shape (ultrawide: more to the sides, not stretched) and the field of view
# (runtime/nvn/output_scale.c rt_persp).

def _persp_matrix(gen, a):
    assert _word(gen, a) == 0x2d558801, hex(_word(gen, a))  # ldp s1, s2, [x0, #0xac]
    return ('{ extern void rt_persp(uint64_t, uint32_t *, uint32_t *); uint32_t t = LD32(c->x[0] + 0xac), '
            'k = LD32(c->x[0] + 0xb0); rt_persp(c->x[0], &t, &k); c->v[1] = t; c->v[2] = k; }'
            f'  /* {a:#x}: ldp s1, s2, [x0, #0xac] (perspective matrix: tan(fovy / 2), aspect) */')


# Frustum projections' matrix (sead's FrustumProjection, its vtable +0x58; 1.8.2 0x7000da18d4): left / right at
# +0xa8 / +0xac and top / bottom at +0xa0 / +0xa4, each pair loaded twice. Some HUD layers are these (the menus'
# cursor): a 16:9 one is widened as the perspective ones are (runtime/nvn/output_scale.c rt_frustum).

def _frustum_load(word, regs, what):
    def patch(gen, a):
        assert _word(gen, a) == word, hex(_word(gen, a))
        r0, r1 = regs
        k = 0 if what == 'lr' else 2
        return ('{ extern void rt_frustum(uint64_t, float *); float f[4]; rt_frustum(c->x[0], f); '
                f'union {{ float f; uint32_t u; }} p0 = {{ f[{k}] }}, p1 = {{ f[{k + 1}] }}; '
                f'c->v[{r0}] = p0.u; c->v[{r1}] = p1.u; }}'
                f'  /* {a:#x}: ldp s{r0}, s{r1}, [x0, #{0xa8 if what == "lr" else 0xa0:#x}] (frustum matrix) */')
    return patch


# Projections' update (sead's Projection, 1.8.2 0x7000da0e18): every getter of the matrix, the device matrix and a
# point's projection makes the matrix again first when its dirty flag (+8) is set. It is taken as always set, so every
# matrix follows the window's shape and the field of view now (runtime/nvn/output_scale.c rt_persp): one made before
# the first frame, or before a change, stayed as it was (the menus' cursor is drawn by a HUD layer made at startup).

def _proj_update(gen, a):
    assert _word(gen, a) == 0x39402008, hex(_word(gen, a))  # ldrb w8, [x0, #8]
    return f'c->x[8] = 1;  /* {a:#x}: ldrb w8, [x0, #8] (projection update: dirty, always) */'


# ... and its load of the view's offset (+0xb4 x, +0xb8 y: a frustum moved by a fraction of its width and height; the
# inventory's Link is drawn to the right that way), which the widened view takes as a fraction of its 16:9 part
# (runtime/nvn/output_scale.c rt_persp_offset).

def _persp_matrix_offset(gen, a):
    assert _word(gen, a) == 0x2d569404, hex(_word(gen, a))  # ldp s4, s5, [x0, #0xb4]
    return ('{ extern void rt_persp_offset(uint64_t, uint32_t *, uint32_t *); uint32_t x = LD32(c->x[0] + 0xb4), '
            'y = LD32(c->x[0] + 0xb8); rt_persp_offset(c->x[0], &x, &y); c->v[4] = x; c->v[5] = y; }'
            f'  /* {a:#x}: ldp s4, s5, [x0, #0xb4] (perspective matrix: offset) */')


# Perspective projections' screen position to camera position (their vtable +0x68; 1.8.2 0x7000da14c0): the game
# places some things on screen with it (the menus' cursor corners), so it takes the same widened view as the matrix.

def _persp_unproject_y(gen, a):
    assert _word(gen, a) == 0xbd40ac01, hex(_word(gen, a))  # ldr s1, [x0, #0xac]
    return ('{ extern void rt_persp(uint64_t, uint32_t *, uint32_t *); uint32_t t = LD32(c->x[0] + 0xac), '
            'k = LD32(c->x[0] + 0xb0); rt_persp(c->x[0], &t, &k); c->v[1] = t; }'
            f'  /* {a:#x}: ldr s1, [x0, #0xac] (screen to camera: tan(fovy / 2)) */')


def _persp_unproject_x(gen, a):
    assert _word(gen, a) == 0x2d558c02, hex(_word(gen, a))  # ldp s2, s3, [x0, #0xac]
    return ('{ extern void rt_persp(uint64_t, uint32_t *, uint32_t *); uint32_t t = LD32(c->x[0] + 0xac), '
            'k = LD32(c->x[0] + 0xb0); rt_persp(c->x[0], &t, &k); c->v[2] = t; c->v[3] = k; }'
            f'  /* {a:#x}: ldp s2, s3, [x0, #0xac] (screen to camera: tan(fovy / 2), aspect) */')


# Two views the game makes every frame from its camera's (1.9.0 0x70010bb1c8), in one projection on its stack: the
# camera's near and far, a wider angle and half its aspect. That aspect comes from the camera as widened, so they are
# never widened themselves; on a 32:9 window half of it is 16:9 and they were taken for the world's camera (#1244).
# From the projection's constructor to its destructor the runtime leaves them alone (runtime/nvn/output_scale.c
# rt_persp_own).

def _persp_own(on):
    def patch(gen, a):
        assert _word(gen, a) == 0x910b43e0, hex(_word(gen, a))  # add x0, sp, #0x2d0
        return ('{ extern void rt_persp_own(uint64_t, int); c->x[0] = c->sp + 0x2d0; '
                f'rt_persp_own(c->x[0], {on}); }}'
                f'  /* {a:#x}: add x0, sp, #0x2d0 (a view with its own shape, {"made" if on else "gone"}) */')
    return patch


# The mouse camera (runtime/hle/input.c). Every camera action (CameraChase, CameraAiming, CameraHorse...) reads the
# right stick through one function (1.9.0 0x7000d57fe0), which applies a dead zone, squares the tilt (v |v|) and
# keeps it in the unit circle; the chase-like ones (CameraChase, CameraShieldSurfing, CameraWakeboard) square the
# vertical part once more (y |y|). The camera then turns by that x its speeds x the frame's length (VFR). Fine for a
# stick; from the mouse it crept on slow moves, sped up on fast ones and stopped at the stick's top speed. While the
# mouse has the camera the runtime answers the stick input itself (rt_cam_stick: the frame's mouse motion over the
# frame's length, linear, not clamped) and the vertical part goes through unsquared (rt_cam_pitch), so a frame's turn
# is the mouse's motion in it times the sensitivity, at any frame rate. The cameras turn the horizontal part 1.78
# times as fast as the vertical one for a stick, and the bow's (CameraAiming) and a held item's (CameraAiming2) scale
# them apart again (lngStickScale 0.7 and latStickScale 1; 0.8 and 1.5): the runtime gives the vertical part 1.78
# times the mouse's motion, and those two cameras' vertical part the horizontal part's scale (rt_cam_pitch_scale), so
# the mouse turns both alike. Optional sites (tools/game_sites.py OPTIONAL_GROUPS): without them the mouse moves the
# stick, as before.

# The four champion abilities' "can this be used" checks (tools/game_sites.py hero_soul_*; runtime/assists.c
# rt_hero_soul): each returns 0 while the game forbids hero souls, as the shrines and the Trial of the Sword do, and
# while the ability recharges. With the option on the check passes, so the ability works from the start of the game and
# in those places; off, the original instruction runs.
def _hero_soul_entry(gen, a, which, who):
    w = _word(gen, a)
    assert (w & 0x9F000000) == 0x90000000, hex(w)  # adrp
    return (f'{{ extern int rt_hero_soul(int); if (rt_hero_soul({which})) {{ c->x[0] = 1; return; }} '
            f'c->x[{w & 31}] = {adrp_page(w, a):#x}ull; }}'
            f'  /* {a:#x}: adrp (the check for {who}) */')


def _hero_soul_wind(gen, a):
    return _hero_soul_entry(gen, a, 0, "Revali's Gale")


def _hero_soul_electric(gen, a):
    return _hero_soul_entry(gen, a, 1, "Urbosa's Fury")


def _hero_soul_fire(gen, a):
    return _hero_soul_entry(gen, a, 2, "Daruk's Protection")


def _hero_soul_water(gen, a):
    # Mipha's check is the one that saves the caller's registers before testing
    assert _word(gen, a) == 0xa9be7bfd, hex(_word(gen, a))  # stp x29, x30, [sp, #-0x20]!
    return ('{ extern int rt_hero_soul(int); if (rt_hero_soul(3)) { c->x[0] = 1; return; } '
            'uint64_t ea = c->sp - 0x20; ST64(ea, c->x[29]); ST64(ea + 8, c->x[30]); c->sp = ea; }'
            f"  /* {a:#x}: stp x29, x30, [sp, #-0x20]! (the check for Mipha's Grace) */")


def _enemy_hp_numbers(gen, a):
    # The enemy health gauge's update reads "show the HP numbers" from its per-enemy data (1.9.0 0x7000e1bf74: ldrb
    # w20, [x28, #0x1e]). The Champion's Tunic is what normally sets it; with the option on the runtime answers yes, so
    # the gauge prints the numbers for every enemy it draws. Off, the flag is read as the game wrote it.
    assert _word(gen, a) == 0x39407b94, hex(_word(gen, a))  # ldrb w20, [x28, #0x1e]
    return ('{ extern int rt_enemy_hp_numbers(void); '
            'c->x[20] = rt_enemy_hp_numbers() ? 1u : (uint64_t)LD8(c->x[28] + 0x1e); }'
            f'  /* {a:#x}: ldrb w20, [x28, #0x1e] (enemy gauge: show the HP numbers) */')


def _cam_stick(gen, a):
    assert _word(gen, a) == _sub_sp(0x30), hex(_word(gen, a))
    return ('{ extern int rt_cam_stick(uint64_t, uint64_t); if (rt_cam_stick(c->x[0], c->x[30])) return; '
            'c->sp -= 0x30; }'
            f'  /* {a:#x}: sub sp, sp, #0x30 (camera stick input) */')


# Its way out, for every path through it: x19 is where the stick's value went. The game keeps that within the stick's
# circle, so Controls > Controller camera speed scales it here (runtime/hle/input.c rt_cam_stick_end), past full tilt.
def _cam_stick_end(gen, a):
    assert _word(gen, a) == 0xfd400be8, hex(_word(gen, a))  # ldr d8, [sp, #0x10]
    return ('{ extern void rt_cam_stick_end(uint64_t); rt_cam_stick_end(c->x[19]); c->v[8] = LD64(c->sp + 0x10); }'
            f'  /* {a:#x}: ldr d8, [sp, #0x10] (camera stick input: its end) */')


def _silent_link(gen, a):
    # The game's noise setter (object = x0, channel = w1, value = s0). With the option on, channel 1 stays at zero: the
    # setter returns before storing anything, and the runtime puts the zero in the channel (runtime/assists.c). The
    # other channels (and every other actor) go through the setter as before.
    assert _word(gen, a) == 0x51000429, hex(_word(gen, a))  # sub w9, w1, #1
    return ('{ extern int rt_silent_link(uint64_t, uint32_t); '
            'if (rt_silent_link(c->x[0], (uint32_t)c->x[1])) return; '
            'c->x[9] = (uint32_t)((uint32_t)c->x[1] - 1u); }'
            f'  /* {a:#x}: sub w9, w1, #1 (the noise setter: (object, channel, value)) */')


def _rune_no_cd_bomb(gen, a):
    # The bombs' reload time, as the player's parameter list gives it: the two places that start a bomb's cooldown are
    # its only callers (0x7000b335c4 and 0x7000b33638, which hand it to Timer::set on the rune's timer for that bomb,
    # +0x3c8 and +0x3e0). With the option on it reads as zero, and Timer::set takes a zero time as already finished,
    # so the bomb is usable at once. Only the bombs are affected: the shared timer setter (0x7000e70e58) has 62 other
    # callers, the stamina wheel's timers among them, and shortening those is what used to break stamina
    # (runtime/assists.c rt_rune_no_cd).
    assert _word(gen, a) == 0xbc696900, hex(_word(gen, a))  # ldr s0, [x8, x9]
    return ('{ extern int rt_rune_no_cd(void); uint64_t ea = c->x[8] + c->x[9]; '
            'c->v[0] = rt_rune_no_cd() ? 0u : (uint32_t)LD32(ea); }'
            f'  /* {a:#x}: ldr s0, [x8, x9] (the bombs\' reload time) */')


def _rune_no_cd_stasis(gen, a):
    # The stasis rune's cooldown timer is at +0x144, reached as the +0x100 sub-object's +0x44 (x19 + 0x100 + 0x44);
    # using stasis writes the value that starts its cooldown there. With the option on the store is skipped, so the
    # timer stays at zero, which is what makes the rune usable (runtime/assists.c rt_rune_no_cd).
    assert _word(gen, a) == 0xbd004660, hex(_word(gen, a))  # str s0, [x19, #0x44]
    return ('{ extern int rt_rune_no_cd(void); '
            'if (!rt_rune_no_cd()) { uint64_t ea = c->x[19] + 0x44ull; ST32(ea, (uint32_t)c->v[0]); } }'
            f'  /* {a:#x}: str s0, [x19, #0x44] (rune cooldown reset: stasis) */')


def _enemy_regen(gen, a):
    # Master Mode's enemies: the time left before the next heal ran out (runtime/assists.c rt_no_enemy_regen)
    w = _word(gen, a)
    assert (w & 0xff00001f) == 0x54000009, hex(w)  # b.ls
    target = gen.lift(a).target
    return ('{ extern int rt_no_enemy_regen(void); '
            f'if (COND_LS(c) && !rt_no_enemy_regen()) goto L_{target:x}; }}'
            f'  /* {a:#x}: b.ls {target:#x} (an enemy heals) */')


def _blss(gen, a):
    # While Link steps up onto something, a ray ahead of him finds a body there and he takes on its velocity (a moving
    # platform carries him along). x3 is the collision group the ray ignores: none in 1.6.0, so it also hit the object
    # he holds (the Bow Lift Smuggle Slide), and Link's own in 1.9.0, which misses it. The option brings back none.
    assert _word(gen, a) == 0xaa0003e3, hex(_word(gen, a))  # mov x3, x0
    return ('{ extern int rt_blss(void); c->x[3] = rt_blss() ? 0ull : c->x[0]; }'
            f'  /* {a:#x}: mov x3, x0 (the group the step-up ray ignores) */')


def _cook_great_success(gen, a):
    # The cook result's random bonus check: the dish's success rate (w22) against a random percentage (w8), and when
    # the rate is above it the branch goes to the bonus, which sets the result's great-success flag and adds the
    # bonus (runtime/assists.c rt_cook_great_success). With the option on the branch is always taken; off, the
    # comparison decides as the game wrote it.
    w = _word(gen, a)
    assert (w & 0xff00001f) == 0x5400000c, hex(w)  # b.gt
    target = gen.lift(a).target
    return ('{ extern int rt_cook_great_success(void); '
            f'if (rt_cook_great_success() || COND_GT(c)) goto L_{target:x}; }}'
            f'  /* {a:#x}: b.gt {target:#x} (cooking: great success) */')


def _cam_pitch(gen, a):
    # fmul s1, s0, s0 just above, fnmul s3, s0, s0 here: the vertical part kept its sign squared, s1 or s3 by s0's sign
    assert _word(gen, a) == 0x1e208803 and _word(gen, a - 4) == 0x1e200801, hex(_word(gen, a))
    return ('{ extern int rt_cam_pitch(float *); union { uint32_t u; float f; } y = { .u = (uint32_t)c->v[0] }; '
            'if (rt_cam_pitch(&y.f)) c->v[1] = y.u; else { y.f = y.f * y.f; c->v[1] = y.u; y.f = -y.f; } c->v[3] = y.u; }'
            f'  /* {a:#x}: fnmul s3, s0, s0 (camera: the vertical stick part squared) */')


def _cam_pitch_aim(gen, a):
    # ldr s1, [x8]: the camera's latStickScale, through the parameter pointer loaded just above (ldr x8, [x19, #off]);
    # its lngStickScale's pointer is the next one (the parameters load in that order)
    assert _word(gen, a) == 0xbd400101, hex(_word(gen, a))
    w = next(_word(gen, a - 4 * i) for i in range(1, 5) if _word(gen, a - 4 * i) & 0xffc003ff == 0xf9400268)
    lng = ((w >> 10) & 0xfff) * 8 + 8
    return ('{ extern uint32_t rt_cam_pitch_scale(uint32_t, uint32_t); '
            f'c->v[1] = rt_cam_pitch_scale(LD32(c->x[8]), LD32(LD64(c->x[19] + {lng:#x}))); }}'
            f'  /* {a:#x}: ldr s1, [x8] (camera: latStickScale) */')


# CameraAiming (the bow, its zoom, the scope) keeps its direction as the eye and the point it looks at. The scope's point
# is 0.1 m from the eye, so in world coordinates (a float there has steps of 0.12 or 0.24 mm) the direction comes in
# steps of 0.07 or 0.14 degrees; worse, each frame the camera reads its angles back from those two points and adds the
# frame's turn, so a turn smaller than a step is lost. At 30 fps a frame's turn was above most steps; at 60 or 120 it
# isn't, and the scope moved in jumps. The runtime keeps the offset the camera computed, before it is added to the
# point (rt_aim_offset), and gives it back for the next frame's angles (rt_aim_angles) and for the view (rt_lookat).

# The Camera rune's camera does the same with its point just as near (finder_angles, finder_offset).

def _aim_angles(cam):  # cam: the register with the game's camera
    def patch(gen, a):
        w = _word(gen, a)
        assert w >> 26 == 0x25, hex(w)  # bl <a vector's length and angles>: x0 = where to, x1 = eye - at
        t = a + sext(w & 0x3FFFFFF, 26) * 4
        return (f'{{ extern void f_{t:x}(Cpu *); extern void rt_aim_angles(uint64_t, uint64_t); '
                f'rt_aim_angles(c->x[{cam}], c->x[1]); c->x[30] = {a + 4:#x}ull; f_{t:x}(c); }}'
                f'  /* {a:#x}: bl {t:#x} (an aiming camera: its angles from eye - at) */')
    return patch


def _aim_offset(gen, a):
    w = _word(gen, a)
    assert w >> 26 == 0x25, hex(w)  # bl <the vector of a length and angles>: s0, s1, s2 = eye - at
    t = a + sext(w & 0x3FFFFFF, 26) * 4
    return (f'{{ extern void f_{t:x}(Cpu *); extern void rt_aim_offset(uint32_t, uint32_t, uint32_t); '
            f'c->x[30] = {a + 4:#x}ull; f_{t:x}(c); '
            'rt_aim_offset((uint32_t)c->v[0], (uint32_t)c->v[1], (uint32_t)c->v[2]); }'
            f'  /* {a:#x}: bl {t:#x} (an aiming camera: eye - at from its angles) */')


# The game's Camera X-axis / Y-axis options (Inverted) are applied by the cameras' controller (the one the camera
# input reads, id 3 of the controller manager): every frame it reads the flags (CameraRLReverse, CameraUpDownReverse)
# and turns that axis of its right stick around. The mouse's camera input doesn't go through it, so the runtime is
# told the flags here and turns the mouse's motion around the same way (rt_cam_reverse).

def _cam_reverse(axis):
    def patch(gen, a):
        w = _word(gen, a)
        assert w >> 26 == 0x25, hex(w)  # bl <the flag's getter>
        t = a + sext(w & 0x3FFFFFF, 26) * 4
        return (f'{{ extern void f_{t:x}(Cpu *); extern void rt_cam_reverse(int, int); c->x[30] = {a + 4:#x}ull; '
                f'f_{t:x}(c); rt_cam_reverse({axis}, (int)(c->x[0] & 1)); }}'
                f'  /* {a:#x}: bl {t:#x} (camera controller: {"XY"[axis]}-axis inverted) */')
    return patch


def _pc_button_group(gen, a):
    assert _word(gen, a) == _sub_sp(0x60), hex(_word(gen, a))
    return ('{ extern void rt_pc_button_group(Cpu *); rt_pc_button_group(c); c->sp -= 0x60; }'
            f' /* {a:#x}: native mouse pointer arguments */')

def _pc_cursor_manager(gen, a):
    assert _word(gen, a) == _sub_sp(0x50), hex(_word(gen, a))
    return ('{ extern void rt_pc_cursor_manager(Cpu *, uint64_t, uint64_t); '
            f'rt_pc_cursor_manager(c, {gen.sites["pc_cursor_activate"]:#x}ull, {gen.sites["pc_pane_bounds"]:#x}ull); '
            'c->sp -= 0x50; }')

def _pc_map_focus(position):
    def patch(gen, a):
        expected = _sub_sp(0x30) if position else 0xa9be7bfd
        assert _word(gen, a) == expected, hex(_word(gen, a))
        prologue = 'c->sp -= 0x30;' if position else 'c->sp -= 0x20; ST64(c->sp, c->x[29]); ST64(c->sp + 8, c->x[30]);'
        return ('{ extern int rt_pc_map_focus(Cpu *, int); '
                f'if (rt_pc_map_focus(c, {int(position)})) return; {prologue} }}')
    return patch

# Placed actors' traverse distance (1.9.0 0x70010a4640, 1.8.2 0x7000f908b0): how far from the camera an actor placed
# on the map is created (trees and bushes 150 m, rocks and buildings 300-3000 m, the full model of a building with a
# "_Far" version ~500 m, enemies 150 m). It is the actor's traverseDist (ActorInfo; 100 when unset) times a scale: the
# float at +0x310 of the actor debug manager (the object at 1.9.0 0x7001e39348, made only when its "ActorDebug" heap
# exists, which the released game doesn't have), or 1 without it. Every placed actor's distance goes through here.
# Video > Draw distance multiplies that scale, on both paths (runtime/draw_distance.c rt_traverse_scale; Original:
# the game's own).

def _traverse_scale(gen, a):
    assert _word(gen, a) == 0xbd431101, hex(_word(gen, a))  # ldr s1, [x8, #0x310]
    return ('{ extern uint32_t rt_traverse_scale(uint32_t, uint32_t); '
            'c->v[1] = rt_traverse_scale(LD32(c->x[8] + 0x310), (uint32_t)c->v[0]); }'
            f'  /* {a:#x}: ldr s1, [x8, #0x310] (placement: traverse distance scale) */')


def _traverse_entry(gen, a):
    # x0: the placed actor's object, for the scale below (runtime/draw_distance.c rt_traverse_obj)
    assert _word(gen, a) == 0x2f00e400, hex(_word(gen, a))  # movi d0, #0
    return ('{ extern void rt_traverse_obj(Cpu *); rt_traverse_obj(c); c->v[0] = 0; }'
            f'  /* {a:#x}: movi d0, #0 (placement: the actor the traverse distance is for) */')


def _placement_pool_take(gen, a):
    # x0: the placed object's pool entry, null when the map's pool is full (#1362): then on to the next placement, the
    # loop's own `add w25, w25, #1`, as the pool's other caller skips a placement without an entry
    assert _word(gen, a) == 0x39402808, hex(_word(gen, a))  # ldrb w8, [x0, #0xa]
    nxt = a + 0x78
    assert _word(gen, nxt) == 0x11000739, hex(_word(gen, nxt))  # add w25, w25, #1
    return ('{ extern void rt_placement_pool_full(void); '
            f'if (!c->x[0]) {{ rt_placement_pool_full(); goto L_{nxt:x}; }} c->x[8] = LD8(c->x[0] + 0xa); }}'
            f'  /* {a:#x}: ldrb w8, [x0, #0xa] (placement: its entry in the placed object pool) */')


# The room for the placed objects in range. Every frame the placement manager lists them in the order of its map cells,
# not by distance, into arrays made with the field: every object in range (4096), and those made as actors (1500). Its
# MassRenderer, which draws every placed model whose actor isn't made, takes the first 3400 of the first list. What
# doesn't fit is left out without a word, near Link or not: rocks, houses and walls by Link went missing with a longer
# Video > Draw distance (#1556). runtime/draw_distance.c rt_placement_cap gives them more room.

def _placement_cap(word, reg, size):
    def patch(gen, a):
        assert _word(gen, a) == word, hex(_word(gen, a))
        return (f'{{ extern uint32_t rt_placement_cap(uint32_t); c->x[{reg}] = rt_placement_cap({size:#x}); }}'
                f'  /* {a:#x}: mov {reg}, #{size:#x} (placement: room for the objects in range) */')
    return patch


def _placement_pool_size(gen, a):
    # the entries of the map's pool of placed objects: a dungeon's 4096 filled at 1.5x in the Final Trial, which also
    # places Hyrule's far models, and the placements past it were skipped (_placement_pool_take)
    assert _word(gen, a) == 0xb85fc3a2, hex(_word(gen, a))  # ldur w2, [x29, #-4]
    return ('{ extern uint32_t rt_placement_pool_size(uint32_t); '
            'c->x[2] = rt_placement_pool_size(LD32(c->x[29] - 4)); }'
            f'  /* {a:#x}: ldur w2, [x29, #-4] (placement: room in the pool of placed objects) */')


def _placement_list_add(gen, a):
    # x9: the list, x10: its count and room. A full list takes no more, without a word: counted for the log
    assert _word(gen, a) == 0x2940314b, hex(_word(gen, a))  # ldp w11, w12, [x10]
    return ('{ extern void rt_placement_add(uint32_t, uint32_t, uint32_t); '
            'c->x[11] = LD32(c->x[10]); c->x[12] = LD32(c->x[10] + 4); '
            'rt_placement_add((uint32_t)c->x[9], (uint32_t)c->x[11], (uint32_t)c->x[12]); }'
            f'  /* {a:#x}: ldp w11, w12, [x10] (placement: an object in range goes into a list) */')


def _placement_unit(gen, a):
    assert _word(gen, a) == 0xb942501b, hex(_word(gen, a))  # ldr w27, [x0, #0x250]
    return ('{ extern void rt_placement_fade(uint64_t, uint32_t); rt_placement_fade(c->x[0], (uint32_t)c->x[1]); '
            'c->x[27] = LD32(c->x[0] + 0x250); }'
            f'  /* {a:#x}: ldr w27, [x0, #0x250] (placement: how fast a new object fades in) */')


def _placement_cells(gen, a):
    return _replace_call(gen, a, 0x9428bbeb, 'rt_placement_cells')


def _traverse_scale_default(gen, a):
    assert _word(gen, a) == 0x1e2e1001, hex(_word(gen, a))  # fmov s1, #1.0
    return ('{ extern uint32_t rt_traverse_scale(uint32_t, uint32_t); '
            'c->v[1] = rt_traverse_scale(0x3f800000u, (uint32_t)c->v[0]); }'
            f'  /* {a:#x}: fmov s1, #1.0 (placement: traverse distance scale, no debug manager) */')


# The grass's view context (1.9.0 0x70013ad8b0, 1.8.2 0x70012999d0): both grass layers (blades, and the crossed
# quads) build it every frame from the camera (x2; s3 is the layer's cell size, 3 m or 10 m). s1 and s2 are
# screen-size limits (in 1.9.0's play: blades 0.0858 and 2, crossed quads 0.0162 and 0.186) that give the region the
# layer makes and lists its cells in: about 1 / (max(tan(fovy / 2), s0) * s1), s0 = tan(10 deg), out to at most
# 1 / (s0 * s1) (a narrow view, the scope: 66 m for the blades, inside their +-69 m grid). Video > Draw distance takes
# the blades' region further by dividing both limits by their factor and multiplying s0 by it, which keeps that
# most where it was (runtime/draw_distance.c rt_grass_range; Original: the game's own).

def _grass_range(gen, a):
    assert _word(gen, a) == 0xbd400024, hex(_word(gen, a))  # ldr s4, [x1]
    return ('{ extern int rt_grass_range(uint64_t, uint32_t, uint32_t *, uint32_t *, uint32_t *); '
            'uint32_t s0 = (uint32_t)c->v[0], '
            's1 = (uint32_t)c->v[1], s2 = (uint32_t)c->v[2]; '
            'if (rt_grass_range(c->x[2], (uint32_t)c->v[3], &s0, &s1, &s2)) { c->v[0] = s0; c->v[1] = s1; c->v[2] = s2; } '
            'c->v[4] = LD32(c->x[1]); }'
            f'  /* {a:#x}: ldr s4, [x1] (grass view context: its screen-size limits) */')


# Every change to the grass (1.9.0 0x7001493d0c) is a request (x19): its kind at +0, the place (x, y, z) behind +8, radius
# +0x10, amount +0x14, then a byte each for what it does: +0x18 writes the grass's own map and blades, +0x19 and +0x1a
# what goes with it. Cut grass off (runtime/draw_distance.c rt_grass_cut) clears +0x18 for a cut before it is read.

def _grass_cut(gen, a):
    assert _word(gen, a) == 0x39406268, hex(_word(gen, a))  # ldrb w8, [x19, #0x18]
    return ('{ extern void rt_grass_cut(uint64_t); rt_grass_cut(c->x[19]); c->x[8] = LD8(c->x[19] + 0x18); }'
            f'  /* {a:#x}: ldrb w8, [x19, #0x18] (a change to the grass: does it write the grass itself) */')


# ... and how each grass layer fades out: by cell, from 1 / (k * distance), with k = max(the camera's tan(fovy / 2)
# at +0x170, tan(10 deg)) stored once a frame (blades: +0x373e8 of their manager, 1.9.0 0x70013a85d0; crossed quads:
# +0x4fdb8, 0x70013baa5c). The blades fade from about 8 m to 21.5 m (clamp((1 / (k d) - 0.1) / 0.17), k = 0.466 in
# play), the crossed quads out to about 46 m. Every reader of k is a fade of that kind, so a smaller k fades the same
# grass that many times further out (runtime/draw_distance.c rt_grass_fade; Original: the game's own).

def _grass_fade(base, off):
    def patch(gen, a):
        want = 0xbd000000 | ((off // 4) << 10) | (base << 5)  # str s0, [x<base>, #off]
        assert _word(gen, a) == want, hex(_word(gen, a))
        fn = 'rt_grass_fade_blades' if off == 0x240 else 'rt_grass_fade_quads'
        return (f'{{ extern uint32_t {fn}(uint64_t, uint32_t); '
                f'ST32(c->x[{base}] + {off:#x}, {fn}(c->x[{base}] + {off:#x} - {0x373e8 if off == 0x240 else 0x4fdb8:#x}, (uint32_t)c->v[0])); }}'
                f'  /* {a:#x}: str s0, [x{base}, #{off:#x}] (grass: its fades\' camera scale) */')
    return patch


# The blades' draw slots: their manager makes 256 at boot (1.9.0 0x70013a7230, `mov w1, #0x100` before the array's
# creation; each slot a 2 x 800-byte shader block), its main pass draws its nearest cells into as many as there are,
# and two other passes stop at the 256th cell (0x70013b32e0, 0x7001496c40: `cmp wN, #0xff; b.hi`). A blade region
# 2.5 times the game's needs more: runtime/draw_distance.c rt_grass_blade_slots makes 512 when the game starts at
# High (Original and Medium: the game's 256, and the two passes as the game has them).

def _grass_blade_slots(gen, a):
    assert _word(gen, a) == 0x52802001, hex(_word(gen, a))  # mov w1, #0x100
    return ('{ extern uint32_t rt_grass_blade_slots(uint32_t); c->x[1] = rt_grass_blade_slots(0x100); }'
            f'  /* {a:#x}: mov w1, #0x100 (grass blades: draw slots) */')


def _grass_blade_cap(gen, a, fn='rt_grass_blade_cap'):
    w = _word(gen, a)
    assert w & 0xfffffc1f == 0x7103fc1f, hex(w)  # cmp wN, #0xff
    n = (w >> 5) & 31
    return (f'{{ extern uint32_t {fn}(void); '
            f'(void)(subs32(c, (uint32_t)c->x[{n}], {fn}())); }}'
            f'  /* {a:#x}: cmp w{n}, #0xff (grass blades: the last draw slot) */')


# The per-frame pass that points each draw slot at this frame's half of its double-buffered shader block (1.9.0
# 0x70013ae920: for the drawn cells, at most 256 of them, `cmp w8, #0xff; ...; mov w9, #0xff; csel`) has the same cap.
# With 512 slots and more than 256 cells drawn, the slots past the 256th kept last frame's half: the cells drawn there
# alternated between this frame's grass and the one from two frames before, every frame (round 4: a flicker at
# High only, seen near Link and in the far grass). Its count and its clamp now stop at the last slot.

def _grass_blade_cap_swap(gen, a):
    return _grass_blade_cap(gen, a, 'rt_grass_blade_swap_cap')


def _grass_blade_cap_max(gen, a):
    w = _word(gen, a)
    assert w & 0xffffffe0 == 0x52801fe0, hex(w)  # mov wN, #0xff
    n = w & 31
    return ('{ extern uint32_t rt_grass_blade_swap_cap(void); '
            f'c->x[{n}] = rt_grass_blade_swap_cap(); }}'
            f'  /* {a:#x}: mov w{n}, #0xff (grass blades: the last draw slot) */')


# The blades' region test, per cell of their grid as their update lists them (1.9.0 0x70013a8eec..): the cell's offset
# from the camera (x s9, z s13, squared distance s21), the view direction (a, b at sp+0x204, sp+0x208), its distance
# from the view's axis (s0 = |a z - b x|), then `fcmp s0, s6` (the near part's half width + 1.5 m) and `fcmp s0, s7`
# (the far part's). The parts are slabs as wide as the view is at their end, so a region 2.5 times as deep lists
# about 760 cells at 60 m and the list holds 512. runtime/draw_distance.c rt_grass_blade_lateral narrows them, only
# past the game's own near distance and only at High, to a cone a little wider than the view: the cells the game
# lists itself stay listed, and the region reaches further within the list.

def _grass_blade_lateral(gen, a):
    w = _word(gen, a)
    assert w in (0x1e262000, 0x1e272000), hex(w)  # fcmp s0, s6 / fcmp s0, s7
    n = (w >> 16) & 31
    return ('{ extern float rt_grass_blade_lateral(int, float, float, float, float, uint32_t, uint32_t); '
            f'c->nzcv = rt_fcmp_s(c, rt_vf32(c, 0), rt_grass_blade_lateral({n - 6}, rt_vf32(c, {n}), rt_vf32(c, 9), rt_vf32(c, 13), rt_vf32(c, 21), '
            'LD32(c->sp + 0x204), LD32(c->sp + 0x208))); }'
            f'  /* {a:#x}: fcmp s0, s{n} (grass blades: a cell inside the region\'s width) */')


# The game's memory (game_memory_mb, runtime/kernel.c kernel_memory_setup). nninitStartup asks SetMemoryHeapSize for
# 3120 MB (1.9.0 0x700000071c) and main gives sead's root heap that less the 32 MB malloc keeps (0x7000c617c0); the
# resource heap takes what the root heap has left. Both sizes come from the runtime: the game's own unless the
# setting asks for more.

def _game_heap_size(gen, a):
    assert _word(gen, a) == 0x52b86000, hex(_word(gen, a))  # mov w0, #0xc3000000
    return ('{ extern uint64_t rt_game_heap_size(void); c->x[0] = rt_game_heap_size(); }'
            f'  /* {a:#x}: mov w0, #0xc3000000 (SetMemoryHeapSize) */')


def _game_root_heap_size(gen, a):
    assert _word(gen, a) == 0x52b82008, hex(_word(gen, a))  # mov w8, #0xc1000000
    return ('{ extern uint64_t rt_game_heap_size(void); c->x[8] = rt_game_heap_size() - 0x2000000; }'
            f'  /* {a:#x}: mov w8, #0xc1000000 (the root heap: the heap less malloc\'s 32 MB) */')


# The resource system's FixedHeap (374 MB, 1.9.0 0x700131aef8) and the TexArcWork heap it makes inside itself (192 MB,
# 0x700131b49c), where texture archives are tried first: with an HD texture pack those tries fail more often and fall
# back. Both grow by the same amount with game_memory_mb (runtime/kernel.c rt_game_heap_grow; nothing without it).

def _game_heap_grow(word, reg, size, fn='rt_game_heap_grow'):
    def patch(gen, a):
        assert _word(gen, a) == word, hex(_word(gen, a))
        return (f'{{ extern uint64_t {fn}(uint64_t); c->x[{reg}] = {fn}({size:#x}); }}'
                f'  /* {a:#x}: mov w{reg}, #{size:#x} */')
    return patch


# The resource manager's ForResourceS / ForResourceL heaps (1.9.0 0x700155fda4 / 0x700155fde0), sized from its
# settings: StarterPackMgr, where the resident packs load, takes what ForResourceL (694 MB) has left, and an HD
# Pack/TitleBG.pack (363 MB) does not fit (crash at the title). The size read grows with game_memory_mb
# (runtime/kernel.c rt_game_resource_heap; nothing without it).

def _game_resource_heap(word, off, which):
    def patch(gen, a):
        assert _word(gen, a) == word, hex(_word(gen, a))
        return ('{ extern uint64_t rt_game_resource_heap(uint32_t, int); '
                f'c->x[8] = rt_game_resource_heap(LD32(c->x[20] + {off:#x}), {which}); }}'
                f'  /* {a:#x}: ldr w8, [x20, #{off:#x}] */')
    return patch


# ... and StarterPackMgr's own heap inside ForResourceL (225 MB, 1.9.0 0x7001209a8c), which the resident packs load
# into: it grows by what ForResourceL grows by. "Quit to Start Screen" makes it again at 20 MB, the mode the csel after
# it picks (0x7001209a90), for Pack/Title.pack alone: an HD Title.pack (25 MB) did not fit (#1531). That one grows in
# the same proportion.

def _game_starter_pack(gen, a):
    assert _word(gen, a) == 0x52a1c208, hex(_word(gen, a))  # mov w8, #0xe100000
    return ('{ extern uint64_t rt_game_resource_heap(uint32_t, int); c->x[8] = rt_game_resource_heap(0xe100000, 2); }'
            f'  /* {a:#x}: mov w8, #0xe100000 (StarterPackMgr) */')


def _game_starter_pack_title(gen, a):
    assert _word(gen, a) == 0x52a02809, hex(_word(gen, a))  # mov w9, #0x1400000
    return ('{ extern uint64_t rt_game_resource_heap(uint32_t, int); c->x[9] = rt_game_resource_heap(0x1400000, 3); }'
            f'  /* {a:#x}: mov w9, #0x1400000 (StarterPackMgr at the title) */')


# The save manager's buffer for game_data.sav (1 MB) and its heap (3 MB), one register with both (1.9.0 0x700112b228).
# The game's own save takes all but 21 KB of the buffer: with a mod that adds game data (a 1000 item pouch) the save did
# not fit and the game stopped saving without a word (SWMMPlus #22, #24). 1.5 and 4 MB, the sizes that mod's own patch for
# the console uses. Always, not only with such a mod: without the room, a save made with it starts a new game once the
# mod is off. The game's own save is the same file as before.

def _game_save_buffer(gen, a):
    assert _word(gen, a) == 0xf2e00209, hex(_word(gen, a))  # movk x9, #0x10, lsl #48 (after mov x9, #0x300000)
    return f'c->x[9] = 0x18000000400000ull;  /* {a:#x}: movk x9, #0x10, lsl #48 */'


# The texture streamer's buffer (30 MB, 1.9.0 0x700156087c) and DungeonPackMgr's heap (0x7000d0389c), made in it as a
# shrine loads: a mod's bigger Pack/Dungeon*.pack never loaded. The buffer is made bigger and only that heap uses the
# extra (runtime/kernel.c rt_game_shrine_room; nothing when the packs fit).

def _game_shrine_buffer(gen, a):
    assert _word(gen, a) == 0x72a03c00, hex(_word(gen, a))  # movk w0, #0x1e0, lsl #16 (after mov w0, #0x1000)
    return ('{ extern uint64_t rt_game_shrine_room(uint64_t); c->x[0] = rt_game_shrine_room(0x1e01000); }'
            f'  /* {a:#x}: movk w0, #0x1e0, lsl #16 */')


def _game_shrine_heap(gen, a):
    assert _word(gen, a) == 0x8b080121, hex(_word(gen, a))  # add x1, x9, x8
    return ('{ extern uint64_t rt_game_shrine_room(uint64_t); c->x[1] = rt_game_shrine_room(c->x[9] + c->x[8]); }'
            f'  /* {a:#x}: add x1, x9, x8 (DungeonPackMgr) */')


# The GPU memory pool the models' textures load into (1.9.0 0x700127b6e0: 500 MB, or 400 MB in the mode the csel
# after it picks). It is made at boot and never grows: with an HD texture pack it runs out and models whose textures
# do not fit are left out (the Shrine of Resurrection without walls). It grows with game_memory_mb
# (runtime/kernel.c rt_game_texture_pool; nothing without it).


# TextureHandle's second try at a texture that found no room in that pool (1.9.0 0x700131ed0c). The game comes here every
# 2 seconds with each such texture, its archive loaded again, and the function is empty (mov w0, #1 / ret): the texture
# stayed out with room for it, and after 60 seconds the game asked for a "panic" blood moon to load everything again
# (#1762). runtime/texture_retry.c loads it, with these functions of the game (their first two instructions are checked).

_TEXTURE_RETRY_USES = {
    0x700131ea78: (0xd10103ff, 0xa9027bfd),  # TextureHandle: the load into the pool
    0x700131e890: (0xa9be7bfd, 0xf9000bf3),  # ... and its end
    0x7001329524: (0xaa0003e8, 0xf9401800),  # tells a user of the handle that its texture has loaded
    0x7000eaff08: (0x91008000, 0x141bc185),  # a lock
    0x7000eaff18: (0x91008000, 0x141bc185),  # ... let go
}


def _texture_retry(gen, a):
    assert (_word(gen, a), _word(gen, a + 4)) == (0x52800020, 0xd65f03c0), hex(_word(gen, a))
    for fn, words in _TEXTURE_RETRY_USES.items():
        assert (_word(gen, fn), _word(gen, fn + 4)) == words, hex(fn)
    return ('{ extern uint32_t rt_texture_retry(Cpu *); c->x[0] = rt_texture_retry(c); }'
            f'  /* {a:#x}: mov w0, #1 */')


# The malice's first frame (GrudgeRenderer, 1.9.0 0x7001252748: x19 the renderer, x20 the actor's model, x21 its malice): it takes
# textures from its material that may not be there, with the pool above full (#1762). runtime/texture_retry.c looks first, and
# gives it others; with none to give this frame doesn't draw it, as when the actor has no malice (the cbz before).

def _malice_draw(gen, a):
    words = (0xf9400515, None, 0x3962c2a8, 0x52800069, 0x6a28013f)  # ldr x21, [x8, #8]; cbz x21, done; ldrb w8, [x21, #0x8b0]...
    assert all(w is None or _word(gen, a - 8 + 4 * i) == w for i, w in enumerate(words)), hex(a)
    assert _word(gen, a - 4) & 0xff00001f == 0xb4000015, hex(_word(gen, a - 4))
    call = gen.lift(a + 12).target  # b.eq: mov x0, x19; mov x1, x20; mov x2, x21; bl (the function that takes them)
    assert tuple(_word(gen, call + 4 * i) for i in range(3)) == (0xaa1303e0, 0xaa1403e1, 0xaa1503e2), hex(call)
    done, take = gen.lift(a - 4).target, gen.lift(call + 12).target
    return ('{ extern uint32_t rt_malice_flags(Cpu *, uint64_t, uint64_t, uint64_t, uint64_t); '
            f'uint32_t w = rt_malice_flags(c, c->x[19], c->x[20], c->x[21], {take:#x}ull); '
            f'if (w > 0xff) goto L_{done:x}; c->x[8] = w; }}  /* {a:#x}: ldrb w8, [x21, #0x8b0] */')


# The smaller heaps the HD texture pack's own emulator patch also enlarges (UI, Havok physics, game data, save area):
# the pack's sizes with game_memory_mb, the game's own without it (runtime/kernel.c rt_game_heap_pick).

def _game_heap_pick(word, reg, size, more):
    def patch(gen, a):
        assert _word(gen, a) == word, hex(_word(gen, a))
        return (f'{{ extern uint64_t rt_game_heap_pick(uint64_t, uint64_t); c->x[{reg}] = rt_game_heap_pick({size:#x}, '
                f'{more:#x}); }}  /* {a:#x}: {size:#x} */')
    return patch


# The terrain's distant trees (tera::Core::Tree, 1.9.0 0x70013c94ac, 1.8.2 0x70012b55cc: its per-frame shader setup).
# The trees past the actor trees are drawn by the terrain, from where it fades them in (+0x14cb0, 100 m; +0x14cb4 the
# fade, 100 m) out to +0x14cb8 (4000 m, fading over the last +0x14cbc, 500 m; +0x14cc0, 4000 m, where its blocks
# change detail). The constructor sets them, and the game writes them again as it plays (about twice a frame; the end
# is sometimes 4444.5 m); this setup and the per-frame update (1.9.0 0x70013c8898) read them. Video > Draw distance
# sets them at the setup's entry, from the game's latest values times its factor (runtime/draw_distance.c
# rt_tree_ranges; Original: the game's own).

def _tree_ranges(gen, a):
    w = _word(gen, a)
    assert w & 0x9f00001f == 0x90000008, hex(w)  # adrp x8, <page>
    page = adrp_page(w, a)
    return (f'{{ extern void rt_tree_ranges(uint64_t); rt_tree_ranges(c->x[0]); c->x[8] = {page:#x}ull; }}'
            f'  /* {a:#x}: adrp x8, {page:#x} (distant trees: their ranges) */')


# A placed tree and the terrain's distant tree in the same spot: the game draws the real one within about 85-100 m and
# fades the distant one out over the 50 m the player walks closer. For a tree already that near when its group is set up
# (a save loaded, a warp) it starts the same fade from there. A tree 40 m away then had its distant version drawn over it
# until the player was next to it (#1369). Those trees now start with the distant one hidden, as the game does nearer
# than that.
def _tree_start(gen, a):
    assert _word(gen, a) >> 26 == 0x05, hex(_word(gen, a))  # b <the fade>
    le = _word(gen, a - 4)
    assert le & 0xff00001f == 0x5400000d, hex(le)  # b.le <distant tree hidden>
    near = a - 4 + ((le >> 5 & 0x7ffff) << 2)
    return f'goto L_{near:x};  /* {a:#x}: b (a tree in range at the start: its distant one hidden) */'


# The same trees, the other way. A tree takes its near model closer than a distance of its own (85-140 m) and gives it
# back to the terrain's distant one 1 m past it. The distance is the camera's, which goes several metres round the
# player: turning it, or walking along that edge, swapped the two models back and forth, once per turn of the camera.
# It is given back further out now (runtime/draw_distance.c rt_tree_margin). The distant tree is already whole out
# there, so nothing is missing in between, and the near model comes in at the game's own distance.
def _tree_margin(gen, a):
    assert _word(gen, a) == 0x1e2c29a1, hex(_word(gen, a))  # fadd s1, s13, s12 (the distance + 1)
    return (f'{{ extern uint32_t rt_tree_margin(uint32_t, uint32_t); '
            f'c->v[1] = rt_tree_margin((uint32_t)c->v[13], (uint32_t)c->v[12]); }}'
            f'  /* {a:#x}: fadd s1, s13, s12 (a near tree back to its distant one) */')


# Accessibility > Infinite arrows (runtime/assists.c rt_infinite_arrows). The pause menu data's arrow removal (1.9.0
# 0x7000d93814; x0 the pause menu data, x1 the arrow's name, w2 how many) returns at once when the actor info doesn't
# tag the item 0x19f6c13a (an arrow), else takes the count off the pouch's arrows of that name (each item's count at
# +0x20; a stack that runs out goes to 0 and the rest comes off the next) and writes the counts to the game data
# (PorchItem_Value1). Two places reach it, both for a bow the player holds: the bow's shot (1.9.0 0x700092ddb4) and a
# weapon function that takes one arrow (its tail call at 0x70007fe9f8, after the weapon's vtable +0x4e8 says the
# player holds it). With the option on it returns before taking any; the shot itself still needs an arrow in the pouch.

def _remove_arrows(gen, a):
    assert _word(gen, a) == _sub_sp(0x70), hex(_word(gen, a))
    return ('{ extern int rt_infinite_arrows(void); if (rt_infinite_arrows()) return; c->sp -= 0x70; }'
            f'  /* {a:#x}: sub sp, sp, #0x70 (remove arrows: none with Infinite arrows) */')


# amiibo > Unlimited amiibo usage (runtime/assists.c rt_unlimited_amiibo). The amiibo rune turns a figure away when
# today's date is the save's AmiiboLastTouchDate and the hash of its serial number is in AmiiboTouchHistory. With the
# option on the date check (1.9.0 0x7000b0b33c, x0 true: a new day) always says a new day, so each scan takes the
# game's own new-day path, and the history check (0x7000b0a4b4, x0 true: scanned already) says no. Serial numbers stay
# the figure's own: the Horse_*AmiiboUidHash flags tie Epona to one, so she isn't given twice.

def _amiibo_new_day(gen, a):
    assert _word(gen, a) == _sub_sp(0x60), hex(_word(gen, a))
    return ('{ extern int rt_unlimited_amiibo(void); if (rt_unlimited_amiibo()) { c->x[0] = 1; return; } c->sp -= 0x60; }'
            f'  /* {a:#x}: sub sp, sp, #0x60 (amiibo: a new day with Unlimited amiibo usage) */')


def _amiibo_touched(gen, a):
    w = _word(gen, a)
    assert w & 0x9f00001f == 0x90000008, hex(w)  # adrp x8, <page>
    page = adrp_page(w, a)
    return (f'{{ extern int rt_unlimited_amiibo(void); if (rt_unlimited_amiibo()) {{ c->x[0] = 0; return; }} c->x[8] = {page:#x}ull; }}'
            f'  /* {a:#x}: adrp x8, {page:#x} (amiibo: never scanned already with Unlimited amiibo usage) */')


# Accessibility > Unbreakable weapons (runtime/assists.c rt_keep_wear, rt_no_wear; from #296). The pouch's setter for
# an equipped item's value (type w22: 0 weapon, 1 bow, 2 arrows, 3 shield; new value w20; the item x11, value at
# +0x20) is where a hit's wear lands, in hundredths (1700 = 17). The runtime keeps the old value when the new one is
# lower.

def _no_wear(gen, a):
    assert _word(gen, a) == 0xb9002174, hex(_word(gen, a))  # str w20, [x11, #0x20]
    return ('{ extern int rt_keep_wear(uint32_t, int32_t, int32_t); '
            'if (!rt_keep_wear((uint32_t)c->x[22], (int32_t)c->x[20], (int32_t)LD32(c->x[11] + 0x20))) '
            'ST32(c->x[11] + 0x20, c->x[20]); }'
            f'  /* {a:#x}: str w20, [x11, #0x20] (equipped item value: no wear) */')


# Every life goes through one method (1.9.0 0x7000b952b8, 1.8.2 0x7000a81da8; x1 the life, a copy the caller stores):
# every frame, for everything that has one, it takes the cost of the frame's hits (w9) off the life (w8) with
# `sub w8, w8, w9`. The saved return address, at sp + 0x28, tells whose life it is: a weapon's durability, in
# hundredths, when the call comes from the weapon's update (no_wear_ret, from #296: Unbreakable weapons, the actor's
# own copy, which is what breaks); Link's hearts when it comes from his damage handling (the call just before
# link_life_store; his losses are left to _link_life); anything else's otherwise (One-hit kill, the damage dealt).
# runtime/assists.c rt_life_cost. Without Link's sites every call that isn't a weapon's counts as his.

def _no_wear_hit(gen, a):
    assert _word(gen, a) == 0x4b090108, hex(_word(gen, a))  # sub w8, w8, w9
    wret = gen.sites['no_wear_ret']
    if 'link_life_store' in gen.sites:
        s = gen.sites['link_life_store']
        bl = _word(gen, s - 0x20)  # (Link's call of this method: bl, then 6 instructions to the store)
        assert bl >> 26 == 0x25 and 0 <= a - (s - 0x20 + sext(bl & 0x3FFFFFF, 26) * 4) < 0x400, hex(bl)
        whose = f'r == {wret:#x}ull ? 1 : r == {s - 0x1c:#x}ull ? 2 : 0'
    else:
        whose = f'r == {wret:#x}ull ? 1 : 2'
    return ('{ extern uint32_t rt_life_cost(uint32_t, int32_t, int); uint64_t r = LD64(c->sp + 0x28); '
            f'c->x[8] = (uint32_t)((uint32_t)c->x[8] - rt_life_cost((uint32_t)c->x[9], (int32_t)c->x[8], {whose})); }}'
            f'  /* {a:#x}: sub w8, w8, w9 (a life\'s hit: Accessibility) */')


# Link's damage handling (1.9.0 0x7000cc4c3c; x21 his life, in quarter hearts) works on a copy of it (w25, also at
# sp + 0xc): the frame's hits through the method above, a few cases of its own (one quarter, four, the death path,
# which may leave one quarter), and stores the copy at its end (link_life_store, `str w25, [x21]`); another path takes
# one quarter off and stores it at once (link_life_tick, `str w8, [x21]`). God mode keeps the old life, Damage taken
# scales the loss (runtime/assists.c rt_link_life); the copy gets the same value, so what follows sees it.

def _link_life(gen, a):
    w = _word(gen, a)
    if w == 0xb90002b9:  # str w25, [x21]
        return ('{ extern int32_t rt_link_life(int32_t, int32_t); '
                'int32_t v = rt_link_life((int32_t)LD32(c->x[21]), (int32_t)c->x[25]); '
                'c->x[25] = (uint32_t)v; ST32(c->sp + 0xc, (uint32_t)v); ST32(c->x[21], (uint32_t)v); }'
                f'  /* {a:#x}: str w25, [x21] (Link\'s life: Accessibility) */')
    assert w == 0xb90002a8, hex(w)  # str w8, [x21]
    return ('{ extern int32_t rt_link_life(int32_t, int32_t); '
            'c->x[8] = (uint32_t)rt_link_life((int32_t)LD32(c->x[21]), (int32_t)c->x[8]); ST32(c->x[21], c->x[8]); }'
            f'  /* {a:#x}: str w8, [x21] (Link\'s life: Accessibility) */')


# Accessibility > Infinite stamina (runtime/assists.c rt_stamina): the stamina setter (1.9.0 0x7000cc7410; x0
# PlayerInfo, s0 the new stamina, 1000 a wheel) stores it at +0xa4; with the option on a lower value isn't stored.

def _stamina(gen, a):
    assert _word(gen, a) == 0xbd00a668, hex(_word(gen, a))  # str s8, [x19, #0xa4]
    return ('{ extern uint32_t rt_stamina(uint32_t, uint32_t); '
            'ST32(c->x[19] + 0xa4, rt_stamina(LD32(c->x[19] + 0xa4), (uint32_t)c->v[8])); }'
            f'  /* {a:#x}: str s8, [x19, #0xa4] (stamina: Accessibility) */')


# Perfect dodge window: PlayerSideStep and PlayerBackJump's enter_ copy JustAvoidTime into the action's state; only that
# one parameter is scaled.
def _just_avoid_time(gen, a):
    assert _word(gen, a) == 0xbd400120, hex(_word(gen, a))  # ldr s0, [x9]
    return ('{ extern float rt_just_avoid_time(float); union { uint32_t u; float f; } v = '
            '{ .u = (uint32_t)LD32(c->x[9]) }; v.f = rt_just_avoid_time(v.f); c->v[0] = v.u; }'
            f'  /* {a:#x}: ldr s0, [x9] (JustAvoidTime: Perfect dodge window) */')


# Perfect guard window: PlayerGuardJust::enter_ resets the window's frame count and ::calc_ ticks it every frame; only
# the action's TypeIndex 14 branch is taken over, not the TypeIndex 3 attack check in the same action.
def _guard_just_begin(gen, a):
    assert _word(gen, a) == 0xa9be7bfd, hex(_word(gen, a))  # stp x29, x30, [sp, #-0x20]!
    return ('{ extern void rt_guard_just_begin(void); rt_guard_just_begin(); '
            'uint64_t ea = c->sp - 0x20; ST64(ea, (uint64_t)c->x[29]); ST64(ea + 8, (uint64_t)c->x[30]); c->sp = ea; }'
            f'  /* {a:#x}: stp x29, x30, [sp, #-0x20]! (PlayerGuardJust entry: reset guard-just window) */')


def _guard_just_tick(gen, a):
    assert _word(gen, a) == 0xd101c3ff, hex(_word(gen, a))  # sub sp, sp, #0x70
    return ('{ extern void rt_guard_just_tick(void); rt_guard_just_tick(); c->sp -= 0x70; }'
            f'  /* {a:#x}: sub sp, sp, #0x70 (PlayerGuardJust calc: count the window frames) */')


def _guard_just_window(gen, a):
    w = _word(gen, a)
    assert w & 0xfff8001f == 0x36000000, hex(w)  # tbz w0, #0, <not in the window>
    target = gen.lift(a).target
    return (f'{{ extern int rt_guard_just_window(int); '
            f'if (!rt_guard_just_window((int32_t)c->x[0])) goto L_{target:x}; }}'
            f'  /* {a:#x}: tbz w0, #0, {target:#x} (perfect guard: TypeIndex 14 window) */')


# Perfect guard window's independent part: Player::isGuardJust's virtual entry reads +0xc40; the original ldrb goes
# through runtime/assists.c rt_guard_just_read, which adds bit 5 while the shield's guard state (bit 4) is set and the
# window has not ended, before the original tbnz.
def _guard_just_read(gen, a):
    assert _word(gen, a) == 0x39710008, hex(_word(gen, a))  # ldrb w8, [x0, #0xc40]
    return ('{ extern uint32_t rt_guard_just_read(uint64_t); '
            'c->x[8] = rt_guard_just_read((uint64_t)c->x[0]); }'
            f'  /* {a:#x}: ldrb w8, [x0, #0xc40] (Player::isGuardJust: independent window) */')


# Cheats > Free sprint (runtime/free_sprint.c): Link's Move action, his walk, run and sprint on the ground (its update,
# 1.9.0 0x7000c84664), loads what a sprint costs from its own parameters: EnergyDash, the stamina a second of sprinting
# takes (sprint_cost, handed to the per-second cost 0x7000ce9e98), and EnergyDashTrig, what a sprint press takes
# (sprint_press_cost, handed to the cost itself 0x7000ce9ef0). Both end in that cost, which takes nothing for 0.

def _sprint_cost(gen, a):
    assert _word(gen, a) == 0xbd400100, hex(_word(gen, a))  # ldr s0, [x8]
    return ('{ extern uint32_t rt_sprint_cost(uint32_t); c->v[0] = rt_sprint_cost(LD32(c->x[8])); }'
            f'  /* {a:#x}: ldr s0, [x8] (a sprint\'s stamina: Cheats) */')


# Accessibility > Stamina drain leaves the bow's slow motion in midair at the game's own cost (runtime/assists.c
# rt_bow_slow_cost, D1963): the player's update loads EnergyBowSlow, the stamina a second of it takes, and hands it to
# the per-second cost 0x7000ce9e98, its only user. The option scales the wheel's whole loss of a frame in its setter
# (_stamina), where the costs are already one number, so this one is divided by the option beforehand.

def _bow_slow_cost(gen, a):
    assert _word(gen, a) == 0xbd41f100, hex(_word(gen, a))  # ldr s0, [x8, #0x1f0]
    return ('{ extern uint32_t rt_bow_slow_cost(uint32_t); c->v[0] = rt_bow_slow_cost(LD32(c->x[8] + 0x1f0)); }'
            f'  /* {a:#x}: ldr s0, [x8, #0x1f0] (the bow\'s slow motion: Stamina drain) */')


# Free sprint's "in combat": the game hands its battle info (x1) to the music mode that is on (the virtual method at
# +0x40 of the eight modes, 1.9.0 0x70013395b4 and others), and the mode to one of three battle music controllers'
# setters: the field battle music's (0x7001345060; its state machine 0x7001344c88 starts the music when the first word
# is 1 or more and fades it out at 0) and two others' (0x700133dcac, 0x7001349648). Each setter tells the runtime that
# first word, with which of them it is.

def _battle_info(which):
    def patch(gen, a):
        w = _word(gen, a)
        if w == 0xa9402428:  # ldp x8, x9, [x1]
            load = 'c->x[8] = LD64(c->x[1]); c->x[9] = LD64(c->x[1] + 8);'
        else:
            assert w == 0xb9400028, hex(w)  # ldr w8, [x1]
            load = 'c->x[8] = LD32(c->x[1]);'
        return (f'{{ extern void rt_battle_info(int, int32_t); {load} rt_battle_info({which}, (int32_t)c->x[8]); }}'
                f'  /* {a:#x}: the battle info\'s count (enemies in battle: Cheats) */')
    return patch
# Cheats > Improved horse controls, its stops (runtime/sure_footed.c): every frame the horse's update (1.9.0
# 0x70006afe4c; x1 of its checks is its state: the gear at +0x34, the gear it just picked at +0x38) asks two checks
# whether to stop the horse (new gear 0). The crash check (0x70006b16c4), only at the top gear (4), looks at what the
# horse's Body touches: a steep face ahead, higher than the horse can step, is a crash, flagged (+0x3ac bit 15) for
# the animation picker (0x70006b26bc) to play Crash. Without a crash, the stop check (0x70006b19c8) overrules a picked
# gear above 0 for what lies ahead, stopping a horse or keeping a standing one still. The horse's probe rays
# (0x70006b0eac) end in the state's hit flags, and when the one at +0x1c4 finds nothing (the step ahead too high for
# it, as at a big root, or no ground: a cliff edge) the check stops (or holds) the horse at any gear but the top one;
# at the top gear it stops it only when its look-ahead (0x70006b4218, as far as the gear and speed carry it) also
# finds the way blocked. The picker plays Courbette for a stop from gear 3 or 4, and Dislike (a short rear) for a stop
# within half a second of a spur. A stop the rider asks for (pulling back) comes from the gear the update picks, not
# from these checks. With the option on, the crash check reads gear 0 and the stop check answers "keep going", so no
# obstacle stops a horse at any gear.

def _horse_crash(gen, a):
    assert _word(gen, a) == 0xb9403428, hex(_word(gen, a))  # ldr w8, [x1, #0x34]
    return ('{ extern int rt_sure_footed(void); c->x[8] = rt_sure_footed() ? 0 : LD32(c->x[1] + 0x34); }'
            f'  /* {a:#x}: ldr w8, [x1, #0x34] (the horse\'s gear at its crash check: Cheats) */')


def _horse_stop_check(gen, a):
    assert _word(gen, a) == 0xb940382a, hex(_word(gen, a))  # ldr w10, [x1, #0x38]
    return ('{ extern int rt_sure_footed(void); if (rt_sure_footed()) { c->x[0] = 0; return; }'
            ' c->x[10] = LD32(c->x[1] + 0x38); }'
            f'  /* {a:#x}: ldr w10, [x1, #0x38] (the horse\'s stop check: no stop with Cheats) */')


# Cheats > Improved horse controls, its steering (runtime/improved_horse.c). The ridden horse's update (1.9.0
# 0x70006afe4c, x0 the riding action) runs its stick through smoothers that take the frame's delta: the lean
# (+0x268) is the rider's steering (the turn at +0x278 and the term at +0x290 are the horse's own: roads, obstacles).
# Its steering scales the stick by a per-gear table first (0x70006b1cf4: half at the top gear). The runtime sets the
# lean's rates in the action at the update's entry and answers the table load. The steering then stores the horse's
# play rate in its unit (0x70006b218c, +0x154): the runtime raises it while the horse turns, so the turning run keeps
# the straight run's speed.

def _horse_ride(gen, a):
    assert _word(gen, a) == _sub_sp(0x280), hex(_word(gen, a))
    return ('{ extern void rt_horse_ride(uint64_t); rt_horse_ride(c->x[0]); c->sp -= 0x280; }'
            f'  /* {a:#x}: sub sp, sp, #0x280 (the ridden horse\'s update: its steering rates) */')


def _horse_stick_scale(gen, a):
    # s0 holds the stick's x (loaded from [x19, #0x18] just before), multiplied by s1 next
    assert _word(gen, a) == 0xbc697901, hex(_word(gen, a))  # ldr s1, [x8, x9, lsl #2]
    return ('{ extern float rt_horse_stick_scale(int64_t, float, float *); union { uint32_t u; float f; } r = '
            '{ .u = LD32(c->x[8] + (c->x[9] << 2)) }, s = { .u = (uint32_t)c->v[0] }; '
            'r.f = rt_horse_stick_scale((int64_t)c->x[9], r.f, &s.f); c->v[0] = s.u; c->v[1] = r.u; }'
            f'  /* {a:#x}: ldr s1, [x8, x9, lsl #2] (the stick\'s share of the horse\'s steering for its gear) */')


def _horse_play_rate(gen, a):
    # x8: the horse's unit (the steering's [x19]), x20: the riding action; s0 the value stored
    assert _word(gen, a) == 0xbd015500, hex(_word(gen, a))  # str s0, [x8, #0x154]
    return ('{ extern float rt_horse_play_rate(uint64_t, float); union { uint32_t u; float f; } r = '
            '{ .u = (uint32_t)c->v[0] }; r.f = rt_horse_play_rate(c->x[20], r.f); ST32(c->x[8] + 0x154, r.u); }'
            f'  /* {a:#x}: str s0, [x8, #0x154] (the ridden horse\'s rate while it steers) */')


# Cheats > Ride the Master Cycle Zero on water (runtime/cycle_water.c). The cycle's own update (1.9.0 0x70005c8190, x19 the
# cycle) calls for the point where each wheel touches the ground, then drives with it: in between, a wheel in water gets the
# surface. Its AI (1.9.0 0x70009766cc, x21 the cycle) loads the part of it under water and has it vanish past a limit.

def _cycle_wheels(gen, a):
    assert _word(gen, a) == 0xaa1303e0, hex(_word(gen, a))  # mov x0, x19
    return ('{ extern void rt_cycle_wheels(Cpu *, uint64_t); rt_cycle_wheels(c, c->x[19]); c->x[0] = c->x[19]; }'
            f'  /* {a:#x}: mov x0, x19 (the cycle, its wheels\' ground just found) */')


def _cycle_sunk(gen, a):
    assert _word(gen, a) == 0xbd46f6a0, hex(_word(gen, a))  # ldr s0, [x21, #0x6f4]
    return ('{ extern float rt_cycle_sunk(float); union { uint32_t u; float f; } r = { .u = LD32(c->x[21] + 0x6f4) }; '
            'r.f = rt_cycle_sunk(r.f); c->v[0] = r.u; }'
            f'  /* {a:#x}: ldr s0, [x21, #0x6f4] (how much of the cycle is under water) */')


# The cycle's model (1.9.0 0x70005cd030, x19 the cycle): each wheel's matrix is worked out at x29 - 0x70 and handed to its
# bone in x2. On water the bone gets a turned copy, the wheel lying flat; the game's own stays, as it aims the arms with it.
# x29 - 0xa0 holds the chassis's matrix.

def _cycle_wheel_bone(wheel):
    def patch(gen, a):
        assert _word(gen, a) == 0xbc1b03a1, hex(_word(gen, a))  # stur s1, [x29, #-0x50]
        return ('{ extern uint64_t rt_cycle_wheel_bone(uint64_t, int, uint64_t, uint64_t); '
                'ST32(c->x[29] - 0x50, (uint32_t)c->v[1]); '
                f'c->x[2] = rt_cycle_wheel_bone(c->x[19], {wheel}, c->x[29] - 0x70, c->x[29] - 0xa0); }}'
                f'  /* {a:#x}: stur s1, [x29, #-0x50] (a wheel\'s matrix, whole) */')
    return patch


# Infinite arrows with a full quiver (runtime/assists.c rt_infinite_arrows, #1783): the pouch's "is there no room for
# this" (1.9.0 0x7000d91198) keeps the item's type in w23 (2: arrows) and, for a stack, stores there what the stack
# check (w0: it fits) says the other way round. With the option on arrows always fit, so a chest gives its arrows and
# opens; the item get itself keeps the stack at 999.

def _arrow_stack_full(gen, a):
    assert _word(gen, a) == 0x52000017, hex(_word(gen, a))  # eor w23, w0, #1
    return ('{ extern int rt_infinite_arrows(void); '
            'uint32_t full = (uint32_t)c->x[0] ^ 1u; '
            'c->x[23] = (uint32_t)c->x[23] == 2 && rt_infinite_arrows() ? 0 : full; }'
            f'  /* {a:#x}: eor w23, w0, #1 (a full stack: arrows with Infinite arrows) */')


# More than 100 pieces of armor (runtime/pouch_room.c): the same function's one exit, its answer in w23 (after what Infinite
# arrows makes of it), and the call that takes each item of a save into the pouch.

def _pouch_room(gen, a):
    assert _word(gen, a) == 0xaa1303e0, hex(_word(gen, a))  # mov x0, x19
    return ('{ extern void rt_pouch_room(Cpu *); rt_pouch_room(c); c->x[0] = c->x[19]; }'
            f'  /* {a:#x}: mov x0, x19 (whether the pouch has room) */')


def _pouch_load_item(gen, a):
    word = _word(gen, a)
    assert word >> 26 == 0x25, hex(word)
    target = a + sext(word & 0x3ffffff, 26) * 4
    return (f'{{ extern void rt_pouch_loading(int); extern void f_{target:x}(Cpu *); rt_pouch_loading(1); '
            f'c->x[30] = {a + 4:#x}ull; f_{target:x}(c); rt_pouch_loading(0); }}')


# Accessibility > No bullet time (runtime/link_perks.c): whether Link's bow may slow time down now (1.9.0 0x7000cda080:
# x0 Link, returns w0). Both places that start it ask here.

def _bullet_time_ok(gen, a):
    assert _word(gen, a) == 0xfc1d0fe8, hex(_word(gen, a))  # str d8, [sp, #-0x30]!
    return ('{ extern int rt_no_bullet_time(void); if (rt_no_bullet_time()) { c->x[0] = 0; return; } '
            'c->sp -= 0x30; ST64(c->sp, (uint64_t)c->v[8]); }'
            f'  /* {a:#x}: str d8, [sp, #-0x30]! (may the bow slow time down: No bullet time) */')


# Gameplay > Skip cutscenes (runtime/link_perks.c rt_demo_skip_state): the demo manager's skip prompt (1.9.0
# 0x7000d0a244, every frame of an event; x19 the manager, its state at +0x10, the event at +8). A press that skips
# stores 3 there, and the prompt's second press also sets bit 37 of the event's flags (+0x340); the manager's update
# then fades out and skips. The option stores the same without a press.

def _demo_skip_state(gen, a):
    assert _word(gen, a) == 0xb9401268, hex(_word(gen, a))  # ldr w8, [x19, #0x10]
    return ('{ extern uint32_t rt_demo_skip_state(uint32_t); '
            'uint32_t was = (uint32_t)LD32(c->x[19] + 0x10), now = rt_demo_skip_state(was); '
            'if (now != was) { ST32(c->x[19] + 0x10, now); '
            'if (was != 4) { uint64_t ev = LD64(c->x[19] + 8); ST64(ev + 0x340, LD64(ev + 0x340) | (1ull << 37)); } } '
            'c->x[8] = now; }'
            f'  /* {a:#x}: ldr w8, [x19, #0x10] (the skip prompt: Skip cutscenes) */')


# Cheats > No slipping in the rain (runtime/link_perks.c): the check of a wall Link climbs asks the weather whether it
# is wet (w0) and leaves with "no slip" when it isn't.

def _rain_slip(gen, a):
    w = _word(gen, a)
    assert w & 0xfff8001f == 0x36000000, hex(w)  # tbz w0, #0, <no slip>
    target = gen.lift(a).target
    return ('{ extern int rt_no_rain_slip(void); '
            f'if (!(c->x[0] & 1) || rt_no_rain_slip()) goto L_{target:x}; }}'
            f'  /* {a:#x}: tbz w0, #0, {target:#x} (a wet wall: No slipping in the rain) */')


# Cheats > Call your horse from anywhere (runtime/link_perks.c): can the called horse appear next to Link (1.9.0
# 0x70011c3a54). First whether it wears the saddle that does it (w0), then where the story and the place allow it:
# only the saddle's answer changes.

def _horse_warp(gen, a):
    w = _word(gen, a)
    assert w & 0xfff8001f == 0x36000000, hex(w)  # tbz w0, #0, <it can't>
    target = gen.lift(a).target
    return ('{ extern int rt_horse_call_anywhere(void); '
            f'if (!(c->x[0] & 1) && !rt_horse_call_anywhere()) goto L_{target:x}; }}'
            f'  /* {a:#x}: tbz w0, #0, {target:#x} (the horse\'s saddle: Call your horse from anywhere) */')


# Cheats > Enemies chase farther (runtime/link_perks.c): the number of an AI program's parameter, as the enemy asks for it
# by name (x20 the parameter, +8 its name's CRC-32; x0 where the number is), and the reach of the check that an enemy
# has lost Link (v0 far, v1 below, v2 above).

def _enemy_float_param(gen, a):
    assert _word(gen, a) == 0x52800028, hex(_word(gen, a))  # mov w8, #1
    return ('{ extern uint64_t rt_enemy_float_param(uint32_t, uint64_t); '
            'c->x[0] = rt_enemy_float_param(LD32(c->x[20] + 8), c->x[0]); c->x[8] = 1; }'
            f'  /* {a:#x}: mov w8, #1 (an AI number by name: Enemies chase farther) */')


def _enemy_lost_range(gen, a):
    assert _word(gen, a) == 0xbd40f102, hex(_word(gen, a))  # ldr s2, [x8, #0xf0]
    return ('{ extern void rt_enemy_lost_range(Cpu *); c->v[2] = LD32(c->x[8] + 0xf0); rt_enemy_lost_range(c); }'
            f'  /* {a:#x}: ldr s2, [x8, #0xf0] (has an enemy lost Link: Enemies chase farther) */')


# Cheats > Cryonis blocks (runtime/link_perks.c rt_cryonis_break): the rune takes one of its three block slots for a new
# block, and with all three in use breaks the oldest one's block first (x0 the rune, x1 the slot's link) and hands that
# slot out. The call goes to the runtime, with the break itself and the check of a link it starts with.

def _cryonis_break(gen, a):
    def call(at):
        w = _word(gen, at)
        assert w >> 26 == 0x25, hex(w)  # bl
        return at + sext(w & 0x3ffffff, 26) * 4
    brk = call(a)
    return ('{ extern void rt_cryonis_break(Cpu *, uint64_t, uint64_t); '
            f'rt_cryonis_break(c, {brk:#x}ull, {call(brk + 0x1c):#x}ull); }}'
            f'  /* {a:#x}: bl {brk:#x} (the oldest Cryonis block breaks: Cryonis blocks) */')


# Cheats > Running / Swimming / Climbing speed (runtime/link_perks.c rt_link_speed): Link's rate of motion (1.9.0
# 0x7000cd72ec) is s9 (sand and snow) times s8, what the armor's and the meals' level gives for running, swimming or
# climbing. Each of the three is scaled where it goes into s8.

def _link_speed(kind):
    def patch(gen, a):
        w = _word(gen, a)
        assert w == (0x1e28cc08 if kind == 0 else 0x1e204008), hex(w)  # fcsel s8, s0, s8, gt / fmov s8, s0
        src = '(uint32_t)c->v[COND_GT(c) ? 0 : 8]' if kind == 0 else '(uint32_t)c->v[0]'
        return ('{ extern float rt_link_speed(int, float); union { uint32_t u; float f; } r = '
                f'{{ .u = {src} }}; r.f = rt_link_speed({kind}, r.f); c->v[8] = r.u; }}'
                f'  /* {a:#x}: Link\'s {("running", "swimming", "climbing")[kind]} rate: Cheats */')
    return patch


# Cheats > Protection (runtime/link_perks.c rt_armor_resist): what the worn armor adds up to for one effect (x0 the
# equipment, returns w0, the level). Link's update and the screen's gauges both ask these.

def _armor_resist(kind):
    def patch(gen, a):
        assert _word(gen, a) == _sub_sp(0x50), hex(_word(gen, a))
        return ('{ extern int rt_armor_resist(int); '
                f'int level = rt_armor_resist({kind}); if (level) {{ c->x[0] = (uint32_t)level; return; }} c->sp -= 0x50; }}'
                f'  /* {a:#x}: sub sp, sp, #0x50 (an armor effect\'s level: Cheats > Protection) */')
    return patch


# The levels alone stop at 2 for fire: the third, no fire at all, is the whole set's bonus (bit 4 of the byte read).
def _armor_fire_set(gen, a):
    assert _word(gen, a) == 0x39400008, hex(_word(gen, a))  # ldrb w8, [x0]
    return ('{ extern int rt_armor_resist(int); c->x[8] = LD8(c->x[0]) | (rt_armor_resist(2) ? 0x10u : 0u); }'
            f'  /* {a:#x}: ldrb w8, [x0] (the armor sets\' bonuses: Fireproof) */')


# Adding items (runtime/items.c rt_item_tick): at the entry of Link's damage handling (every frame in play, on the game
# thread, as picking an item up is) the runtime calls the pause menu data's item get for what was asked for. The item
# get takes the item's name as a sead::SafeString; its vtable is the one the item get itself loads (`adrp x26` /
# `ldr x26, [x26, #off]` at +0x24 / +0x30, then +0x10).

def _pouch_item_get(gen, a):
    assert _word(gen, a) == _sub_sp(0x90), hex(_word(gen, a))
    return ('{ extern uint32_t rt_item_get_scale(uint64_t, uint32_t); '
            'c->x[2] = rt_item_get_scale(c->x[1], (uint32_t)c->x[2]); c->sp -= 0x90; }'
            f'  /* {a:#x}: sub sp, sp, #0x90 (PauseMenuDataMgr::itemGet: item pickup multiplier) */')


def _pouch_item_get_one(gen, a):
    # (the pause menu data, the item's name as a sead::SafeString *): the multiplier's extra copies go in first, through
    # the item get (runtime/items.c rt_item_get_one), then this adds its one
    assert _word(gen, a) == _sub_sp(0x40), hex(_word(gen, a))
    get = gen.sites['pouch_item_get']
    return ('{ extern void rt_item_get_one(Cpu *, uint64_t); '
            f'rt_item_get_one(c, {get:#x}ull); c->sp -= 0x40; }}'
            f'  /* {a:#x}: sub sp, sp, #0x40 (PauseMenuDataMgr: one of an item by name: item pickup multiplier) */')


def _item_tick(gen, a):
    assert _word(gen, a) == _sub_sp(0x70), hex(_word(gen, a))
    get = gen.sites['pouch_item_get']
    adrp, ldr = _word(gen, get + 0x24), _word(gen, get + 0x30)
    assert adrp & 0x9f00001f == 0x9000001a and ldr & 0xffc003ff == 0xf940035a, (hex(adrp), hex(ldr))  # x26
    got = adrp_page(adrp, get + 0x24) + ((ldr >> 10) & 0xfff) * 8
    return ('{ extern void rt_item_tick(Cpu *, uint64_t, uint64_t, uint64_t); '
            f'rt_item_tick(c, {get:#x}ull, {gen.sites["pouch_mgr"]:#x}ull, LD64({got:#x}ull) + 0x10); c->sp -= 0x70; }}'
            f'  /* {a:#x}: sub sp, sp, #0x70 (Link\'s damage handling: adding items) */')


# tools/game_sites.py site -> its patch
# A material's texture by index (1.9.0 0x7000ec3edc: `ldr x8, [x0, #0x50]; ldr x8, [x8, w1, sxtw #3]`, NULL when the
# slot is empty) reads past its array when the index is past the material's textures: a shader that assigns a sampler
# the material doesn't have (index 0xff in the program's table; mods such as Zelda's Ballad and Linkle, SWMMPlus #8).
# The count is the ResMaterial's texture count (+0xa9, the one 0x7000ec3f54 copies the textures by). Out of range is
# no texture, which every caller already skips.
def _mat_texture_get(gen, a):
    assert _word(gen, a) == 0xf9402808, hex(_word(gen, a))  # ldr x8, [x0, #0x50]
    return ('{ if ((uint32_t)c->x[1] >= LD8(LD64(c->x[0]) + 0xa9)) { c->x[0] = 0; return; } '
            'c->x[8] = LD64(c->x[0] + 0x50); }'
            f'  /* {a:#x}: ldr x8, [x0, #0x50] (material texture by index: none past the material textures) */')


# The sampler binding loop (1.9.0 0x7000f9d50c) also reads the caller's texture overrides (x19) by that index before
# it checks the texture: past the material's textures there is no override either, so the entry is skipped.
def _mat_texture_override(gen, a):
    assert _word(gen, a) == 0xf8687a69, hex(_word(gen, a))  # ldr x9, [x19, x8, lsl #3]
    return ('c->x[9] = c->x[8] < LD8(LD64(c->x[20]) + 0xa9) ? LD64(c->x[19] + (c->x[8] << 3)) : 0;'
            f'  /* {a:#x}: ldr x9, [x19, x8, lsl #3] (texture override by index: none past the material textures) */')


# BOTW's streaming Yaz0 decoder (1.9.0 0x700131d674; x0 its state, x1/w2 the input chunk): in native code
# (runtime/hle/yaz0.c rt_yaz0, which declines the first call of a stream, the one that reads its header). Its return
# instruction checks the native result against the game's code with SAVAGEWIND_YAZ0=2.
def _yaz0_stream(gen, a):
    assert _word(gen, a) == 0xa9bd7bfd, hex(_word(gen, a))  # stp x29, x30, [sp, #-0x30]!
    return ('{ extern int rt_yaz0(Cpu *); if (rt_yaz0(c)) return; '
            'uint64_t ea = c->sp - 0x30; ST64(ea, c->x[29]); ST64(ea + 8, c->x[30]); c->sp = ea; }'
            f'  /* {a:#x}: stp x29, x30, [sp, #-0x30]! (Yaz0 stream decoder) */')


def _yaz0_stream_ret(gen, a):
    assert _word(gen, a) == 0xd65f03c0, hex(_word(gen, a))  # ret
    return '{ extern void rt_yaz0_done(Cpu *); rt_yaz0_done(c); return; }' + f'  /* {a:#x}: ret (Yaz0 stream decoder) */'


# A shrine apparatus (DungeonRotateGyro::calc_, 1.9.0): the call that fetches the mechanism's input, then a heartbeat
# with the mechanism (x19) and what the call returned (x0), so runtime/pc_gyro_scene.c knows the player controls one.
def _gyro_scene_actor(gen, a):
    w = _word(gen, a)
    assert w >> 26 == 0x25, hex(w)  # bl
    t = a + sext(w & 0x3ffffff, 26) * 4
    return (f'{{ extern void f_{t:x}(Cpu *); extern void rt_gyro_scene_actor(Cpu *, uint64_t, uint64_t); '
            f'c->x[30] = {a + 4:#x}ull; f_{t:x}(c); rt_gyro_scene_actor(c, c->x[19], c->x[0]); }}'
            f'  /* {a:#x}: bl (shrine apparatus input) */')


# Per-action bindings (runtime/hle/bindings.c, docs/ACTIONS.md). The game reads its pad object through two functions,
# isHold(pad, action) and isTrig(pad, action): each looks the action's pad mask up in a table of 41 (act_masks) and tests
# it against the pad object's held (+0x11c) or pressed (+0x10) word. An action the player gave a binding of its own is
# answered by the runtime from the host key / button instead (rt_act_query); every other answer stays the game's.
# Controls > Menus wrap around (runtime/menu_wrap.c): the UI focus search (1.9.0 0x7000f58404, called when the focused
# button has no neighbour link that way) ends with `mov x0, x20`, its result: the nearest focusable button roughly the
# way pressed, or none at the end of a list. With x19 the control and w22 the direction, the runtime may answer with the
# button farthest the other way instead.
def _menu_wrap(gen, a):
    assert _word(gen, a) == 0xaa1403e0, hex(_word(gen, a))  # mov x0, x20
    # (Like every patch site it runs on the Cpu: with gen.py --locals the registers are spilled before it, so c->sp is
    # the guest sp the runtime calls the game's functions on. A function's locals, sp_ among them, exist only when it
    # keeps registers in locals, which a function with SIMD asm batches never does: the aarch64 build, #909.)
    return ('{ extern uint64_t rt_menu_wrap(Cpu *, uint64_t, uint64_t, uint32_t); '
            'c->x[0] = rt_menu_wrap(c, c->x[20], c->x[19], (uint32_t)c->x[22]); }'
            f'  /* {a:#x}: mov x0, x20 (UI focus search result: menus wrap around) */')


def _act_query(kind):
    def patch(gen, a):
        assert _word(gen, a) == 0xa9be7bfd, hex(_word(gen, a))  # stp x29, x30, [sp, #-0x20]!
        return ('{ extern int rt_act_query(int, uint64_t, uint64_t, uint64_t, uint64_t); '
                f'int r = rt_act_query({kind}, c->x[0], c->x[1], c->x[30], {gen.sites["act_masks"]:#x}ull); '
                'if (r >= 0) { c->x[0] = (uint64_t)r; return; } '
                'uint64_t ea = c->sp - 0x20; ST64(ea, c->x[29]); ST64(ea + 8, c->x[30]); c->sp = ea; }'
                f'  /* {a:#x}: stp x29, x30, [sp, #-0x20]! ({"pressed" if kind else "held"} query of an action) */')
    return patch


# The free camera (runtime/hle/freecam.c rt_lookat): sead::LookAtCamera::doUpdateMatrix (1.9.0 0x7000eb2d5c) builds
# a camera's view from its eye (+0x38), at (+0x44) and up (+0x50); the runtime sees each camera there first and may
# put its own eye and at in place before they are read.

def _lookat_update(gen, a):
    assert _word(gen, a) == 0x2d470801, hex(_word(gen, a))  # ldp s1, s2, [x0, #0x38]
    return ('{ extern void rt_lookat(uint64_t); rt_lookat(c->x[0]); c->v[1] = LD32(c->x[0] + 0x38); '
            'c->v[2] = LD32(c->x[0] + 0x3c); }'
            f'  /* {a:#x}: ldp s1, s2, [x0, #0x38] (LookAtCamera view: eye x, y) */')


# The wait for the ground. Every game update asks (at 1.9.0 FUN_71010b7a40, called from the code that raises pause reason
# 9, bit 9 of the flags at pause_state + 0 / 0x7001e1611c) whether the map sections around Link (his position +-200 on
# x and z) are still loading. While they are, reason 9 pauses the world, and the world's own update is what loads
# them, so after a jump of a few hundred units it waits for itself and the world is frozen for good. The control
# endpoint's teleport (runtime/control_tp.c) asks for the question to be answered "ready" for a while: the world keeps
# running (and loads) while the runtime holds Link in the air, and the real answer is reported back so the hold ends
# when the ground is there. The patch runs the game's own function and only changes what its caller sees.
def _tp_gate(gen, a):
    assert _word(gen, a) == _sub_sp(0xa0), hex(_word(gen, a))
    fn = _fn(gen, 'tp_gate')
    return ('{ extern int rt_tp_gate_begin(void); extern void rt_tp_gate_end(uint64_t); '
            f'if (rt_tp_gate_begin()) {{ {fn}(c); rt_tp_gate_end(c->x[0]); c->x[0] = 0; return; }} '
            'c->sp -= 0xa0; }'
            f'  /* {a:#x}: sub sp, sp, #0xa0 (is the ground around Link still loading?) */')


# The read the whole marker update is built on: the record's visit count. With the option on it reads as 1 for a place
# never visited, so the game marks it as visited itself and draws its marker - no game data is written at all. The
# record pointer goes along so the runtime can leave everything that is not a shrine, tower, stable or lab alone.
def _place_count_read(gen, a):
    assert _word(gen, a) == 0xb9401d08, hex(_word(gen, a))  # ldr w8, [x8, #0x1c]
    return ('{ extern uint32_t rt_place_count(uint64_t, uint32_t); '
            'c->x[8] = rt_place_count(c->x[8], LD32(c->x[8] + 0x1c)); }'
            f'  /* {a:#x}: ldr w8, [x8, #0x1c] (map markers: Cheats > Map) */')


# The travel bit of a place marker: the update computes a marker's flags with 0x400 for its state and 0x200 for "the
# map may travel here". Cheats > Map replaces that select: a place the option shows is a travel destination without
# being activated, which is also what leaves the map fog alone (activating a tower is what reveals its region). The
# original select is kept for everything the option does not cover.
def _place_travel(gen, a):
    assert _word(gen, a) == 0x1a9f116b, hex(_word(gen, a))  # csel w11, w11, wzr, ne
    return ('{ extern uint32_t rt_place_travel(uint64_t, uint32_t); '
            'c->x[11] = ((c->x[1] & 1u) ? (uint32_t)c->x[11] : 0u); '
            'c->x[11] = rt_place_travel(c->x[0], (uint32_t)c->x[11]); }'
            f'  /* {a:#x}: csel w11, w11, wzr, ne (map markers: Cheats > Map) */')


# The marker draw's colour decision: it reads the marker's flags and tests the travel bit (0x200) - a marker the
# option made travelable would be drawn as an activated tower. For a place that was never visited (its record's count
# is still 0 in memory), the bit is cleared for this read only, so the marker keeps its normal look while the travel
# point stays in the flags.
def _place_icon(gen, a):
    assert _word(gen, a) == 0xb9403e68, hex(_word(gen, a))  # ldr w8, [x19, #0x3c]
    return ('{ extern uint32_t rt_place_icon(uint64_t, uint32_t); '
            'c->x[8] = rt_place_icon(c->x[19], LD32(c->x[19] + 0x3c)); }'
            f'  /* {a:#x}: ldr w8, [x19, #0x3c] (map markers: Cheats > Map) */')


# Cheats > More map stamps (runtime/map_stamps.c). The map makes 100 stamp objects; the runtime makes more as they are
# needed, puts on the map those the save's flags have no room for, keeps them when the game writes the flags, chooses
# which get one of the map screen's icons (STAMPS_ICONS) when there are more stamps than those, and says
# how many may be placed: for whether the map screen may place one more, and for the stamp window's two numbers.
def _stamps_load(gen, a):
    assert _word(gen, a) == 0xb946d268, hex(_word(gen, a))  # ldr w8, [x19, #0x6d0]
    return ('{ extern void rt_stamps_load(Cpu *, uint64_t); rt_stamps_load(c, c->x[19]); c->x[8] = LD32(c->x[19] + 0x6d0); }'
            f'  /* {a:#x}: ldr w8, [x19, #0x6d0] (map: before the save\'s markers are read) */')


def _stamps_loaded(gen, a):
    assert _word(gen, a) == 0xa9444ff4, hex(_word(gen, a))  # ldp x20, x19, [sp, #0x40]
    return ('{ extern void rt_stamps_loaded(Cpu *, uint64_t); rt_stamps_loaded(c, c->x[19]); '
            'c->x[20] = LD64(c->sp + 0x40); c->x[19] = LD64(c->sp + 0x48); }'
            f'  /* {a:#x}: ldp x20, x19, [sp, #0x40] (map: the save\'s markers are read) */')


def _stamps_store(gen, a):
    assert _word(gen, a) == _sub_sp(0x40), hex(_word(gen, a))
    return ('{ extern void rt_stamps_store(uint64_t); rt_stamps_store(c->x[0]); c->sp -= 0x40; }'
            f'  /* {a:#x}: sub sp, sp, #0x40 (map: its markers go to the save\'s flags) */')


def _stamps_free(gen, a):
    assert _word(gen, a) == 0xa9bd7bfd, hex(_word(gen, a))  # stp x29, x30, [sp, #-0x30]!
    return ('{ extern void rt_stamps_free(uint64_t); rt_stamps_free(c->x[0]); '
            'c->sp -= 0x30; ST64(c->sp, c->x[29]); ST64(c->sp + 8, c->x[30]); }'
            f'  /* {a:#x}: stp x29, x30, [sp, #-0x30]! (map: its markers go away) */')


STAMPS_ICONS = 3000  # (runtime/map_stamps.h)


def _stamps_icons(gen, a):
    assert _word(gen, a) == 0xd2800c88, hex(_word(gen, a))  # mov x8, #100
    return f'c->x[8] = {STAMPS_ICONS};  /* {a:#x}: mov x8, #100 (map: icons made for the stamps) */'


def _stamps_view(gen, a):
    assert _word(gen, a) == 0xf9431515, hex(_word(gen, a))  # ldr x21, [x8, #0x628]
    return ('{ extern void rt_stamps_view(Cpu *, uint64_t); uint64_t map = c->x[8]; rt_stamps_view(c, map); '
            'c->x[21] = LD64(map + 0x628); }'
            f'  /* {a:#x}: ldr x21, [x8, #0x628] (map screen: the stamps that have no icon yet) */')


def _stamp_next(gen, a):
    assert _word(gen, a) == 0xf9432809, hex(_word(gen, a))  # ldr x9, [x0, #0x650]
    return ('{ extern uint64_t rt_stamp_next(uint64_t); c->x[9] = rt_stamp_next(c->x[0]); }'
            f'  /* {a:#x}: ldr x9, [x0, #0x650] (map: the next stamp, if one may be placed) */')


def _stamps_left(gen, a):
    assert _word(gen, a) == 0x4b090100, hex(_word(gen, a))  # sub w0, w8, w9
    return ('{ extern uint32_t rt_stamps_left(uint32_t); '
            'c->x[0] = rt_stamps_left((uint32_t)c->x[9]); }'
            f'  /* {a:#x}: sub w0, w8, w9 (map: stamps left) */')


def _stamps_max(gen, a):
    assert _word(gen, a) == 0xb9461400, hex(_word(gen, a))  # ldr w0, [x0, #0x614]
    return ('{ extern uint32_t rt_stamps_max(uint32_t); c->x[0] = rt_stamps_max(LD32(c->x[0] + 0x614)); }'
            f'  /* {a:#x}: ldr w0, [x0, #0x614] (map: stamps at most) */')


# The stamp window writes how many stamps there can be once, when it is made, and how many are left while it is up.
# The second first writes the first again when the option moved the limit since.
def _stamps_text(gen, a):
    assert _word(gen, a) == _sub_sp(0x70), hex(_word(gen, a))
    fn = _fn(gen, 'stamps_text_max')
    return (f'{{ extern int rt_stamps_max_moved(void); extern void {fn}(Cpu *); if (rt_stamps_max_moved()) {{ '
            f'uint64_t self = c->x[0]; {fn}(c); c->x[0] = self; }} c->sp -= 0x70; }}'
            f'  /* {a:#x}: sub sp, sp, #0x70 (map: the stamp window\'s numbers) */')


# The map's completion rate (tools/game_sites.py map_clear_rate; runtime/assists.c rt_map_clear_rate): the map screen
# asks the game whether the save has the GameClear flag (1.9.0 0x7000d36aa0) and hides its rate block when the answer is
# no. With the option on the answer is 1, so the rate shows before the game is cleared.
def _map_clear_rate(gen, a):
    w = _word(gen, a)
    assert w >> 26 == 0x25, hex(w)  # bl isGameClear
    target = a + sext(w & 0x3ffffff, 26) * 4
    fn = f'f_{target:x}'
    return ('{ extern int rt_map_clear_rate(void); if (rt_map_clear_rate()) c->x[0] = 1; '
            f'else {{ extern void {fn}(Cpu *); c->x[30] = {a + 4:#x}ull; {fn}(c); }} }}'
            f'  /* {a:#x}: bl {target:#x} (map: is the game cleared) */')


# Gameplay > Keep crouch after camera (runtime/camera_stealth.c): when Link enters the Camera rune (`カメラ`), the
# normal camera action clears his crouch bit and leaves him standing (`待機`) on exit. Record his crouch bit before
# entering, route normal Camera exits back to crouch idle (`しゃがみ待機`) when enabled, and clear pending state on
# Camera::leave() so non-normal exits (damage, demos, climbing, water) never leave stale state behind.
def _adrp_add_cstr(gen, a):
    w0, w1 = _word(gen, a), _word(gen, a + 4)
    assert (w0 & 0x9f000000) == 0x90000000, hex(w0)
    assert (w1 & 0xffc00000) == 0x91000000 and ((w1 >> 5) & 31) == (w0 & 31), (hex(w0), hex(w1))
    va = adrp_page(w0, a) + ((w1 >> 10) & 0xfff)
    off = va - gen.base
    end = gen.nso.image.index(0, off)
    return bytes(gen.nso.image[off:end]).decode('utf-8')


def _camera_enter_start(gen, a):
    assert _word(gen, a) == 0xf9400668, hex(_word(gen, a))  # ldr x8, [x19, #8]
    assert _adrp_add_cstr(gen, a + 4) == 'カメラ'
    return ('{ extern void rt_camera_stealth_enter(uint64_t, int); uint64_t p = LD64(c->x[19] + 8); '
            'rt_camera_stealth_enter(p, p ? (int)((LD32(p + 0xcec) >> 2) & 1u) : 0); c->x[8] = p; }'
            f'  /* {a:#x}: ldr x8, [x19, #8] (Camera entry: record crouch bit) */')


def _camera_exit_finished(gen, a):
    w = _word(gen, a)
    assert (w & 0xfff8001f) == 0x37000000, hex(w)  # tbnz w0, #0, stand
    assert _adrp_add_cstr(gen, a - 28) == 'カメラ'
    stand = gen.lift(a).target
    squat = gen.sites['camera_squat_idle']
    assert _adrp_add_cstr(gen, stand) == '待機'
    assert _adrp_add_cstr(gen, squat) == 'しゃがみ待機'
    return (f'{{ extern int rt_camera_stealth_exit(uint64_t); if (c->x[0] & 1) {{ '
            f'if (rt_camera_stealth_exit(LD64(c->x[19] + 8))) {{ goto L_{squat:x}; }} '
            f'goto L_{stand:x}; }} }}'
            f'  /* {a:#x}: tbnz w0, #0, {stand:#x} (Camera finished: restore crouch idle) */')


def _camera_exit_active(gen, a):
    w = _word(gen, a)
    assert (w & 0xfc000000) == 0x14000000, hex(w)  # b stand
    stand = gen.lift(a).target
    squat = gen.sites['camera_squat_idle']
    assert _adrp_add_cstr(gen, stand) == '待機'
    assert _adrp_add_cstr(gen, squat) == 'しゃがみ待機'
    return (f'{{ extern int rt_camera_stealth_exit(uint64_t); '
            f'if (rt_camera_stealth_exit(LD64(c->x[19] + 8))) {{ goto L_{squat:x}; }} '
            f'goto L_{stand:x}; }}'
            f'  /* {a:#x}: b {stand:#x} (Camera active exit: restore crouch idle) */')


def _camera_leave(gen, a):
    assert _word(gen, a) == 0xf9400100, hex(_word(gen, a))  # ldr x0, [x8]
    return ('{ extern void rt_camera_stealth_leave(void); rt_camera_stealth_leave(); c->x[0] = LD64(c->x[8]); }'
            f'  /* {a:#x}: ldr x0, [x8] (Camera::leave: clear pending crouch state) */')


def _arabic_reader(gen, a):
    assert _word(gen, a) == 0xf9400009
    return ('{ extern int rt_arabic_reader(Cpu *); if (rt_arabic_reader(c)) return; '
            'c->x[9] = LD64(c->x[0]); }')


def _arabic_layouter(gen, a):
    # The glyph-array path bypasses the character reader. Use the writer path for Arabic panes.
    assert _word(gen, a) == 0xf900b2c8
    return '{ extern int language_arabic(void); ST64(c->x[22] + 0x160, language_arabic() ? 0 : c->x[8]); }'


# The armor popup has a native three-row layout for other items. On armor its
# middle row becomes Equip Set. Keep the usual Equip/Remove and Cancel answers.
def _equip_set_open(gen, a):
    assert _word(gen, a) == 0xd63f0100  # blr x8
    return ('{ extern void rt_equip_set_open(Cpu *, uint64_t); extern void rt_equip_set_enable(Cpu *); '
            'rt_equip_set_open(c, c->x[19]); '
            f'c->pc = c->x[8]; c->x[30] = {a + 4:#x}ull; rt_dispatch(c); rt_equip_set_enable(c); }}')


def _equip_set_layout(gen, a):
    assert _word(gen, a) == 0x5400022c  # b.gt to two-row layout
    target = gen.lift(a).target
    return ('{ extern int rt_equip_set_menu(uint64_t); '
            f'if (COND_GT(c) && !rt_equip_set_menu(c->x[19])) goto L_{target:x}; }}')


def _equip_set_text(gen, a):
    w = _word(gen, a)
    assert w in (0x9400b0a6, 0x9400af1e)
    dest = gen.lift(a).target
    return (f'{{ extern void f_{dest:x}(Cpu *); extern int rt_equip_set_menu(uint64_t); '
            'extern void rt_equip_set_text(uint64_t); '
            'if (rt_equip_set_menu(c->x[19])) rt_equip_set_text(c->x[2]); '
            f'c->x[30] = {a + 4:#x}ull; f_{dest:x}(c); }}')


def _equip_set_choose(gen, a):
    assert _word(gen, a) == 0xb9404688  # ldr w8, [x20, #0x44]
    return ('{ extern void rt_equip_set_choose(uint64_t, uint32_t); '
            'c->x[8] = LD32(c->x[20] + 0x44); rt_equip_set_choose(c->x[19], c->x[8]); }')


def _equip_set_answer(gen, a):
    assert _word(gen, a) == 0x9400627c
    dest = gen.lift(a).target
    return (f'{{ extern void f_{dest:x}(Cpu *); extern void rt_equip_set_answer(Cpu *, uint64_t); '
            f'c->x[30] = {a + 4:#x}ull; f_{dest:x}(c); rt_equip_set_answer(c, c->x[19]); }}')


# A save that never ends (#1899). The save manager's state goes from step to step on the game thread, and three of its
# steps start work on the save thread and wait for it: they start the work first and store the "waiting" state after
# that (1.9.0 0x7000d4bcf0, 0x7000d4bff0, 0x7000d4bc24). The save thread's completion callback acts on that state. When
# the system takes the processor from the game thread between the two, which a PC with four cores or fewer does, the
# work ends first: its callback finds no one waiting and sets "idle", and the late store then waits for a callback that
# has already run. "Saving" stays on the screen and no save starts again. The state is stored before the work starts,
# as the game itself does in its other saves (1.9.0 0x7000d4f9d8).
def _save_wait(state, word, op):
    def patch(gen, a):
        assert _word(gen, a) == word, hex(_word(gen, a))
        return ('{ ST32(c->x[19] + 0x3c, %d); %s }  /* %#x: the save manager waits from here */' % (state, op, a))
    return patch


def _save_wait_late(gen, a):
    assert _word(gen, a) == 0xb9003e68, hex(_word(gen, a))  # str w8, [x19, #0x3c]
    return '{ }  /* %#x: str w8, [x19, #0x3c] (stored before the work started) */' % a


PATCHES = {
    'arabic_reader': _arabic_reader,
    'arabic_layouter': _arabic_layouter,
    'arabic_print': lambda g, a: _replace_call(g, a, 0x94000030, 'rt_arabic_print'),
    'arabic_lines': lambda g, a: _replace_call(g, a, 0x9400000e, 'rt_arabic_print'),
    'arabic_glyph': lambda g, a: _replace_call(g, a, 0x94000451, 'rt_arabic_glyph'),
    'arabic_begin': lambda g, a: _replace_call(g, a, 0x97ffb9d0, 'rt_arabic_begin'),
    'arabic_end': lambda g, a: _replace_call(g, a, 0x97ffb9ab, 'rt_arabic_end'),
    'silent_link': _silent_link,
    'enemy_hp_numbers': _enemy_hp_numbers,
    'hero_soul_wind': _hero_soul_wind,
    'hero_soul_electric': _hero_soul_electric,
    'hero_soul_fire': _hero_soul_fire,
    'hero_soul_water': _hero_soul_water,
    'rune_no_cd_bomb': _rune_no_cd_bomb,
    'rune_no_cd_stasis': _rune_no_cd_stasis,
    'cook_great_success': _cook_great_success,
    'enemy_regen': _enemy_regen,
    'blss_step_ray': _blss,
    'ui_layout_draw': _ui_layout_draw,
    'ui_layout_pane': _ui_layout_pane,
    'replace_tick_call': _replace_tick_call,
    'replace_fill_call': _replace_fill_call,
    'replace_full_info_call': _replace_full_info_call,
    'replace_popup': _replace_popup,
    'replace_item_popup': _replace_item_popup,
    'replace_receive': _replace_receive,
    'replace_target_gate': _replace_target,
    'event_flow': _event_flow,
    'replace_card_close_gate': _replace_card_close,
    'replace_card_action': _replace_card_action,
    'replace_pane_draw': _replace_pane,
    'replace_anim_advance': _replace_anim,
    'replace_query': _replace_query,
    'replace_query_return': _replace_query_return,
    'replace_chest_update': _replace_chest,
    'replace_chest_return': _replace_chest_return,
    'replace_toast_update': _replace_toast,
    'replace_toast_return': _replace_toast_exit,
    'replace_toast_tail_a': _replace_toast_exit,
    'replace_toast_tail_b': _replace_toast_exit,
    'replace_ui_draw': _replace_ui_draw,
    'quick_drop_tick': _quick_drop_tick,
    'quick_drop_actor_call': _quick_drop_actor_call,
    'quick_sort_enter': _quick_sort_enter,
    'quick_sort_menu': _quick_sort_menu,
    'lookat_update': _lookat_update,
    'aim_angles': _aim_angles(20),
    'aim_offset': _aim_offset,
    'finder_angles': _aim_angles(19),
    'finder_offset': _aim_offset,
    'pc_map_focus': _pc_map_focus(False),
    'pc_map_focus_target': _pc_map_focus(True),
    'pc_map_focus_now': _pc_map_focus(True),
    'pc_button_group': _pc_button_group,
    'pc_cursor_manager': _pc_cursor_manager,
    'gyro_scene_actor': _gyro_scene_actor,
    'pause_options_update': _pause_option_state,
    'opt_two_redraw': _opt_two_redraw,
    'opt_two_select': _opt_two_callback(0),
    'opt_two_state': _opt_two_callback(1),
    'opt_two_decide': _opt_two_callback(2),
    'opt_two_after': _opt_two_callback(3),
    'opt_two_row_state': _opt_two_row_state,
    'opt_two_update_control': _opt_two_control(False),
    'opt_two_initial_control': _opt_two_control(True),
    'opt_two_left': _opt_two_horizontal,
    'opt_two_right': _opt_two_horizontal,
    'opt_create_rows': _opt_rows,
    'opt_row_init_flag_type': _opt_flag_type,
    'opt_read': _opt_read,
    'opt_store': _opt_store,
    'opt_reset': _opt_reset,
    'opt_msg_call': _opt_msg,
    'opt_decide': _opt_decide,
    'opt_update': _opt_tick,
    'opt_back_call': _opt_back,
    'dialogue_fast_tick': _dialogue_fast_tick,
    'dialogue_reveal': _dialogue_reveal,
    'equip_set_open': _equip_set_open,
    'equip_set_layout_equip': _equip_set_layout,
    'equip_set_layout_remove': _equip_set_layout,
    'equip_set_text_equip': _equip_set_text,
    'equip_set_text_remove': _equip_set_text,
    'equip_set_choose': _equip_set_choose,
    'equip_set_answer': _equip_set_answer,
    'dialog_texts': _dialog_texts,
    'dialog_back': _dialog_back,
    'title_update': _title_tick,
    'title_button': _title_event,
    'pause_button': _pause_button,
    'sensor_plus_get': _sensor_plus_get,
    'sensor_compendium_get': _sensor_plus_get,
    'korok_radar_begin': _korok_radar_begin,
    'korok_panel_focus': _korok_panel_focus,
    'korok_picker_tick': _korok_picker_tick,
    'korok_picker_open': _korok_picker_open,
    'korok_guides': _korok_guides,
    'korok_radar_update': _korok_radar_update,
    'korok_search_npc': _korok_search_found,
    'korok_search_linked': _korok_search_found,
    'native_history_tick': _native_history_tick,
    'native_history_open': _native_history_open,
    'native_history_pick': _native_history_pick,
    'native_history_accept': _native_history_accept,
    'history_pause_poll': _history_confirm(False),
    'history_title_update': _history_confirm(True),
    'pause_upgrade_offer': _pause_upgrade(0x280, 1),
    'pause_upgrade_owned': _pause_upgrade(0x281, 0),
    'pause_upgrade_text': _pause_upgrade_text,
    'msg_find': _msg_find,
    'msg_lookup': _title_msg,
    'frame_wait': _frame_wait,
    'title_version_text_a': _title_version_text(20, 0xf9408682),
    'title_version_text_b': _title_version_text(21, 0xf94086a2),
    'yaz0_stream': _yaz0_stream,
    'yaz0_stream_ret': _yaz0_stream_ret,
    'vfr_ratio': _vfr_ratio,
    'gui_speed': _gui_speed,
    'quick_menu_capture_alpha': _quick_menu_capture_alpha,
    'day_cycle_time_only': _day_cycle_step,
    'day_cycle_normal': _day_cycle_step,
    'weather_forecast': _weather_forecast,
    'weather_forecast_refresh': _weather_forecast_refresh,
    'weather_forecast_publish': _weather_forecast_publish,
    'weather_hud_refresh': _weather_hud_refresh,
    'wind_cloth': _wind_cloth,
    'wind_look': _wind_look,
    'wind_look_low': _wind_look,
    'wind_look_high': _wind_look,
    'arrow_fall_gravity': _arrow_gravity,
    'arrow_falls': _arrow_falls,
    'glide_overspeed_dec_181c': _glide_overspeed_dec,
    'glide_overspeed_dec_1824': _glide_overspeed_dec,
    'glide_overspeed_add_181c': _glide_overspeed_add,
    'glide_overspeed_add_1824': _glide_overspeed_add,
    'surf_contact': _surf_contact,
    'surf_boost_remove': _surf_boost_remove,
    'surf_jump_request': _surf_jump_request,
    'stale_actor_helper': _stale_actor_helper,
    'stale_actor_helper2': _stale_actor_helper,
    'stale_actor_kind': _stale_actor_kind,
    'stale_actor_target': _stale_actor_target,
    'stale_actor_flag': _stale_actor_flag,
    'stale_actor_flag2': _stale_actor_flag,
    'stale_actor_flag3': _stale_actor_flag,
    'stale_actor_flag4': _stale_actor_flag,
    'stale_actor_ai_msg': _stale_actor_ai_msg,
    'stale_actor_aimed': _stale_actor_aimed,
    'stale_actor_last': _stale_actor_last,
    'phys_solver_steps': _solver_steps,
    'kf_angle': _kf_angle,
    'demo_move_arrive': _demo_move_arrive,
    'as_trigger_wait': _as_trigger_wait,
    'as_mark': _as_mark,
    'climb_grip_still': _climb_grip_still,
    'water_check_gap': _water_check_gap,
    'rail_point_radius': _rail_point_radius,
    'phys_tick': _phys_tick,
    'phys_tick_mt': _phys_tick,
    'phys_motion_tick': _phys_motion_tick,
    'phys_motion_tick_c': _phys_motion_tick,
    'snd_frame_floor': _snd_frame_floor,
    'snd_fade_frames': _snd_fade_frames,
    'fx_shader_step': _fx_shader_step,
    'persp_matrix': _persp_matrix,
    'persp_matrix_offset': _persp_matrix_offset,
    'persp_unproject_y': _persp_unproject_y,
    'persp_unproject_x': _persp_unproject_x,
    'persp_own_begin': _persp_own(1),
    'persp_own_end': _persp_own(0),
    'proj_update': _proj_update,
    'frustum_lr0': _frustum_load(0x2d550001, (1, 0), 'lr'),
    'frustum_lr1': _frustum_load(0x2d550c02, (2, 3), 'lr'),
    'frustum_tb0': _frustum_load(0x2d540800, (0, 2), 'tb'),
    'frustum_tb1': _frustum_load(0x2d540c02, (2, 3), 'tb'),
    'tp_gate': _tp_gate,
    'cam_stick': _cam_stick,
    'cam_stick_end': _cam_stick_end,
    'cam_pitch_chase': _cam_pitch,
    'cam_pitch_surf': _cam_pitch,
    'cam_pitch_wakeboard': _cam_pitch,
    'cam_pitch_aim': _cam_pitch_aim,
    'cam_pitch_item': _cam_pitch_aim,
    'cam_reverse_x': _cam_reverse(0),
    'cam_reverse_y': _cam_reverse(1),
    'traverse_scale': _traverse_scale,
    'traverse_scale_default': _traverse_scale_default,
    'traverse_entry': _traverse_entry,
    'placement_pool_take': _placement_pool_take,
    'placement_list_a': _placement_cap(0x52820001, 1, 0x1000),          # mov w1, #0x1000
    'placement_list_b': _placement_cap(0x52820001, 1, 0x1000),          # mov w1, #0x1000
    'placement_list_made': _placement_cap(0x5280bb9a, 26, 0x5dc),       # mov w26, #0x5dc
    'placement_mass_units': _placement_cap(0xd281a908, 8, 0xd48),       # mov x8, #0xd48 (a movk adds the type count)
    'placement_mass_heap': _placement_cap(0x52a02808, 8, 0x1400000),    # mov w8, #0x1400000
    'placement_pool_size': _placement_pool_size,
    'placement_list_add': _placement_list_add,
    'placement_unit': _placement_unit,
    'placement_cells': _placement_cells,
    'pouch_item_get_one': _pouch_item_get_one,
    'grass_range': _grass_range,
    'grass_cut': _grass_cut,
    'grass_fade_blades': _grass_fade(27, 0x240),
    'grass_fade_quads': _grass_fade(24, 0x4),
    'grass_blade_slots': _grass_blade_slots,
    'grass_blade_cap_a': _grass_blade_cap,
    'grass_blade_cap_b': _grass_blade_cap,
    'grass_blade_cap_c': _grass_blade_cap_swap,
    'grass_blade_cap_c_max': _grass_blade_cap_max,
    'grass_blade_lateral_near': _grass_blade_lateral,
    'grass_blade_lateral_far': _grass_blade_lateral,
    'tree_ranges': _tree_ranges,
    'tree_start': _tree_start,
    'tree_margin': _tree_margin,
    'game_heap_size': _game_heap_size,
    'game_root_heap_size': _game_root_heap_size,
    'game_fixed_heap_size': _game_heap_grow(0x52a2ec00, 0, 0x17600000, 'rt_game_fixed_heap'),   # mov w0, #0x17600000
    'game_texarc_heap_size': _game_heap_grow(0x52a18000, 0, 0xc000000),   # mov w0, #0xc000000
    'game_texture_pool': _game_heap_grow(0x52a3e809, 9, 0x1f400000, 'rt_game_texture_pool'),    # mov w9, #0x1f400000
    'game_texture_pool_b': _game_heap_grow(0x52a3200b, 11, 0x19000000, 'rt_game_texture_pool'),  # mov w11, #0x19000000
    'game_resource_s': _game_resource_heap(0xb940ce88, 0xcc, 0),   # ldr w8, [x20, #0xcc]
    'game_resource_l': _game_resource_heap(0xb940ca88, 0xc8, 1),   # ldr w8, [x20, #0xc8]
    'game_starter_pack': _game_starter_pack,
    'game_starter_pack_title': _game_starter_pack_title,
    'game_save_buffer': _game_save_buffer,
    'game_shrine_buffer': _game_shrine_buffer,
    'game_shrine_heap': _game_shrine_heap,
    'texture_retry': _texture_retry,
    'malice_draw': _malice_draw,
    'game_ui_heap': _game_heap_pick(0x52a03800, 0, 0x1c00000, 0x3600000),        # mov w0, #0x1c00000
    'game_ui_heap_b': _game_heap_pick(0x52a03600, 0, 0x1b00000, 0x3600000),      # mov w0, #0x1b00000
    'game_havok_heap': _game_heap_pick(0x52a05a03, 3, 0x2d00000, 0x3780000),     # mov w3, #0x2d00000
    'game_physics_system': _game_heap_pick(0x72a00040, 0, 0x24000, 0x28000),     # movk w0, #2, lsl #16 (0x24000)
    'game_physics_temp': _game_heap_pick(0x52a000c0, 0, 0x60000, 0x90000),       # mov w0, #0x60000
    'game_physics_temp_low': _game_heap_pick(0x52a00060, 0, 0x30000, 0x40000),   # mov w0, #0x30000
    'game_gamedata_work': _game_heap_pick(0x52a00800, 0, 0x400000, 0xc00000),    # mov w0, #0x400000
    'game_gamedata_heap': _game_heap_pick(0x52a01e00, 0, 0xf00000, 0x1280000),   # mov w0, #0xf00000
    'game_save_area': _game_heap_pick(0x52a00a00, 0, 0x500000, 0x780000),        # mov w0, #0x500000
    'mat_texture_get': _mat_texture_get,
    'mat_texture_override': _mat_texture_override,
    'menu_wrap': _menu_wrap,
    'act_hold': _act_query(0),
    'act_trig': _act_query(1),
    'pouch_remove_arrows': _remove_arrows,
    'amiibo_new_day': _amiibo_new_day,
    'amiibo_touched': _amiibo_touched,
    'no_wear_store': _no_wear,
    'no_wear_hit': _no_wear_hit,
    'link_life_store': _link_life,
    'link_life_tick': _link_life,
    'stamina_store': _stamina,
    'just_avoid_time_side_step': _just_avoid_time,
    'just_avoid_time_back_jump': _just_avoid_time,
    'guard_just_enter': _guard_just_begin,
    'guard_just_calc': _guard_just_tick,
    'guard_just_window': _guard_just_window,
    'guard_just_read': _guard_just_read,
    'pouch_item_get': _pouch_item_get,
    'load_steps_call': _load_steps_call,
    'sprint_cost': _sprint_cost,
    'sprint_press_cost': _sprint_cost,
    'bow_slow_cost': _bow_slow_cost,
    'battle_info_field': _battle_info(0),
    'battle_info_b': _battle_info(1),
    'battle_info_c': _battle_info(2),
    'horse_crash': _horse_crash,
    'horse_stop_check': _horse_stop_check,
    'camera_enter_start': _camera_enter_start,
    'camera_exit_finished': _camera_exit_finished,
    'camera_exit_active': _camera_exit_active,
    'camera_leave': _camera_leave,
    'cycle_wheels': _cycle_wheels,
    'cycle_sunk': _cycle_sunk,
    'cycle_wheel_front': _cycle_wheel_bone(0),
    'cycle_wheel_rear': _cycle_wheel_bone(1),
    'horse_ride': _horse_ride,
    'horse_stick_scale': _horse_stick_scale,
    'horse_play_rate': _horse_play_rate,
    'arrow_stack_full': _arrow_stack_full,
    'pouch_room': _pouch_room,
    'pouch_load_item': _pouch_load_item,
    'bullet_time_ok': _bullet_time_ok,
    'demo_skip_state': _demo_skip_state,
    'rain_slip': _rain_slip,
    'horse_warp': _horse_warp,
    'enemy_float_param': _enemy_float_param,
    'enemy_lost_range': _enemy_lost_range,
    'cryonis_break': _cryonis_break,
    'link_speed_run': _link_speed(0),
    'link_speed_swim': _link_speed(1),
    'link_speed_climb': _link_speed(2),
    'armor_resist_heat': _armor_resist(0),
    'armor_resist_cold': _armor_resist(1),
    'armor_resist_fire': _armor_resist(2),
    'armor_resist_ice': _armor_resist(3),
    'armor_resist_shock': _armor_resist(4),
    'armor_resist_lightning': _armor_resist(5),
    'armor_fire_set': _armor_fire_set,
    'item_tick': _item_tick,
    'save_wait_end': _save_wait(0xd, 0xaa1303e0, 'c->x[0] = c->x[19];'),  # mov x0, x19
    'save_wait_end_late': _save_wait_late,
    'save_wait_auto': _save_wait(0xb, 0xaa1403e0, 'c->x[0] = c->x[20];'),  # mov x0, x20
    'save_wait_auto_late': _save_wait_late,
    'save_wait_manual': _save_wait(2, 0x7976d268, 'c->x[8] = LD16(c->x[19] + 0x1b68);'),  # ldrh w8, [x19, #0x1b68]
    'save_wait_manual_late': _save_wait_late,
    'place_count_read': _place_count_read,
    'place_travel': _place_travel,
    'place_icon': _place_icon,
    'map_clear_rate': _map_clear_rate,
    'stamps_load': _stamps_load,
    'stamps_loaded': _stamps_loaded,
    'stamps_store': _stamps_store,
    'stamps_free': _stamps_free,
    'stamps_icons': _stamps_icons,
    'stamps_view': _stamps_view,
    'stamp_next': _stamp_next,
    'stamps_left': _stamps_left,
    'stamps_max': _stamps_max,
    'stamps_text': _stamps_text,
    'cjk_font_size': _cjk_font_size,
    'cjk_font_bin': _cjk_font_bin,
    'cjk_font_quad': _cjk_font_quad,
    'cjk_font_evict_width': _cjk_font_evict_width,
    'cjk_font_evict_prev': _cjk_font_evict_prev,
    'cjk_font_evict_tail': _cjk_font_evict_tail,
}


# Two features patch the same two instructions: the quick replacement (runtime/quick_replace.c) and the UI layouts
# (runtime/ui_layout.c), at the pane draw's entry and at the layout draw thunk. With one patch per address the later
# one in PATCHES had silently replaced the other since 2026-11-12, so the layouts never ran. At a shared address both
# run, in one patch; any other two sites at one address stop the generator.
def _pane_chain(gen, a):
    assert _word(gen, a) == 0x39416008, hex(_word(gen, a))  # ldrb w8, [x0, #0x58]
    fn = _fn(gen, 'ui_layout_pane')
    return (f'{{ extern void {fn}(Cpu *); extern _Bool rt_quick_replace_pane(Cpu *); '
            f'extern _Bool rt_ui_layout_pane_draw(Cpu *, void (*)(Cpu *)); '
            f'if (rt_quick_replace_pane(c) || rt_ui_layout_pane_draw(c, {fn})) return; '
            'c->x[8] = LD8(c->x[0] + 0x58); }')


def _ui_draw_chain(gen, a):
    assert gen.sites['ui_layout_native'] == gen.sites['replace_ui_draw_native']
    _ui_layout_draw(gen, a)  # (its checks: the thunk's branch and the native body's gates)
    fn = _fn(gen, 'ui_layout_native')
    return (f'{{ extern void {fn}(Cpu *); extern void rt_ui_draw_chain(Cpu *, void (*)(Cpu *)); '
            f'rt_ui_draw_chain(c, {fn}); return; }}')


SHARED = {
    frozenset(('ui_layout_pane', 'replace_pane_draw')): _pane_chain,
    frozenset(('ui_layout_draw', 'replace_ui_draw')): _ui_draw_chain,
}


def table(sites):
    """address -> patch, for the main module whose sites these are (tools/game_sites.py; an optional site it lacks
    has no patch). Sites at one address take their SHARED patch; any other two stop the generator."""
    by_addr = {}
    for name in PATCHES:
        if name in sites:
            by_addr.setdefault(sites[name], []).append(name)
    out = {}
    for addr, names in by_addr.items():
        if len(names) == 1:
            out[addr] = PATCHES[names[0]]
        elif frozenset(names) in SHARED:
            out[addr] = SHARED[frozenset(names)]
        else:
            raise AssertionError('sites %s share %#x: give them a SHARED patch' % (', '.join(names), addr))
    return out
