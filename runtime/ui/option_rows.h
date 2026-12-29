// Settings pages in two panes (runtime/ui/option_rows.mm): option rows on the left - an uppercase label, the value on
// the right (brighter when it isn't the default) - and the selected (controller) or hovered (mouse) row's description on
// the right, instead of tooltips. A / click changes a row (toggle / next value), left / right step it.
//
//   opt_begin("##video", scale);
//   opt_section("Display");
//   if (opt_toggle("Room reverb", &g_settings.reverb, true, "The room reverb effect.")) settings_save();
//   opt_end();
#pragma once

// footer: room is kept under the rows' card for a bar of buttons (opt_footer), which stays in sight while the rows scroll
void opt_begin(const char *id, float scale, bool footer = false);
// Use the containing page's scroll area and show row descriptions in tooltips.
void opt_begin_inline(const char *id, float scale);
void opt_end_inline(void);
// A section header; after opt_fold_sections one that folds: its rows (up to the next section or opt_end) are skipped
// while it is folded
void opt_section(const char *title);
// (right after opt_begin) this page's sections fold and unfold, the first one open to begin with
// first_open: the page's first section starts open (else every section starts folded)
void opt_fold_sections(bool first_open = true);
// the rows being drawn are in a folded section (a caller's own widgets between rows skip themselves)
bool opt_section_collapsed(void);
bool opt_toggle(const char *label, bool *v, bool def, const char *desc);
// item toggle: label as written (upper = false), optional value_override (else On/Off), highlighted while *v is true
bool opt_toggle_item(const char *label, bool *v, const char *value_override, const char *desc);
// wrap: past the last value back to the first (and the other way); false: stops at the ends
bool opt_choice(const char *label, int *v, const char *const *names, int n, int def, const char *desc, bool wrap = true);
// an item in an order (a mod): the item switch, then arrows on the right to move it up (higher) or down (lower) -
// clicked, or LB / RB on a controller and Page Up / Page Down while the row is selected. can_up / can_down: the ends.
// Returns OPT_ORDER_TOGGLED (*v flipped), OPT_ORDER_UP, OPT_ORDER_DOWN or 0.
enum { OPT_ORDER_TOGGLED = 1, OPT_ORDER_UP, OPT_ORDER_DOWN };
int opt_order_item(const char *label, bool *v, const char *value_override, bool can_up, bool can_down, const char *desc);
// item choice: values shown verbatim without tr() and label casing controlled by upper (default false)
bool opt_choice_item(const char *label, int *v, const char *const *names, int n, int def, const char *desc,
                     bool wrap = true, bool upper = false);
// a long choice: A / click opens the values as a list (*picked: one was picked there), left / right step through them
bool opt_list(const char *label, int *v, const char *const *names, int n, int def, const char *desc, bool *picked);
// A dropdown: the value in a box with ▼; a click (A, Enter) opens the list, left / right don't step through it
bool opt_dropdown(const char *label, int *v, const char *const *names, int n, int def, const char *desc);
// a choice where some values can't be picked yet (avail[i] false: shown greyed when stepped onto, never stored): *v
// keeps the last available value, *shown is the one on screen (-1: *v). True when *v changed. wrap: as opt_choice's
bool opt_choice_avail(const char *label, int *v, int *shown, const char *const *names, const bool *avail, int n, int def,
                      const char *desc, bool wrap = true);
// steps of `step` between lo and hi; fmt formats the value (e.g. "%gx")
bool opt_slider(const char *label, float *v, float lo, float hi, float step, float def, const char *fmt, const char *desc);
// whole numbers lo..hi in steps of `step` (holding left / right speeds up); fmt formats it (e.g. "%d rupees"), lo_name
// (if given) is shown for lo instead (e.g. "Any")
bool opt_int(const char *label, int *v, int lo, int hi, int step, int def, const char *fmt, const char *desc,
             const char *lo_name = NULL);
