// BOTW's sun shadow masks (fs 8c42c9bc921ed716, 6e5c0c0e4e68df7d, 2a77d31aaea378c2 and their variants): each pixel
// takes one of three shadow cascades by its view depth, cut at two distances (cb3[58][0] and [1]), and averages four
// taps of it. At a cut the shadow's detail changes at once: a line across the ground about 15-20 m out that follows the
// camera as it turns (#1282).
//
// Beta 1 hid that line by moving each cut per pixel with a noise pattern, so the cascades mixed over a band; nothing
// in BOTW's frame resolves a per-pixel pattern, and the band stayed a grid of dots across every large shadow (#1253,
// #1267, #1282, #1335, #1366, #1371). Here the band is a real blend, with no pattern: over BAND of the cut's distance
// past it, the pixel's result goes smoothly from the nearer cascade's (what the pixel just before the cut shows) to the
// farther one's, by depth.
//
// Two shapes of the translated mask:
// - Plain: the cascade's index (the sum of the two cut compares), its matrix rows (cbr(cb3, index << 6 + ...)), four
//   taps, their average. In the band the code from the index to that average runs a second time on copies of the
//   registers with the index one lower (the nearer cascade), and the two averages are mixed. Only in the band: past it
//   and before the cut nothing more runs.
// - With the game's resample block: past a cut, where the farther cascade's average is under 1, the game multiplies in
//   one tap of the nearer cascade (its fine grass and edge shadows); where it is lit that detail stops at once. In the
//   band the block runs whatever the average, and its result goes from the nearer cascade's tap alone to the game's.
//
// The nearer cascade is fitted to its own slice of the view: past its cut a pixel can be off its map (the map's edge,
// or beyond its far depth), where a lookup says "in shadow" or stretches the edge texel. Each lookup of the nearer
// cascade the blend adds weight to notes how far inside the map it is (sw_in), and the blend gives way to the game's
// own result as it gets to the edge: no shadow that neither cascade has.
//
// Only the deferred light passes, the ones that shade the ground and what stands on it (the masks, c5, and the
// passes with two or three outputs). The materials drawn forward (one colour output, c0; with a motion vector output
// or without) look the cascades up too, one tap each, in hundreds of variants (some 630 seen around Hateno, against
// six of the others): blended, every one of them is a shader the precompiled shaders don't have, made again at each
// start (the pre-warm took 2.4 s for 1.0 s on an RTX 3060), for a line nobody sees on a single object. They are left
// as the game's.
// Anything else is left as it is. Pure text in, text out: tests/test_cascade_blend.c runs it on translations.
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cascade_blend.h"

#define BAND "0.15"
// (the two cuts, read where main reads them: a helper ahead of main that read cb3 itself put that buffer first among the
//  shader's resources in the SPIR-V, another order than the game's shader has them in)
#define CUTS "uintBitsToFloat(cb3[58][0]), uintBitsToFloat(cb3[58][1])"

typedef struct { char *p; size_t n, cap; } Buf;
static void put(Buf *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) {
        size_t c = b->cap ? b->cap * 2 : 4096;
        while (c < b->n + n + 1) c *= 2;
        b->p = realloc(b->p, c), b->cap = c;
    }
    memcpy(b->p + b->n, s, n), b->n += n, b->p[b->n] = 0;
}
static void puts_(Buf *b, const char *s) { put(b, s, strlen(s)); }

static bool word_start(const char *s, const char *p) { return p == s || !(p[-1] == '_' || (p[-1] >= 'a' && p[-1] <= 'z') || (p[-1] >= 'A' && p[-1] <= 'Z') || (p[-1] >= '0' && p[-1] <= '9')); }

// A register ("r12") or predicate ("p0") name at p: copies it into out, returns the length (0: neither)
static size_t name_at(const char *s, const char *p, char kind, char *out, size_t n) {
    if (p[0] != kind || p[1] < '0' || p[1] > '9' || !word_start(s, p)) return 0;
    size_t k = 1;
    while (p[k] >= '0' && p[k] <= '9') k++;
    char c = p[k];
    if (c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || k + 1 > n) return 0;
    memcpy(out, p, k), out[k] = 0;
    return k;
}
static size_t reg_at(const char *p, char *out, size_t n) { return name_at(p, p, 'r', out, n); }

