// Control remapping (runtime/hle/bindings.c): per-action host bindings and the raw Switch layer. Edited from
// the in-game menu's Controls tab and the start screen (runtime/ui/controls_ui.mm), saved in savagewind.ini.
// The runtime overlay and launcher keep fixed navigation shortcuts. The game's menus read the raw Switch layer.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef union SDL_Event SDL_Event;

// Switch inputs, in nn::hid button-bit order (runtime/hle/input.c BTN_*), then the keyboard's stick directions.
enum {
    BIND_A, BIND_B, BIND_X, BIND_Y, BIND_LSTICK, BIND_RSTICK, BIND_L, BIND_R, BIND_ZL, BIND_ZR, BIND_PLUS, BIND_MINUS,
    BIND_LEFT, BIND_UP, BIND_RIGHT, BIND_DOWN,
    BIND_PAD_COUNT,                                      // controller: the 16 buttons (its sticks stay the sticks)
    BIND_LS_UP = BIND_PAD_COUNT, BIND_LS_DOWN, BIND_LS_LEFT, BIND_LS_RIGHT,
    BIND_RS_UP, BIND_RS_DOWN, BIND_RS_LEFT, BIND_RS_RIGHT,
    BIND_WALK,                                           // held: left stick at 40%, keyboard or controller
    BIND_TILT,                                           // held: mouse / sensorless controller sticks tilt (motion)
    BIND_GYRO_UP, BIND_GYRO_DOWN, BIND_GYRO_LEFT, BIND_GYRO_RIGHT,  // key or controller button: virtual gyro during a shrine
    BIND_GYRO_TURN_LEFT, BIND_GYRO_TURN_RIGHT, BIND_GYRO_CENTER,    // apparatus (runtime/hle/motion.c motion_keyboard)
    BIND_FLY,                                            // toggles fly mode (control endpoint builds, runtime/control_fly.c)
    BIND_MENU_SUBTAB_PREV, BIND_MENU_SUBTAB_NEXT,        // pause menu sub-tab switch (mirrors right stick left/right)
    BIND_CONSOLE,                                        // opens/closes the console (runtime/ui/menu.mm; keyboard only)
    BIND_DURABILITY,                                     // inventory and Quick Replace only
    BIND_MAP_PLACES,                                     // the game's map with Cheats > Interactive map on: opens it
    BIND_ARMOR_NEXT, BIND_ARMOR_PREV,                    // in play: the next / previous armor set (runtime/equip_set.c)
    BIND_KEY_COUNT                                       // keyboard: buttons + both sticks + walk + tilt + gyro + fly + sub-tab + console + durability + map + armor sets
};
// BIND_DEV_ANY (a capture only): the next press of either device is taken, a controller button for the controller side,
// a key or mouse button for the keyboard side (only the stick-direction slots ignore the controller)
enum { BIND_DEV_PAD, BIND_DEV_KEY, BIND_DEV_ANY };
// Gyro grouping is for the UI. Walk, Tilt and gyro bindings allow duplicates on both devices and never take part
// in swaps, including when a legacy slot is rebound to their input. Other host slots keep their shared context.
static inline bool bind_key_gyro(int slot) { return slot >= BIND_GYRO_UP && slot <= BIND_GYRO_CENTER; }
// A shortcut of one menu: it may share its key with anything (the stick click with gameplay crouch). The armor sets' too:
// putting one on a button never leaves the game's menus without it.
static inline bool bind_slot_shares(int slot) { return slot >= BIND_DURABILITY && slot <= BIND_ARMOR_PREV; }
static inline bool bind_key_same_context(int a, int b) {
    if (bind_slot_shares(a) || bind_slot_shares(b)) return false;
    if ((a == BIND_MENU_SUBTAB_PREV || a == BIND_MENU_SUBTAB_NEXT) &&
        (b == BIND_MENU_SUBTAB_PREV || b == BIND_MENU_SUBTAB_NEXT))
        return true;
    return (a < BIND_WALK || a > BIND_GYRO_CENTER) && (b < BIND_WALK || b > BIND_GYRO_CENTER) &&
           a != BIND_MENU_SUBTAB_PREV && a != BIND_MENU_SUBTAB_NEXT &&
           b != BIND_MENU_SUBTAB_PREV && b != BIND_MENU_SUBTAB_NEXT;
}
// A keyboard binding can also be a mouse button: BIND_MOUSE + SDL_BUTTON_LEFT (1) .. SDL_BUTTON_X2 (5), past every
// SDL scancode.
#define BIND_MOUSE 0x400
#define BIND_MOUSE_LAST (BIND_MOUSE + 5)
// What the player uses (runtime/hle/input.c input_last_device)
enum { DEVICE_KEYBOARD, DEVICE_PAD };
int input_last_device(void);
int input_pad_family(void);  // the open controller: 0 Nintendo / other / none, 1 Xbox, 2 PlayStation, 3 Steam Deck
bool input_window_focused(void);
bool input_menu_ab_swapped(void);  // a game menu is up with game_menu_swap_ab on (confirm_button.h)
bool input_pad_focused(void);  // the controller device with Controls > Controller in background on
#define BIND_VALVE_VENDOR 0x28de  // (USB vendor of the Steam Deck's controls and of Steam Input's virtual pads)
#define BIND_DECK_PRODUCT 0x1205  // (the Steam Deck's controls, read directly)
// A controller's family for its icons and drawings (the numbers above), from what SDL says of it (type, USB vendor and
// product, name; first: the first Valve pad opened); runtime/hle/bindings.c
int bind_pad_family(int type, int vendor, int product, const char *name, bool first);

