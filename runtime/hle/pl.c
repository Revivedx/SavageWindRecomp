// nn::pl shared system fonts. The Switch's system fonts are not part of the game; in order of preference:
//  1. SAVAGEWIND_FONT=<file> (.ttf / .otf / .ttc face 0 / .bfttf) for the Standard type, and SAVAGEWIND_CJK_FONT=<file>
//     for the Chinese and Korean types (they need hanzi/hangul the Standard font does not have)
//  2. a dump from the user's own console in fonts/: nintendo_udsg-r_std_003.bfttf (Standard, Morisawa UD Shin Go)
//     and nintendo_ext_003.bfttf (NintendoExt button glyphs); plain .ttf versions of those names also work
//  3. a Japanese gothic like UD Shin Go (much closer to the game's look than Arial): Hiragino Sans W4 on macOS,
//     Yu Gothic Regular / Medium on Windows
//  4. Arial
// .bfttf is the console's obfuscated TTF: 8-byte header (magic, size) then every u32 XORed with a fixed key.
// .ttc collections get face 0 copied out as a standalone font (the game's font engine wants one sfnt).
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "../hle.h"

typedef struct { uint64_t addr, size; } Font;
// [0] Standard (Latin, kana, cyrillic and the rest), [1] NintendoExt when a dump provides it, [2] Chinese (hanzi),
// [3] Korean (hangul) - each when a font with them was found. The game asks for its text in one of the
// SharedFontTypes below and does not fall back itself: a Chinese or Korean type given the Standard (Japanese) font
// shows Japanese or blank glyphs, and a Chinese font has no hangul (Windows' Microsoft YaHei is one).
static Font fonts[4];

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

static uint8_t *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *len = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *p = malloc(*len + 4);
    if (fread(p, 1, *len, f) != *len) { free(p); p = NULL; }
    fclose(f);
    return p;
}

// .bfttf -> TTF in place (returns the new length, 0 if it isn't one)
static size_t bfttf_decode(uint8_t *d, size_t len) {
    static const uint32_t KEY = 0x49621806;
    if (len < 12) return 0;
    for (int swap = 0; swap < 2; swap++) {  // the key's byte order differs between descriptions; accept both
        uint32_t k = swap ? __builtin_bswap32(KEY) : KEY;
        uint32_t w0, w1, w2;
        memcpy(&w0, d, 4); memcpy(&w1, d + 4, 4); memcpy(&w2, d + 8, 4);
        uint32_t size = w1 ^ k, ver = w2 ^ k;
        if (size == 0 || size > len - 8 || (ver != 0x00000100u && ver != 0x4F54544Fu)) continue;  // sfnt 1.0 / OTTO
        (void)w0;
        for (size_t i = 0; i + 4 <= size; i += 4) {
            uint32_t w;
            memcpy(&w, d + 8 + i, 4);
            w ^= k;
            memcpy(d + i, &w, 4);
        }
        return size;
    }
    return 0;
}

// .ttc -> face 0 as its own sfnt (table data copied, offsets rewritten)
static uint8_t *ttc_face0(const uint8_t *f, size_t len, size_t *out_len) {
    if (len < 16 || memcmp(f, "ttcf", 4)) return NULL;
    uint32_t o = be32(f + 12);
    if (o + 12 > len) return NULL;
    uint32_t nt = (uint32_t)f[o + 4] << 8 | f[o + 5];
    size_t total = 12 + 16 * nt;
    for (uint32_t i = 0; i < nt; i++) total += (be32(f + o + 12 + 16 * i + 12) + 3) & ~3u;
    uint8_t *out = calloc(1, total);
    memcpy(out, f + o, 12);
    size_t pos = 12 + 16 * nt;
    for (uint32_t i = 0; i < nt; i++) {
        const uint8_t *e = f + o + 12 + 16 * i;
        uint32_t off = be32(e + 8), n = be32(e + 12);
        if ((size_t)off + n > len) { free(out); return NULL; }
        memcpy(out + 12 + 16 * i, e, 8);  // tag, checksum
        put32(out + 12 + 16 * i + 8, (uint32_t)pos);
        put32(out + 12 + 16 * i + 12, n);
        memcpy(out + pos, f + off, n);
        pos += (n + 3) & ~3u;
    }
    *out_len = total;
    return out;
}

