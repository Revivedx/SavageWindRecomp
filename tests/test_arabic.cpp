// Standalone synthetic writer. No guest code or game files.
#include <cassert>
#include "../runtime/arabic.cpp"

static int enabled, passes, calls;
static float advance = 2;
extern "C" int language_arabic(void) { return enabled; }

static uint64_t noop(Cpu*, GFN_PARAMS) {
    ++calls;
    return 0;
}

static uint64_t glyph(Cpu* c, GFN_PARAMS) {
    Writer* w = (Writer*)a0_;
    CharAttr& a = w->buf->attrs[w->buf->count++];
    a.x = w->cursor_x;
    a.y = w->cursor_y;
    a.h = 1;
    a.color0 = (u32)c->x[25];
    w->cursor_x += advance;
    return 0;
}

static uint64_t print(Cpu* c, GFN_PARAMS) {
    ++passes;
    Writer* w = (Writer*)a0_;
    Reader r = {(const u16*)a1_};
    assert(a2_ == 5 && c->x[30] == 42);
    while (*r.p) {
        c->x[0] = (uintptr_t)&r;
        int handled = rt_arabic_reader(c);
        assert(handled);
        if (c->x[0] == '\n') {
            w->cursor_x = 0;
            ++w->cursor_y;
            continue;
        }
        c->x[25] = c->x[0];
        c->x[0] = a0_;
        ST64(c->sp + 0x80, (uintptr_t)r.p);
        rt_arabic_glyph(c, (GuestFn)glyph);
    }
    c->x[1] = c->x[2] = c->x[30] = 0;
    c->v[0] = 123;
    return 0;
}

// Compare a direct synthetic writer with the same calls through every inactive hook.
static bool hooked;
static uint64_t stock_print(Cpu* c, GFN_PARAMS) {
    Writer* w = (Writer*)a0_;
    Reader r = {(const u16*)a1_};
    u32 color = 0;
    while (*r.p) {
        c->x[0] = (uintptr_t)&r;
        if (hooked) {
            const u16* before = r.p;
            assert(!rt_arabic_reader(c));
            assert(r.p == before && c->x[0] == (uintptr_t)&r);
        }
        u16 unit = *r.p++;
        if (unit == 14) {  // synthetic colour tag with one UTF-16 argument
            color = r.p[3];
            r.p += 4;
        } else if (unit == '\n') {
            w->cursor_x = 0;
            ++w->cursor_y;
        } else {
            c->x[25] = unit;
            c->x[0] = a0_;
            if (hooked) rt_arabic_glyph(c, (GuestFn)glyph);
            else GUEST_CALL(glyph, c);
            w->buf->attrs[w->buf->count - 1].color1 = color;
        }
    }
    c->x[0] = a0_;
    return 0;
}

static void check_passthrough() {
    u16 text[] = {'P', 'l', 'a', 'y', ' ', 0xe001, '\n', 14, 0, 3, 2, 7,
                  'C', 'a', 'f', 0xe9, ' ', 0x65e5, 0x672c, ' ', '1', '2', 0};
    u16 original[sizeof text / sizeof *text];
    memcpy(original, text, sizeof text);
    CharAttr attrs[2][20] = {};
    for (int i = 0; i < 2; ++i) {
        hooked = i;
        Cpu c = {};
        DispBuf buf = {};
        buf.attrs = attrs[i];
        Writer w = {};
        w.buf = &buf;
        c.x[0] = (uintptr_t)&w;
        c.x[1] = (uintptr_t)text;
        calls = 0;
        if (hooked) {
            rt_arabic_begin(&c, (GuestFn)noop);
            rt_arabic_print(&c, (GuestFn)stock_print);
            rt_arabic_end(&c, (GuestFn)noop);
        } else {
            GUEST_CALL(noop, &c);
            GUEST_CALL(stock_print, &c);
            GUEST_CALL(noop, &c);
        }
        assert(calls == 2 && !logs && !memcmp(text, original, sizeof text));
        assert(buf.count == 16 && w.cursor_x == 20 && w.cursor_y == 1);
        assert(attrs[i][5].color0 == 0xe001 && attrs[i][6].color1 == 7);
    }
    assert(!memcmp(attrs[0], attrs[1], sizeof attrs[0]));
}