// The letters printed on a controller (Controls > Letters on this controller, #807), kept by its USB vendor and product
enum { PAD_LETTERS_AUTO, PAD_LETTERS_NINTENDO, PAD_LETTERS_XBOX, PAD_LETTERS_COUNT };
int bind_pad_letters(int vendor, int product);
// Automatic at once; the other two ask for a press of the bottom button first (bind_capture_event takes it)
void bind_pad_letters_choose(int vendor, int product, int letters);
int bind_pad_letters_asking(int *ms_left);  // the choice waiting for that press, PAD_LETTERS_AUTO: none
// Main thread, every turn of the window's loop: gives the connected controllers the button order their entry asks for.
// true: an entry or the connected controllers changed since the last call
bool bind_pad_letters_update(void);
void bind_pad_connected(void);
void bind_pad_restarted(void);  // (input.c: SDL's controllers were started again)
// The controller the Controls page is about: the one last noted while it is connected, else the first one (0: none)
void bind_pad_note(uint32_t id);  // (an SDL_JoystickID: not every file here has SDL)
uint32_t bind_pad_current(void);

// Controller binding values: an SDL_GamepadButton, or the analog triggers as buttons
enum { PADB_LTRIGGER = 26 /* SDL_GAMEPAD_BUTTON_COUNT */, PADB_RTRIGGER, PADB_HOST_COUNT };

extern int16_t g_bind_pad[BIND_KEY_COUNT];  // PADB value, -1 = none; use bind_pad_slot (stick directions stay keyboard-only)
extern int16_t g_bind_key[BIND_KEY_COUNT];  // SDL_Scancode or BIND_MOUSE + button per input (0 = none)
extern int16_t g_bind_pad2[BIND_KEY_COUNT]; // optional secondary PADB value, -1 = none
extern int16_t g_bind_key2[BIND_KEY_COUNT]; // optional secondary SDL_Scancode or BIND_MOUSE + button (0 = none)
// BIND_MAP_PLACES until it is given a binding of its own: what D-pad Down is bound to
#define BIND_FOLLOW (-2)
int bind_host(int dev, int slot, bool alt); // what the slot answers to now, with that
bool bind_pad_slot(int slot);               // raw buttons, walk, tilt, gyro and fly; false for stick directions