// TrueType outlines (a 'glyf' table): the game's font engine crashes on CFF ones (most Noto Sans CJK)
static bool sfnt_has_glyf(const uint8_t *d, size_t len) {
    if (len < 12) return false;
    uint32_t nt = (uint32_t)d[4] << 8 | d[5];
    for (uint32_t i = 0; i < nt && 12 + 16 * (size_t)i + 16 <= len; i++)
        if (!memcmp(d + 12 + 16 * i, "glyf", 4)) return true;
    return false;
}



static int load_font(const char *path, Font *ft, bool truetype_only) {
    size_t len;
    uint8_t *d = read_file(path, &len);
    if (!d) return 0;
    size_t n = strlen(path);
    if (n > 6 && !strcasecmp(path + n - 6, ".bfttf")) {
        len = bfttf_decode(d, len);
        if (!len) { LOG("[pl] %s: not a valid .bfttf\n", path); free(d); return 0; }
    } else if (len >= 4 && !memcmp(d, "ttcf", 4)) {
        size_t l2;
        uint8_t *f0 = ttc_face0(d, len, &l2);
        free(d);
        if (!f0) { LOG("[pl] %s: bad font collection\n", path); return 0; }
        d = f0;
        len = l2;
    }
    if (truetype_only && !sfnt_has_glyf(d, len)) { LOG("[pl] %s: not TrueType outlines (CFF), left out\n", path); free(d); return 0; }
    void *p = hle_alloc(len + 16);
    memcpy(p, d, len);
    free(d);
    ft->addr = (uint64_t)p;
    ft->size = len;
    LOG("[pl] system font %s (%zu bytes)\n", path, len);
    return 1;
}
static int load_one(const char *path, Font *ft) { return load_font(path, ft, false); }

#ifdef __linux__
// Linux keeps fonts in many places (each distribution's folders, a container's, ~/.local/share/fonts): fontconfig
// lists the fonts for a pattern and the first with TrueType outlines is taken (#1443). lang: only fonts that have that
// language's letters (fc-list: hanzi, hangul); NULL: the nearest sans-serif fonts, best first (fc-match).
static bool load_fc(const char *lang, Font *ft) {
    char cmd[256], line[1024];
    if (lang) snprintf(cmd, sizeof cmd, "fc-list -f '%%{file}\n' ':lang=%s:fontformat=TrueType' 2>/dev/null", lang);
    else snprintf(cmd, sizeof cmd, "fc-match -s -f '%%{file}\n' 'sans-serif:lang=en:fontformat=TrueType' 2>/dev/null");
    FILE *f = popen(cmd, "r");
    if (!f) return false;
    for (int n = 0; n < 40 && !ft->addr && fgets(line, sizeof line, f); n++) {
        line[strcspn(line, "\r\n")] = 0;
        if (line[0] == '/') load_font(line, ft, true);
    }
    pclose(f);
    return ft->addr != 0;
}
#endif

static int g_fonts_loaded;
RT_ON_RESET(pl_reset) { g_fonts_loaded = 0; memset(fonts, 0, sizeof fonts); }  // (they were in the HLE heap)

