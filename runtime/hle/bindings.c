// Control remapping: tables runtime/hle/input.c reads on every input event (so a change applies at once), the
// capture used by the "click a binding, then press" UI, and their savagewind.ini lines. See runtime/input_bind.h.
#include <SDL3/SDL.h>
#include <ctype.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../input_bind.h"
#include "../confirm_button.h"
#include "../game_sites.h"
#include "../settings.h"
#include "../framepace.h"
#include "../motion.h"

_Static_assert(PADB_LTRIGGER == SDL_GAMEPAD_BUTTON_COUNT, "trigger pseudo-buttons follow SDL's buttons");

// Defaults: Nintendo layout by position (east = A, south = B, north = X, west = Y), triggers = ZL / ZR.
// Keyboard and mouse, laid out for BOTW the way PC action games are: WASD move (C held: walk), the mouse turns the
// camera (I / J / K / L too, runtime/hle/input.c), Space = X (jump), Left Shift = B (sprint, back), E = A
// (interact, confirm), left click = Y (attack), right click = ZL (shield, lock on), F = ZR (bow), Q = L (rune),
// R = R (throw), Left Ctrl = left stick press (crouch), middle click = right stick press (look), Tab = Plus
// (inventory), M = Minus (map), 1 / 2 / 3 / 4 = d-pad right / left / up / down (weapons, shields, runes, whistle:
// the quick menus), T held = the mouse tilts the controller (motion puzzles, runtime/hle/motion.c). Esc and F1 stay the overlay menu's (runtime/ui/menu.mm).
#define DEF_PAD { \
    SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_NORTH, SDL_GAMEPAD_BUTTON_WEST, \
    SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, \
    SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, PADB_LTRIGGER, PADB_RTRIGGER, SDL_GAMEPAD_BUTTON_START, SDL_GAMEPAD_BUTTON_BACK, \
    SDL_GAMEPAD_BUTTON_DPAD_LEFT, SDL_GAMEPAD_BUTTON_DPAD_UP, SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SDL_GAMEPAD_BUTTON_DPAD_DOWN, \
    [BIND_WALK ... BIND_GYRO_CENTER] = -1, \
    [BIND_FLY] = SDL_GAMEPAD_BUTTON_MISC1,  /* fly mode (test builds): the Capture / Share / Mute button, which the game never uses */ \
    [BIND_MENU_SUBTAB_PREV ... BIND_CONSOLE] = -1, [BIND_DURABILITY] = SDL_GAMEPAD_BUTTON_LEFT_STICK, \
    [BIND_MAP_PLACES] = BIND_FOLLOW, [BIND_ARMOR_NEXT] = -1, [BIND_ARMOR_PREV] = -1}
#define DEF_KEY { \
    SDL_SCANCODE_E, SDL_SCANCODE_LSHIFT, SDL_SCANCODE_SPACE, BIND_MOUSE + SDL_BUTTON_LEFT, SDL_SCANCODE_LCTRL, \
    BIND_MOUSE + SDL_BUTTON_MIDDLE, SDL_SCANCODE_Q, SDL_SCANCODE_R, BIND_MOUSE + SDL_BUTTON_RIGHT, SDL_SCANCODE_F, \
    SDL_SCANCODE_TAB, SDL_SCANCODE_M, \
    SDL_SCANCODE_2, SDL_SCANCODE_3, SDL_SCANCODE_1, SDL_SCANCODE_4, \
    SDL_SCANCODE_W, SDL_SCANCODE_S, SDL_SCANCODE_A, SDL_SCANCODE_D, SDL_SCANCODE_I, SDL_SCANCODE_K, \
    SDL_SCANCODE_J, SDL_SCANCODE_L, SDL_SCANCODE_C, SDL_SCANCODE_T, \
    SDL_SCANCODE_I, SDL_SCANCODE_K, SDL_SCANCODE_J, SDL_SCANCODE_L, SDL_SCANCODE_U, SDL_SCANCODE_O, SDL_SCANCODE_P, \
    SDL_SCANCODE_F7, 0, 0, SDL_SCANCODE_GRAVE, SDL_SCANCODE_LCTRL, BIND_FOLLOW, 0, 0}
static const int16_t k_def_pad[BIND_KEY_COUNT] = DEF_PAD, k_def_key[BIND_KEY_COUNT] = DEF_KEY;
int16_t g_bind_pad[BIND_KEY_COUNT] = DEF_PAD, g_bind_key[BIND_KEY_COUNT] = DEF_KEY;
int16_t g_bind_pad2[BIND_KEY_COUNT], g_bind_key2[BIND_KEY_COUNT];

bool bind_pad_slot(int slot) {
    return (slot >= 0 && slot < BIND_PAD_COUNT) || (slot >= BIND_WALK && slot <= BIND_MENU_SUBTAB_NEXT) || bind_slot_shares(slot);
}

int bind_host(int dev, int slot, bool alt) {
    const int16_t *t = dev == BIND_DEV_PAD ? g_bind_pad : g_bind_key, *t2 = dev == BIND_DEV_PAD ? g_bind_pad2 : g_bind_key2;
    if (t[slot] == BIND_FOLLOW && !(alt && t2[slot] > (dev == BIND_DEV_PAD ? -1 : 0))) slot = BIND_DOWN;
    return alt ? t2[slot] : t[slot];
}

static const char *const k_ini[BIND_KEY_COUNT] = {
    "a", "b", "x", "y", "lstick", "rstick", "l", "r", "zl", "zr", "plus", "minus", "left", "up", "right", "down",
    "ls_up", "ls_down", "ls_left", "ls_right", "rs_up", "rs_down", "rs_left", "rs_right", "walk", "tilt",
    "gyro_up", "gyro_down", "gyro_left", "gyro_right", "gyro_turn_left", "gyro_turn_right", "gyro_center", "fly",
    "menu_subtab_prev", "menu_subtab_next", "console", "durability", "map_places",
    "armor_next", "armor_prev",
};
// What each raw Switch input does apart from the 41 actions: the Key bindings page and the F1 overlay list these by
// function, never by the Switch button. Left stick press has no function of its own (the action Crouch covers it): it
// is not listed and keeps its Switch name. D-pad Down's own is Magnesis pulling the object closer (#967; Up, the runes'
// quick menu, pushes it away).
static const char *const k_names[BIND_KEY_COUNT] = {
    "Menu: confirm", "Menu: back", "Menu: Hero's Path", "Menu: sort / sensor",
    "Left stick press", "Menu: inspect / zoom", "Menu: previous tab", "Menu: next tab",
    "Menu: previous tab 2", "Menu: next tab 2", "Pause menu", "Map (Sheikah Slate)",
    "Quick menu: shields", "Quick menu: runes", "Quick menu: weapons", "Magnesis: pull closer",
    "Move forward", "Move back", "Move left",
    "Move right", "Camera up", "Camera down", "Camera left", "Camera right", "Walk",
    "Tilt (hold)",
    "Gyro tilt up", "Gyro tilt down", "Gyro tilt left", "Gyro tilt right",
    "Gyro turn left", "Gyro turn right", "Gyro recenter",
    "Fly mode (test builds)",
    "Menu: previous sub-tab", "Menu: next sub-tab",
    "Console", "Show Equipment Durability", "Interactive map",
    "Next armor set", "Previous armor set",
};
// controller buttons by position (savagewind.ini)
static const char *const k_pad_ini[PADB_HOST_COUNT] = {
    "south", "east", "west", "north", "back", "guide", "start", "lstick", "rstick", "lshoulder", "rshoulder",
    "dpad_up", "dpad_down", "dpad_left", "dpad_right", "misc1", "rpaddle1", "lpaddle1", "rpaddle2", "lpaddle2",
    "touchpad", "misc2", "misc3", "misc4", "misc5", "misc6", "ltrigger", "rtrigger",
};

int bind_slot_from_name(const char *name) {
    for (int i = 0; i < BIND_KEY_COUNT; i++) if (!strcmp(name, k_ini[i])) return i;
    return -1;
}
int bind_pad_from_name(const char *name) {
    for (int i = 0; i < PADB_HOST_COUNT; i++) if (!strcmp(name, k_pad_ini[i])) return i;
    return -1;
}

const char *bind_input_name(int slot) {
    if (bind_slot_is_action(slot)) return act_name(slot - BIND_ACTION) ? act_name(slot - BIND_ACTION) : "Action";  // (the page numbers the unnamed)
    return slot >= 0 && slot < BIND_KEY_COUNT ? k_names[slot] : "?";
}

const char *bind_tab_help(int slot) {
    if (slot >= BIND_L && slot <= BIND_ZR) return "The pause menu's main tabs. Tab and tab 2 do the same.";
    if (slot == BIND_MENU_SUBTAB_PREV || slot == BIND_MENU_SUBTAB_NEXT) return "Inside a tab: the inventory's categories, the quest log's lists.";
    return NULL;
}

const char *bind_input_group(int slot) { return bind_key_gyro(slot) ? "gyro" : NULL; }

// fam: 0 Nintendo (and pads SDL doesn't name), 1 Xbox, 2 PlayStation
const char *bind_pad_label(int host, int fam) {
    static const char *const nin[PADB_HOST_COUNT] = {
        "B", "A", "Y", "X", "Minus", "Home", "Plus", "Left stick press", "Right stick press", "L", "R",
        "D-pad Up", "D-pad Down", "D-pad Left", "D-pad Right", "Capture", "Right paddle 1", "Left paddle 1",
        "Right paddle 2", "Left paddle 2", "Touchpad", "Misc 2", "Misc 3", "Misc 4", "Misc 5", "Misc 6", "ZL", "ZR",
    };
    static const char *const xb[PADB_HOST_COUNT] = {
        "A", "B", "X", "Y", "View", "Xbox", "Menu", "LS (press)", "RS (press)", "LB", "RB",
        "D-pad Up", "D-pad Down", "D-pad Left", "D-pad Right", "Share", "Paddle P1", "Paddle P3",
        "Paddle P2", "Paddle P4", "Touchpad", "Misc 2", "Misc 3", "Misc 4", "Misc 5", "Misc 6", "LT", "RT",
    };
    static const char *const ps[PADB_HOST_COUNT] = {
        "Cross", "Circle", "Square", "Triangle", "Create", "PS", "Options", "L3", "R3", "L1", "R1",
        "D-pad Up", "D-pad Down", "D-pad Left", "D-pad Right", "Mute", "Right back button", "Left back button",
        "Right Fn", "Left Fn", "Touchpad", "Misc 2", "Misc 3", "Misc 4", "Misc 5", "Misc 6", "L2", "R2",
    };
    static const char *const deck[PADB_HOST_COUNT] = {
        "A", "B", "X", "Y", "View", "Steam", "Menu", "L3", "R3", "L1", "R1",
        "D-pad Up", "D-pad Down", "D-pad Left", "D-pad Right", "...", "R4", "L4",
        "R5", "L5", "Touchpad", "Misc 2", "Misc 3", "Misc 4", "Misc 5", "Misc 6", "L2", "R2",
    };
    if (host < 0 || host >= PADB_HOST_COUNT) return "(none)";
    return fam == 1 ? xb[host] : fam == 2 ? ps[host] : fam == 3 ? deck[host] : nin[host];
}

static const char *const k_mouse[5] = {"Mouse Left", "Mouse Middle", "Mouse Right", "Mouse Back", "Mouse Forward"};

const char *bind_key_label(int sc) {
    if (sc > BIND_MOUSE && sc <= BIND_MOUSE_LAST) return k_mouse[sc - BIND_MOUSE - 1];
    if (sc <= 0 || sc >= SDL_SCANCODE_COUNT) return "(none)";
    const char *n = SDL_GetScancodeName((SDL_Scancode)sc);
    return n && *n ? n : "(unnamed key)";
}

static bool contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return false;
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (needle[i] && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) i++;
        if (!needle[i]) return true;
    }
    return false;
}

// ------------------------------------------------------------------ the letters on a controller (#807, #1969)
// An 8BitDo or a Flydigi with Xbox letters says it is Nintendo's in its Switch mode, so its icons were Nintendo's.
// The player says which letters it has. Such a controller sends the button printed A either as the button of that place
// or as Nintendo's A, the one on the right, and nothing it says of itself tells which: one press of the bottom button
// does. Sent by letter, A / B and X / Y change places as they come in, and from there every button is where it is.
// Kept by USB vendor and product, so two alike share an entry: a serial number would tell them apart, but it is often
// the controller's Bluetooth address, and players paste their settings file in public.
typedef struct { uint16_t vendor, product; uint8_t letters; bool by_letter; } PadModel;
static PadModel models[64];  // (letters PAD_LETTERS_AUTO: a free place)
static _Atomic bool letters_dirty;
static _Atomic int ask_letters;  // the choice that waits for the bottom button
static int ask_vendor, ask_product;
static Uint64 ask_start;

static PadModel *model_of(int vendor, int product) {
    if (vendor || product)
        for (size_t i = 0; i < sizeof models / sizeof *models; i++)
            if (models[i].letters && models[i].vendor == vendor && models[i].product == product) return &models[i];
    return NULL;
}
static PadModel *model_new(int vendor, int product) {
    PadModel *m = model_of(vendor, product);
    for (size_t i = 0; !m && i < sizeof models / sizeof *models; i++)
        if (!models[i].letters) m = &models[i], *m = (PadModel){(uint16_t)vendor, (uint16_t)product, PAD_LETTERS_AUTO, false};
    return m;
}
int bind_pad_letters(int vendor, int product) {
    const PadModel *m = model_of(vendor, product);
    return m ? m->letters : PAD_LETTERS_AUTO;
}

static _Atomic SDL_JoystickID noted_pad;
void bind_pad_note(SDL_JoystickID id) { noted_pad = id; }
SDL_JoystickID bind_pad_current(void) {
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n), id = ids && n > 0 ? ids[0] : 0;
    for (int i = 0; ids && i < n; i++) if (ids[i] == noted_pad) id = ids[i];
    SDL_free(ids);
    return id;
}