static const char *line_start(const char *s, const char *p) { while (p > s && p[-1] != '\n') p--; return p; }
static const char *line_end(const char *p) { const char *e = strchr(p, '\n'); return e ? e + 1 : p + strlen(p); }

// The depth the cut at `cut` compares: "rX = (<depth> > uintBitsToFloat(cb3[58][k]))) && true) ? ...", the leading
// parentheses its expression doesn't close left out; the compare's destination register too
static bool cut_depth(const char *s, const char *cut, char *depth, size_t n, char *dst, const char **line) {
    const char *c = strstr(s, cut);
    if (!c || strstr(c + 1, cut)) return false;
    const char *ls = line_start(s, c), *q = ls;
    while (*q == ' ') q++;
    if (!reg_at(q, dst, 16)) return false;
    const char *eq = strstr(ls, " = ");
    if (!eq || eq > c) return false;
    const char *a = eq + 3;
    for (;;) {  // (drop the opening parentheses that close after the compare, not inside the depth)
        int open = 0;
        for (const char *t = a; t < c; t++) open += *t == '(' ? 1 : *t == ')' ? -1 : 0;
        if (open <= 0 || *a != '(') break;
        a++;
    }
    size_t len = (size_t)(c - a);
    if (len == 0 || len + 1 > n) return false;
    memcpy(depth, a, len), depth[len] = 0;
    *line = ls;
    return true;
}

static const char k_fn[] =
    "// (SavageWind: the sun shadow cascades blended over a band past each cut, #1282)\n"
    "float sw_cd = 0.0, sw_cw = 1.0, sw_near = 1.0;\n"
    "float sw_cut_w(float d, uint k, float c0, float c1) {\n"
    "  if (k == 0u || k > 2u) return 1.0;\n"
    "  float c = k == 1u ? c0 : c1;\n"
    "  return c > 0.0 ? clamp((d - c) / (c * " BAND "), 0.0, 1.0) : 1.0;\n"
    "}\n"
    // (a lookup of the nearer cascade: sw_in falls to 0 as it leaves that cascade's map, by its edge or its far depth)
    "float sw_in = 1.0;\n"
    "float sw_note(vec4 c) {\n"
    "  vec2 e = min(c.xy, 1.0 - c.xy);\n"
    "  sw_in = min(sw_in, clamp(min(min(e.x, e.y) * 32.0, (1.0 - c.w) * 64.0), 0.0, 1.0));\n"
    "  return 0.0;\n"
    "}\n"
    "#define sw_tap(s, c) (sw_note(c), texture(s, c))\n";

