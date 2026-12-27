// Arabic shaping and bidi adapted from HeshamRTL by Hesham (7akeem0), its author.
// HeshamRTL itself is not under the MIT License. Its author licenses this adaptation
// (this file, arabic.cpp and their tests) to Savage Wind Recomp under the project's MIT License.
#pragma once

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
typedef int s32;

namespace rtl {

struct ShapeRow { u8 join; u16 iso, fin, ini, med; };
#include "arabic_tables.inc"

enum { kZwsp = 0x200B, kTatweel = 0x0640, kLam = 0x0644 };

// ---------------------------------------------------------------- joining

inline bool is_mark(u32 c) {
    return (c >= 0x064B && c <= 0x065F) || c == 0x0670 || (c >= 0x06D6 && c <= 0x06ED && c != 0x06DD && c != 0x06DE && c != 0x06E5 && c != 0x06E6 && c != 0x06E9);
}

inline const ShapeRow* row(u32 c) {
    if (c < 0x0620 || c >= 0x0700) return 0;
    const ShapeRow* r = &kShape[c - 0x0620];
    return r->iso ? r : 0;
}

// Joining type: 0 none, 1 right-joining, 2 dual-joining, 3 join-causing (tatweel).
inline int join_type(u32 c) {
    if (c == kTatweel) return 3;
    const ShapeRow* r = row(c);
    return r ? r->join : 0;
}

inline bool joins_to_next(u32 c) { int j = join_type(c); return j == 2 || j == 3; }
inline bool joins_to_prev(u32 c) { int j = join_type(c); return j != 0; }

// Lam-alef ligature forms for an alef variant; returns false for other letters.
// Constants only: a table of pointers would need load-time relocations.
inline bool lam_alef(u32 alef, u16* iso = 0, u16* fin = 0) {
    u16 a, b;
    switch (alef) {
    case 0x0622: a = 0xFEF5; b = 0xFEF6; break;
    case 0x0623: a = 0xFEF7; b = 0xFEF8; break;
    case 0x0625: a = 0xFEF9; b = 0xFEFA; break;
    case 0x0627: a = 0xFEFB; b = 0xFEFC; break;
    default: return false;
    }
    if (iso) *iso = a;
    if (fin) *fin = b;
    return true;
}

// Base letter for an already shaped presentation form (0 if none).
inline u32 unshape(u32 c) {
    if (c < 0xFB50 || c > 0xFEFC) return 0;
    int lo = 0, hi = (int)(sizeof(kUnshape) / sizeof(kUnshape[0])) - 1;
    while (lo <= hi) {
        int mid = (lo + hi) >> 1;
        if (kUnshape[mid][0] == c) return kUnshape[mid][1];
        if (kUnshape[mid][0] < c) lo = mid + 1; else hi = mid - 1;
    }
    return 0;
}

// Units of the MSBT tag at p (0x0E: group, type, argument bytes, arguments; 0x0F: group, type), 0 for one that is
// cut short: it goes past end or, where the end is not known (0), claims more arguments than any real tag has.
enum { kMaxTagUnits = 4 + 256 };
inline u32 tag_units(const u16* p, const u16* end) {
    u32 head = *p == 0x0E ? 4 : 3;
    if (end && (end < p || (u64)(end - p) < head)) return 0;
    u32 n = head == 4 ? 4u + (p[3] >> 1) : 3u;
    return end ? ((u64)(end - p) < n ? 0 : n) : (n > kMaxTagUnits ? 0 : n);
}

// Next visible character after p, skipping MSBT tags (0x0E ... / 0x0F ...)
// and transparent marks. Stops at 0, at control characters, at end (0: not known) and at a tag cut short.
inline u32 peek_next(const u16* p, const u16* end = 0) {
    for (int guard = 0; guard < 64; ++guard) {
        if (end && p >= end) return 0;
        u32 c = *p;
        if (c == 0x0E || c == 0x0F) {
            u32 n = tag_units(p, end);
            if (!n) return 0;
            p += n;
            continue;
        }
        if (is_mark(c)) { ++p; continue; }
        return c;
    }
    return 0;
}

// True when [from, to) holds only complete MSBT tags (so joining continues
// across them, e.g. a colour change inside a word).
inline bool only_tags(const u16* from, const u16* to) {
    if (from > to || to - from > 256) return false;
    while (from < to) {
        u32 n = *from == 0x0E || *from == 0x0F ? tag_units(from, to) : 0;
        if (!n) return false;
        from += n;
    }
    return from == to;
}

// Shaping state of one reader object (one pass over one string).
struct ReaderState {
    const void* key;      // reader object address
    const u16* next;      // pointer the reader will read next if the pass continues
    const u16* end;       // end of the string, 0 if not known
    u8 prev_joins;        // previous visible letter joins towards this one
    u8 skip_alef;         // the previous lam became a lam-alef ligature
    u8 pad[6];
};

// consume: the reader takes the alef of a lam-alef ligature and the harakat
// after a letter together with that letter (one glyph for several code
// units). For bitmap fonts without a zero-width glyph: U+200B would draw the
// font's alternate character, a space in BOTW's fonts.
// ligatures: lam-alef ligatures (Skyward Sword's fonts have none: lam and alef keep their joined forms).
struct ShapeOptions { u8 strip_marks; u8 consume; u8 ligatures; };

// Contextual form for c at p (p points at c itself).
inline u32 shape_at(ReaderState& st, const u16* p, u32 c, const ShapeOptions& opt) {
    if (u32 base = unshape(c)) c = base;  // tolerate pre-shaped input

    if (is_mark(c)) return opt.strip_marks ? kZwsp : c;  // transparent: state unchanged

    if (st.skip_alef && lam_alef(c)) {
        st.skip_alef = 0;
        st.prev_joins = 0;  // the ligature ends the joining run
        return kZwsp;       // engine skips U+200B: no glyph, no advance
    }
    st.skip_alef = 0;

    int jt = join_type(c);
    if (jt == 0) {                      // hamza: isolated form (the deco fonts only map PF-B)
        st.prev_joins = 0;
        const ShapeRow* r = row(c);
        return r ? r->iso : c;
    }
    if (jt == 3) { st.prev_joins = 1; return c; }  // tatweel keeps joining

    bool prev = st.prev_joins;
    u32 n = peek_next(p + 1, st.end);
    if (u32 b = unshape(n)) n = b;

    if (c == kLam && opt.ligatures) {
        u16 iso, fin;
        u32 a = n;
        if (opt.consume) {  // the ligature takes the alef only when nothing but marks lies between
            const u16* q = p + 1;
            while ((!st.end || q < st.end) && is_mark(*q)) ++q;
            a = st.end && q >= st.end ? 0 : *q;
            if (u32 b = unshape(a)) a = b;
        }
        if (lam_alef(a, &iso, &fin)) {
            st.skip_alef = 1;
            st.prev_joins = 0;
            return prev ? fin : iso;
        }
    }

    const ShapeRow* r = row(c);
    bool next = (jt == 2) && joins_to_prev(n);
    st.prev_joins = (jt == 2);
    if (prev && next) return r->med ? r->med : r->fin;
    if (prev) return r->fin ? r->fin : r->iso;
    if (next) return r->ini ? r->ini : r->iso;
    return r->iso;
}

inline bool is_lam_alef_form(u32 c) { return c >= 0xFEF5 && c <= 0xFEFC; }

// Code units the reader takes for the character at p whose drawn form is
// `form` (consume mode): the character, the harakat right after it and, for a
// lam-alef ligature, the alef with its harakat. 1 otherwise.
inline u32 consumed_units(ReaderState& st, const u16* p, u32 form, const ShapeOptions& opt) {
    if (!opt.consume || is_mark(*p)) return 1;
    const u16* end = st.end;
    const u16* q = p + 1;
    while ((!end || q < end) && is_mark(*q)) ++q;
    if (st.skip_alef && is_lam_alef_form(form) && (!end || q < end)) {
        u32 a = *q;
        if (u32 b = unshape(a)) a = b;
        if (lam_alef(a)) {
            ++q;
            while ((!end || q < end) && is_mark(*q)) ++q;
            st.skip_alef = 0;
        }
    }
    return (u32)(q - p);
}

// Shapes a whole UTF-16 string exactly like a sequential read through
// rtl_read_char (tags are copied and do not break joining). Same length.
inline void shape_string(const u16* s, u32 len, u16* out, const ShapeOptions& opt) {
    ReaderState st = {};
    st.end = s + len;
    u32 i = 0;
    while (i < len) {
        u32 c = s[i];
        if (c == 0x0E || c == 0x0F) {
            u32 n = c == 0x0E ? 4u + (i + 3 < len ? (u32)(s[i + 3] >> 1) : 0u) : 3u;
            for (u32 k = 0; k < n && i < len; ++k, ++i) out[i] = s[i];
            continue;
        }
        if (c < 0x0600 || (c > 0x06FF && c < 0xFB50) || c > 0xFEFC) {
            st.prev_joins = 0;
            st.skip_alef = 0;
            out[i] = (u16)c;
        } else {
            out[i] = (u16)shape_at(st, s + i, c, opt);
        }
        ++i;
    }
}

// ---------------------------------------------------------------- bidi

enum Bidi : u8 { L, R, AL, EN, ES, ET, AN, CS, NSM, BN, B, S, WS, ON };

inline Bidi bidi_class(u32 c) {
    if (c >= 'A' && c <= 'Z') return L;
    if (c >= 'a' && c <= 'z') return L;
    if (c >= '0' && c <= '9') return EN;
    if (c < 0x80) {
        switch (c) {
        case ' ': return WS;
        case '\t': case 0x0B: case 0x1F: return S;
        case '\n': case '\r': case 0x1C: case 0x1D: case 0x1E: return B;
        case '+': case '-': return ES;
        case '#': case '$': case '%': return ET;
        case ',': case '.': case '/': case ':': return CS;
        default: return c < 0x20 || c == 0x7F ? BN : ON;
        }
    }
    if (c == 0x00A0) return CS;
    if ((c >= 0x00A2 && c <= 0x00A5) || c == 0x00B0 || c == 0x00B1) return ET;
    if (c == 0x00AA || c == 0x00B5 || c == 0x00BA) return L;
    if (c >= 0x00C0 && c <= 0x024F && c != 0x00D7 && c != 0x00F7) return L;
    if (c >= 0x0370 && c <= 0x058F) return L;  // Greek, Cyrillic, Armenian
    if (c >= 0x0590 && c <= 0x05FF) return R;
    if (c >= 0x0600 && c <= 0x06FF) {
        if (c >= 0x0660 && c <= 0x0669) return AN;
        if (c == 0x066B || c == 0x066C) return AN;
        if (c >= 0x06F0 && c <= 0x06F9) return EN;
        if (c == 0x060C) return CS;
        if (c == 0x0609 || c == 0x060A || c == 0x066A) return ET;
        if (is_mark(c)) return NSM;
        return AL;
    }
    if (c >= 0x0750 && c <= 0x077F) return AL;
    if (c >= 0x08A0 && c <= 0x08FF) return AL;
    if (c >= 0x2000 && c <= 0x200A) return WS;
    if (c == 0x200B || c == 0x200C || c == 0x200D || (c >= 0x2060 && c <= 0x2064) || c == 0xFEFF) return BN;
    if (c == 0x200E) return L;
    if (c == 0x200F) return R;
    if (c == 0x2028 || c == 0x205F || c == 0x3000) return WS;
    if (c == 0x2029) return B;
    if (c >= 0x2030 && c <= 0x2034) return ET;
    if (c >= 0x20A0 && c <= 0x20CF) return ET;
    if (c == 0x2212) return ES;
    // CJK punctuation, e.g. the katakana middle dot BOTW uses as a list bullet
    if (c == 0x30A0 || c == 0x30FB || (c >= 0x3001 && c <= 0x3004) || (c >= 0x3008 && c <= 0x3020) ||
        c == 0x3030 || c == 0x3036 || c == 0x3037 || (c >= 0x303D && c <= 0x303F)) return ON;
    if (c >= 0x3040 && c <= 0x9FFF) return L;   // kana, CJK
    if (c >= 0xAC00 && c <= 0xD7A3) return L;   // Hangul
    if (c >= 0xE000 && c <= 0xF8FF) return L;   // game icons: adjacent icons keep their order
    if (c >= 0xFB1D && c <= 0xFB4F) return R;
    if (c >= 0xFB50 && c <= 0xFDFF) return AL;
    if (c >= 0xFE70 && c <= 0xFEFE) return AL;
    if (c >= 0xFF21 && c <= 0xFF3A) return L;
    if (c >= 0xFF41 && c <= 0xFF5A) return L;
    if (c >= 0xFF10 && c <= 0xFF19) return EN;
    return ON;
}

inline bool is_rtl_char(u32 c) { Bidi b = bidi_class(c); return b == R || b == AL; }

inline bool is_mirrored(u32 c) {
    switch (c) {
    case '(': case ')': case '[': case ']': case '{': case '}': case '<': case '>':
    case 0x00AB: case 0x00BB: case 0x2039: case 0x203A:
    case 0xFF08: case 0xFF09: case 0xFF3B: case 0xFF3D:
        return true;
    }
    return false;
}

// First strong direction in the codes, -1 if none: 0 LTR, 1 RTL.
inline int first_strong(const u16* codes, int n) {
    for (int i = 0; i < n; ++i) {
        Bidi b = bidi_class(codes[i]);
        if (b == L) return 0;
        if (b == R || b == AL) return 1;
    }
    return -1;
}

inline u32 closing_bracket(u32 c) {
    switch (c) {
    case '(': return ')';
    case '[': return ']';
    case '{': return '}';
    case 0xFF08: return 0xFF09;
    case 0xFF3B: return 0xFF3D;
    }
    return 0;
}

inline Bidi strong_of(u8 t) { return t == L ? L : (t == R || t == EN || t == AN) ? R : ON; }

// UAX #9 BD16 + N0 for one line (no isolates): types are the W-resolved classes.
inline void resolve_brackets(const u16* codes, int n, int para, u8* types) {
    const int kDepth = 63;
    int stack_pos[kDepth];
    u32 stack_close[kDepth];
    int depth = 0;
    Bidi e = para ? R : L;
    for (int i = 0; i < n; ++i) {
        if (types[i] != ON) continue;
        u32 c = codes[i];
        if (u32 cl = closing_bracket(c)) {
            if (depth == kDepth) return;           // BD16: stop on overflow
            stack_pos[depth] = i;
            stack_close[depth] = cl;
            ++depth;
            continue;
        }
        int k = depth - 1;
        while (k >= 0 && stack_close[k] != c) --k;
        if (k < 0) continue;                       // a closing bracket without its opener
        int o = stack_pos[k];
        depth = k;                                 // pop the pair and everything opened inside it
        bool found_e = false, found_opp = false;
        for (int j = o + 1; j < i; ++j) {
            Bidi s = strong_of(types[j]);
            if (s == e) found_e = true;
            else if (s != ON) found_opp = true;
        }
        Bidi set = ON;
        if (found_e) set = e;
        else if (found_opp) {
            Bidi before = para ? R : L;            // sos
            for (int j = o - 1; j >= 0; --j) {
                Bidi s = strong_of(types[j]);
                if (s != ON) { before = s; break; }
            }
            set = before != e ? before : e;
        }
        if (set != ON) { types[o] = (u8)set; types[i] = (u8)set; }
    }
}

// Resolve embedding levels for one line of characters (UAX #9 W1-W7, N0-N2,
// I1-I2, L1; no explicit embeddings). levels[i] receives the level of
// codes[i]; returns the highest level.
inline int resolve_levels(const u16* codes, int n, int para, u8* types, u8* levels) {
    for (int i = 0; i < n; ++i) types[i] = bidi_class(codes[i]);
    Bidi sos = para ? R : L;
    // W1
    for (int i = 0; i < n; ++i)
        if (types[i] == NSM) types[i] = i ? (types[i - 1] == BN ? (u8)ON : types[i - 1]) : sos;
    // W2, W3
    Bidi last = sos;
    for (int i = 0; i < n; ++i) {
        Bidi t = (Bidi)types[i];
        if (t == L || t == R || t == AL) last = t;
        else if (t == EN && last == AL) types[i] = AN;
    }
    for (int i = 0; i < n; ++i) if (types[i] == AL) types[i] = R;
    // W4
    for (int i = 1; i + 1 < n; ++i) {
        if (types[i] == ES && types[i - 1] == EN && types[i + 1] == EN) types[i] = EN;
        else if (types[i] == CS && types[i - 1] == EN && types[i + 1] == EN) types[i] = EN;
        else if (types[i] == CS && types[i - 1] == AN && types[i + 1] == AN) types[i] = AN;
    }
    // W5
    for (int i = 0; i < n; ++i) {
        if (types[i] != ET) continue;
        int j = i;
        while (j < n && types[j] == ET) ++j;
        bool en = (i > 0 && types[i - 1] == EN) || (j < n && types[j] == EN);
        for (int k = i; k < j; ++k) if (en) types[k] = EN;
        i = j - 1;
    }
    // W6
    for (int i = 0; i < n; ++i)
        if (types[i] == ES || types[i] == ET || types[i] == CS) types[i] = ON;
    // W7
    last = sos;
    for (int i = 0; i < n; ++i) {
        if (types[i] == L || types[i] == R) last = (Bidi)types[i];
        else if (types[i] == EN && last == L) types[i] = L;
    }
    // N0: bracket pairs take the direction of what they enclose, e.g. "Joy-Con (R)"
    // inside Arabic keeps its brackets with the Latin text.
    resolve_brackets(codes, n, para, types);
    // N1, N2
    for (int i = 0; i < n; ++i) {
        Bidi t = (Bidi)types[i];
        if (!(t == ON || t == WS || t == S || t == B || t == BN)) continue;
        int j = i;
        while (j < n && (types[j] == ON || types[j] == WS || types[j] == S || types[j] == B || types[j] == BN)) ++j;
        Bidi before = i ? (Bidi)types[i - 1] : sos;
        Bidi after = j < n ? (Bidi)types[j] : sos;
        if (before == EN || before == AN) before = R;
        if (after == EN || after == AN) after = R;
        Bidi set = (before == after) ? before : (para ? R : L);
        for (int k = i; k < j; ++k) types[k] = set;
        i = j - 1;
    }
    // I1, I2
    int maxl = para;
    for (int i = 0; i < n; ++i) {
        int lv = para;
        Bidi t = (Bidi)types[i];
        if (!para) { if (t == R) lv = 1; else if (t == AN || t == EN) lv = 2; }
        else { if (t == L || t == EN || t == AN) lv = 2; }
        levels[i] = (u8)lv;
        if (lv > maxl) maxl = lv;
    }
    // L1: trailing whitespace and separators take the paragraph level.
    for (int i = n - 1; i >= 0; --i) {
        Bidi o = bidi_class(codes[i]);
        if (o == WS || o == S || o == BN) levels[i] = (u8)para; else break;
    }
    for (int i = 0; i < n; ++i) {
        Bidi o = bidi_class(codes[i]);
        if (o == S || o == B) {
            levels[i] = (u8)para;
            for (int k = i - 1; k >= 0; --k) {
                Bidi p = bidi_class(codes[k]);
                if (p == WS || p == BN) levels[k] = (u8)para; else break;
            }
        }
    }
    return maxl;
}

// L2: visual order (order[v] = logical index shown at visual position v).
inline void visual_order(const u8* levels, int n, int maxl, u16* order) {
    for (int i = 0; i < n; ++i) order[i] = (u16)i;
    // lowest odd level at or above the lowest level present: a line whose
    // characters are all at level 2 (digits or Latin alone in an RTL
    // paragraph) is not reversed
    int lowest = maxl;
    for (int i = 0; i < n; ++i) if (levels[i] < lowest) lowest = levels[i];
    int lowest_odd = lowest | 1;
    for (int lv = maxl; lv >= lowest_odd && lv >= 1; --lv) {
        for (int i = 0; i < n; ++i) {
            if (levels[order[i]] < lv) continue;
            int j = i;
            while (j < n && levels[order[j]] >= lv) ++j;
            for (int a = i, b = j - 1; a < b; ++a, --b) { u16 t = order[a]; order[a] = order[b]; order[b] = t; }
            i = j - 1;
        }
    }
}

// ---------------------------------------------------------------- line layout

struct LineScratch { u8* types; u8* levels; u16* order; float* width; float* gap; };

// Reorders one laid-out line. x0/x1 are the pen spans of each glyph in logical
// order (as nn::font advanced them, left to right). Writes the new pen start
// for every glyph into nx0 and sets flip[i] for mirrored glyphs drawn RTL.
// The line keeps its extent [x0[0], x1[n-1]]. Returns false when nothing moves.
inline bool reorder_line(const u16* codes, const float* x0, const float* x1, int n, int para,
                         LineScratch& s, float* nx0, u8* flip) {
    if (n <= 0) return false;
    int maxl = resolve_levels(codes, n, para, s.types, s.levels);
    if (maxl == 0) return false;
    visual_order(s.levels, n, maxl, s.order);
    for (int k = 0; k < n; ++k) {
        s.width[k] = x1[k] - x0[k];
        s.gap[k] = k ? x0[k] - x1[k - 1] : 0.0f;  // char spacing + kerning before glyph k
    }
    float pos = x0[0];
    for (int v = 0; v < n; ++v) {
        int k = s.order[v];
        if (s.levels[k] & 1) { nx0[k] = pos; pos += s.width[k] + s.gap[k]; }  // RTL: gap on its right
        else { nx0[k] = pos + s.gap[k]; pos += s.gap[k] + s.width[k]; }
        flip[k] = (s.levels[k] & 1) && is_mirrored(codes[k]);
    }
    return true;
}

}  // namespace rtl
