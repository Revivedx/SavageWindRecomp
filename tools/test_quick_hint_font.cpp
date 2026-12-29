// Exercise real game-font decoding without booting the guest. Supply a RomFS
// directory from the user's dump; no font fixtures are stored in the repository.
#include <assert.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <SDL3/SDL.h>
#include "../runtime/ui/quick_hint_font.mm"
extern "C" {
#include "../runtime/settings.h"
#include "../runtime/input_bind.h"
#include "../runtime/game_sites.h"
const char *g_romfs_dir;
Settings g_settings;
static int device = DEVICE_PAD, family;
int input_last_device(void) { return device; }
extern "C" bool input_menu_ab_swapped(void) { return false; }
int input_pad_family(void) { return family; }
bool settings_steam_deck(void) { return false; }
bool pc_cursor_preview_active(void) { return false; }
bool pc_cursor_sensor_active(void) { return false; }
bool rt_resource(const char *name, const char *dev_rel, char *out, size_t cap) {
    (void)name;
    snprintf(out, cap, "%s", dev_rel);
    FILE *file = fopen(out, "rb");
    if (!file) return false;
    fclose(file);
    return true;
}
// Reached by glyphs.c and runtime/hle/bindings.c, which the font loader links; none is exercised here.
GameSites g_site;  // (no game: bindings.c finds no HUD prompt)
uint64_t rt_log_bytes;  // (rt.h's LOG: runtime/dispatch.c)
void rt_log_capped(void) {}
bool framepace_dialogue_ui(void) { return false; }
bool framepace_in_event(void) { return false; }
bool input_cam_live(void) { return false; }
bool input_pad_id_sensor_only(SDL_JoystickID id) { (void)id; return false; }  // (runtime/hle/input.c)
bool input_toggle_sprint_action(bool held) { return held; }  // (runtime/hle/input.c)
uint64_t framepace_period_ns(void) { return 0; }
const char *collectibles_region_name(int) { return NULL; }  // (runtime/collectibles.c: no region labels)
// (runtime/gamefs.c, without its .nup half: a file on the disk)
uint8_t *gf_load(const char *path, size_t max, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    uint8_t *data = size >= 0 && (size_t)size <= max ? (uint8_t *)malloc((size_t)size + 1) : NULL;
    rewind(f);
    if (data && fread(data, 1, (size_t)size, f) != (size_t)size) free(data), data = NULL;
    if (data) data[size] = 0, *n = (size_t)size;
    fclose(f);
    return data;
}
}
const char *tr(const char *s) {
    return !strcmp(s, "Sort") ? "Сортировать" : !strcmp(s, "Drop") ? "Выбросить" : !strcmp(s, "Back") ? "Назад" : !strcmp(s, "Replace") ? "Заменить" : s;
}