// The game's resample block after the compares (see the top): its predicate lines, its if, its end and last line
static char *with_block(const char *s, const char *body, const char *after, const char *depth, const char *sampler) {
    static const char lt[] = "{ bool cmp = (uintBitsToFloat(", lt_end[] = ") < uintBitsToFloat(0x3f800000u)); bool pp = true;";
    static const char gt[] = "{ bool cmp = (int(", gt_end[] = ") > int(0u)); bool pp = p0;";
    static const char block[] = "  if (!(!p0 && true)) {\n";
    const char *p1 = after, *p2 = NULL, *blk = NULL;
    char rc[16], rs[16];
    for (;; p1++) {
        p1 = strstr(p1, lt);
        if (!p1) return NULL;
        size_t a = reg_at(p1 + sizeof lt - 1, rc, sizeof rc);
        if (!a || strncmp(p1 + sizeof lt - 1 + a, lt_end, sizeof lt_end - 1)) continue;
        p2 = strstr(p1, gt);
        blk = p2 ? strstr(p2, block) : NULL;
        if (!p2 || !blk || blk - p1 > 300) return NULL;  // (the index test and the block follow at once)
        size_t b = reg_at(p2 + sizeof gt - 1, rs, sizeof rs);
        if (!b || strncmp(p2 + sizeof gt - 1 + b, gt_end, sizeof gt_end - 1)) return NULL;
        break;
    }
    const char *bend = strstr(blk + sizeof block - 1, "\n  }\n");
    if (!bend) return NULL;
    const char *ll = line_start(blk, bend);  // "rR = floatBitsToUint((uintBitsToFloat(rA) * uintBitsToFloat(rB)));"
    char rr[16], ra[16], rb[16];
    const char *q = ll;
    while (*q == ' ') q++;
    static const char m1[] = " = floatBitsToUint((uintBitsToFloat(", m2[] = ") * uintBitsToFloat(", m3[] = ")));";
    size_t n1 = reg_at(q, rr, sizeof rr);
    if (!n1 || strncmp(q + n1, m1, sizeof m1 - 1)) return NULL;
    q += n1 + sizeof m1 - 1;
    size_t n2 = reg_at(q, ra, sizeof ra);
    if (!n2 || strncmp(q + n2, m2, sizeof m2 - 1)) return NULL;
    q += n2 + sizeof m2 - 1;
    size_t n3 = reg_at(q, rb, sizeof rb);
    if (!n3 || strncmp(q + n3, m3, sizeof m3 - 1) || q + n3 + sizeof m3 - 1 != bend) return NULL;
    const char *tap = NULL;  // (the nearer cascade's tap: the block's last sample, "rF = as_u(t[0]);")
    for (const char *t = blk; (t = strstr(t, " = as_u(t[0]);")) && t < ll; t++) tap = t;
    if (!tap) return NULL;
    char rf[16];
    const char *tl = tap;
    while (tl > blk && tl[-1] != ' ') tl--;
    if (!reg_at(tl, rf, sizeof rf)) return NULL;
    const char *fine = !strcmp(rf, ra) ? ra : !strcmp(rf, rb) ? rb : NULL, *coarse = fine == ra ? rb : ra;
    if (!fine) return NULL;
    char tapcall[40];  // (that tap's lookup, the line before: through sw_tap, which notes whether the map covers it)
    snprintf(tapcall, sizeof tapcall, "texture(%s, vec4(", sampler);
    const char *tc = NULL;
    for (const char *t = line_start(blk, line_start(blk, tap) - 1); (t = strstr(t, tapcall)) && t < tap; t++) tc = t;
    if (!tc) return NULL;

    char line[400];
    Buf o = {0};
    put(&o, s, (size_t)(body - s));
    puts_(&o, k_fn);
    put(&o, body, (size_t)(after - body));
    snprintf(line, sizeof line, "    sw_cd = %s;\n", depth), puts_(&o, line);
    const char *p1l = line_start(after, p1);
    put(&o, after, (size_t)(p1l - after));
    snprintf(line, sizeof line, "    sw_cw = sw_cut_w(sw_cd, %s, " CUTS ");\n", rs), puts_(&o, line);
    put(&o, p1l, (size_t)(p1 - p1l));
    snprintf(line, sizeof line, "{ bool cmp = (uintBitsToFloat(%s) < uintBitsToFloat(0x3f800000u) || sw_cw < 1.0); bool pp = true;", rc);
    puts_(&o, line);
    const char *rest = p1 + (sizeof lt - 1) + strlen(rc) + (sizeof lt_end - 1);
    put(&o, rest, (size_t)(tc - rest));
    puts_(&o, "sw_tap(");
    put(&o, tc + 8, (size_t)(ll - (tc + 8)));
    snprintf(line, sizeof line,
             "    { float sw_f = uintBitsToFloat(%s), sw_c = uintBitsToFloat(%s);\n"
             "      %s = floatBitsToUint(mix(sw_f, sw_c < 1.0 ? sw_f * sw_c : sw_c, 1.0 - (1.0 - sw_cw) * sw_in)); }",
             fine, coarse, rr);
    puts_(&o, line);
    puts_(&o, bend);
    return o.p;
}