// SDL keeps a mapping for all controllers of one GUID, and for those connected later in the same run: the exchanged one
// is always made from the first one seen, so a controller that comes back doesn't get it twice.
typedef struct { SDL_GUID guid; char *first; bool swapped; } PadMap;
static PadMap maps[64];
static int nmaps;
static PadMap *map_of(SDL_GUID g) {
    for (int i = 0; i < nmaps; i++) if (!memcmp(&maps[i].guid, &g, sizeof g)) return &maps[i];
    return NULL;
}
// "guid,name,a:b0,b:b1,x:b2,y:b3,...": the same with a / b and x / y exchanged
static char *map_exchanged(const char *map) {
    char *out = SDL_strdup(map);
    int field = 0;
    for (char *p = out; p && *p; p++) {
        if (p == out || p[-1] == ',') field++;
        else continue;
        if (field > 2 && p[1] == ':' && *p) {
            const char *at = strchr("abxy", *p);
            if (at) *p = "bayx"[at - "abxy"];
        }
    }
    return out;
}
static bool face_held(SDL_Gamepad *g) {
    for (int b = SDL_GAMEPAD_BUTTON_SOUTH; b <= SDL_GAMEPAD_BUTTON_NORTH; b++)
        if (SDL_GetGamepadButton(g, (SDL_GamepadButton)b)) return true;
    return false;
}

void bind_pad_connected(void) { letters_dirty = true; }
void bind_pad_restarted(void) {  // (SDL's controllers started again: it forgot the mappings)
    while (nmaps) SDL_free(maps[--nmaps].first);
    letters_dirty = true;
}
bool bind_pad_letters_update(void) {
    if (!atomic_exchange(&letters_dirty, false)) return false;
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n; i++) {
        const PadModel *m = model_of(SDL_GetGamepadVendorForID(ids[i]), SDL_GetGamepadProductForID(ids[i]));
        const bool want = m && m->by_letter;
        const SDL_GUID guid = SDL_GetGamepadGUIDForID(ids[i]);
        PadMap *k = map_of(guid);
        if (k ? k->swapped == want : !want) continue;
        // (a button held meanwhile would never be let go: its release comes as the other one)
        bool held = false;
        for (int j = 0; j < n; j++) {
            SDL_GUID g = SDL_GetGamepadGUIDForID(ids[j]);
            held |= !memcmp(&g, &guid, sizeof g) && face_held(SDL_GetGamepadFromID(ids[j]));
        }
        if (held) { letters_dirty = true; continue; }
        if (!k) {
            char *first = nmaps < (int)(sizeof maps / sizeof *maps) ? SDL_GetGamepadMappingForID(ids[i]) : NULL;
            if (!first) continue;
            k = &maps[nmaps++], *k = (PadMap){guid, first, false};
        }
        char *map = want ? map_exchanged(k->first) : NULL;
        bool ok = SDL_SetGamepadMapping(ids[i], want ? map : k->first);
        SDL_free(map);
        k->swapped = want;  // (also when it failed: it would fail on every turn)
        LOG("[input] %s: A / B and X / Y %s%s%s\n", SDL_GetGamepadNameForID(ids[i]), want ? "exchanged" : "as they come",
            ok ? "" : ", failed: ", ok ? "" : SDL_GetError());
    }
    SDL_free(ids);
    return true;
}

static void result(int kind, int dev, int slot, int other);
void bind_pad_letters_choose(int vendor, int product, int letters) {
    ask_letters = PAD_LETTERS_AUTO;
    if (letters == PAD_LETTERS_AUTO) {
        PadModel *m = model_of(vendor, product);
        if (m) m->letters = PAD_LETTERS_AUTO, m->by_letter = false;
        LOG("[input] controller %04x:%04x: letters automatic\n", vendor, product);
        letters_dirty = true;
        result(9, BIND_DEV_PAD, -1, -1);
        return;
    }
    ask_vendor = vendor, ask_product = product, ask_start = SDL_GetTicks();
    ask_letters = letters;
}
int bind_pad_letters_asking(int *ms_left) {
    const int letters = ask_letters;
    const int left = BIND_CAPTURE_MS - (int)(SDL_GetTicks() - ask_start);
    if (letters == PAD_LETTERS_AUTO) return PAD_LETTERS_AUTO;
    if (left <= 0) { ask_letters = PAD_LETTERS_AUTO; return PAD_LETTERS_AUTO; }
    if (ms_left) *ms_left = left;
    return letters;
}
static bool letters_event(const SDL_Event *e) {
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
        if (e->key.scancode == SDL_SCANCODE_ESCAPE) ask_letters = PAD_LETTERS_AUTO;
        return true;
    case SDL_EVENT_TEXT_INPUT: return true;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
        return e->gaxis.axis != SDL_GAMEPAD_AXIS_LEFT_TRIGGER && e->gaxis.axis != SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: {
        const SDL_JoystickID id = e->gbutton.which;
        const bool south = e->gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH, east = e->gbutton.button == SDL_GAMEPAD_BUTTON_EAST;
        if ((!south && !east) || input_pad_id_sensor_only(id) || SDL_GetGamepadVendorForID(id) != ask_vendor ||
            SDL_GetGamepadProductForID(id) != ask_product) return true;
        const PadMap *k = map_of(SDL_GetGamepadGUIDForID(id));
        PadModel *m = model_new(ask_vendor, ask_product);
        if (m) m->by_letter = east != (k && k->swapped), m->letters = (uint8_t)ask_letters;
        LOG("[input] controller %04x:%04x: %s letters, sent by %s%s\n", ask_vendor, ask_product,
            ask_letters == PAD_LETTERS_XBOX ? "Xbox" : "Nintendo", m && m->by_letter ? "letter" : "place", m ? "" : " (no room: not kept)");
        ask_letters = PAD_LETTERS_AUTO;
        letters_dirty = true;
        result(9, BIND_DEV_PAD, -1, -1);
        return true;
    }
    default: return false;
    }
}

static const char *const k_letters_ini[PAD_LETTERS_COUNT] = {"auto", "nintendo", "xbox"};
static bool letters_load(const char *key, const char *val) {
    unsigned vendor, product;
    char what[16];
    const int n = sscanf(key, "pad_%4x_%4x_%15s", &vendor, &product, what);  // i18n-skip
    if (n != 3 || !(vendor || product)) return false;
    PadModel *m = model_new((int)vendor, (int)product);
    if (!m) return true;
    // (the file has the letters first: without them the entry is a free place, and by_letter alone says nothing)
    if (!strcmp(what, "letters")) {
        for (int i = 1; i < PAD_LETTERS_COUNT; i++) if (!strcmp(val, k_letters_ini[i])) m->letters = (uint8_t)i;
    } else if (!strcmp(what, "by_letter") && m->letters) m->by_letter = atoi(val) != 0;
    letters_dirty = true;
    return true;
}
static void letters_save(FILE *f) {
    for (size_t i = 0; i < sizeof models / sizeof *models; i++) {
        const PadModel *m = &models[i];
        if (!m->letters) continue;
        fprintf(f, "pad_%04x_%04x_letters = %s\n", m->vendor, m->product, k_letters_ini[m->letters]);
        if (m->by_letter) fprintf(f, "pad_%04x_%04x_by_letter = 1\n", m->vendor, m->product);
    }
}

// Steam Input (a Deck's Gaming Mode) shows every controller as a virtual one of Valve's, an "Xbox 360" pad; SDL gives
// the controller behind it (type, name) when Steam says, often it doesn't (an 8BitDo: "Steam Virtual Gamepad"). So:
// PlayStation by its type, Sony vendor or name; Nintendo's by theirs; a Valve pad is the Deck's own controls when it
// says so (the Deck's product, its name) or, saying nothing, when it is the first one opened (Steam Input's for the
// Deck's controls, there from boot) in Steam Deck mode; Steam Input's for another controller, an Xbox one; otherwise
// Xbox by type, Microsoft vendor or name; fallback Nintendo.
#if SDL_VERSION_ATLEAST(3, 4, 0)
#define BIND_TYPE_GAMECUBE SDL_GAMEPAD_TYPE_GAMECUBE
#else  // (SDL 3.2, a distribution's own: no GameCube type; Nintendo's vendor id still finds those adapters)
#define BIND_TYPE_GAMECUBE (-1)
#endif
int bind_pad_family(int type, int vendor, int product, const char *name, bool first) {
    int letters = bind_pad_letters(vendor, product);
    if (letters != PAD_LETTERS_AUTO) return letters == PAD_LETTERS_XBOX ? 1 : 0;
    if (type == SDL_GAMEPAD_TYPE_PS3 || type == SDL_GAMEPAD_TYPE_PS4 || type == SDL_GAMEPAD_TYPE_PS5 ||
        vendor == 0x054c || contains_ci(name, "playstation") || contains_ci(name, "dualsense") ||
        contains_ci(name, "dualshock") || contains_ci(name, "sixaxis") || contains_ci(name, "ps5") ||
        contains_ci(name, "ps4") || contains_ci(name, "ps3"))
        return 2;
    if (type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO || type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT ||
        type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT || type == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR ||
        type == BIND_TYPE_GAMECUBE || vendor == 0x057e || contains_ci(name, "nintendo") ||
        contains_ci(name, "switch") || contains_ci(name, "joy-con"))
        return 0;
    // 8BitDo's own ids (0x2dc8): its X-input and PC modes, laid out as an Xbox pad (A at the bottom), and SDL often
    // types them only "standard" (#1297 2dc8:310b, #1406 2dc8:6012). Its Switch mode says Nintendo's ids instead.
    if (vendor == 0x2dc8) return 1;
    if (vendor == BIND_VALVE_VENDOR) {
        if (product == BIND_DECK_PRODUCT || (name && strstr(name, "Steam Deck"))) return 3;
        bool unnamed = !name || !*name || strstr(name, "Steam Virtual") || strstr(name, "Steam Controller");
        return unnamed && first && settings_steam_deck() ? 3 : 1;
    }
    if (type == SDL_GAMEPAD_TYPE_XBOX360 || type == SDL_GAMEPAD_TYPE_XBOXONE || vendor == 0x045e ||
        contains_ci(name, "xbox") || contains_ci(name, "x-box") || contains_ci(name, "xinput") ||
        contains_ci(name, "x360"))
        return 1;
    return 0;
}

int bind_label_family(void) {
    extern int input_pad_family(void);  // runtime/hle/input.c (the game's open pad, or SAVAGEWIND_PAD_TYPE)
    int f = input_pad_family();
    if (f) return f;
    SDL_JoystickID id = bind_pad_current();  // start screen: input.c hasn't opened a pad yet
    if (id)
        f = bind_pad_family(SDL_GetGamepadTypeForID(id), SDL_GetGamepadVendorForID(id), SDL_GetGamepadProductForID(id),
                            SDL_GetGamepadNameForID(id), true);
    return f;
}

static int act_default(int dev, int id);
static void act_refresh(void);
static bool climb_on(int dev);  // (the ledge prompt, further down)
static bool climb_bound(void);
static void climb_swap(int dev, int a, int b);

void bind_reset(int dev) {
    if (dev == BIND_DEV_PAD) {
        memcpy(g_bind_pad, k_def_pad, sizeof g_bind_pad);
        for (int i = 0; i < BIND_KEY_COUNT; i++) g_bind_pad2[i] = -1;
    } else {
        memcpy(g_bind_key, k_def_key, sizeof g_bind_key);
        memset(g_bind_key2, 0, sizeof g_bind_key2);
    }
    for (int id = 0; id <= ACT_CLIMB_DOWN; id++) {
        act_set(dev, id, ACT_FOLLOW);
        act_set2(dev, id, ACT_NONE);
    }
    LOG("[input] %s bindings reset to the defaults\n", dev == BIND_DEV_PAD ? "controller" : "keyboard");
    result(5, dev, -1, -1);
}

void bind_clear_keyboard(void) {
    for (int i = 0; i < BIND_KEY_COUNT; i++) {
        if (i == BIND_CONSOLE) continue;
        g_bind_key[i] = 0;
        g_bind_key2[i] = 0;
    }
    for (int id = 0; id <= ACT_CLIMB_DOWN; id++) {
        act_set(BIND_DEV_KEY, id, ACT_NONE);
        act_set2(BIND_DEV_KEY, id, ACT_NONE);
    }
    LOG("[input] keyboard bindings cleared\n");
    result(7, BIND_DEV_KEY, -1, -1);
}

bool bind_keyboard_cleared(void) {
    for (int i = 0; i < BIND_KEY_COUNT; i++) {
        if (i == BIND_CONSOLE) continue;
        if (g_bind_key[i] != 0 || g_bind_key2[i] != 0) return false;
    }
    for (int id = 0; id < ACT_COUNT; id++)
        if (!act_hidden(id) && (g_act_key[id] != ACT_NONE || g_act_key2[id] != ACT_NONE)) return false;
    return !climb_on(BIND_DEV_KEY);
}

void bind_reset_slot(int slot) {
    if (bind_slot_is_action(slot)) {
        act_set(BIND_DEV_PAD, slot - BIND_ACTION, ACT_FOLLOW);
        act_set(BIND_DEV_KEY, slot - BIND_ACTION, ACT_FOLLOW);
        act_set2(BIND_DEV_PAD, slot - BIND_ACTION, ACT_NONE);
        act_set2(BIND_DEV_KEY, slot - BIND_ACTION, ACT_NONE);
        return;
    }
    if (slot < 0 || slot >= BIND_KEY_COUNT) return;
    g_bind_key[slot] = k_def_key[slot];
    g_bind_key2[slot] = 0;
    if (bind_pad_slot(slot)) g_bind_pad[slot] = k_def_pad[slot];
    g_bind_pad2[slot] = -1;
    act_refresh();
}