static void load_fonts(void) {
    if (g_fonts_loaded) return;
    g_fonts_loaded = 1;
    const char *env = getenv("SAVAGEWIND_FONT");
    const char *cjk_env = getenv("SAVAGEWIND_CJK_FONT");
    const char *std[] = {env, "fonts/nintendo_udsg-r_std_003.bfttf", "fonts/nintendo_udsg-r_std_003.ttf",
                         "fonts/nintendo_udsgr_std_003.ttf", "fonts/nintendo_udsgr_std_003.bfttf",
                         "/System/Library/Fonts/ヒラギノ角ゴシック W4.ttc", "C:/Windows/Fonts/YuGothR.ttc",
                         "C:/Windows/Fonts/YuGothM.ttc", "/System/Library/Fonts/Supplemental/Arial.ttf",
                         "C:/Windows/Fonts/arial.ttf",
                         // Linux: DejaVu Sans (Debian / Ubuntu, Arch, Fedora). Not Noto Sans CJK: CFF outlines,
                         // which the game's font engine crashes on (it wants TrueType)
                         "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/usr/share/fonts/TTF/DejaVuSans.ttf",
                         "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf"};
    for (size_t i = 0; i < sizeof std / sizeof *std && !fonts[0].addr; i++)
        if (std[i]) load_one(std[i], &fonts[0]);
#ifdef __linux__
    if (!fonts[0].addr) load_fc(NULL, &fonts[0]);
#endif
    if (!load_one("fonts/nintendo_ext_003.bfttf", &fonts[1])) load_one("fonts/nintendo_ext_003.ttf", &fonts[1]);

    // Chinese (ChineseSimple/Ext, ChineseTraditional) and Korean: the Standard font above is a Japanese gothic or
    // Arial and has no hanzi or hangul. Only TrueType outlines (glyf): the game's font engine crashes on CFF, and
    // Noto Sans CJK (.otf / most .ttc) is CFF, so it is not listed here. SAVAGEWIND_CJK_FONT first (one font for
    // both, as WenQuanYi has hanzi and hangul), then a TrueType font a system already has. Not found: those types
    // keep the Standard font, as before.
    const char *cjk_zh[] = {cjk_env,
                            "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",  // hanzi + hangul
                            "/usr/share/fonts/wqy-microhei/wqy-microhei.ttc",
                            "/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc",
                            "/usr/share/fonts/wqy-zenhei/wqy-zenhei.ttc",
                            "C:/Windows/Fonts/msyh.ttc", "C:/Windows/Fonts/simsun.ttc",  // (TrueType, unlike Noto CJK)
                            "/System/Library/Fonts/PingFang.ttc"};
    for (size_t i = 0; i < sizeof cjk_zh / sizeof *cjk_zh && !fonts[2].addr; i++)
        if (cjk_zh[i]) load_one(cjk_zh[i], &fonts[2]);

    // Korean needs hangul, which Microsoft YaHei has not: a font of its own, after the env override and a CJK font
    // that has both (WenQuanYi). Malgun Gothic is the Korean font of every Windows since Vista.
    const char *cjk_ko[] = {cjk_env,
                            "/usr/share/fonts/truetype/wqy/wqy-microhei.ttc",
                            "/usr/share/fonts/wqy-microhei/wqy-microhei.ttc",
                            "/usr/share/fonts/truetype/wqy/wqy-zenhei.ttc",
                            "/usr/share/fonts/wqy-zenhei/wqy-zenhei.ttc",
                            "C:/Windows/Fonts/malgun.ttf",
                            "/System/Library/Fonts/AppleSDGothicNeo.ttc"};
    for (size_t i = 0; i < sizeof cjk_ko / sizeof *cjk_ko && !fonts[3].addr; i++)
        if (cjk_ko[i]) load_one(cjk_ko[i], &fonts[3]);
#ifdef __linux__
    if (!fonts[2].addr) load_fc("zh-cn", &fonts[2]);
    if (!fonts[3].addr) load_fc("ko", &fonts[3]);
#endif
    // No Latin font found (a container without DejaVu, #1443): a Chinese or Korean font has Latin letters too
    if (!fonts[0].addr) fonts[0] = fonts[2].addr ? fonts[2] : fonts[3];
    if (!fonts[0].addr) FATAL("no usable system font substitute: set SAVAGEWIND_FONT to a TrueType (.ttf) font\n");
}

// SharedFontType: 0 Standard, 1 ChineseSimple, 2 ChineseSimpleExt, 3 ChineseTraditional, 4 Korean, 5 NintendoExt
static const Font *font_for(uint64_t type) {
    load_fonts();
    if (type == 5) return fonts[1].addr ? &fonts[1] : &fonts[0];
    if (type >= 1 && type <= 3 && fonts[2].addr) return &fonts[2];  // Chinese: hanzi
    if (type == 4) {
        if (fonts[3].addr) return &fonts[3];  // Korean: hangul
        if (fonts[2].addr) return &fonts[2];  // (a CJK font with hangul in it, e.g. WenQuanYi)
    }
    return &fonts[0];
}

HLE_FUNC("_ZN2nn2pl22GetSharedFontLoadStateENS0_14SharedFontTypeE", pl_get_load_state) { c->x[0] = 1; }
HLE_FUNC("_ZN2nn2pl20GetSharedFontAddressENS0_14SharedFontTypeE", pl_get_address) { c->x[0] = font_for(c->x[0])->addr; }
HLE_FUNC("_ZN2nn2pl17GetSharedFontSizeENS0_14SharedFontTypeE", pl_get_size) { c->x[0] = font_for(c->x[0])->size; }
