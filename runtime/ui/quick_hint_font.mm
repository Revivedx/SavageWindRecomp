#include "quick_hint_font.h"
#include "imgui_internal.h"
#include "i18n.h"
#include <string>
#include <vector>
#include <algorithm>
#include <map>
#include <string.h>
#include <stdio.h>
extern "C" {
#include "../rt.h"
#include "../mods.h"
#include "../services/archive.h"
#include "../nvn/tegra.h"
#include "../nvn/glyphs.h"
#include "../nvn/text_redraw.h"
#include "../collectibles.h"
#include "../settings.h"
}

namespace {
struct Bitmap {
    std::vector<unsigned char> data;
    bool has(size_t o, size_t n) const { return o <= data.size() && n <= data.size() - o; }
    unsigned u16(size_t o) const { return data[o] | (unsigned)data[o + 1] << 8; }
    unsigned u32(size_t o) const { return u16(o) | u16(o + 2) << 16; }
    unsigned glyph(unsigned ch) const {
        size_t p = u32(0x30);
        for (int hop = 0; p && hop < 128; hop++) {
            if (p < 8 || !has(p - 8, 26) || memcmp(data.data() + p - 8, "CMAP", 4)) break;
            unsigned lo = u32(p), hi = u32(p + 4), method = u16(p + 8);
            if (lo > hi || hi > 0xffff) break;
            if (ch >= lo && ch <= hi) {
                if (method == 0) return u16(p + 16) + ch - lo;
                if (method == 1 && has(p + 16, (size_t)(hi - lo + 1) * 2)) return u16(p + 16 + (ch - lo) * 2);
                if (method == 2) {
                    unsigned count = u16(p + 16);
                    if (!has(p + 18, count * 4)) break;
                    for (unsigned i = 0; i < count; i++)
                        if (u16(p + 18 + i * 4) == ch) return u16(p + 20 + i * 4);
                }
                return 0xffff;
            }
            p = u32(p + 12);
        }
        return 0xffff;
    }
    bool width(unsigned gi, int &left, unsigned &advance) const {
        size_t p = u32(0x2c);
        for (int hop = 0; p && hop < 128; hop++) {
            if (p < 8 || !has(p - 8, 16) || memcmp(data.data() + p - 8, "CWDH", 4)) break;
            unsigned lo = u16(p), hi = u16(p + 2);
            size_t at = p + 8 + (size_t)(gi >= lo ? gi - lo : 0) * 3;
            if (gi >= lo && gi <= hi && has(at, 3)) {
                left = (signed char)data[at]; advance = data[at + 2]; return true;
            }
            p = u32(p + 4);
        }
        return false;
    }
};
struct Cell { int rect; std::vector<unsigned char> pixels; };

// BC4 coverage at a single texel in a linear sheet.
unsigned char coverage(const unsigned char *sheet, unsigned w, unsigned x, unsigned y) {
    const unsigned char *b = sheet + ((size_t)(y / 4) * (w / 4) + x / 4) * 8;
    unsigned char pal[8] = {b[0], b[1]};
    if (b[0] > b[1]) for (unsigned i = 1; i < 7; i++) pal[i + 1] = ((7 - i) * b[0] + i * b[1]) / 7;
    else {
        for (unsigned i = 1; i < 5; i++) pal[i + 1] = ((5 - i) * b[0] + i * b[1]) / 5;
        pal[7] = 255;
    }
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (i * 8);
    return pal[(bits >> (3 * ((y % 4) * 4 + x % 4))) & 7];
}

// One cell with the one-texel gutter before it (on its left and above it: the glyphs reach the cell's last column and
// row), s pixels for each texel, from a sheet enlarged s times (rows bottom-up, as stored)
std::vector<unsigned char> cut_cell(const unsigned char *sheet, unsigned w, unsigned h, unsigned s, unsigned x0, unsigned y0,
                                    unsigned cw, unsigned ch) {
    unsigned rw = (cw + 1) * s, rh = (ch + 1) * s;
    std::vector<unsigned char> out((size_t)rw * rh);
    for (unsigned y = 0; y < rh; y++) memcpy(out.data() + (size_t)y * rw, sheet + (size_t)(h * s - 1 - y0 * s - y) * w * s + x0 * s, rw);
    return out;
}

// Gameplay > Sharper text, for the overlay's copy of the game's font (#1316): the map's region names are drawn at 1.8
// times the sheet's size at 1440p and 2.7 at 4K, and were its texels stretched. The sheets the characters are on go
// through what the game's own do (text_upscale.c, then text_redraw.c from the same outlines), and the characters' cells
// are kept: the atlas is made again whenever the button icons change. While the outlines are being made the cells are
// the enlarged ones, and the sheets stay here to be drawn when they are there (quick_hint_fonts_ready).
struct SharpText {
    struct Sheet { unsigned index; bool done; std::vector<unsigned char> plain, big; };
    uint64_t key = 0;
    unsigned s = 0, w = 0, h = 0;
    const TextSheetInfo *info = nullptr;  // (never freed: text_redraw.c keeps it)
    std::string cache_dir;
    std::vector<Sheet> sheets;  // (empty once they are drawn)
    uint32_t seen = 0;          // text_redraw_generation before the sheets were last tried
    std::map<unsigned, unsigned> glyphs;  // character: glyph index
    std::map<unsigned, std::vector<unsigned char>> cells;

