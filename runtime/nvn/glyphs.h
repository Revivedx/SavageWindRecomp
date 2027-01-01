// Button icons for the device in use (runtime/nvn/glyphs.c): the game's button glyph font sheet, redrawn.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The texture at addr (format: NVN format, w x h texels) is a button glyph sheet: lin holds its texels as uploaded
// (linear rows of 4x4 BC4 blocks, wb x hb); they are replaced by the glyphs for the current device. Returns true when
// the texture is such a sheet (whether or not it changed it).
bool glyphs_apply(uint64_t addr, uint64_t pool_lo, uint64_t pool_hi, uint32_t format, uint32_t w, uint32_t h,
                  uint8_t *lin, uint32_t wb, uint32_t hb);

// A button pack mod's own External_00.bffnt (f: n bytes; NULL: none this boot), from fs.c: its sheet is recognised too,
// and its icons are moved between its cells per the controller bindings (keys drawn into them with the keyboard).
void glyphs_pack_font(const uint8_t *f, size_t n);
// w x h is the size of a button glyph sheet (the game's or a pack's)
bool glyphs_sheet_dims(uint32_t w, uint32_t h);

// Gameplay > Sharper text: the texture at addr is that sheet (create_image gives it a larger image)
bool glyphs_sheet_known(uint64_t addr, uint64_t pool_lo, uint64_t pool_hi, uint32_t format, uint32_t w, uint32_t h);
// The sheet drawn k (2 to 4) times larger for the current device: out gets (w * k) x (h * k) R8 texels, rows in the
// sheet's own order; lin as for glyphs_apply. False, with the texels only enlarged, when its memory holds something else.
bool glyphs_draw_sheet(uint64_t addr, uint64_t pool_lo, uint64_t pool_hi, uint32_t format, uint32_t w, uint32_t h,
                       const uint8_t *lin, uint32_t wb, uint32_t hb, uint32_t k, uint8_t *out);

// The same in two steps, the second on any thread: what the sheet is drawn from now (free() it; NULL: it isn't one), with a
// key that is the same for the same icons, and the drawing, k (1 to 4) times larger.
typedef struct GlyphSheetJob GlyphSheetJob;
GlyphSheetJob *glyphs_sheet_job(uint64_t addr, uint64_t pool_lo, uint64_t pool_hi, uint32_t format, uint32_t w, uint32_t h,
                                const uint8_t *lin, uint32_t wb, uint32_t hb, uint64_t *key);
void glyphs_sheet_draw(const GlyphSheetJob *j, uint32_t k, uint8_t *out);

// The same for the HUD's button textures (R8 masks, w x h texels, rows `row` bytes apart in lin): true when the texture
// is one of them.
bool glyphs_apply_layout(uint32_t format, uint32_t w, uint32_t h, uint8_t *lin, uint32_t row);
// One of those textures (R8 texels, deswizzled)?
bool glyphs_is_layout_icon(uint32_t w, uint32_t h, const uint8_t *lin, uint32_t row);
// Sharper text: such a texture drawn s (2 to 4) times larger into out ((w * s) x (h * s) R8 texels); false, with the
// texels only enlarged, when it isn't one
bool glyphs_draw_layout(uint32_t w, uint32_t h, const uint8_t *lin, uint32_t row, uint32_t s, uint8_t *out);

// Changes whenever the icons to draw change (device, bindings, setting): sheets uploaded under another one go up again.
uint32_t glyphs_generation(void);
// The same without the menu pointer's state: what the overlay's fonts are made for (their icons are the face buttons).
uint32_t glyphs_font_generation(void);

// The diamond vertex (0: East, 1: South, 2: North, 3: West) for each Switch face button (A, B, X, Y) on the HUD.
void glyphs_hud_positions(int pos[4]);
// Those come from button_layout in savagewind.ini, not from the bindings
bool glyphs_hud_layout_drawn(void);
// The vertex where a controller button (SDL_GAMEPAD_BUTTON_*) is, with those positions; -1: not a face button.
int glyphs_hud_corner(int host, const int pos[4]);
// The controller button at the vertex of Switch face button i (0..3: A B X Y): what its dim letter shows.
int glyphs_hud_letter_host(int i, const int pos[4]);
// The HUD's layouts were patched with these positions (runtime/services/fs.c, when the game files are opened).
void glyphs_hud_positions_built(const int pos[4]);
// True when glyphs_hud_positions differs from the layout the HUD has this boot (bindings or HUD button layout changed
// since): the diamond moves at the next start. False before the HUD is built (the start screen).
bool glyphs_hud_positions_stale(void);
// The character the dim letter of Switch face button btn (0..3: A B X Y) in that diamond is written as
// (runtime/services/fs.c): a cell of the icon font no prompt uses, drawn as the controller's button in that place, while
// the prompts' own A B X Y follow the actions in play (Jump moved to A: "Jump" shows A, the diamond still shows Y).
int glyphs_letter_code(int btn);
// That character's glyph index in External_00.bffnt (its CWDH entry: runtime/services/fs.c makes it the letter's width)
int glyphs_letter_index(int btn);

// The device the Controls page and the tips draw instead of the Switch (runtime/nvn/hw_illust.c HW_DEVICE_*), -1 for
// the Switch: Button icons' device, or on Automatic the controller connected. Decided when the game files are opened
// (the layouts are patched then): another one shows from the next start.
int glyphs_console(void);
bool glyphs_console_stale(void);  // another one would be drawn from the next start
// Active controller family for button prompts (0 Nintendo/Switch, 1 Xbox, 2 PlayStation, 3 Steam Deck).
int glyphs_pad_family(void);
// The icons the prompts show now (ICONS_*, never ICONS_AUTO): Button icons' choice, or on Automatic the device in use
int glyphs_icons(void);