// Which of the controller's buttons confirms: the right one with back at the bottom (Nintendo's places), the bottom one
// with back on the right (Xbox, PlayStation), or neither: other buttons, or a game action of A or B on the other one of
// the two (#934: Cancel left on the confirm button). (The hidden actions have no row: one of them says nothing.)
int bind_confirm(void) {
    const int a = g_bind_pad[BIND_A], b = g_bind_pad[BIND_B];
    const bool bottom = bind_ab_swapped();
    if (!bottom && (a != SDL_GAMEPAD_BUTTON_EAST || b != SDL_GAMEPAD_BUTTON_SOUTH)) return CONFIRM_CUSTOM;
    for (int id = 0; id < ACT_COUNT; id++) {
        const int sb = act_switch_button(id);
        if (!act_hidden(id) && ((sb == BIND_A && g_act_pad[id] == b) || (sb == BIND_B && g_act_pad[id] == a))) return CONFIRM_CUSTOM;
    }
    return bottom ? CONFIRM_BOTTOM : CONFIRM_RIGHT;
}

// Puts confirm at the bottom and back on the right, or the other way round. From one to the other the two, and every
// action on either host button, take each other's; from any other layout each goes to its button as a whole. Then the
// game's own A and B actions still on the other one of the two follow them: bindings made one by one, or an earlier
// swap, can leave some behind (#934: letting go of a wall, closing the paraglider, leaving a talk on the confirm button).
void bind_confirm_at(bool bottom) {
    const int south = SDL_GAMEPAD_BUTTON_SOUTH, east = SDL_GAMEPAD_BUTTON_EAST;
    const int a = bottom ? south : east, b = bottom ? east : south;
    if (g_bind_pad[BIND_A] == b && g_bind_pad[BIND_B] == a) {
        g_bind_pad[BIND_A] = (int16_t)a, g_bind_pad[BIND_B] = (int16_t)b;
        for (int id = 0; id < ACT_COUNT; id++) {
            if (g_act_pad[id] == a) act_set(BIND_DEV_PAD, id, b);
            else if (g_act_pad[id] == b) act_set(BIND_DEV_PAD, id, a);
        }
        climb_swap(BIND_DEV_PAD, a, b);
    } else {
        if (g_bind_pad[BIND_A] != a) bind_move_whole(BIND_DEV_PAD, BIND_A, a);
        if (g_bind_pad[BIND_B] != b) bind_move_whole(BIND_DEV_PAD, BIND_B, b);
    }
    for (int id = 0; id < ACT_COUNT; id++) {
        const int sb = act_switch_button(id);
        if (sb == BIND_A && g_act_pad[id] == b) act_set(BIND_DEV_PAD, id, a);
        else if (sb == BIND_B && g_act_pad[id] == a) act_set(BIND_DEV_PAD, id, b);
    }
    LOG("[input] controller: %s confirms, %s goes back\n", k_pad_ini[a], k_pad_ini[b]);
    result(6, BIND_DEV_PAD, -1, -1);
}

bool bind_ab_swapped(void) {
    return g_bind_pad[BIND_A] == SDL_GAMEPAD_BUTTON_SOUTH && g_bind_pad[BIND_B] == SDL_GAMEPAD_BUTTON_EAST;
}

bool bind_is_default(int dev) {
    for (int id = 0; id <= ACT_CLIMB_DOWN; id++)
        if (!bind_is_default_slot(dev, BIND_ACTION + id)) return false;
    if (dev == BIND_DEV_PAD) {
        if (memcmp(g_bind_pad, k_def_pad, sizeof g_bind_pad)) return false;
        for (int i = 0; i < BIND_KEY_COUNT; i++) if (g_bind_pad2[i] != -1) return false;
        return true;
    }
    if (memcmp(g_bind_key, k_def_key, sizeof g_bind_key)) return false;
    for (int i = 0; i < BIND_KEY_COUNT; i++) if (g_bind_key2[i] != 0) return false;
    return true;
}

bool bind_is_default_slot(int dev, int slot) {
    if (bind_slot_is_action(slot)) {
        int id = slot - BIND_ACTION;
        if (id == ACT_CLIMB_DOWN) return !climb_on(dev);
        return act_default(dev, id) == (dev == BIND_DEV_PAD ? g_act_pad[id] : g_act_key[id]) &&
               (dev == BIND_DEV_PAD ? g_act_pad2[id] : g_act_key2[id]) == ACT_NONE;
    }
    if (slot < 0 || slot >= BIND_KEY_COUNT) return true;
    return dev == BIND_DEV_PAD ? (g_bind_pad[slot] == k_def_pad[slot] && g_bind_pad2[slot] == -1) :
                                 (g_bind_key[slot] == k_def_key[slot] && g_bind_key2[slot] == 0);
}


// ------------------------------------------------------------------ capture
static _Atomic int cap_dev = -1, cap_slot = -1;
static _Atomic bool cap_alt, cap_whole;
static _Atomic uint64_t cap_deadline;
static _Atomic int res_kind, res_dev, res_slot, res_other, res_serial;

static void result(int kind, int dev, int slot, int other) {
    res_kind = kind, res_dev = dev, res_slot = slot, res_other = other;
    res_serial++;
}

void bind_capture_begin_alt(int dev, int slot, bool alt) {
    if (!bind_slot_is_action(slot) &&
        (slot < 0 || slot >= BIND_KEY_COUNT || (dev == BIND_DEV_PAD && !bind_pad_slot(slot)))) return;
    if (dev == BIND_DEV_ANY && !bind_slot_is_action(slot) && slot >= BIND_KEY_COUNT) return;
    cap_deadline = SDL_GetTicks() + BIND_CAPTURE_MS;
    cap_alt = alt;
    cap_whole = false;
    cap_slot = slot;
    cap_dev = dev;
}
void bind_capture_begin(int dev, int slot) { bind_capture_begin_alt(dev, slot, false); }
void bind_capture_begin_whole(int dev, int slot) {
    if (slot < 0 || slot >= BIND_KEY_COUNT) return;
    bind_capture_begin(dev, slot);
    cap_whole = true;
}
bool bind_capture_is_alt(void) { return cap_dev >= 0 && cap_alt; }

void bind_capture_cancel(void) {
    ask_letters = PAD_LETTERS_AUTO;
    if (cap_dev < 0) return;
    result(3, cap_dev, cap_slot, -1);
    cap_dev = -1;
}

bool bind_capture_active(int *dev, int *slot, int *ms_left) {
    int d = cap_dev;
    if (d >= 0 && SDL_GetTicks() >= cap_deadline) {
        // (a mouse whose own software sends a side button as something else arrives as nothing at all: #1036)
        LOG("[input] binding %s: nothing pressed in %d s\n", bind_input_name(cap_slot), BIND_CAPTURE_MS / 1000);
        result(4, d, cap_slot, -1);
        cap_dev = d = -1;
    }
    if (dev) *dev = d;
    if (slot) *slot = d >= 0 ? cap_slot : -1;
    if (ms_left) *ms_left = d >= 0 ? (int)(cap_deadline - SDL_GetTicks()) : 0;
    return d >= 0;
}

int bind_last_result(int *dev, int *slot, int *other, int *serial) {
    if (dev) *dev = res_dev;
    if (slot) *slot = res_slot;
    if (other) *other = res_other;
    if (serial) *serial = res_serial;
    return res_kind;
}

void bind_set2(int dev, int slot, int host) {
    if (slot < 0 || slot >= BIND_KEY_COUNT) return;
    if (dev == BIND_DEV_PAD) {
        if (bind_pad_slot(slot)) g_bind_pad2[slot] = (int16_t)host;
    } else {
        g_bind_key2[slot] = (int16_t)host;
    }
    act_refresh();
}

// A Switch input's main binding set directly (the Controls page's Unbind / Use default): no capture, nothing swaps.
// host: -1 (pad) / 0 (key) = none; BIND_HOST_DEFAULT = the factory binding.
void bind_set1(int dev, int slot, int host) {
    if (slot < 0 || slot >= BIND_KEY_COUNT) return;
    if (dev == BIND_DEV_PAD) {
        if (bind_pad_slot(slot)) g_bind_pad[slot] = (int16_t)(host == BIND_HOST_DEFAULT ? k_def_pad[slot] : host);
    } else {
        g_bind_key[slot] = (int16_t)(host == BIND_HOST_DEFAULT ? k_def_key[slot] : host);
    }
    act_refresh();
}

// A host button as actions store it: none is ACT_NONE there, -1 / 0 in the Switch layer
static int act_host(int dev, int host) { return host < 0 || (dev == BIND_DEV_KEY && !host) ? ACT_NONE : host; }

// The Switch input `slot` moved to `host` with everything on it, menus and actions alike (the Controls page's Simple
// mode): the input and the actions that were on `host` take its old button, as if the two buttons of the controller
// changed places (#1344, #1024). Moving only the Switch input left every action of the game where it was. Returns the
// input that gave its button up, or -1.
int bind_move_whole(int dev, int slot, int host) {
    if (slot < 0 || slot >= BIND_KEY_COUNT || (dev == BIND_DEV_PAD && !bind_pad_slot(slot))) return -1;
    int16_t *t = dev == BIND_DEV_PAD ? g_bind_pad : g_bind_key;
    int16_t *t2 = dev == BIND_DEV_PAD ? g_bind_pad2 : g_bind_key2;
    const int16_t *a = dev == BIND_DEV_PAD ? g_act_pad : g_act_key, *a2 = dev == BIND_DEV_PAD ? g_act_pad2 : g_act_key2;
    if (host == BIND_HOST_DEFAULT) host = dev == BIND_DEV_PAD ? k_def_pad[slot] : k_def_key[slot];
    const int old = t[slot], from = act_host(dev, old), to = act_host(dev, host);
    if (from == to || to == ACT_NONE) return -1;
    int other = -1;
    for (int i = 0; i < BIND_KEY_COUNT; i++) {
        if (i == slot || (dev == BIND_DEV_PAD && !bind_pad_slot(i)) || !bind_key_same_context(i, slot)) continue;
        if (t[i] == host) other = i, t[i] = (int16_t)old;
        if (t2[i] == host) t2[i] = (int16_t)old;
        else if (from != ACT_NONE && t2[i] == old) t2[i] = (int16_t)host;
    }
    if (t2[slot] == host) t2[slot] = (int16_t)old;
    t[slot] = (int16_t)host;
    for (int id = 0; id < ACT_COUNT; id++) {
        if (act_hidden(id)) continue;  // (no row of their own: they go on following their Switch input)
        const bool mine = from == ACT_NONE ? a[id] == ACT_NONE && act_switch_button(id) == slot : a[id] == from;
        if (mine) act_set(dev, id, to);
        else if (a[id] == to) act_set(dev, id, from);
        if (a2[id] == to) act_set2(dev, id, from);
        else if (from != ACT_NONE && a2[id] == from) act_set2(dev, id, to);
    }
    climb_swap(dev, from, to);
    act_refresh();
    LOG("[input] %s %s -> %s with its actions%s%s\n", dev == BIND_DEV_PAD ? "controller" : "keyboard", k_names[slot],
        dev == BIND_DEV_PAD ? k_pad_ini[host] : bind_key_label(host), other >= 0 ? ", swapped with " : "",
        other >= 0 ? k_names[other] : "");
    return other;
}

static bool subtab_slot(int slot) { return slot == BIND_MENU_SUBTAB_PREV || slot == BIND_MENU_SUBTAB_NEXT; }
static bool maintab_slot(int slot) { return slot >= BIND_L && slot <= BIND_ZR; }

// A pause menu's main tabs and what is inside a tab can't switch on the same press: a sub-tab row takes its button from
// the main tab rows, and they take it back the same way (D1658). The one that loses it is left with none, not with the
// other's old button, which may be a menu button too. Only these: a sub-tab row put on Menu: confirm must not leave the
// menus without one. Returns the row that lost its button, or -1.
static int tabs_take(int dev, int slot, int host) {
    if (!subtab_slot(slot) && !maintab_slot(slot)) return -1;
    const int none = dev == BIND_DEV_PAD ? -1 : 0;
    int16_t *t = dev == BIND_DEV_PAD ? g_bind_pad : g_bind_key, *t2 = dev == BIND_DEV_PAD ? g_bind_pad2 : g_bind_key2;
    int lost = -1;
    for (int i = 0; i < BIND_KEY_COUNT; i++) {
        if (subtab_slot(slot) ? !maintab_slot(i) : !subtab_slot(i)) continue;
        if (t[i] == host) t[i] = (int16_t)none, lost = i;
        if (t2[i] == host) t2[i] = (int16_t)none, lost = i;
    }
    if (lost >= 0) LOG("[input]   %s has lost that button\n", k_names[lost]);
    return lost;
}

// A main tab row with no button of its own (tabs_take, Unbind): the actions of its Switch input keep theirs
static bool tab_unbound(int dev, int slot) {
    return maintab_slot(slot) && act_host(dev, dev == BIND_DEV_PAD ? g_bind_pad[slot] : g_bind_key[slot]) == ACT_NONE;
}