    // The sheets not drawn from their outlines yet, if those are there now; the cells cut again. true: all drawn
    bool draw() {
        seen = text_redraw_generation();
        bool all = true;
        for (Sheet &sh : sheets) {
            if (!sh.done)
                sh.done = text_redraw_sheet(info, sh.index, sh.plain.data(), w, h, sh.big.data(), s,
                                            cache_dir.empty() ? nullptr : cache_dir.c_str()) != -1;
            all &= sh.done;
        }
        unsigned per = info->cols * info->rows;
        for (auto &g : glyphs)
            for (Sheet &sh : sheets)
                if (sh.index == g.second / per)
                    cells[g.first] = cut_cell(sh.big.data(), w, h, s, g.second % per % info->cols * (info->cell_w + 1u),
                                              g.second % per / info->cols * (info->cell_h + 1u), info->cell_w, info->cell_h);
        if (all) sheets.clear();
        return all;
    }
};
SharpText g_sharp;

ImFont *append(ImFontAtlas *atlas, const unsigned char *src, size_t size, const std::vector<unsigned> &chars,
               std::vector<Cell> &cells, bool buttons = false, unsigned s = 1, const char *cache_dir = nullptr) {
    Bitmap f; f.data.assign(src, src + size);
    if (!f.has(0, 0x60) || memcmp(src, "FFNT\xff\xfe", 6) || f.u32(8) != 0x04010000 || f.u32(0xc) != size) return nullptr;
    size_t t = f.u32(0x28);
    if (t < 8 || !f.has(t - 8, 32) || memcmp(src + t - 8, "TGLP", 4)) return nullptr;
    unsigned cw = src[t], ch = src[t + 1], sheets = src[t + 2];
    unsigned cols = f.u16(t + 12), rows = f.u16(t + 14), w = f.u16(t + 16), h = f.u16(t + 18);
    size_t bntx = f.u32(t + 20);
    if (!cw || !ch || !cols || !rows || !sheets || sheets > 16 || !w || !h || w > 2048 || h > 2048 ||
        w % 4 || h % 4 || cols * (cw + 1) > w || rows * (ch + 1) > h ||
        !f.has(bntx, 0x20) || memcmp(src + bntx, "BNTX", 4)) return nullptr;
    // Switch 4.1 font sheets have a single BNTX texture, with a mip pointer
    // relative to the BNTX base. Validate its format and bounds before decoding.
    size_t brti = 0;
    for (size_t p = bntx; f.has(p, 0x78) && p < bntx + 0x1000; p += 4)
        if (!memcmp(src + p, "BRTI", 4)) { brti = p; break; }
    if (!brti || f.u32(brti + 0x1c) != 0x1d01 || f.u32(brti + 0x24) != w || f.u32(brti + 0x28) != h) return nullptr;
    size_t ptr = bntx + f.u32(brti + 0x70);
    if (!f.has(ptr, 8)) return nullptr;
    size_t start = bntx + f.u32(ptr), sheet_size = (size_t)w * h / 2;
    if (!f.has(start, sheet_size * sheets)) return nullptr;
    std::vector<unsigned char> linear(sheet_size * sheets);
    for (unsigned i = 0; i < sheets; i++)
        tegra_deswizzle(src + start + i * sheet_size, linear.data() + i * sheet_size,
                       w / 4, h / 4, 1, 8, tegra_default_block_height_log2(h / 4), 0);
    // Use exactly the game's icon policy, including raw Switch bindings,
    // keyboard/mouse and controller families. Modified sheets are kept intact
    // by glyphs_apply's content check, just as in the guest renderer.
    if (buttons && sheets != 1) s = 1;
    std::vector<unsigned char> icons;
    if (buttons && s > 1) {  // (drawn at Sharper text's size, as for the game, and brought down to 2x)
        unsigned k = g_settings.sharper_text == 4 ? 4 : 2;
        icons.resize((size_t)w * k * h * k);
        glyphs_draw_sheet((uintptr_t)(src + start), (uintptr_t)src, (uintptr_t)src + size, 0x49, w, h, linear.data(), w / 4, h / 4,
                          k, icons.data());
        s = 2;
        for (unsigned y = 0; k == 4 && y < h * 2; y++)  // (in place: each row is read before it is overwritten)
            for (unsigned x = 0; x < w * 2; x++) {
                const unsigned char *a = icons.data() + (size_t)y * 2 * w * 4 + x * 2, *b = a + w * 4;
                icons[(size_t)y * w * 2 + x] = (unsigned char)((a[0] + a[1] + b[0] + b[1] + 2) / 4);
            }
    } else if (buttons && sheets == 1)
        glyphs_apply((uintptr_t)(src + start), (uintptr_t)src, (uintptr_t)src + size,
                     0x49, w, h, linear.data(), w / 4, h / 4);
    if (s > 1 && !buttons) {
        uint64_t key = 0xcbf29ce484222325ull;
        for (unsigned char b : linear) key = (key ^ b) * 0x100000001b3ull;
        std::map<unsigned, unsigned> glyphs;
        for (unsigned code : chars) {
            unsigned gi = f.glyph(code);
            if (gi != 0xffff && gi < cols * rows * sheets) glyphs[code] = gi;
        }
        if (g_sharp.key != key || g_sharp.s != s || g_sharp.glyphs != glyphs) {
            g_sharp = SharpText();
            g_sharp.key = key, g_sharp.s = s, g_sharp.w = w, g_sharp.h = h, g_sharp.glyphs = glyphs;
            if (cache_dir) g_sharp.cache_dir = cache_dir;
            g_sharp.info = new TextSheetInfo{TEXT_FONT_NORMAL, (uint16_t)cw, (uint16_t)ch, (uint16_t)cols, (uint16_t)rows,
                                             "overlay/Normal_00.bffnt"};
            for (unsigned i = 0; i < sheets; i++) {
                if (std::none_of(glyphs.begin(), glyphs.end(), [&](const std::pair<const unsigned, unsigned> &g) {
                        return g.second / (cols * rows) == i; })) continue;
                SharpText::Sheet sh = {i, false, std::vector<unsigned char>((size_t)w * h),
                                       std::vector<unsigned char>((size_t)w * h * s * s)};
                for (unsigned y = 0; y < h; y++)
                    for (unsigned x = 0; x < w; x++) sh.plain[(size_t)y * w + x] = coverage(linear.data() + i * sheet_size, w, x, y);
                text_upscale(sh.plain.data(), w, h, s, true, cw, ch, sh.big.data());
                g_sharp.sheets.push_back(std::move(sh));
            }
            g_sharp.draw();
        }
    }
    ImFontConfig cfg;
    cfg.SizePixels = ch * s;
    static const ImWchar space[] = {0x20, 0x20, 0};  // (ImGui's own letters under the game's: none, at these sizes)
    if (s > 1) cfg.GlyphRanges = space;
    snprintf(cfg.Name, sizeof cfg.Name, "quick_selector_bitmap");
    ImFont *font = atlas->AddFontDefault(&cfg);
    for (unsigned code : chars) {
        unsigned gi = f.glyph(code), sheet = gi / (cols * rows), local = gi % (cols * rows), advance;
        int left;
        if (gi == 0xffff || sheet >= sheets || !f.width(gi, left, advance)) continue;
        unsigned x0 = local % cols * (cw + 1), y0 = local / cols * (ch + 1);
        Cell cell;
        cell.rect = atlas->AddCustomRectFontGlyph(font, (ImWchar)code, (cw + 1) * s, (ch + 1) * s, advance * s, ImVec2((float)left * s, 0));
        if (s > 1) cell.pixels = buttons ? cut_cell(icons.data(), w, h, s, x0, y0, cw, ch) : g_sharp.cells[code];
        else {
            cell.pixels.resize((cw + 1) * (ch + 1));
            for (unsigned y = 0; y <= ch; y++) for (unsigned x = 0; x <= cw; x++)
                cell.pixels[y * (cw + 1) + x] = coverage(linear.data() + sheet * sheet_size, w, x0 + x, h - 1 - y0 - y);
        }
        cells.push_back(std::move(cell));
    }
    return font;
}
} // namespace