const char *bind_input_name(int slot);         // "Pause menu", "Move forward", "Camera up"...
const char *bind_tab_help(int slot);           // what the pause menu's tab and sub-tab rows switch (NULL: other rows)
const char *bind_input_group(int slot);        // "gyro" for the seven gyro slots, NULL otherwise
const char *bind_pad_label(int host, int fam); // controller button in the pad family's own words (fam: input_pad_family)
const char *bind_key_label(int scancode);
int bind_label_family(void);                   // the connected controller's family (also on the start screen)
void bind_reset(int dev);
void bind_clear_keyboard(void);                // clears all gameplay keyboard bindings (controls_ui.mm)
bool bind_keyboard_cleared(void);              // true when all gameplay keyboard slots & non-hidden actions are cleared
int bind_confirm(void);                        // CONFIRM_* (confirm_button.h): where the bindings have confirm and back
void bind_confirm_at(bool bottom);             // confirm at the bottom and back on the right, or the other way round, with their actions
bool bind_ab_swapped(void);                    // A on the bottom face button and B on the right one (the Xbox convention)
void bind_reset_slot(int slot);              // one input (or action: BIND_ACTION + id) back to its defaults, both devices
bool bind_is_default(int dev);
bool bind_is_default_slot(int dev, int slot);

// "Click a binding, then press": begun from the UI; the next press (any thread's SDL event) is taken. Escape cancels,
// as does BIND_CAPTURE_MS without a press. On a conflict the two inputs swap.
#define BIND_CAPTURE_MS 5000
void bind_capture_begin(int dev, int slot);
void bind_capture_begin_alt(int dev, int slot, bool alt);
void bind_capture_begin_whole(int dev, int slot);  // the press moves the input with all its actions (bind_move_whole)
bool bind_capture_is_alt(void);
void bind_capture_cancel(void);
// capturing: dev / slot (else -1), ms left
bool bind_capture_active(int *dev, int *slot, int *ms_left);
// Main thread, before anything else sees the event: true = consumed by a capture
bool bind_capture_event(const SDL_Event *e);
// Last change for the UI: 0 none, 1 set, 2 swapped (with *other), 3 cancelled, 4 timed out, 5 reset, 6 confirm and back moved, 7 keyboard cleared,
// 8 set, and *other left with none; 9 a controller's letters set; *serial bumps
int bind_last_result(int *dev, int *slot, int *other, int *serial);

// savagewind.ini: bind_pad_<input> / bind_key_<input> (only the ones that differ from the defaults are written)
bool bind_settings_load(const char *key, const char *val);
void bind_settings_save(FILE *f);

// bind_* names (savagewind.ini): Switch input "a", "zl", "ls_up"... -> slot; controller button "south"... -> PADB value
int bind_slot_from_name(const char *name);
int bind_pad_from_name(const char *name);

// ---- Per-action bindings
// The game asks "is action N held / pressed" through two functions (tools/patches.py _act_query); each action reads one
// Switch button (a table in the game: several actions share a button). Every action owns an explicit host key and
// controller binding, initially copied from that button's factory defaults for 1.9.0. An action differing on either
// device reads both host bindings directly. A factory-default action leaves the game to answer from its Switch layer,
// preserving JumpButtonChange and raw Switch injection. Before act_schema = 2, legacy ini raw-button rebinds migrate
// for action/device pairs without an act_* line. Menus also use the Switch layer. input.c publishes host state.
#define ACT_COUNT 41
// Not one of the game's: its ledge prompt (climbing down from an edge) on a binding of its own. For act_set and act_set2,
// and in the ini (act_key_41 = ...)
#define ACT_CLIMB_DOWN 41
enum { ACT_FOLLOW = -1, ACT_NONE = -2 };
extern int16_t g_act_key[ACT_COUNT];  // SDL_Scancode / BIND_MOUSE + button, or ACT_NONE
extern int16_t g_act_pad[ACT_COUNT];  // PADB value or ACT_NONE
extern int16_t g_act_key2[ACT_COUNT]; // optional secondary key, or ACT_NONE
extern int16_t g_act_pad2[ACT_COUNT]; // optional secondary controller button, or ACT_NONE
// An action as a capture slot: bind_capture_begin(dev, BIND_ACTION + id)
#define BIND_ACTION 0x100
static inline bool bind_slot_is_action(int slot) { return slot >= BIND_ACTION && slot <= BIND_ACTION + ACT_CLIMB_DOWN; }
// The rows of the actions on the Controls pages, 0 to ACT_COUNT: the ledge prompt's comes right after Interact's
static inline int act_row(int row) { return row == 0 ? 0 : row == 1 ? ACT_CLIMB_DOWN : row - 1; }
int act_bound(int dev, int id, bool second);  // the stored binding of an action or the ledge prompt, or ACT_NONE