static std::vector<unsigned char> button_mask(int kind) {
    ImGui::CreateContext();
    ImFontAtlas *atlas = ImGui::GetIO().Fonts;
    atlas->AddFontDefault();
    g_settings.button_icons = kind;
    ImFont *text, *buttons;
    quick_hint_fonts_load(atlas, &text, &buttons);
    assert(buttons);
    unsigned char *pixels; int w, h;
    atlas->GetTexDataAsAlpha8(&pixels, &w, &h);
    const ImFontGlyph *g = buttons->FindGlyphNoFallback(0xe042);
    assert(g && g->Visible);
    std::vector<unsigned char> result;
    for (int y = (int)(g->V0 * h); y < (int)(g->V1 * h); y++)
        for (int x = (int)(g->U0 * w); x < (int)(g->U1 * w); x++) result.push_back(pixels[y * w + x]);
    ImGui::DestroyContext();
    return result;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    unsetenv("SAVAGEWIND_ROMFS_OVERLAY");
    bind_reset(BIND_DEV_PAD);
    bind_reset(BIND_DEV_KEY);
    g_settings.button_icons = ICONS_NINTENDO;
    ImGui::CreateContext();
    ImFontAtlas *atlas = ImGui::GetIO().Fonts;
    atlas->AddFontDefault();
    ImFont *text, *buttons;
    g_romfs_dir = "/nonexistent";
    quick_hint_fonts_load(atlas, &text, &buttons);
    assert(!text && !buttons); // missing optional resources preserve fallback
    g_romfs_dir = argv[1];
    quick_hint_fonts_load(atlas, &text, &buttons);
    assert(text && buttons);
    assert(text->FindGlyphNoFallback(0x440)); // Cyrillic р from the translated Sort label
    assert(text->FindGlyphNoFallback(0x412)); // Cyrillic В from Drop
    assert(text->FindGlyphNoFallback(0x44b)); // ы from Drop
    assert(text->FindGlyphNoFallback(0x417)); // З from Replace
    assert(text->FindGlyphNoFallback(0x43c)); // м from Replace
    assert(text->FindGlyphNoFallback(0x435)); // е from Replace
    assert(text->FindGlyphNoFallback(0x43d)); // н from Replace
    assert(text->FindGlyphNoFallback(0x421)); // С appears only in the translated Sort label
    assert(buttons->FindGlyphNoFallback(0xe041));
    assert(text->CalcTextSizeA(32, FLT_MAX, 0, "Сортировать").x > 100);
    const ImFontGlyph *a = text->FindGlyphNoFallback('A');
    assert(a && a->Visible && a->AdvanceX > 15);
    unsigned char *rgba; int w, h;
    atlas->GetTexDataAsRGBA32(&rgba, &w, &h);
    assert(w > 0 && h > 0);
    // Native letters and icon masks must contain coverage, not blank rectangles.
    const ImFontGlyph *masks[] = {a, buttons->FindGlyphNoFallback(0xe041)};
    for (const ImFontGlyph *g : masks) {
        int lit = 0;
        for (int y = (int)(g->V0 * h); y < (int)(g->V1 * h); y++)
            for (int x = (int)(g->U0 * w); x < (int)(g->U1 * w); x++)
                lit += rgba[(y * w + x) * 4 + 3] > 128;
        assert(lit > 30);
    }
    // Invalid font headers must fail without registering custom cells.
    unsigned char damaged[128] = {};
    std::vector<Cell> cells;
    assert(!append(atlas, damaged, sizeof damaged, {65}, cells));
    assert(!append(atlas, damaged, 4, {65}, cells));
    assert(cells.empty());
    ImGui::DestroyContext();

    auto native = button_mask(ICONS_NINTENDO);
    auto xbox = button_mask(ICONS_XBOX);
    auto ps = button_mask(ICONS_PLAYSTATION);
    auto keyboard = button_mask(ICONS_KEYBOARD);
    assert(native != xbox && xbox != ps && ps != keyboard);
    g_bind_pad[BIND_X] = SDL_GAMEPAD_BUTTON_SOUTH;
    auto ps_remapped = button_mask(ICONS_PLAYSTATION);
    assert(ps_remapped != ps);
    g_bind_key[BIND_X] = SDL_SCANCODE_Q;
    auto key_remapped = button_mask(ICONS_KEYBOARD);
    assert(key_remapped != keyboard);
    g_bind_key[BIND_X] = BIND_MOUSE + SDL_BUTTON_RIGHT;
    auto mouse = button_mask(ICONS_KEYBOARD);
    assert(mouse != key_remapped);
    device = DEVICE_PAD; family = 2;
    assert(button_mask(ICONS_AUTO) == ps_remapped);
    device = DEVICE_KEYBOARD;
    assert(button_mask(ICONS_AUTO) == mouse);
    // A controller picked in Button icons keeps its buttons while the keyboard and mouse are in use: a Steam Deck's
    // trackpad camera is a mouse (#1770)
    assert(button_mask(ICONS_PLAYSTATION) == ps_remapped);

    // A synthetic replacement sheet must retain its own art, like a mod.
    std::vector<unsigned char> modified(0x20000, 0), linear(0x20000, 0x5a), before = linear;
    uint64_t source = (uintptr_t)modified.data();
    assert(!glyphs_apply(source, source, source + modified.size(), 0x49, 256, 1024,
                         linear.data(), 64, 256));
    assert(linear == before);

    // A replacement archive takes precedence over the base game's font. Use
    // deliberately invalid synthetic bytes, never a bundled game fixture.
    char overlay[] = "/tmp/quick-sort-font-XXXXXX";
    assert(mkdtemp(overlay));
    std::string directory = std::string(overlay) + "/Font";
    std::string file = directory + "/Font_EU.sbfarc";
    assert(!mkdir(directory.c_str(), 0700));
    FILE *replacement = fopen(file.c_str(), "wb");
    assert(replacement && fwrite("synthetic", 1, 9, replacement) == 9);
    fclose(replacement);
    setenv("SAVAGEWIND_ROMFS_OVERLAY", overlay, 1);
    ImGui::CreateContext();
    atlas = ImGui::GetIO().Fonts;
    atlas->AddFontDefault();
    quick_hint_fonts_load(atlas, &text, &buttons);
    assert(!text && !buttons);
    ImGui::DestroyContext();
    unsetenv("SAVAGEWIND_ROMFS_OVERLAY");
    assert(!unlink(file.c_str()) && !rmdir(directory.c_str()) && !rmdir(overlay));
    puts("ok: bitmap text, Cyrillic, four icon families, pad/key/mouse remaps, Auto, modified sheets and overlay precedence");
}