// The plain shape (see the top): from the index's sum to the four taps' average, run again on copies for the band
static char *plain(const char *s, const char *body, const char *after, const char *depth, const char *sampler) {
    // the index: "rI = (rX + rY);" of the two compares' (made positive) masks, the first sum after them
    const char *sum = NULL;
    char ri[16], rx[16], ry[16];
    for (const char *p = after; (p = strstr(p, " = (r")); p++) {
        const char *ls = line_start(s, p), *q = ls;
        while (*q == ' ') q++;
        size_t a = reg_at(q, ri, sizeof ri);
        if (!a || q + a != p) continue;
        q = p + 4;
        size_t b = reg_at(q, rx, sizeof rx);
        if (!b || strncmp(q + b, " + ", 3)) continue;
        q += b + 3;
        size_t c = reg_at(q, ry, sizeof ry);
        if (!c || strncmp(q + c, ");\n", 3)) continue;
        sum = ls;
        break;
    }
    if (!sum || sum - after > 1200) return NULL;
    const char *seg = line_end(sum);
    // the average: "rR = floatBitsToUint((uintBitsToFloat(rQ) * uintBitsToFloat(0x3e800000u)));" after four taps
    char tapcall[40];
    snprintf(tapcall, sizeof tapcall, "texture(%s, vec4(", sampler);
    size_t ntap = strlen(tapcall);
    const char *avg = NULL;
    int taps = 0;
    for (const char *p = seg; *p; p = line_end(p)) {
        const char *e = line_end(p);
        const char *t = strstr(p, tapcall);
        if (t && t < e) taps++;
        const char *m = strstr(p, " * uintBitsToFloat(0x3e800000u)));");
        if (m && m < e && taps == 4) { avg = p; break; }
        if (taps > 4 || p - seg > 20000) break;
    }
    char rr[16];
    const char *segend;
    if (avg) {
        const char *q = avg;
        while (*q == ' ') q++;
        if (!reg_at(q, rr, sizeof rr)) return NULL;
        segend = line_end(avg);
    } else {  // (one tap only, as the masks of transparent things take: its result is the cascade's shadow)
        const char *t = strstr(seg, tapcall);
        if (!t || t - seg > 20000) return NULL;
        const char *r = strstr(t, " = as_u(t[0]);\n"), *close = strstr(t, "\n    }\n");
        if (!r || !close || r > close) return NULL;
        const char *q = line_start(s, r);
        while (*q == ' ') q++;
        if (!reg_at(q, rr, sizeof rr)) return NULL;
        segend = close + strlen("\n    }\n");
    }
    // straight code at one level: braces balanced, never closing the enclosing block
    int depth_b = 0;
    for (const char *p = seg; p < segend; p++) {
        depth_b += *p == '{' ? 1 : *p == '}' ? -1 : 0;
        if (depth_b < 0) return NULL;
    }
    if (depth_b) return NULL;
    // the registers and predicates it uses: copies named sw_<name>
    char names[160][8];
    int nn = 0;
    for (const char *p = seg; p < segend; p++) {
        char nm[8];
        size_t k = name_at(s, p, 'r', nm, sizeof nm);
        if (!k) k = name_at(s, p, 'p', nm, sizeof nm);
        if (!k) continue;
        int i = 0;
        while (i < nn && strcmp(names[i], nm)) i++;
        if (i == nn) {
            if (nn == 160) return NULL;
            strcpy(names[nn++], nm);
        }
        p += k - 1;
    }

    char line[600];
    Buf o = {0};
    put(&o, s, (size_t)(body - s));
    puts_(&o, k_fn);
    put(&o, body, (size_t)(after - body));
    snprintf(line, sizeof line, "    sw_cd = %s;\n", depth), puts_(&o, line);
    put(&o, after, (size_t)(seg - after));
    // (the band: the nearer cascade's average, on copies)
    snprintf(line, sizeof line, "    sw_cw = sw_cut_w(sw_cd, %s, " CUTS ");\n    if (%s > 0u && sw_cw < 1.0) {\n", ri, ri);
    puts_(&o, line);
    for (int i = 0; i < nn; i++) {
        snprintf(line, sizeof line, "      %s sw_%s = %s%s;\n", names[i][0] == 'p' ? "bool" : "uint", names[i], names[i],
                 !strcmp(names[i], ri) ? " - 1u" : "");
        puts_(&o, line);
    }
    for (const char *p = seg; p < segend;) {
        char nm[8];
        size_t k = name_at(s, p, 'r', nm, sizeof nm);
        if (!k) k = name_at(s, p, 'p', nm, sizeof nm);
        if (k) { puts_(&o, "sw_"); put(&o, p, k); p += k; continue; }
        if (!strncmp(p, tapcall, ntap)) { puts_(&o, "sw_tap("); put(&o, p + 8, ntap - 8); p += ntap; continue; }
        put(&o, p, 1), p++;
    }
    snprintf(line, sizeof line, "      sw_near = uintBitsToFloat(sw_%s);\n      sw_cw = 1.0 - (1.0 - sw_cw) * sw_in;\n    }\n", rr);
    puts_(&o, line);
    put(&o, seg, (size_t)(segend - seg));
    snprintf(line, sizeof line, "    if (%s > 0u && sw_cw < 1.0) %s = floatBitsToUint(mix(sw_near, uintBitsToFloat(%s), sw_cw));\n",
             "sw_k", rr, rr);
    // (the index register may be reused inside: the test uses what it was at the start, sw_k)
    puts_(&o, line);
    puts_(&o, segend);
    // sw_k: the index at the band's start, declared with the globals and set there
    Buf f = {0};
    const char *tag = "float sw_cd = 0.0, sw_cw = 1.0, sw_near = 1.0;\n";
    char *g = strstr(o.p, tag);
    if (!g) { free(o.p); return NULL; }
    put(&f, o.p, (size_t)(g - o.p) + strlen(tag));
    puts_(&f, "uint sw_k = 0u;\n");
    const char *h = g + strlen(tag);
    char mark[160];
    snprintf(mark, sizeof mark, "    sw_cw = sw_cut_w(sw_cd, %s, " CUTS ");\n", ri);
    char *m = strstr(h, mark);
    if (!m) { free(o.p); free(f.p); return NULL; }
    put(&f, h, (size_t)(m - h));
    snprintf(line, sizeof line, "    sw_k = %s;\n", ri), puts_(&f, line);
    puts_(&f, m);
    free(o.p);
    return f.p;
}