// Rotate a signed stick vector (+X right, +Y up) in 90-degree clockwise steps (0=off, 1=90 CW, 2=180, 3=90 CCW).
static inline int32_t input_stick_neg(int32_t v) { return v <= -32767 ? 32767 : v >= 32767 ? -32767 : -v; }
static inline void input_rotate_stick(int32_t *x, int32_t *y, int rot) {
    int32_t ox = *x, oy = *y;
    switch (rot & 3) {
    case 1: *x = oy; *y = input_stick_neg(ox); break;
    case 2: *x = input_stick_neg(ox); *y = input_stick_neg(oy); break;
    case 3: *x = input_stick_neg(oy); *y = ox; break;
    default: break;
    }
}

void act_set(int dev, int id, int host);      // ACT_FOLLOW = restore factory default (not stored); ACT_NONE = nothing
void act_set2(int dev, int id, int host);     // secondary binding: ACT_NONE = none
void bind_set2(int dev, int slot, int host);  // secondary Switch/host binding: -1 (pad) / 0 (key) = none
#define BIND_HOST_DEFAULT (-100)
void bind_set1(int dev, int slot, int host);  // main binding of a Switch input: -1 (pad) / 0 (key) = none, BIND_HOST_DEFAULT
int bind_move_whole(int dev, int slot, int host);  // a Switch input and its actions to another button, the two change places
bool bind_actions_follow(void);               // every action is on the button of its Switch input
void bind_actions_follow_now(void);           // put them there
bool act_is_default(int id);                  // both sides equal their factory defaults
bool act_hidden(int id);                      // no code reaches it in the game (or only by a computed number): not on the page
const char *act_name(int id);                 // what the game does with it, or NULL while unknown
int act_switch_button(int id);                // the Switch input (BIND_*) in the game table (1.9.0 fallback before boot)
// The host button a Switch button's prompt character stands for in play (dev BIND_DEV_PAD / BIND_DEV_KEY, sw
// BIND_A..BIND_ZR, the character the game draws: with its Swap jump and cancel, B for Jump and X for Sprint / Cancel):
// the one every action of that family answers to (act_effective), or, when they differ, the one of the action its
// prompts mostly name (Interact, Cancel, Jump, Attack...); -1 when that one is unbound (the character keeps following the
// Switch layer, g_bind_pad / g_bind_key)
int act_prompt_host(int dev, int sw);
// What action id answers to on one device now (act_pad_host's swap, Lower shield following Sprint, Dodge and others
// Jump or Attack); *how (may be NULL):
// 0 a binding of its own or none, 1 its factory binding, 2 following another action
int act_effective(int dev, int id, int *how);
// The game asked about action id in the last ms milliseconds (its HUD shows what it can do now: Activate rune while a
// rune is out)
bool act_asked_within(int id, unsigned ms);
#define ACT_SPRINT 12  // (the game's action numbers: "Sprint", bindings.c k_act_names)
#define ACT_LOWER_SHIELD 9  // ("Lower shield": also puts the weapon away)
#define ACT_CANCEL 14
#define ACT_CROUCH 17
#define ACT_BOW 18
void act_jump_swap(bool on);  // the game's Swap jump and cancel, from runtime/hle/input.c: factory pad answers follow it
bool act_sprint_custom(void);  // Sprint has a binding of its own: the game asks for the action, not for B (toggle sprint)
bool act_cycle_live(void);  // the game asks about Cycle accelerate (38) every frame: Link rides the Master Cycle Zero
// The HUD's A prompt: 0 while it isn't shown, else a hash of its label (the same text: the same prompt, in any language)
uint32_t act_a_prompt_label(void);
uint32_t act_label_hash(const uint16_t *text);  // what act_a_prompt_label gives for these words (UTF-16)
bool act_climb_bound(void);                     // the ledge prompt has a binding
void prompt_text_poll(void);                    // (runtime/prompt_text.c: reads those words once the prompt has a binding)
bool act_climb_prompt(void);                    // ... and that prompt is on screen
void act_climb_label(uint32_t label);           // the words it is known by (0: unknown, Interact keeps the prompt)
// A pane of the HUD's A slot by name (DoCommand_00 > N_A_00 > ...), or 0
uint64_t act_a_slot_pane(const char *name);
// A pane of one of the HUD's four face-button diamond slots (slot 0..3: N_A_00, N_B_00, N_X_00, N_Y_00), or 0
uint64_t act_hud_slot_pane(int slot, const char *name);
void act_masks(const uint32_t *table);        // the game's table of one mask per action (its address, from the patch)
void act_reset(void);                         // every action back to the default