// The player's Font_EU archive, unpacked (NULL: not there); free() it
static unsigned char *font_archive(size_t *size) {
    if (!g_romfs_dir) return nullptr;
    char path[1200];
    const char *overlay = getenv("SAVAGEWIND_ROMFS_OVERLAY");
    FILE *file = nullptr;
    if (overlay && *overlay) {
        snprintf(path, sizeof path, "%s/Font/Font_EU.sbfarc", overlay);
        file = fopen(path, "rb");
    }
    if (!file) {
        snprintf(path, sizeof path, "%s/Font/Font_EU.sbfarc", g_romfs_dir);
        file = fopen(path, "rb");
    }
    if (!file) return nullptr;
    fseek(file, 0, SEEK_END); long length = ftell(file); rewind(file);
    if (length <= 0 || length > 16 * 1024 * 1024) { fclose(file); return nullptr; }
    std::vector<unsigned char> packed(length);
    bool read = fread(packed.data(), 1, length, file) == (size_t)length; fclose(file);
    return read ? yaz0_unpack(packed.data(), packed.size(), size) : nullptr;
}

static std::vector<Cell> g_game_cells;  // (game_fonts_add's glyphs, until game_fonts_fill)

void game_fonts_add(ImFontAtlas *atlas, const char *const *fonts, int n, const unsigned *chars, int nchars, ImFont **out) {
    for (int i = 0; i < n; i++) out[i] = nullptr;
    g_game_cells.clear();
    size_t size;
    unsigned char *archive = font_archive(&size);
    if (!archive) return;
    std::vector<unsigned> want(chars, chars + nchars);
    for (int i = 0; i < n; i++) {
        uint32_t base, lo, hi;
        if (sarc_find(archive, size, fonts[i], &base, &lo, &hi) >= 0)
            out[i] = append(atlas, archive + base + lo, hi - lo, want, g_game_cells);
    }
    free(archive);
}