// A material drawn forward (see the top): its one colour output is c0 ("layout(location = 0) out vec4 c0;"; the motion
// vector output of some is mv_out, not a colour)
static bool forward_material(const char *s, const char *body) {
    static const char decl[] = ") out vec4 c";
    int n = 0;
    bool only_c0 = true;
    for (const char *p = s; (p = strstr(p, decl)) && p < body; p += sizeof decl - 1) {
        const char *d = p + sizeof decl - 1;
        if (*d < '0' || *d > '9') continue;
        n++;
        if (!(d[0] == '0' && d[1] == ';')) only_c0 = false;
    }
    return n == 1 && only_c0;
}

char *cascade_blend_glsl(const char *s) {
    static const char *const cut[2] = {" > uintBitsToFloat(cb3[58][0])))", " > uintBitsToFloat(cb3[58][1])))"};
    const char *body = strstr(s, "void main() {\n");
    const char *u = strstr(s, "uniform sampler2DArrayShadow ");
    if (!body || !u || forward_material(s, body)) return NULL;
    char sampler[16] = "";
    if (sscanf(u + strlen("uniform sampler2DArrayShadow "), "%15[a-z0-9]", sampler) != 1) return NULL;
    char depth[2][96], dst[2][16];
    const char *ln[2];
    for (int k = 0; k < 2; k++)
        if (!cut_depth(body, cut[k], depth[k], sizeof depth[k], dst[k], &ln[k]) || strcmp(depth[k], depth[0])) return NULL;
    const char *after = line_end(ln[0] > ln[1] ? ln[0] : ln[1]);  // (past the later compare's line)
    char *o = with_block(s, body, after, depth[0], sampler);
    return o ? o : plain(s, body, after, depth[0], sampler);
}