// Every action on the page is on the button of its Switch input (so the Simple mode says what each button does)
bool bind_actions_follow(void) {
    for (int id = 0; id < ACT_COUNT; id++) {
        const int b = act_switch_button(id);
        if (act_hidden(id) || b < 0) continue;
        if (!tab_unbound(BIND_DEV_PAD, b) && (g_act_pad[id] != act_host(BIND_DEV_PAD, g_bind_pad[b]) ||
                                              g_act_pad2[id] != act_host(BIND_DEV_PAD, g_bind_pad2[b])))
            return false;
        if (!tab_unbound(BIND_DEV_KEY, b) && (g_act_key[id] != act_host(BIND_DEV_KEY, g_bind_key[b]) ||
                                              g_act_key2[id] != act_host(BIND_DEV_KEY, g_bind_key2[b])))
            return false;
    }
    return !climb_bound();
}
void bind_actions_follow_now(void) {
    for (int dev = BIND_DEV_PAD, i = 0; i < 2; i++, dev = BIND_DEV_KEY)  // (the ledge prompt: Interact's again)
        act_set(dev, ACT_CLIMB_DOWN, ACT_NONE), act_set2(dev, ACT_CLIMB_DOWN, ACT_NONE);
    for (int id = 0; id < ACT_COUNT; id++) {
        const int b = act_switch_button(id);
        if (act_hidden(id) || b < 0) continue;
        if (!tab_unbound(BIND_DEV_PAD, b)) {
            act_set(BIND_DEV_PAD, id, act_host(BIND_DEV_PAD, g_bind_pad[b]));
            act_set2(BIND_DEV_PAD, id, act_host(BIND_DEV_PAD, g_bind_pad2[b]));
        }
        if (!tab_unbound(BIND_DEV_KEY, b)) {
            act_set(BIND_DEV_KEY, id, act_host(BIND_DEV_KEY, g_bind_key[b]));
            act_set2(BIND_DEV_KEY, id, act_host(BIND_DEV_KEY, g_bind_key2[b]));
        }
    }
}

// Bind `host` to `slot`; only legacy host slots swap. Actions, Walk, Tilt and gyro allow shared inputs.
static void assign(int dev, int slot, int host) {
    if (cap_whole && !bind_slot_is_action(slot)) {
        int moved = bind_move_whole(dev, slot, host), lost = tabs_take(dev, slot, host);
        act_refresh();
        result(moved >= 0 ? 2 : lost >= 0 ? 8 : 1, dev, slot, moved >= 0 ? moved : lost);
        return;
    }
    if (cap_alt) {
        if (bind_slot_is_action(slot)) {
            act_set2(dev, slot - BIND_ACTION, host);
            result(1, dev, slot, -1);
            return;
        }
        bind_set2(dev, slot, host);
        int lost = tabs_take(dev, slot, host);
        act_refresh();
        result(lost >= 0 ? 8 : 1, dev, slot, lost);
        return;
    }
    if (bind_slot_is_action(slot)) {  // an action may share its key with any other: nothing swaps
        act_set(dev, slot - BIND_ACTION, host);
        LOG("[input] %s action %d -> %s\n", dev == BIND_DEV_PAD ? "controller" : "keyboard", slot - BIND_ACTION,
            dev == BIND_DEV_PAD ? k_pad_ini[host] : bind_key_label(host));
        result(1, dev, slot, -1);
        return;
    }
    int16_t *t = dev == BIND_DEV_PAD ? g_bind_pad : g_bind_key;
    int other = -1;
    for (int i = 0; i < BIND_KEY_COUNT; i++)
        if (i != slot && (dev == BIND_DEV_KEY ? bind_key_same_context(i, slot) : (bind_pad_slot(i) && bind_key_same_context(i, slot))) && t[i] == host) {
            other = i;
            t[i] = t[slot];
        }
    t[slot] = (int16_t)host;
    LOG("[input] %s %s -> %s%s%s%s\n", dev == BIND_DEV_PAD ? "controller" : "keyboard", k_names[slot],
        dev == BIND_DEV_PAD ? k_pad_ini[host] : bind_key_label(host), other >= 0 ? " (swapped with " : "",
        other >= 0 ? k_names[other] : "", other >= 0 ? ")" : "");
    if (other >= 0) LOG("[input]   %s -> %s\n", k_names[other], dev == BIND_DEV_PAD ? bind_pad_label(t[other], 0) : bind_key_label(t[other]));
    int lost = tabs_take(dev, slot, host);
    act_refresh();
    result(other >= 0 ? 2 : lost >= 0 ? 8 : 1, dev, slot, other >= 0 ? other : lost);
}

bool bind_capture_event(const SDL_Event *e) {
    if (bind_pad_letters_asking(NULL)) return letters_event(e);
    int dev = cap_dev;
    if (dev < 0) return false;
    // which sides this capture takes (BIND_DEV_ANY: both, the controller only where the input has a controller side)
    const bool kd = dev != BIND_DEV_PAD;
    const bool pd = dev == BIND_DEV_PAD || (dev == BIND_DEV_ANY && (bind_slot_is_action(cap_slot) || bind_pad_slot(cap_slot)));
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
        if (e->key.repeat) return true;
        if (e->key.scancode == SDL_SCANCODE_ESCAPE) { bind_capture_cancel(); return true; }
        // A key SDL has no scancode for (a mouse button its software turned into a key: #1036) would bind "(none)"
        if (kd && e->key.scancode == SDL_SCANCODE_UNKNOWN) {
            LOG("[input] binding %s: a key with no scancode (key code %#x) can't be bound\n", bind_input_name(cap_slot),
                (unsigned)e->key.key);
            return true;
        }
        // F1 (menu), F9 (frame dump), F11 (fullscreen), PrintScreen (screenshot) and the active Console key stay
        // the overlay's; a controller capture ignores keys. Only Console's own keys open it (#1402).
        bool is_console = cap_slot != BIND_CONSOLE &&
                          ((g_bind_key[BIND_CONSOLE] > 0 && e->key.scancode == g_bind_key[BIND_CONSOLE]) ||
                           (g_bind_key2[BIND_CONSOLE] > 0 && e->key.scancode == g_bind_key2[BIND_CONSOLE]));
        if (!kd || e->key.scancode == SDL_SCANCODE_F1 || e->key.scancode == SDL_SCANCODE_F9 ||
            e->key.scancode == SDL_SCANCODE_F11 || e->key.scancode == SDL_SCANCODE_PRINTSCREEN ||
            is_console || e->key.scancode >= SDL_SCANCODE_COUNT) return true;
        cap_dev = -1;
        assign(BIND_DEV_KEY, cap_slot, e->key.scancode);
        return true;
    // Keep host held-state current even while capturing. Swallowing the release of the confirm key / button left
    // it down in input.c, so ending a capture pressed confirm again and reopened the binding row (#175).
    case SDL_EVENT_KEY_UP:
        return false;
    case SDL_EVENT_TEXT_INPUT:
        return true;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:  // a keyboard binding can be a mouse button (a controller capture ignores it)
        if (kd && (e->button.button < SDL_BUTTON_LEFT || e->button.button > SDL_BUTTON_X2))
            LOG("[input] binding %s: mouse button %d can't be bound\n", bind_input_name(cap_slot), e->button.button);
        if (!kd || e->button.button < SDL_BUTTON_LEFT || e->button.button > SDL_BUTTON_X2) return true;
        cap_dev = -1;
        assign(BIND_DEV_KEY, cap_slot, BIND_MOUSE + e->button.button);
        return true;
    case SDL_EVENT_MOUSE_BUTTON_UP:
        return false;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        // Home / Guide opens the menu; a keyboard capture ignores the controller (it times out, or Esc)
        // (and a controller behind Steam Input's pad, whose buttons are Steam's to map: input_pad_id_sensor_only)
        if (!pd || e->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE || e->gbutton.button >= SDL_GAMEPAD_BUTTON_COUNT ||
            input_pad_id_sensor_only(e->gbutton.which))
            return true;
        cap_dev = -1;
        assign(BIND_DEV_PAD, cap_slot, e->gbutton.button);
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
        return false;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
        if ((e->gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || e->gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) &&
            e->gaxis.value <= 16000) return false;  // a trigger may also have been bound to confirm
        if (pd && e->gaxis.value > 16000 &&
            (e->gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || e->gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) &&
            !input_pad_id_sensor_only(e->gaxis.which)) {
            cap_dev = -1;
            assign(BIND_DEV_PAD, cap_slot, e->gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER ? PADB_LTRIGGER : PADB_RTRIGGER);
        }
        return true;  // (sticks: no menu movement while waiting)
    default:
        return false;
    }
}

// ------------------------------------------------------------------ savagewind.ini
static bool act_settings_load(const char *key, const char *val);
static void act_migrate(int dev, int slot);
bool bind_settings_load(const char *key, const char *val) {
    if (!strncmp(key, "pad_", 4)) return letters_load(key, val);
    if (!strncmp(key, "act_", 4)) return act_settings_load(key, val);
    bool pad2 = !strncmp(key, "bind_pad2_", 10), kb2 = !strncmp(key, "bind_key2_", 10);
    if (pad2 || kb2) {
        for (int i = 0; i < BIND_KEY_COUNT; i++) {
            if (strcmp(key + 10, k_ini[i]) || (pad2 && !bind_pad_slot(i))) continue;
            if (pad2) {
                int h = !strcmp(val, "none") ? -1 : bind_pad_from_name(val);
                if (h >= -1) g_bind_pad2[i] = (int16_t)h;
            } else {
                int sc = strcmp(val, "none") ? (int)SDL_GetScancodeFromName(val) : SDL_SCANCODE_UNKNOWN;
                for (int m = 0; m < 5; m++)
                    if (!strcmp(val, k_mouse[m])) sc = BIND_MOUSE + 1 + m;
                if (sc != SDL_SCANCODE_UNKNOWN || !strcmp(val, "none")) g_bind_key2[i] = (int16_t)sc;
            }
        }
        act_refresh();
        return true;
    }
    bool pad = !strncmp(key, "bind_pad_", 9), kb = !strncmp(key, "bind_key_", 9);
    if (!pad && !kb) return false;
    for (int i = 0; i < BIND_KEY_COUNT; i++) {
        if (strcmp(key + 9, k_ini[i]) || (pad && !bind_pad_slot(i))) continue;
        if (pad) {
            int h = !strcmp(val, "none") ? -1 : bind_pad_from_name(val);
            if (h < 0 && strcmp(val, "none")) continue;
            g_bind_pad[i] = (int16_t)h;
        } else {
            int sc = strcmp(val, "none") ? (int)SDL_GetScancodeFromName(val) : SDL_SCANCODE_UNKNOWN;
            for (int m = 0; m < 5; m++)
                if (!strcmp(val, k_mouse[m])) sc = BIND_MOUSE + 1 + m;
            if (sc == SDL_SCANCODE_UNKNOWN && strcmp(val, "none")) continue;
            g_bind_key[i] = (int16_t)sc;
        }
        if (i < BIND_PAD_COUNT) act_migrate(pad ? BIND_DEV_PAD : BIND_DEV_KEY, i);
    }
    act_refresh();
    return true;
}

static void act_settings_save(FILE *f);
void bind_settings_save(FILE *f) {
    act_settings_save(f);
    letters_save(f);
    for (int i = 0; i < BIND_KEY_COUNT; i++)
        if (bind_pad_slot(i) && g_bind_pad[i] != k_def_pad[i] && g_bind_pad[i] >= -1 && g_bind_pad[i] < PADB_HOST_COUNT)
            fprintf(f, "bind_pad_%s = %s\n", k_ini[i], g_bind_pad[i] < 0 ? "none" : k_pad_ini[g_bind_pad[i]]);
    for (int i = 0; i < BIND_KEY_COUNT; i++)
        if (g_bind_key[i] != k_def_key[i])
            fprintf(f, "bind_key_%s = %s\n", k_ini[i], g_bind_key[i] ? bind_key_label(g_bind_key[i]) : "none");
    for (int i = 0; i < BIND_KEY_COUNT; i++)
        if (bind_pad_slot(i) && g_bind_pad2[i] >= 0 && g_bind_pad2[i] < PADB_HOST_COUNT)
            fprintf(f, "bind_pad2_%s = %s\n", k_ini[i], k_pad_ini[g_bind_pad2[i]]);
    for (int i = 0; i < BIND_KEY_COUNT; i++)
        if (g_bind_key2[i] > 0)
            fprintf(f, "bind_key2_%s = %s\n", k_ini[i], bind_key_label(g_bind_key2[i]));
}

// ------------------------------------------------------------------ per-action bindings
// Each action owns its host defaults, copied from the factory Switch layout. ACT_FOLLOW remains an API reset
// command for the existing UI, never a stored binding. Only actions differing from their defaults use host answers.
int16_t g_act_key[ACT_COUNT], g_act_pad[ACT_COUNT];
int16_t g_act_key2[ACT_COUNT], g_act_pad2[ACT_COUNT];
static bool a_schema;  // schema 2 or newer: legacy raw-button migration has already happened
static _Atomic uint64_t a_custom;  // at least one device differs from its factory action default (or live mask swapped)
static _Atomic uint64_t a_mask_diff;  // k_masks[id] != k_masks_190[id] at the last act_refresh()
// The game's own "Swap jump and cancel" (JumpButtonChange): isHold / isTrig turn a B mask into X and an X mask into B as
// they test the pad (1.9.0 0x7000d16f0c), after the table. An answer from the runtime comes before that, so a factory
// controller binding has to make the same swap itself (#1492).
static _Atomic bool a_jump_swap;
static uint64_t a_explicit_key, a_explicit_pad;  // ini/action edits take precedence over legacy raw-button lines

// The ledge prompt (D1658: Link at an edge he can climb down from): not an action of the game's but one of Interact's
// prompts, on a binding of its own. Nothing is bound from the start: Interact answers it, as always. Kept apart from the
// game's actions, whose table has 41 entries.
static int16_t climb_key[2] = {ACT_NONE, ACT_NONE}, climb_pad[2] = {ACT_NONE, ACT_NONE};  // [0] main, [1] second
static bool climb_on(int dev) {
    return dev == BIND_DEV_PAD ? climb_pad[0] >= 0 || climb_pad[1] >= 0 : climb_key[0] > 0 || climb_key[1] > 0;
}
static bool climb_bound(void) { return climb_on(BIND_DEV_KEY) || climb_on(BIND_DEV_PAD); }
static void climb_swap(int dev, int a, int b) {  // (the two buttons change places: bind_confirm_at, bind_move_whole)
    int16_t *c = dev == BIND_DEV_PAD ? climb_pad : climb_key;
    for (int i = 0; i < 2; i++)
        if (c[i] != ACT_NONE) c[i] = (int16_t)(c[i] == a ? b : c[i] == b ? a : c[i]);
}
bool act_climb_bound(void) { return climb_bound(); }