void game_fonts_fill(ImFontAtlas *atlas) {
    if (g_game_cells.empty()) return;
    unsigned char *pixels; int w, h;
    atlas->GetTexDataAsAlpha8(&pixels, &w, &h);
    for (const Cell &cell : g_game_cells) {
        const ImFontAtlasCustomRect *r = atlas->GetCustomRectByIndex(cell.rect);
        for (unsigned y = 0; y < r->Height; y++)
            memcpy(pixels + (r->Y + y) * w + r->X, cell.pixels.data() + y * r->Width, r->Width);
    }
    LOG("[fonts] game fonts for the overlay: %zu glyphs\n", g_game_cells.size());
    g_game_cells.clear();
}

// What quick_hint_icons_redraw needs of the last load: the icons' font, their scale and their places in the atlas
static struct { std::vector<unsigned char> font; std::vector<unsigned> chars; std::vector<int> rects; int scale; ImFontAtlas *atlas; } g_icons;

// Making every font again for five icons froze the game for ~150 ms on a Steam Deck, at each change between its controls
// and its trackpad or gyroscope used as a mouse (#1744).
bool quick_hint_icons_redraw(ImFontAtlas *atlas) {
    if (g_icons.atlas != atlas || g_icons.rects.empty() || !atlas->TexPixelsAlpha8) return false;
    ImFontAtlas scratch;  // (append places glyphs in an atlas: only their pixels are used)
    std::vector<Cell> cells;
    if (!append(&scratch, g_icons.font.data(), g_icons.font.size(), g_icons.chars, cells, true, g_icons.scale) ||
        cells.size() != g_icons.rects.size()) return false;
    for (size_t i = 0; i < cells.size(); i++) {
        const ImFontAtlasCustomRect *r = atlas->GetCustomRectByIndex(g_icons.rects[i]);
        if (cells[i].pixels.size() != (size_t)r->Width * r->Height) return false;
    }
    for (size_t i = 0; i < cells.size(); i++) {
        const ImFontAtlasCustomRect *r = atlas->GetCustomRectByIndex(g_icons.rects[i]);
        for (unsigned y = 0; y < r->Height; y++)
            for (unsigned x = 0; x < r->Width; x++) {
                size_t at = (size_t)(r->Y + y) * atlas->TexWidth + r->X + x;
                unsigned char a = cells[i].pixels[(size_t)y * r->Width + x];
                atlas->TexPixelsAlpha8[at] = a;
                if (atlas->TexPixelsRGBA32) atlas->TexPixelsRGBA32[at] = IM_COL32(255, 255, 255, a);
            }
    }
    return true;
}