// an action: true when activated
bool opt_button(const char *label, const char *desc);
// one of a set of choices (a ring on the right, filled when selected); true when chosen
bool opt_radio(const char *label, bool selected, const char *desc);
// an action / item row with a value on the right (upper: the label in capitals, as option rows; false: as written,
// e.g. a folder); true when activated
bool opt_action(const char *label, const char *value, const char *desc, bool upper = true);
// text: the value shown on the right (hint when empty); A / click turns the row into a text field (the on-screen
// keyboard with a controller). True when Enter / the keyboard confirmed a change.
#include <stddef.h>
bool opt_text(const char *label, char *buf, size_t cap, const char *hint, const char *desc);
// that text row is being edited (its buffer is the user's: don't overwrite it)
bool opt_text_editing(const char *label);
// the next row is shown greyed out and can't be changed (e.g. not usable in this mode)
void opt_disable_next(void);
// the next opt_choice_avail's value isn't greyed: it can't be picked there, but it is what is set
void opt_value_set_next(void);
// how far a row's label is from the row's left edge: for a caller's own text between rows
float opt_label_margin(void);
// rows after this sit one step in (+1) or back out (-1): options that belong to the row above
void opt_indent(int step);
// Buttons, for the actions a page is for (a row looks like a setting, and those were missed): primary (filled with the
// accent: the next step), danger (red outline: can't be undone) or secondary (dark, bordered). value, when not empty,
// follows the label (e.g. "Working..."); desc shows on the right as a row's; opt_disable_next greys the next one.
// True when activated. (The same values as ui_theme.h's UI_BTN_*.)
enum { OPT_BUTTON_SECONDARY, OPT_BUTTON_PRIMARY, OPT_BUTTON_DANGER };
// a button among the rows, as wide as a row
bool opt_action_button(const char *label, const char *value, const char *desc, int kind);
// The page's main actions (opt_begin with footer): ends the rows' card and starts the bar under it, n buttons side by
// side in the order drawn. Without a footer the buttons go among the rows.
void opt_footer(int n);
bool opt_footer_button(const char *label, const char *value, const char *desc, int kind);
void opt_end(void);
// A picture shown above the description while the row just drawn is hovered / selected (the Saves tab's save
// pictures). Call it right after the row, every frame it is drawn; tex is the backend's ImTextureID.
void opt_desc_image(unsigned long long tex, int w, int h);
// An RGBA8 picture as the backend's ImTextureID (runtime/ui/saves_tab.mm), and giving it back
unsigned long long ui_texture_rgba(const unsigned char *px, int w, int h);
void ui_texture_free(unsigned long long tex);
// The Search page (runtime/ui/menu.mm tab_search). Between opt_collect(list) and opt_collect(NULL) the rows are not
// drawn: each one is added to the list. opt_collecting: a page's own widgets between rows skip themselves
#include <string>
#include <vector>
struct OptFound { std::string label, desc, section; int page = 0; };  // (English, as the rows give them)
void opt_collect(std::vector<OptFound> *into);
bool opt_collecting(void);
// the same for rows and headers drawn without these functions; opt_collect_hint: the text under the last row
bool opt_collect_row(const char *label, const char *desc);  // true: collecting (don't draw it)
bool opt_collect_section(const char *title);
void opt_collect_hint(const char *text);
// The row of that name, in that section, takes the cursor and scrolls into view when its page draws it, its section
// unfolded. opt_goto_hit: for a row drawn without these functions (true: it is the one); opt_goto_tick: once a frame
void opt_goto(const char *label, const char *section);
bool opt_goto_hit(const char *label);
void opt_goto_tick(void);
// the next page's first row takes the controller's cursor (Down on the tab bar: ImGui's own pick across the nested
// panes was unreliable - some tabs went to a row further down, some nowhere). Cleared by the next opt_begin / call.
void opt_focus_first(bool on);
// restore focus to the page's last focused row (if any) instead of jumping to the first row
void opt_restore_focus(bool on);