static const uint32_t *k_masks;  // the game's table: one pad mask (sead::Controller bit) per action
static _Atomic uint64_t a_keys, a_pads;  // held now, by the keyboard side / the controller side (main thread)
static _Atomic uint64_t a_hold, a_trig;  // frozen at the last poll: what the game's queries see
static _Atomic bool a_live;

// What the game calls them. NULL until a run with the logging build (SAVAGEWIND_ACTLOG) has seen what an action does;
// only the ones whose use is certain are named.
static const char *const k_act_names[ACT_COUNT] = {
    [0] = "Interact", [2] = "Jump", [3] = "Attack", [5] = "Shield bash", [9] = "Lower shield", [10] = "Crouch step", [11] = "Dodge",
    [12] = "Sprint", [13] = "Guard / lock on", [14] = "Cancel", [15] = "Scope", [17] = "Crouch", [18] = "Bow",
    [19] = "Paraglider", [25] = "Dismount", [26] = "Speed up horse", [27] = "Pet horse", [28] = "Throw weapon", [31] = "Take photo",
    [33] = "Aim rune", [34] = "Activate rune", [35] = "Call horse", [36] = "Water spin attack", [37] = "Throw distance", [38] = "Cycle accelerate", [39] = "Cycle brake", [40] = "Cycle jump",
};
// No code in the game reaches these by a number (they may still be asked by a computed one): kept off the page.
// 32 is asked while wall climbing but nothing happens with the answer, so a row for it would only mislead.
#define ACT_HIDDEN_MASK ((1ull << 1) | (1ull << 4) | (1ull << 6) | (1ull << 7) | (1ull << 8) | (1ull << 16) | \
                         (1ull << 20) | (1ull << 21) | (1ull << 22) | (1ull << 23) | (1ull << 24) | (1ull << 29) | \
                         (1ull << 30) | (1ull << 32))

const char *act_name(int id) {
    if (id == ACT_CLIMB_DOWN) return "Climb down a ledge";  // (our words for it, not the prompt's)
    return id >= 0 && id < ACT_COUNT ? k_act_names[id] : NULL;
}
bool act_hidden(int id) { return id >= 0 && id < ACT_COUNT && (ACT_HIDDEN_MASK >> id & 1); }

// The game's mask bits are sead's pad indices (open-ead: PadIdx), not the Switch's nn::hid bits.
static int mask_button(uint32_t m) {
    switch (m) {
    case 0x1: return BIND_A;
    case 0x2: return BIND_B;
    case 0x4: return BIND_ZL;
    case 0x8: return BIND_X;
    case 0x10: return BIND_Y;
    case 0x20: return BIND_ZR;
    case 0x40: return BIND_RSTICK;
    case 0x80: return BIND_LSTICK;
    case 0x2000: return BIND_L;
    case 0x4000: return BIND_R;
    case 0x10000: return BIND_UP;
    case 0x20000: return BIND_DOWN;
    default: return -1;
    }
}

// The game's table for 1.9.0 (all 41 masks): factory defaults and legacy migration always use this fixed table.
// act_switch_button also uses it before the game has supplied its live table.
static const uint32_t k_masks_190[ACT_COUNT] = {
    0x1, 0x2, 0x8, 0x10, 0x8, 0x1, 0x8, 0x2, 0x8, 0x2, 0x8, 0x8, 0x2, 0x4, 0x2, 0x40, 0x1, 0x80, 0x20, 0x8, 0x2,
    0x10000, 0x20000, 0x10000, 0x20000, 0x2, 0x1, 0x2000, 0x4000, 0x4, 0x2, 0x4000, 0x4000, 0x2000, 0x1, 0x20000,
    0x10, 0x20000, 0x1, 0x2, 0x2000};

int act_switch_button(int id) {
    if (id < 0 || id >= ACT_COUNT) return -1;
    return mask_button((k_masks ? k_masks : k_masks_190)[id]);
}

static int act_default(int dev, int id) {
    int b = mask_button(k_masks_190[id]);
    if (b < 0) return ACT_NONE;
    return dev == BIND_DEV_PAD ? k_def_pad[b] : k_def_key[b];
}

bool act_is_default(int id) {
    if (id == ACT_CLIMB_DOWN) return !climb_bound();
    return id < 0 || id >= ACT_COUNT ||
        (g_act_key[id] == act_default(BIND_DEV_KEY, id) && g_act_pad[id] == act_default(BIND_DEV_PAD, id) &&
         g_act_key2[id] == ACT_NONE && g_act_pad2[id] == ACT_NONE);
}

// The raw Switch input b (not a face button) is bound to something other than its defaults. In play the game reads
// those slots for actions at their factory defaults, so Call horse moved with Magnesis: pull closer and Aim rune with
// Menu: previous tab. The face buttons need none of this: in play act_gameplay_buttons builds them from the actions.
static bool raw_moved(int b) {
    if (b < 0 || b >= BIND_PAD_COUNT || b == BIND_A || b == BIND_B || b == BIND_X || b == BIND_Y) return false;
    return g_bind_key[b] != k_def_key[b] || g_bind_key2[b] != 0 || g_bind_pad[b] != k_def_pad[b] ||
           g_bind_pad2[b] != -1;
}

// Jump and Attack exchanged one action at a time left Dodge, Crouch step and Paraglider on Jump's old button, now
// Attack's: with the shield up one press hopped and attacked (#1970), and the exchange the other way round did the same
// to Water spin attack. While such an action is on its factory button and that one has been given to the other of the
// two, it goes with its own. Left alone where nobody else took the button, and once it has a binding of its own.
#define ACT_JUMP 2
#define ACT_ATTACK 3
static int act_leader(int dev, int id) {  // the action whose bindings id answers to on dev, or -1: its own
    const int lead = id == 10 || id == 11 || id == 19 ? ACT_JUMP : id == 36 ? ACT_ATTACK : -1;
    if (lead < 0) return -1;
    const int16_t *a = dev == BIND_DEV_PAD ? g_act_pad : g_act_key, *a2 = dev == BIND_DEV_PAD ? g_act_pad2 : g_act_key2;
    const int own = act_default(dev, id), other = lead == ACT_JUMP ? ACT_ATTACK : ACT_JUMP;
    return a[id] == own && a2[id] == ACT_NONE && a[lead] != own && a[lead] != ACT_NONE && a2[lead] != own && a[other] == own ? lead : -1;
}

static void act_refresh(void) {
    uint64_t custom = 0, diff = 0;
    for (int id = 0; id < ACT_COUNT; id++) {
        bool swapped = k_masks && k_masks[id] != k_masks_190[id];
        if (swapped) diff |= 1ull << id;
        // (an action on the page keeps its own bindings when its Switch input moves; a hidden one, with no row of its
        // own, goes on following that input)
        if (!act_is_default(id) || swapped || act_leader(BIND_DEV_PAD, id) >= 0 || act_leader(BIND_DEV_KEY, id) >= 0 || (!act_hidden(id) && raw_moved(mask_button(k_masks_190[id]))))
            custom |= 1ull << id;
    }
    // Action 29 is the hidden Z-targeting/lock-on check sharing BIND_ZL with action 13 ("Guard / lock on", #1016).
    if (custom >> 13 & 1) custom |= 1ull << 29;
    // Lower shield (9), which puts the weapon away before Link runs, follows a moved Sprint while it is on its factory
    // binding (act_follows_sprint), as it shares B with Sprint on the Switch; a moved Sprint presses no Switch B (#1468)
    if (custom >> ACT_SPRINT & 1) custom |= 1ull << ACT_LOWER_SHIELD;
    a_mask_diff = diff;
    a_custom = custom;
}

// ACT_FOLLOW puts the factory binding back and forgets that the action was set: a binding the player gave (or an ini
// line) is explicit, a reset is not. Before, a reset marked every action explicit, and the hidden lock-on check (29)
// stopped following Guard after one (#1057).
void act_set(int dev, int id, int host) {
    if (id == ACT_CLIMB_DOWN) (dev == BIND_DEV_PAD ? climb_pad : climb_key)[0] = (int16_t)(host < 0 ? ACT_NONE : host);
    if (id < 0 || id >= ACT_COUNT) return;
    const bool reset = host < 0 && host != ACT_NONE;
    if (reset) host = act_default(dev, id);
    uint64_t *explicit = dev == BIND_DEV_PAD ? &a_explicit_pad : &a_explicit_key;
    if (dev == BIND_DEV_PAD) g_act_pad[id] = (int16_t)host;
    else g_act_key[id] = (int16_t)host;
    *explicit = reset ? *explicit & ~(1ull << id) : *explicit | 1ull << id;
    act_refresh();
}

void act_set2(int dev, int id, int host) {
    if (id == ACT_CLIMB_DOWN) (dev == BIND_DEV_PAD ? climb_pad : climb_key)[1] = (int16_t)(host < 0 ? ACT_NONE : host);
    if (id < 0 || id >= ACT_COUNT) return;
    if (host < 0) host = ACT_NONE;
    if (dev == BIND_DEV_PAD) g_act_pad2[id] = (int16_t)host;
    else g_act_key2[id] = (int16_t)host;
    act_refresh();
}

void act_reset(void) {
    for (int i = 0; i < ACT_COUNT; i++) {
        g_act_key[i] = (int16_t)act_default(BIND_DEV_KEY, i);
        g_act_pad[i] = (int16_t)act_default(BIND_DEV_PAD, i);
        g_act_key2[i] = ACT_NONE;
        g_act_pad2[i] = ACT_NONE;
    }
    a_explicit_key = a_explicit_pad = 0;
    climb_key[0] = climb_key[1] = climb_pad[0] = climb_pad[1] = ACT_NONE;
    act_refresh();
}


// Initialized before settings or either Controls page can read the public arrays (also in standalone tests).
__attribute__((constructor)) static void act_init(void) {
    for (int i = 0; i < BIND_KEY_COUNT; i++) g_bind_pad2[i] = -1, g_bind_key2[i] = 0;
    act_reset();
}

void act_masks(const uint32_t *table) {
    k_masks = table;
    act_refresh();
}

// Applied while reading legacy ini lines, independent of line order and independently for each device.
static void act_migrate(int dev, int slot) {
    if (a_schema) return;
    uint64_t explicit = dev == BIND_DEV_PAD ? a_explicit_pad : a_explicit_key;
    int16_t *actions = dev == BIND_DEV_PAD ? g_act_pad : g_act_key;
    int host = dev == BIND_DEV_PAD ? g_bind_pad[slot] : g_bind_key[slot];
    for (int id = 0; id < ACT_COUNT; id++)
        if (!(explicit >> id & 1) && mask_button(k_masks_190[id]) == slot)
            actions[id] = host < 0 || (dev == BIND_DEV_KEY && !host) ? ACT_NONE : (int16_t)host;
    act_refresh();
}

int act_prompt_host(int dev, int sw) {
    if (sw < BIND_A || sw > BIND_ZR) return -1;
    // (with the game's Swap jump and cancel the game draws B for the actions it reads on X, Jump, and X for those on B,
    // Sprint and Cancel: the character stands for that family)
    const int family = a_jump_swap && (sw == BIND_B || sw == BIND_X) ? (sw == BIND_B ? BIND_X : BIND_B) : sw;
    int host = -1;
    for (int id = 0; id < ACT_COUNT; id++) {
        if (act_hidden(id) || act_switch_button(id) != family) continue;
        int h = act_effective(dev, id, NULL);
        if (h == ACT_NONE || (dev != BIND_DEV_PAD && h <= 0)) continue;  // (unbound: says nothing about the others)
        if (host >= 0 && h != host) {
            // (the family is split: the character stands for the action its prompts mostly name, Interact's Talk and
            // Pick up, Cancel's Back, Jump, Attack; a rune, a horse and the Master Cycle Zero are glyphs.c's own cases)
            // (then the stick clicks, L, R, ZL and ZR: Crouch, Scope, Aim rune, Throw weapon, Guard, Bow)
            static const int8_t k_rep[] = {0, 14, 2, 3, ACT_CROUCH, 15, 33, 28, 13, ACT_BOW};
            int r = act_effective(dev, k_rep[family - BIND_A], NULL);
            return r == ACT_NONE || (dev != BIND_DEV_PAD && r <= 0) ? -1 : r;
        }
        host = h;
    }
    return host;
}

// Lower shield takes Sprint's state on a device where its binding is still the factory one (and it has no second one)
// and Sprint has one there: the stored values, so a reload keeps it. Moved elsewhere, or with Sprint unbound on that
// device, it answers from its own binding only.
static bool lower_shield_follows(int dev) {
    const int16_t *a = dev == BIND_DEV_PAD ? g_act_pad : g_act_key, *a2 = dev == BIND_DEV_PAD ? g_act_pad2 : g_act_key2;
    return (a_custom >> ACT_SPRINT & 1) && a[ACT_SPRINT] != ACT_NONE &&
           a[ACT_LOWER_SHIELD] == act_default(dev, ACT_LOWER_SHIELD) && a2[ACT_LOWER_SHIELD] == ACT_NONE;
}
static uint64_t act_follows_sprint(int dev, uint64_t out) {
    if (!lower_shield_follows(dev)) return out;
    return (out & ~(1ull << ACT_LOWER_SHIELD)) | ((out >> ACT_SPRINT & 1ull) << ACT_LOWER_SHIELD);
}