int main() {
    check_passthrough();
    calls = 0;
    Cpu c = {};
    assert(!rt_arabic_reader(&c));
    rt_arabic_print(&c, (GuestFn)noop);
    rt_arabic_glyph(&c, (GuestFn)noop);
    assert(calls == 2 && !logs);
    enabled = 1;
    // An RTL line with a digit run in mirrored brackets. The digits stay in reading order.
    u16 mixed[] = {0xfe8f, ' ', '(', '1', '2', ')'};
    float starts[] = {0, 1, 2, 3, 4, 5}, ends[] = {1, 2, 3, 4, 5, 6};
    ThreadLog* l = log_for(&c);
    rtl::LineScratch scratch = {l->types, l->levels, l->order, l->width, l->gap};
    assert(rtl::reorder_line(mixed, starts, ends, 6, 1, scratch, l->nx0, l->flip));
    assert(l->nx0[0] == 5 && l->nx0[3] == 1 && l->nx0[4] == 2);
    assert(l->flip[2] && l->flip[5] && !l->flip[3]);
    Cpu other = {};
    assert(log_for(&other) != l);
    u16 tagged[] = {0x628, 14, 1, 2, 2, 0, 0x628, 0};
    Reader r = {tagged};
    assert(read_char(l, &r) == 0xfe91);
    assert(read_char(l, &r) == 14);
    r.p += 4;
    assert(read_char(l, &r) == 0xfe90);
    // A tag cut short at the end of the text: nothing past the end is looked at, whatever length the tag gives.
    // Behind each text stands a letter that would join if it were.
    for (int cut = 1; cut <= 4; ++cut) {
        u16 t[] = {0x628, 14, 1, 2, 0xfffe, 0x628, 0x628, 0};
        const u16* end = t + 1 + cut;
        assert(!rtl::tag_units(t + 1, end) && !rtl::peek_next(t + 1, end));
        l->str = t;
        l->str_len = 1 + cut;
        Reader rt = {t};
        assert(read_char(l, &rt) == 0xfe8f && rt.p == t + 1);  // isolated
        assert(read_char(l, &rt) == 14 && rt.p == t + 2);
        l->str = nullptr;
    }
    {
        u16 t[] = {0x628, 14, 1, 2, 4, 0x628, 0x628, 0x628};  // two argument units, one of them past the end
        assert(!rtl::peek_next(t + 1, t + 6) && rtl::peek_next(t + 1, t + 8) == 0x628);
        u16 close[] = {15, 1, 2, 0x628};
        assert(!rtl::peek_next(close, close + 2) && rtl::peek_next(close, close + 4) == 0x628);
        assert(!rtl::peek_next(close, close + 3));             // whole tag, then the end
        u16 wild[] = {14, 1, 2, 0xfffe, 0};                    // the end not known: a length no tag has
        assert(!rtl::tag_units(wild, 0) && !rtl::peek_next(wild));
        u16 marks[] = {0x628, 0x64e, 0x628};                   // a mark is the last unit
        l->str = marks;
        l->str_len = 2;
        Reader rm = {marks};
        assert(read_char(l, &rm) == 0xfe8f && rm.p == marks + 2);
        l->str = nullptr;
    }
    u16 lam[] = {0x644, 0x64e, 0x627, '!', 0};
    r.p = lam;
    assert(read_char(l, &r) == 0xfefb && r.p == lam + 3);
    u16 text[] = {0x628, 0x628, ' ', 0x628, '!', 0};
    CharAttr attrs[8] = {};
    DispBuf buf = {};
    buf.attrs = attrs;
    alignas(16) u8 stack[256] = {};
    c.sp = (uintptr_t)stack;
    Writer w = {};
    w.buf = &buf;
    w.width_limit = kNoLimit;
    TextBox box = {};
    box.text = text;
    box.text_len = 5;
    box.width = 7;
    box.height = 3;
    box.flags2 = 1;
    box.disp = &buf;
    c.x[19] = (uintptr_t)&box;
    c.x[0] = (uintptr_t)&w;
    rt_arabic_begin(&c, (GuestFn)noop);
    c.x[1] = (uintptr_t)text;
    c.x[2] = 5;
    c.x[30] = 42;
    rt_arabic_print(&c, (GuestFn)print);
    assert(passes == 2 && buf.count == 4 && c.v[0] == 123);
    assert(attrs[0].x == 2 && attrs[1].x == 0 && attrs[2].y == 1);
    rt_arabic_end(&c, (GuestFn)noop);
    assert(attrs[0].x == 5 && attrs[1].x == 3 && attrs[2].x == 5);
    assert(attrs[0].color0 == 0xfe91 && attrs[1].color0 == 0xfe90);
    // NPC speech balloons fit their background to the measured line: one line,
    // reordered in place, never wrapped or moved to the pane edge.
    TextBox other_box = box;
    other_box.width = 174;
    other_box.height = 22;
    assert(is_npc_balloon(&other_box));
    other_box.flags2 = 0;
    assert(!is_npc_balloon(&other_box));
    other_box.width = 320;
    other_box.height = 250;
    assert(is_npc_balloon(&other_box));
    passes = 0;
    advance = 100;
    memset(attrs, 0, sizeof attrs);
    buf.count = 0;
    w = {};
    w.buf = &buf;
    w.width_limit = kNoLimit;
    box.width = 224;
    box.height = 22;
    c.x[0] = (uintptr_t)&w;
    rt_arabic_begin(&c, (GuestFn)noop);
    c.x[1] = (uintptr_t)text;
    c.x[2] = 5;
    c.x[30] = 42;
    rt_arabic_print(&c, (GuestFn)print);
    assert(passes == 1 && buf.count == 5);
    for (int i = 0; i < 5; ++i) assert(attrs[i].y == 0);
    float placed[5];
    for (int i = 0; i < 5; ++i) placed[i] = attrs[i].x;
    assert(placed[0] == 400 && placed[4] == 0);
    rt_arabic_end(&c, (GuestFn)noop);
    for (int i = 0; i < 5; ++i) assert(attrs[i].x == placed[i]);
    arabic_reset();
    assert(!logs);
}