bool quick_hint_fonts_ready(void) {
    return !g_sharp.sheets.empty() && g_sharp.seen != text_redraw_generation() && g_sharp.draw();
}

void quick_hint_fonts_load(ImFontAtlas *atlas, ImFont **text, ImFont **buttons, int scale, const char *cache_dir) {
    *text = *buttons = nullptr;
    g_icons.rects.clear();
    if (!g_romfs_dir) return;
    char path[1200];
    FILE *file = nullptr;
    if (mods_find_file("", "Font/Font_EU.sbfarc", path, sizeof path, nullptr, 0)) {
        file = fopen(path, "rb");
    }
    if (!file) {
        snprintf(path, sizeof path, "%s/Font/Font_EU.sbfarc", g_romfs_dir);
        file = fopen(path, "rb");
    }
    if (!file) return;
    fseek(file, 0, SEEK_END); long length = ftell(file); rewind(file);
    if (length <= 0 || length > 16 * 1024 * 1024) { fclose(file); return; }
    std::vector<unsigned char> packed(length);
    bool read = fread(packed.data(), 1, length, file) == (size_t)length; fclose(file);
    if (!read) return;
    size_t size;
    unsigned char *archive = yaz0_unpack(packed.data(), packed.size(), &size);
    if (!archive) return;
    std::vector<unsigned> chars;
    for (unsigned c = 32; c < 127; c++) chars.push_back(c);
    // (and Cheats > Collectible hints on the map's labels, with the tower regions' names in the game's language)
    std::vector<const char *> labels = {tr("Sort"), tr("Drop"), tr("Back"), tr("Replace"), tr("Korok seeds"), tr("Shrines"),
                                         tr("Korok seed"), tr("Shrine"), tr("Hints")};
    for (int i = 0; i < COLLECT_REGIONS; i++)
        if (const char *name = collectibles_region_name(i)) labels.push_back(name);
    for (const char *label : labels) {
        while (*label) {
            unsigned code; int n = ImTextCharFromUtf8(&code, label, nullptr);
            if (!n) break;
            label += n;
            if (code >= 127 && code <= 0xffff && std::find(chars.begin(), chars.end(), code) == chars.end()) chars.push_back(code);
        }
    }
    std::vector<unsigned> icons;
    for (unsigned c = 0xe040; c <= 0xe043; c++) icons.push_back(c);
    icons.push_back(0xe061);  // (D-pad Down: Cheats > Collectible hints on the map's prompt)
    std::vector<Cell> cells;
    for (int i = 0; i < 2; i++) {
        uint32_t base, lo, hi;
        if (sarc_find(archive, size, i ? "External_00.bffnt" : "Normal_00.bffnt", &base, &lo, &hi) < 0) continue;
        size_t first = cells.size();
        *(i ? buttons : text) = append(atlas, archive + base + lo, hi - lo, i ? icons : chars, cells, i != 0, scale, cache_dir);
        if (!i) continue;
        g_icons.font.assign(archive + base + lo, archive + base + hi);
        g_icons.chars = icons, g_icons.scale = scale, g_icons.atlas = atlas;
        for (size_t c = first; c < cells.size(); c++) g_icons.rects.push_back(cells[c].rect);
    }
    free(archive);
    if (cells.empty()) return;
    unsigned char *pixels; int w, h;
    atlas->GetTexDataAsAlpha8(&pixels, &w, &h);
    for (const Cell &cell : cells) {
        const ImFontAtlasCustomRect *r = atlas->GetCustomRectByIndex(cell.rect);
        for (unsigned y = 0; y < r->Height; y++)
            memcpy(pixels + (r->Y + y) * w + r->X, cell.pixels.data() + y * r->Width, r->Width);
    }
    LOG("[quick-hint] loaded game bitmap fonts (%zu glyphs)\n", cells.size());
}