uint64_t act_scan_keys(uint64_t key_buttons, int (*held)(int scancode)) {
    (void)key_buttons;  // kept for callers; actions read host inputs, never the live Switch layout
    uint64_t out = 0, custom = a_custom;
    for (int id = 0; id < ACT_COUNT; id++) {
        if (!(custom >> id & 1)) continue;
        const int lead = act_leader(BIND_DEV_KEY, id), from = lead < 0 ? id : lead;
        int k = g_act_key[from], k2 = g_act_key2[from];
        out |= (uint64_t)((k > 0 && held(k)) || (k2 > 0 && held(k2))) << id;
    }
    if (!(a_explicit_key >> 29 & 1) && (custom >> 13 & 1))
        out = (out & ~(1ull << 29)) | ((out >> 13 & 1ull) << 29);
    return act_follows_sprint(BIND_DEV_KEY, out);
}

// An action's controller binding as it acts: a factory binding is the button the game reads for it, which the game's
// Swap jump and cancel moves between B and X (#1492)
static int act_pad_host(int id) {
    const int lead = act_leader(BIND_DEV_PAD, id);
    if (lead >= 0) id = lead;
    int k = g_act_pad[id];
    const int own = mask_button((k_masks ? k_masks : k_masks_190)[id]);
    if (a_jump_swap && (own == BIND_B || own == BIND_X) && k == g_bind_pad[own]) {
        // (the two buttons moved whole, bind_move_whole: the swap is between where they are now)
        const int to = own == BIND_B ? BIND_X : BIND_B;
        if (g_act_pad[to == BIND_X ? 2 : ACT_SPRINT] == g_bind_pad[to]) return g_bind_pad[to];
    }
    if (k == act_default(BIND_DEV_PAD, id)) {
        int b = own;
        if (a_jump_swap && (b == BIND_B || b == BIND_X)) b = b == BIND_B ? BIND_X : BIND_B;
        if (b >= 0) k = k_def_pad[b];
    }
    return k;
}

uint64_t act_scan_pad(uint64_t pad_buttons, uint32_t host_buttons) {
    (void)pad_buttons;
    uint64_t out = 0, custom = a_custom;
    for (int id = 0; id < ACT_COUNT; id++) {
        if (!(custom >> id & 1)) continue;
        const int lead = act_leader(BIND_DEV_PAD, id);
        int k = act_pad_host(id), k2 = g_act_pad2[lead < 0 ? id : lead];
        bool on = (k >= 0 && k < PADB_HOST_COUNT && (host_buttons >> k & 1)) ||
                  (k2 >= 0 && k2 < PADB_HOST_COUNT && (host_buttons >> k2 & 1));
        out |= (uint64_t)on << id;
    }
    if (!(a_explicit_pad >> 29 & 1) && (custom >> 13 & 1))
        out = (out & ~(1ull << 29)) | ((out >> 13 & 1ull) << 29);
    return act_follows_sprint(BIND_DEV_PAD, out);
}

// What an action answers to on one device now, for everything that shows it (the Controls page, the game's Key bindings
// page, the prompts) and for the prompt's claim on Interact's button: its own binding; a factory controller binding
// where the game's Swap jump and cancel moves it (act_pad_host); Lower shield on Sprint's button while it follows a
// moved Sprint, and Dodge and the others on Jump's or Attack's while they go with it (act_leader). *how: 0 a binding of its
// own (or none), 1 its factory binding, 2 following another action.
int act_bound(int dev, int id, bool second) {
    if (id == ACT_CLIMB_DOWN) return (dev == BIND_DEV_PAD ? climb_pad : climb_key)[second];
    if (id < 0 || id >= ACT_COUNT) return ACT_NONE;
    return dev == BIND_DEV_PAD ? (second ? g_act_pad2 : g_act_pad)[id] : (second ? g_act_key2 : g_act_key)[id];
}

int act_effective(int dev, int id, int *how) {
    int dummy;
    if (!how) how = &dummy;
    if (id == ACT_CLIMB_DOWN) return *how = !climb_on(dev), act_bound(dev, id, false);
    if (id < 0 || id >= ACT_COUNT) return *how = 0, ACT_NONE;
    if (id == ACT_LOWER_SHIELD && lower_shield_follows(dev)) {
        *how = 2;
        return act_effective(dev, ACT_SPRINT, NULL);
    }
    const int lead = act_leader(dev, id);
    if (lead >= 0) {
        *how = 2;
        return act_effective(dev, lead, NULL);
    }
    const int h = dev == BIND_DEV_PAD ? g_act_pad[id] : g_act_key[id];
    *how = h != ACT_NONE && h == act_default(dev, id);
    return dev == BIND_DEV_PAD && h != ACT_NONE ? act_pad_host(id) : h;
}

static bool act_held_host(int id, int (*held)(int scancode), uint32_t host) {
    if (id < 0 || id >= ACT_COUNT) return false;
    const int kl = act_leader(BIND_DEV_KEY, id), pl = act_leader(BIND_DEV_PAD, id);
    const int kf = kl < 0 ? id : kl, pf = pl < 0 ? id : pl;
    int k = g_act_key[kf], k2 = g_act_key2[kf], p = act_pad_host(id), p2 = g_act_pad2[pf];
    return (k > 0 && held && held(k)) || (k2 > 0 && held && held(k2)) ||
           (p >= 0 && p < PADB_HOST_COUNT && (host >> p & 1)) ||
           (p2 >= 0 && p2 < PADB_HOST_COUNT && (host >> p2 & 1));
}

// ZL and ZR in play, once Guard / lock on (13) or Bow (18) answers from its own bindings: the game also reads ZL and ZR
// as buttons, not only through those actions (the shield held up, the lock-on kept), so a moved Menu: previous tab 2 /
// next tab 2 went on guarding in play and Guard's own key did half of it (#1103). Factory defaults leave the raw input
// as it is: the two are the same key then.
static uint64_t act_trigger_buttons(uint64_t raw, int (*held)(int scancode), uint32_t host) {
    uint64_t custom = a_custom;
    if (custom >> 13 & 1) {
        raw &= ~(1ull << BIND_ZL);
        if (act_held_host(13, held, host)) raw |= 1ull << BIND_ZL;
    }
    if (custom >> 18 & 1) {
        raw &= ~(1ull << BIND_ZR);
        if (act_held_host(18, held, host)) raw |= 1ull << BIND_ZR;
    }
    return raw;
}

// The runtime's own view of the face buttons in play (input_buttons_now: the quick replace selector, sorting, movies):
// A is Interact's button, B Sprint's or Cancel's, X Jump's, Y Attack's or Water spin attack's, so a rebound Interact
// still confirms there. Decoupled from raw menu rebinds, so that rebinding a menu slot (e.g. "Menu: sort / sensor")
// never hijacks them in play. Only the raw keyboard/pad mask is rewritten; script/console/cursor/auto-continue bits
// stay untouched. What the game reads in a cutscene too, whose Skip is on X, and in the scope (act_scope_buttons); in the
// rest of play it reads act_game_buttons.
static bool prompt_takes_button(int id);
static void climb_poll(int (*held)(int scancode), uint32_t host);
static uint64_t held_now;  // the actions whose binding is held at this poll (act_poll, right after, takes it)
static uint64_t shown_buttons(uint64_t raw, int (*held)(int scancode), uint32_t host, bool prompt_first) {
#define SHOWN_HELD(id) (!(prompt_first && prompt_takes_button(id)) && act_held_host(id, held, host))
    raw &= ~((1ull << BIND_Y) | (1ull << BIND_X) | (1ull << BIND_A) | (1ull << BIND_B));
    if (SHOWN_HELD(3) || SHOWN_HELD(36)) raw |= 1ull << BIND_Y;
    // (With the game's Swap jump and cancel it reads Jump on B and Sprint / Cancel on X: Sprint moved to L3 set B and
    // jumped as well, #1468)
    const bool swap = a_jump_swap;
    if (SHOWN_HELD(2)) raw |= 1ull << (swap ? BIND_B : BIND_X);
    if (act_held_host(0, held, host)) raw |= 1ull << BIND_A;
    if (SHOWN_HELD(12) || SHOWN_HELD(14)) raw |= 1ull << (swap ? BIND_X : BIND_B);
#undef SHOWN_HELD
    return act_trigger_buttons(raw, held, host);
}
uint64_t act_gameplay_buttons(uint64_t raw, int (*held)(int scancode), uint32_t host) {
    return shown_buttons(raw, held, host, false);
}
// The scope, with Prompts follow action bindings on: its Place pin is A, read from the button itself (#1829). An action
// that shares Interact's button leaves the press to that prompt, as in the rest of play: with Interact on Attack's
// button, placing a pin also swung the sword and left the scope.
uint64_t act_scope_buttons(uint64_t raw, int (*held)(int scancode), uint32_t host) {
    return shown_buttons(raw, held, host, true);
}

// A window that waits for an answer, with Prompts follow action bindings on: its A is held through the other of its two
// buttons. The pictures show Interact's; a talk, a shop and a question (talk) read Menu: confirm from the Switch layer, an
// item's window reads Interact's (act_gameplay_buttons), so buying something asked for one and then the other (#1874).
// Not a button that is also that window's cancel: Menu: back in a talk, Sprint's and Cancel's (Jump's with the game's
// Swap jump and cancel) in an item's window.
bool act_window_confirm(bool talk, int (*held)(int scancode), uint32_t host) {
    static const int8_t k_cancel[] = {ACT_SPRINT, ACT_CANCEL}, k_cancel_swap[] = {2};  // (2: Jump)
    const int8_t *cancel = a_jump_swap ? k_cancel_swap : k_cancel;
    const int n = a_jump_swap ? 1 : 2;
    for (int dev = 0; dev < 2; dev++) {
        const bool pad = dev == BIND_DEV_PAD;
        const int16_t *a2 = pad ? g_act_pad2 : g_act_key2;
        const int16_t *b = pad ? g_bind_pad : g_bind_key, *b2 = pad ? g_bind_pad2 : g_bind_key2;
        const int from[2] = {talk ? act_effective(dev, 0, NULL) : b[BIND_A], talk ? a2[0] : b2[BIND_A]};
        for (int i = 0; i < 2; i++) {
            const int h = from[i];
            if (pad ? h < 0 || h >= PADB_HOST_COUNT || !(host >> h & 1) : h <= 0 || !held || !held(h)) continue;
            bool back = talk && (b[BIND_B] == h || b2[BIND_B] == h);
            for (int k = 0; !talk && k < n; k++) back |= act_effective(dev, cancel[k], NULL) == h || a2[cancel[k]] == h;
            if (!back) return true;
        }
    }
    return false;
}

// The game's A / B / X / Y in play (runtime/hle/input.c fill_state). The game answers only the actions still at their
// factory binding from these bits (the others rt_act_query answers), so a bit is pressed only through the own binding
// of such an action. They used to be rebuilt from six actions (Interact, Jump, Sprint, Cancel, Attack, Water spin
// attack), and every factory action on the same Switch button followed whichever of those moved: Interact on another
// button took Shield bash, Speed up horse, Activate rune and Cycle accelerate with it while the page still showed them
// on their own, and Cancel's button lowered the shield, sprinted and dismounted. The bit pressed is the one the game
// will test: its Swap jump and cancel tests a B mask as X and an X mask as B, so the controller side goes through
// act_pad_host (the swap between where the two families are now, #1492), and the keyboard, never swapped, keeps its keys.
// The game also reads some of these buttons themselves, for no action of the page. With every action of a button moved,
// none was left to press it and those stopped working (#1829): it then comes from the actions its prompt stands for, as
// in act_gameplay_buttons. No action of the page answers to it a second time, as rt_act_query answers all of them.
uint64_t act_game_buttons(uint64_t raw, int (*held)(int scancode), uint32_t host) {
    climb_poll(held, host);
    raw &= ~((1ull << BIND_Y) | (1ull << BIND_X) | (1ull << BIND_A) | (1ull << BIND_B));
    const bool swap = a_jump_swap;
    const uint64_t custom = a_custom;
    held_now = (a_keys | a_pads) & custom;  // (Lower shield as it follows a moved Sprint)
    for (int id = 0; id < ACT_COUNT; id++) held_now |= (uint64_t)act_held_host(id, held, host) << id;
    unsigned left = 0;  // the face buttons with an action of the page still at its factory binding
    for (int id = 0; id < ACT_COUNT; id++) {
        // Hidden actions have no row on the Controls page and stay at their factory bindings when visible actions move:
        // letting them set raw face bits would leak the Nintendo physical button (e.g. north/Xbox Y setting Switch X).
        if (act_hidden(id)) continue;
        const int slot = act_switch_button(id);
        if (slot < BIND_A || slot > BIND_Y || (custom >> id & 1)) continue;
        left |= 1u << (slot - BIND_A);
        if (prompt_takes_button(id)) continue;  // (Jump left to the game's swap on Interact's button: the prompt's)
        const int tested = swap && (slot == BIND_B || slot == BIND_X) ? (slot == BIND_B ? BIND_X : BIND_B) : slot;
        const int k = g_act_key[id], p = act_pad_host(id);
        if ((k > 0 && held && held(k)) || (p >= 0 && p < PADB_HOST_COUNT && (host >> p & 1))) raw |= 1ull << tested;
    }
    static const int8_t k_stands[] = {0, ACT_SPRINT, 14, 2, 3, 36};  // Interact; Sprint, Cancel; Jump; Attack, Water spin attack
    for (unsigned i = 0; i < sizeof k_stands; i++) {
        const int id = k_stands[i], slot = act_switch_button(id);
        if (slot < BIND_A || slot > BIND_Y || (left >> (slot - BIND_A) & 1) || (id && prompt_takes_button(id))) continue;
        const int tested = swap && (slot == BIND_B || slot == BIND_X) ? (slot == BIND_B ? BIND_X : BIND_B) : slot;
        if (act_held_host(id, held, host)) raw |= 1ull << tested;
    }
    return act_trigger_buttons(raw, held, host);
}

// Each side publishes its own half (the keyboard and the controller change at different times)
void act_publish(uint64_t keys, uint64_t pads) {
    if (keys != ~0ull) a_keys = keys;
    if (pads != ~0ull) a_pads = pads;
}