// Host state in, from runtime/hle/input.c. Main thread, on every key / button event:
uint64_t act_scan_keys(uint64_t key_buttons, int (*held)(int scancode));    // actions the keyboard side holds
uint64_t act_scan_pad(uint64_t pad_buttons, uint32_t host_buttons);         // ... the controller side holds
uint64_t act_gameplay_buttons(uint64_t raw, int (*held)(int scancode), uint32_t host_buttons); // the runtime's A/B/X/Y in play
uint64_t act_scope_buttons(uint64_t raw, int (*held)(int scancode), uint32_t host_buttons);    // the game's in the scope, prompts following
bool act_window_confirm(bool talk, int (*held)(int scancode), uint32_t host_buttons);          // a window's A through its other button
uint64_t act_game_buttons(uint64_t raw, int (*held)(int scancode), uint32_t host_buttons);     // the game's A/B/X/Y in play
void act_added(uint64_t set);                                                // (held by no binding of theirs: before act_poll)
void act_moving(bool on);                                                    // (Link moving: before act_poll)
void act_publish(uint64_t keys, uint64_t pads);                             // (bit per action)
// The controller poll (game thread, once per GetNpadStates): freezes the held / pressed sets the game's queries see.
// live = false in the game's menus, with the window unfocused or the overlay up: the Switch layer answers then.
// Filters raw and rebound Crouch / Scope together using the effective Guard button.
uint64_t act_poll(bool live, uint64_t buttons, int crouch_mode, int scope_mode);
// The hook: the answer to hold (kind 0) / trigger (kind 1) of action `id` on game pad object `pad`, or -1 = the game
// answers (factory defaults, a menu or an id out of range). `masks` is the game's mask table.
int rt_act_query(int kind, uint64_t pad, uint64_t id, uint64_t lr, uint64_t masks);

// Logging build (SAVAGEWIND_ACTLOG=1): a live list of what the game says is pressed / held, drawn over the game by the menu
// layer (ui/menu.mm act_overlay_draw) next to the "[act] poll N" lines in the log.
typedef struct {
    int id;
    unsigned pressed, held;  // times the game has said "pressed" / started saying "held" since the start
    uint32_t last_ms;        // SDL_GetTicks of the latest of either
    bool holding;            // the game says held right now
} ActLogRow;
bool act_log_enabled(void);
int act_log_rows(ActLogRow *out, int max);  // actions seen, the most recent first

#ifdef __cplusplus
}
#endif