// ---- logging build: SAVAGEWIND_ACTLOG=1 prints which actions the game asks about, from where, and which of them its
// own pad object answers yes to (the unswapped mask test), once per change, so a scripted run that presses one Switch
// button at a time shows what each action is.
static int act_log_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("SAVAGEWIND_ACTLOG") != NULL;
    return on;
}
static _Atomic uint64_t l_seen[2], l_true[2], l_last[2];
static _Atomic uint64_t l_pads[4];
static _Atomic unsigned l_polls, l_queries[2];
// for the on-screen list (written on the game thread, read by the menu layer)
static _Atomic unsigned l_cnt[2][ACT_COUNT];
static _Atomic uint32_t l_last_ms[ACT_COUNT];
static _Atomic uint64_t l_holding;

bool act_log_enabled(void) { return act_log_on(); }

int act_log_rows(ActLogRow *out, int max) {
    ActLogRow all[ACT_COUNT];
    int n = 0;
    for (int i = 0; i < ACT_COUNT; i++) {
        unsigned p = l_cnt[1][i], h = l_cnt[0][i];
        if (!p && !h) continue;
        ActLogRow r = {i, p, h, l_last_ms[i], (l_holding >> i & 1) != 0};
        int j = n++;
        while (j > 0 && all[j - 1].last_ms < r.last_ms) { all[j] = all[j - 1]; j--; }  // (newest first)
        all[j] = r;
    }
    if (n > max) n = max;
    for (int i = 0; i < n; i++) out[i] = all[i];
    return n;
}

static void act_log_ids(char *out, size_t n, uint64_t set) {
    size_t o = 0;
    out[0] = 0;
    for (int i = 0; i < ACT_COUNT && o + 6 < n; i++)
        if (set >> i & 1) o += (size_t)snprintf(out + o, n - o, "%s%d", o ? "," : "", i);
    if (!o) snprintf(out, n, "-");
}

static void act_log_query(int kind, uint64_t pad, unsigned id, uint64_t lr, bool custom) {
    l_queries[kind]++;
    if (id >= ACT_COUNT || !pad) return;
    if (!(l_seen[kind] >> id & 1)) {
        l_seen[kind] |= 1ull << id;
        LOG("[act] %s of action %u: first asked from %llx on pad object %llx (mask %#x)\n", kind ? "pressed" : "held", id,
            (unsigned long long)lr, (unsigned long long)pad, k_masks ? k_masks[id] : 0);
    }
    for (int i = 0; i < 4; i++) {  // distinct pad objects
        uint64_t p = l_pads[i];
        if (p == pad) break;
        if (!p) { l_pads[i] = pad; LOG("[act] pad object %llx asked\n", (unsigned long long)pad); break; }
    }
    if (custom) return;  // an action with a binding of its own is logged by what the game is told (rt_act_query)
    uint32_t word = *(const uint32_t *)(uintptr_t)(pad + (kind ? 0x10 : 0x11c));
    if (k_masks && (word & k_masks[id])) l_true[kind] |= 1ull << id;
}

static void act_log_poll(void) {
    unsigned n = ++l_polls;
    for (int kind = 0; kind < 2; kind++) {
        uint64_t t = l_true[kind];
        l_true[kind] = 0;
        if (t == l_last[kind]) continue;
        uint64_t fresh = t & ~l_last[kind];
        l_last[kind] = t;
        if (!kind) l_holding = t;
        uint32_t ms = SDL_GetTicks();
        for (int i = 0; i < ACT_COUNT; i++)
            if (fresh >> i & 1) { l_cnt[kind][i]++; l_last_ms[i] = ms; }
        char ids[200];
        act_log_ids(ids, sizeof ids, t);
        LOG("[act] poll %u: game says %s: %s (t=%.1f s)\n", n, kind ? "pressed" : "held", ids, ms / 1000.0);
    }
    if (n % 600 == 0) {
        LOG("[act] %u polls: %u held queries, %u pressed queries\n", n, (unsigned)l_queries[0], (unsigned)l_queries[1]);
        l_queries[0] = l_queries[1] = 0;
    }
}

// ---- the HUD's A prompt (Talk, Pick up, Open, Climb down...) comes first
// An action moved onto the same button as Interact (Jump on A, say) would also fire whenever that button answers the
// prompt: picking something up while swimming dashed, talking jumped. While the prompt is on screen, those actions are
// "not pressed": the button does what the prompt says, as on the Switch where they are different buttons. The actions
// the game itself puts on Switch A (Interact, Activate rune, ...) keep answering. The prompt: DoCommand_00's N_A_00,
// shown while the A prompt is up (its N_InOut_00 fades the whole HUD group out).
static uint64_t pane_child(uint64_t pane, const char *name, unsigned depth, unsigned *budget) {
    if (pane < GUEST_LO || pane >= GUEST_HI - 0x100 || depth > 16 || !*budget) return 0;
    --*budget;
    if (!strncmp((const char *)(uintptr_t)(pane + 0xb8), name, 24)) return pane;
    uint64_t head = pane + 0x20, link = LD64(head + 8);  // (children: links 8 bytes into the child)
    for (int k = 0; link >= GUEST_LO && link < GUEST_HI && link != head && k < 64 && *budget; k++, link = LD64(link + 8)) {
        uint64_t found = pane_child(link - 8, name, depth + 1, budget);
        if (found) return found;
    }
    return 0;
}
static bool named(uint64_t obj, unsigned off, const char *name) {
    uint64_t p = obj >= GUEST_LO && obj < GUEST_HI - 0x100 ? LD64(obj + off) : 0;
    return p >= GUEST_LO && p < GUEST_HI - 64 && !strcmp((const char *)(uintptr_t)p, name);
}
static uint64_t a_label;  // the A prompt's label (T_GuideA_01: its text at +0xe0, UTF-16)
static uint64_t hud_groups[4];  // N_A_00, N_B_00, N_X_00, N_Y_00
// The A prompt's opacity (0-255; 0 while it isn't shown, as in a fade from 0 up and back down)
static int interact_prompt_alpha(void) {
    static uint64_t screen, group, hud;  // DoCommand_00, its N_A_00 and N_InOut_00 (found again when the HUD is rebuilt)
    if (!g_site.screen_mgr) return 0;
    if (!named(screen, 0xd0, "DoCommand_00") || !group || !hud ||
        strncmp((const char *)(uintptr_t)(group + 0xb8), "N_A_00", 8) ||
        strncmp((const char *)(uintptr_t)(hud + 0xb8), "N_InOut_00", 12)) {
        screen = group = hud = 0;
        memset(hud_groups, 0, sizeof hud_groups);
        uint64_t mgr = LD64(g_site.screen_mgr), arr = mgr ? LD64(mgr + 0x30) : 0;
        unsigned count = mgr ? LD32(mgr + 0x28) : 0;
        for (unsigned i = 0; arr && i < count && i < 256 && !screen; i++)
            if (named(LD64(arr + 8 * i), 0xd0, "DoCommand_00")) screen = LD64(arr + 8 * i);
        uint64_t layout = screen ? LD64(screen + 0x30) : 0, root = layout >= GUEST_LO ? LD64(layout + 0x18) : 0;
        unsigned budget = 64;
        hud = pane_child(root, "N_InOut_00", 0, &budget);
        static const char *const gnames[4] = {"N_A_00", "N_B_00", "N_X_00", "N_Y_00"};
        for (int i = 0; i < 4; i++) {
            budget = 64;
            hud_groups[i] = pane_child(hud, gnames[i], 0, &budget);
        }
        group = hud_groups[0];
        budget = 64;
        a_label = pane_child(group, "T_GuideA_01", 0, &budget);
        if (!group) { screen = group = hud = a_label = 0; memset(hud_groups, 0, sizeof hud_groups); return 0; }
    }
    // (+0xfe: 0 not shown, 1 opening, 2 up, 3 closing. Until the first prompt after a load its panes are as the layout
    //  file has them, visible and opaque: an action on Interact's button did nothing until some prompt had been up)
    if (!LD8(screen + 0xfe)) return 0;
    return (LD8(group + 0x58) & 1) && (LD8(hud + 0x58) & 1) ? LD8(hud + 0x5a) : 0;  // (visible; global alpha)
}
static bool interact_prompt_up(void) { return interact_prompt_alpha() >= 0x80; }

uint64_t act_hud_slot_pane(int slot, const char *name) {
    interact_prompt_alpha();  // (finds the slots again after the HUD is rebuilt)
    if (slot < 0 || slot >= 4 || !hud_groups[slot]) return 0;
    unsigned budget = 64;
    return pane_child(hud_groups[slot], name, 0, &budget);
}

uint64_t act_a_slot_pane(const char *name) { return act_hud_slot_pane(0, name); }

uint32_t act_label_hash(const uint16_t *text) {  // (64 characters at most)
    uint32_t h = 2166136261u;
    for (int i = 0; i < 64 && text[i]; i++) h = (h ^ text[i]) * 16777619u;
    return h | 1;
}

uint32_t act_a_prompt_label(void) {  // (while the prompt is on screen at all: fading in or out too)
    if (!interact_prompt_alpha() || !a_label) return 0;
    uint64_t text = LD64(a_label + 0xe0);
    if (text < GUEST_LO || text >= GUEST_HI - 128) return 1;
    return act_label_hash((const uint16_t *)(uintptr_t)text);
}

#define EDGE_KEEP_MS 100  // (several of the game's updates at any frame rate it runs at)

// ---- The ledge prompt on a binding of its own. The prompt is known by its words, from the player's own game files
// (runtime/prompt_text.c). Not found there, or not what is on screen (a mod's text): the prompt stays Interact's.
static _Atomic uint32_t climb_label;  // act_label_hash of the prompt's words, 0 while unknown
void act_climb_label(uint32_t label) { climb_label = label; }

static _Atomic bool climb_owns;   // the prompt a_prompt_ms stands for is the ledge one, and its own binding has it
static _Atomic bool climb_up;     // it is on screen now: that binding answers for Interact, and Interact does not
static _Atomic bool climb_after;  // ... it has gone with Interact held: nothing until Interact is let go
static _Atomic bool climb_hold, climb_trig, climb_served;
static bool climb_prev;    // its binding was held at the last poll
static bool climb_polled;  // (this poll is one of play: act_game_buttons comes before act_poll)

// What answers the ledge prompt: its own binding, and Interact's on a device (keyboard, controller) where it has none
static void climb_hosts(int p[2], int k[2]) {
    const bool pad = climb_on(BIND_DEV_PAD), key = climb_on(BIND_DEV_KEY);
    p[0] = pad ? climb_pad[0] : act_effective(BIND_DEV_PAD, 0, NULL), p[1] = pad ? climb_pad[1] : g_act_pad2[0];
    k[0] = key ? climb_key[0] : act_effective(BIND_DEV_KEY, 0, NULL), k[1] = key ? climb_key[1] : g_act_key2[0];
}
static bool climb_held(int (*held)(int scancode), uint32_t host) {
    int p[2], k[2];
    climb_hosts(p, k);
    for (int i = 0; i < 2; i++)
        if ((k[i] > 0 && held && held(k[i])) || (p[i] >= 0 && p[i] < PADB_HOST_COUNT && (host >> p[i] & 1))) return true;
    return false;
}
bool act_climb_prompt(void) {
    const uint32_t label = climb_label;
    return climb_bound() && label > 1 && act_a_prompt_label() == label;
}

static void climb_poll(int (*held)(int scancode), uint32_t host) {
    static uint64_t edge_ms;
    climb_polled = true;
    if (!climb_bound()) {
        climb_up = climb_after = climb_hold = climb_trig = climb_owns = climb_prev = false;
        return;
    }
    // (Interact counts as held only on a device where the prompt isn't its own)
    const bool up = act_climb_prompt(), interact = act_held_host(0, climb_on(BIND_DEV_KEY) ? held : NULL,
                                                                 climb_on(BIND_DEV_PAD) ? host : 0);
    const bool now_held = climb_held(held, host);
    const uint64_t now = SDL_GetTicks();
    climb_after = !up && interact && (climb_up || climb_after);
    if (up && !climb_up && act_log_on()) LOG("[act] the ledge prompt is on screen at t=%.2f s\n", now / 1000.0);
    climb_up = up;
    if (up) climb_owns = true;
    // (a press nobody has asked about yet is kept for a moment, as act_poll keeps the actions')
    if (up && now_held && !climb_prev) climb_trig = true, edge_ms = now;
    else if (!up || climb_served || now - edge_ms > EDGE_KEEP_MS) climb_trig = false;
    climb_served = false;
    climb_hold = up && now_held;
    climb_prev = now_held;
}

// When the prompt was last seen (each controller poll): answering it takes it away within the same frame, before the
// game asks about Jump, so the press that picked something up still counts as the prompt's for a moment
#define PROMPT_GRACE_MS 250
static _Atomic uint64_t a_prompt_ms;
static _Atomic uint64_t a_suppress_logged;  // (logging build: actions already reported muted in this run of the prompt)

// Sprint held since before the prompt appeared goes on (#733): running past a chest with Interact and Sprint on one button
// stopped the run while its prompt was up. A press made with the prompt up is the prompt's, and Sprint starts once the
// prompt has gone, as before. Not in a conversation. The other actions held with it go on too: Cancel, on the same button,
// was let go and pressed again as the prompt went.
static _Atomic uint64_t carried;  // while Sprint is one of them: the actions held at every poll since before the prompt

static bool shares_interact(int id);
// The HUD's A prompt or a conversation had Interact's button within the grace, and id answers on that button too: the
// press is the prompt's. Both where the runtime answers (rt_act_query) and where the game does (act_game_buttons).
static bool prompt_takes_button(int id) {
    if (carried >> id & 1) return false;
    return SDL_GetTicks() - a_prompt_ms < PROMPT_GRACE_MS && shares_interact(id);
}

// id would answer through Interact's button although the game puts it on another Switch button: any binding of it
// (main or second, either device, where it acts now: act_effective) is one of Interact's
// (while the prompt is the ledge one with a binding of its own, the prompt's are climb_hosts instead)
static bool shares_interact(int id) {
    if (id <= 0 || id >= ACT_COUNT || mask_button(k_masks_190[id]) == mask_button(k_masks_190[0])) return false;
    int ip[2] = {act_effective(BIND_DEV_PAD, 0, NULL), g_act_pad2[0]};
    int ik[2] = {act_effective(BIND_DEV_KEY, 0, NULL), g_act_key2[0]};
    if (climb_owns) climb_hosts(ip, ik);
    const int p[2] = {act_effective(BIND_DEV_PAD, id, NULL), g_act_pad2[id]};
    const int k[2] = {act_effective(BIND_DEV_KEY, id, NULL), g_act_key2[id]};
    for (int i = 0; i < 2; i++)
        for (int j = 0; j < 2; j++)
            if ((p[i] >= 0 && p[i] == ip[j]) || (k[i] > 0 && k[i] == ik[j])) return true;
    return false;
}
static bool any_shares_interact(void) {
    for (int id = 1; id < ACT_COUNT; id++)
        if (shares_interact(id)) return true;
    return false;
}

// A conversation's window (MessageDialog, its closing included), not lines spoken over play, whose camera still turns:
// the press that picks an answer is the prompt's too, and the game asks about Jump again as the window closes
static bool conversation_up(void) {
    extern bool input_cam_live(void);  // (runtime/hle/input.c)
    return framepace_dialogue_ui() && !input_cam_live();
}

// ---- the controller poll and the game's queries
static _Atomic uint64_t a_prev;
static _Atomic bool a_served;  // a pressed query was answered since the last poll

typedef struct {
    uint64_t since;
    bool down, waiting, cancelled;
} FocusPress;

static FocusPress focus_presses[4];  // raw stick clicks, then rebound Crouch and Scope
RT_ON_RESET(focus_presses_reset) { memset(focus_presses, 0, sizeof focus_presses); }

static uint64_t focus_press(FocusPress *press, uint64_t buttons, unsigned bit,
                            int mode, bool guarding, uint64_t now) {
    uint64_t mask = 1ull << bit;
    bool down = (buttons & mask) != 0;
    if (!down || mode == GUARD_ACTION_ON) *press = (FocusPress){.down = down};
    else if (!press->down) *press = (FocusPress){.since = now, .down = true, .waiting = guarding};

    if (!press->waiting) return buttons;
    // Unlocking during a suppressed click must not turn it into a new press.
    if (!guarding) press->cancelled = true;
    if (mode == GUARD_ACTION_HOLD && !press->cancelled && now - press->since >= 300) {
        press->waiting = false;
        return buttons;
    }
    return buttons & ~mask;
}

void act_jump_swap(bool on) { a_jump_swap = on; }
bool act_sprint_custom(void) { return a_custom >> ACT_SPRINT & 1; }  // (Sprint bound elsewhere than B: input.c)

static uint64_t a_added;  // actions held by something other than their bindings (Mouse bow aiming), set before act_poll
void act_added(uint64_t set) { a_added = set; }

static bool a_moving;  // the left stick (or the keys that move Link) out of its rest: act_moving, before act_poll
void act_moving(bool on) { a_moving = on; }

uint64_t act_poll(bool live, uint64_t buttons, int crouch_mode, int scope_mode) {
    static bool was_live;
    uint64_t custom = a_custom;
    uint64_t cur = live ? (a_keys | a_pads | a_added) & custom : 0, prev = a_prev;
    uint64_t now = SDL_GetTicks();
    if (!live) crouch_mode = scope_mode = GUARD_ACTION_ON;
    bool guarding = (buttons >> BIND_ZL & 1) != 0;
    // (Sprint's press puts the weapon away through Lower shield, which follows a moved Sprint in act_scan_*. Cancel keeps
    // its own binding: forcing it from Sprint, #1468, made Sprint's button let go of walls and close the paraglider
    // when Cancel was bound elsewhere.)
    // One press that is both Sprint and Crouch (Sprint moved to L3, Crouch left on it) while Link moves is Sprint's:
    // the game took it as Crouch as well, and Link crouched for a moment before he put the weapon away and ran (#1468).
    // Standing still it stays Crouch's, as the game has it (Sprint does nothing then).
    uint64_t held = live ? a_keys | a_pads : 0;
    if (a_moving && (held >> ACT_SPRINT & 1) && (custom >> ACT_SPRINT & 1)) {
        if ((held >> ACT_CROUCH & 1) && (custom >> ACT_CROUCH & 1)) cur &= ~(1ull << ACT_CROUCH);
        if (!(custom >> ACT_CROUCH & 1)) buttons &= ~(1ull << BIND_LSTICK);  // (Crouch unchanged: the game reads L3 itself)
    }
    buttons = focus_press(&focus_presses[0], buttons, BIND_LSTICK, crouch_mode, guarding, now);
    buttons = focus_press(&focus_presses[1], buttons, BIND_RSTICK, scope_mode, guarding, now);
    // (Accessibility > Toggle sprint with Sprint bound elsewhere, #1251: the game asks for the action, not for B, so the
    // latch is the action's: runtime/hle/input.c input_toggle_sprint_action)
    if (custom >> ACT_SPRINT & 1) {
        extern bool input_toggle_sprint_action(bool held);
        if (input_toggle_sprint_action(live && (cur >> ACT_SPRINT & 1))) cur |= 1ull << ACT_SPRINT;
        else cur &= ~(1ull << ACT_SPRINT);
    }
    uint64_t unfiltered = cur;
    cur = focus_press(&focus_presses[2], cur, 17, crouch_mode, guarding, now);  // Crouch
    cur = focus_press(&focus_presses[3], cur, 15, scope_mode, guarding, now);  // Scope
    if (live && !was_live) prev = cur;  // held through a menu closing: not a new press
    uint64_t edge = cur & ~prev;
    // A poll nobody read (no pressed query since the last one) keeps its edge for the next, so a press is never lost
    // however often the game polls compared with how often it updates its pad - but only for EDGE_KEEP_MS: while a
    // message is up ("You got ..." after a new item) the game asks about no player action, and the press that closed
    // it, kept until the player was asked again, jumped as soon as the message was gone
    static uint64_t edge_ms;
    uint64_t kept = a_served ? 0 : a_trig & ~(unfiltered & ~cur);
    if (kept && now - edge_ms > EDGE_KEEP_MS) kept = 0;
    if (edge) edge_ms = now;
    a_trig = (kept | edge) & custom;
    a_served = false;
    a_hold = cur;
    a_prev = cur;
    a_live = live;
    was_live = live;
    if (!live || !climb_polled) {  // (held through a menu closing: not a new press)
        climb_up = climb_after = climb_hold = climb_trig = false;
        climb_prev = true;
    }
    climb_polled = false;
    // (another prompt, or none for a while: Interact has it again)
    if (climb_owns && !climb_up && (now - a_prompt_ms >= PROMPT_GRACE_MS || interact_prompt_up() || conversation_up()))
        climb_owns = false;
    bool talking = false;
    if (live && any_shares_interact()) {
        bool prompt = climb_up || interact_prompt_up(), talk = !prompt && conversation_up();
        if (prompt || talk) {
            // (logging build: when a run of polls with the prompt's button taken starts, and why)
            if (act_log_on() && now - a_prompt_ms >= PROMPT_GRACE_MS) {
                a_suppress_logged = 0;
                LOG("[act] prompt takes Interact's button: %s (alpha %d, label %#x) at t=%.2f s\n",
                    prompt ? "HUD A prompt" : "conversation", interact_prompt_alpha(), act_a_prompt_label(), now / 1000.0);
            }
            a_prompt_ms = now, talking = talk;
        }
    }
    uint64_t go_on = now - a_prompt_ms >= PROMPT_GRACE_MS ? held_now : carried & held_now;
    carried = (go_on >> ACT_SPRINT & 1) && !talking ? go_on : 0;
    held_now = 0;  // (a menu or a cutscene doesn't ask: let go)
    if (act_log_on()) act_log_poll();
    return buttons;
}

// The last time the game asked the Master Cycle Zero's accelerate action (38): it does every frame while Link rides it
static _Atomic uint64_t cycle_asked_ns;
bool act_cycle_live(void) {
    uint64_t t = cycle_asked_ns;
    return t && SDL_GetTicksNS() - t < 250000000ull;
}

static _Atomic uint32_t a_asked_ms[ACT_COUNT];  // when the game last asked about each action
bool act_asked_within(int id, unsigned ms) {
    return id >= 0 && id < ACT_COUNT && a_asked_ms[id] && (uint32_t)SDL_GetTicks() - a_asked_ms[id] < ms;
}

int rt_act_query(int kind, uint64_t pad, uint64_t id, uint64_t lr, uint64_t masks) {
    if (id == 38) cycle_asked_ns = SDL_GetTicksNS();
    if (id < ACT_COUNT) a_asked_ms[id] = (uint32_t)SDL_GetTicks() | 1;
    if (!k_masks && masks) { k_masks = (const uint32_t *)(uintptr_t)masks; act_refresh(); }
    if (id < ACT_COUNT && k_masks && (k_masks[id] != k_masks_190[id]) != ((a_mask_diff >> id & 1) != 0))
        act_refresh();
    bool custom = id < ACT_COUNT && (a_custom >> id & 1);
    if (act_log_on()) act_log_query(kind, pad, (unsigned)id, lr, custom && a_live);
    if (id == 0 && a_live && (climb_up || climb_after)) {  // Interact, while the ledge prompt is on a binding of its own
        if (kind) climb_served = true;
        const int r = kind ? climb_trig : climb_hold;
        if (r && act_log_on()) LOG("[act] the ledge prompt's binding answers (%s)\n", kind ? "pressed" : "held");
        return r;
    }
    if (id >= ACT_COUNT || !a_live || !custom) return -1;
    int r;
    if (kind) {
        a_served = true;
        r = (int)(a_trig >> id & 1);
    } else {
        r = (int)(a_hold >> id & 1);
    }
    if (r && !(a_added >> id & 1) && prompt_takes_button((int)id)) {
        r = 0;  // (the prompt's button answers the prompt)
        if (act_log_on() && !(a_suppress_logged >> id & 1)) {
            a_suppress_logged |= 1ull << id;
            LOG("[act] %s of action %u answered no: Interact's button is the prompt's (%llu ms ago)\n",
                kind ? "pressed" : "held", (unsigned)id, (unsigned long long)(SDL_GetTicks() - a_prompt_ms));
        }
    }
    if (r && act_log_on()) l_true[kind] |= 1ull << id;
    return r;
}

// ---- savagewind.ini: act_key_<id> / act_pad_<id> = <key | button | none>, written only when not the default
static bool act_settings_load(const char *key, const char *val) {
    if (!strcmp(key, "act_schema")) {
        a_schema = atoi(val) >= 2;
        act_refresh();
        return true;
    }
    bool pad2 = !strncmp(key, "act_pad2_", 9), kb2 = !strncmp(key, "act_key2_", 9);
    bool pad = !strncmp(key, "act_pad_", 8), kb = !strncmp(key, "act_key_", 8);
    if (!pad && !kb && !pad2 && !kb2) return false;
    const char *num = key + (pad2 || kb2 ? 9 : 8);
    char *end;
    long id = strtol(num, &end, 10);
    if (end == num || *end || id < 0 || (id >= ACT_COUNT && id != ACT_CLIMB_DOWN)) return true;
    int host = ACT_FOLLOW;
    if (!strcmp(val, "none")) host = ACT_NONE;
    else if (pad || pad2) {
        int h = bind_pad_from_name(val);
        if (h >= 0) host = h;
    } else {
        int sc = (int)SDL_GetScancodeFromName(val);
        for (int m = 0; m < 5; m++)
            if (!strcmp(val, k_mouse[m])) sc = BIND_MOUSE + 1 + m;
        if (sc != SDL_SCANCODE_UNKNOWN) host = sc;
    }
    if (pad2 || kb2) act_set2(pad2 ? BIND_DEV_PAD : BIND_DEV_KEY, (int)id, host);
    else if (host != ACT_FOLLOW) act_set(pad ? BIND_DEV_PAD : BIND_DEV_KEY, (int)id, host);
    return true;
}

static void act_settings_save(FILE *f) {
    // This must precede every raw bind_* line: missing action lines now mean factory defaults, not migration.
    fprintf(f, "act_schema = 2\n");
    for (int i = 0; i < ACT_COUNT; i++) {
        int k = g_act_key[i], p = g_act_pad[i];
        int k2 = g_act_key2[i], p2 = g_act_pad2[i];
        if (k != act_default(BIND_DEV_KEY, i)) fprintf(f, "act_key_%d = %s\n", i, k == ACT_NONE ? "none" : bind_key_label(k));
        if (p != act_default(BIND_DEV_PAD, i) && (p == ACT_NONE || (p >= 0 && p < PADB_HOST_COUNT)))
            fprintf(f, "act_pad_%d = %s\n", i, p == ACT_NONE ? "none" : k_pad_ini[p]);
        if (k2 > 0) fprintf(f, "act_key2_%d = %s\n", i, bind_key_label(k2));
        if (p2 >= 0 && p2 < PADB_HOST_COUNT) fprintf(f, "act_pad2_%d = %s\n", i, k_pad_ini[p2]);
    }
    for (int i = 0; i < 2; i++) {
        const char *n = i ? "2" : "";
        if (climb_key[i] > 0) fprintf(f, "act_key%s_%d = %s\n", n, ACT_CLIMB_DOWN, bind_key_label(climb_key[i]));
        if (climb_pad[i] >= 0 && climb_pad[i] < PADB_HOST_COUNT)
            fprintf(f, "act_pad%s_%d = %s\n", n, ACT_CLIMB_DOWN, k_pad_ini[climb_pad[i]]);
    }
}
