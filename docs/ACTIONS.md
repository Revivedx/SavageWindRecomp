# Per-action bindings

Each game action owns one keyboard/mouse binding and one controller binding, and an optional second one of each
(`act_key2_<id>` / `act_pad2_<id>` in the ini, the **+** in the overlay and in Configuration). Its factory defaults
are copied from its Switch button's original layout using the fixed 1.9.0 mask table below: Jump starts on Space / North, Interact
on E / East, and so on. If either device differs from its factory default, the action reads its own host bindings on
both devices, independent of raw Switch rebinds. With both devices at factory defaults, the game answers through the
Switch layer as before, preserving its Jump button change option and raw Switch injection. Multiple actions may share
an input. Reset restores each action's factory defaults. `ACT_FOLLOW` remains a reset command accepted by `act_set`;
it is no longer stored in `g_act_key` or `g_act_pad`. `ACT_NONE` unbinds an action side.

Movement and camera directions keep their keyboard-only slots and defaults (W S A D / I K J L). Walk, Tilt and all
seven gyro slots accept both devices; their new controller sides default to unbound (`-1`). Walk scales its device's
left stick to 40%. Tilt holds the mouse clutch and enables the existing sensorless controller stick tilt path. Gyro
buttons and keys combine per direction, only while `gyro_keys_live()`; simultaneous opposite directions cancel.
Walk, Tilt, gyro and game action bindings allow shared inputs on both devices. Assigning one never changes another
slot, including raw Switch menu buttons; rebinding a raw slot also leaves these shared bindings intact. Legacy
host slots still swap among themselves on the same device, including the raw Switch buttons (0 to 15). An action on
the page whose Switch input is not a face button (L, R, ZL, ZR, a stick press, the D-pad) answers from its own bindings
once that raw input differs from its defaults: in play the game reads those raw inputs for factory-default actions, so
without this Call horse moved with Magnesis: pull closer and Aim rune with Menu: previous tab. The face buttons need
none of it (in play `act_game_buttons` builds them from the actions on the page); hidden actions, with no row of
their own, go on following the raw input, and press no face button. A face button whose actions
have all moved comes from the ones its prompt stands for, as the game also reads the button itself in places. A cutscene
reads the buttons themselves (Skip is X): there each goes to the button its prompt shows (`act_gameplay_buttons`; the
raw Switch layer with Prompts follow action bindings off). With that setting on, every window that waits for a confirm
(a talk, a shop, a question, an item's window) takes both Interact's button, which its pictures show, and Menu: confirm
(`act_window_confirm`), except one that is that window's cancel; a press from before the window opened doesn't count as
one through the second button. The scope (Place pin is A) follows its prompts with that setting on too
(`act_scope_buttons`), where an action sharing Interact's button leaves the press to the prompt, as in play; with it off
the scope is as the rest of play. The scope is recognized in 1.9.0 only (`ui_scope_up`).

The game's title, pause and map menus still use the raw Switch layer, including legacy raw-button rebinds. The runtime
overlay and launcher keep their fixed navigation shortcuts. The separate UI update can use `bind_input_name`,
and `bind_input_group` ("gyro" or NULL). Raw Switch inputs are named by what they do (`bind_input_name(BIND_A)` is
"Menu: confirm"), never by the button. No slots are hidden by these helpers; the page and overlay simply do not list
left stick press (its function is the action Crouch). Use `bind_pad_slot` for controller availability and `bind_is_default_slot` for defaults, including
`BIND_ACTION + id`; do not test for a stored `ACT_FOLLOW`.

## The Key bindings page

The game's own Options has a **Key bindings** page. Every row is one input: its name on the left, a keyboard/mouse
button in the middle and a controller button on the right, under a column header row (Keyboard/Mouse, Controller).
Both buttons are real native buttons of the game's Options row, not an overlay. Left/right switches the column,
up/down keeps it, and the mouse hovers and clicks each button on its own. Confirming a button waits for the next press:
a key or mouse button binds the keyboard side, a controller button the controller side (Esc cancels, as does waiting 5
seconds). The hovered button is lit; the other one sits under a darker band, so only one looks selected.

The rows are the 27 actions below, then the menu inputs (see "Menu inputs" below), then Move forward/back/left/right and Camera up/down/left/right (keyboard only: the
controller cell reads "Stick" and is greyed), Walk, Tilt and the seven gyro keys (both devices). The F1 overlay's Controls
page shows the same table from the same in-process state; the launcher is a separate process.

The two-button rows hook the game's Options code through one strict optional signature group
(`tools/game_sites.py`, tested by `tools/test_two_button_sites.py`). If any signature does not match exactly, the group is
off and the page falls back to the single-button rows. `SAVAGEWIND_TWO_BUTTON_ROWS=0` turns them off by hand. The layout
numbers live in `runtime/ui/binding_row_layout.h`; the research notes are in `docs/research/`.

## Menu inputs

No raw Switch button is listed on the page or in the overlay. The functions the Switch layer carries beyond the 41
actions are rows of their own, bound to the same raw slots with the same defaults (ini names unchanged):

| Row | Slot | Default (Switch button) | What it does |
|---|---|---|---|
| Pause menu | Plus | Plus | opens the pause menu |
| Map (Sheikah Slate) | Minus | Minus | opens the map |
| Quick menu: runes | D-pad up | D-pad up | hold for the rune quick menu |
| Quick menu: shields | D-pad left | D-pad left | shield quick menu |
| Quick menu: weapons | D-pad right | D-pad right | weapon quick menu |
| Magnesis: pull closer | D-pad down | D-pad down | pulls the object Magnesis holds closer (D-pad up pushes it away) |
| Menu: confirm | A | A | selects in the game's menus |
| Menu: back | B | B | goes back |
| Menu: Hero's Path | X | X | Hero's Path in the map |
| Menu: sort / sensor | Y | Y | sorts the inventory, Sheikah Sensor in the map |
| Menu: previous / next tab | L / R | L / R | switches the menu tab |
| Menu: previous / next tab 2 | ZL / ZR | ZL / ZR | the same, in the menus that use the triggers |
| Menu: inspect / zoom | right stick click | right stick click | inspect an item, zoom the map |

The two sub-tab rows (Menu: previous / next sub-tab: the inventory's categories, the quest log's lists) have nothing
bound by default; the right stick does it. Bound to a button of the four main tab rows, a sub-tab row takes it from
them, and the other way round: the row that loses it is left unbound. The actions of that button (Aim rune on L) keep it.

Next / Previous armor set (`armor_next`, `armor_prev`; #643) are Savage Wind's own and unbound by default. While playing
they put on the next owned series of two pieces or more, in the inventory's order: the same sets as Equip Set
(`runtime/equip_set.c`). Two outfits of one series are a set each when their dyes differ (#1988). A slot the set has no
piece for keeps what Link wears. They do nothing in a menu, in a scene or where the game forbids changing equipment, and
share their button or key with anything, like Walk and Tilt.

Left stick click (Crouch, a menu use) has no function of its own beyond the action, so it is not listed; it keeps its
slot and default. D-pad down's own is Magnesis pulling closer (#967); Call horse and Throw distance, its actions, keep
their own bindings when it moves. Two greyed rows, Esc and F2, are fixed
and cannot be rebound: Esc is Plus in play and B in menus, F2 frees the mouse cursor. F1 opens the Savage Wind overlay
(controller: Back + Start or Home / Guide), unless the game is started with `SAVAGEWIND_OVERLAY=0`; that overlay's
own page lists it greyed too.

## The actions

| Id | Action | Default (Switch button) | Notes |
|---|---|---|---|
| 0 | Interact | A | |
| 41 | Climb down a ledge | none | not one of the game's: Interact's prompt at an edge, on a binding of its own |
| 2 | Jump | X | |
| 3 | Attack | Y | |
| 5 | Shield bash | A | with the shield up |
| 9 | Lower shield | B | |
| 10 | Crouch step | X | crouching, stick forward: a dash forward |
| 11 | Dodge | X | side hop / backflip while locked on |
| 12 | Sprint | B | |
| 13 | Guard / lock on | ZL | |
| 14 | Cancel | B | |
| 15 | Scope | right stick click | the Sheikah Slate's spyglass |
| 17 | Crouch | left stick click | |
| 18 | Bow | ZR | |
| 19 | Paraglider | X | |
| 25 | Dismount | B | |
| 26 | Speed up horse | A | |
| 27 | Pet horse | L | |
| 28 | Throw weapon | R | |
| 31 | Take photo | R | with the Camera rune's view open |
| 32 | (hidden) | R | asked while wall climbing; nothing happens, so it has no row |
| 33 | Aim rune | L | |
| 34 | Activate rune | A | fires Stasis, Magnesis, Cryonis; the bombs ignore it |
| 35 | Call horse | d-pad down | |
| 36 | Water spin attack | Y | swimming with the Zora Helm |
| 37 | Throw distance | d-pad down | toggles how far an item in hand is put down |
| 38 | Cycle accelerate | A | Master Cycle Zero |
| 39 | Cycle brake | B | Master Cycle Zero |
| 40 | Cycle jump | L | Master Cycle Zero |

## savagewind.ini

The schema marker is written before all action and raw-button bindings, followed by factory-default differences:

```
act_schema = 2
act_key_2 = G
act_pad_3 = south
act_pad_9 = none
```

`act_key_<id>` / `act_pad_<id>` take a key or controller button name as `bind_key_*` / `bind_pad_*` do (`none`: no
binding). `<id>` is the game's action number, 0 to 40, or 41 for Climb down a ledge. A missing action/device line starts from its factory default;
when loading a legacy file without `act_schema = 2`, `bind_key_<button>` and `bind_pad_<button>` lines migrate into
bindings for actions reading that button unless an explicit action line exists on that device. Explicit lines win
in either file order. Migration uses the
fixed 1.9.0 table, never the current game table. On the next save, `act_schema = 2` disables that migration for future
loads. This preserves omitted factory-default action values even when raw buttons differ. Resetting actions does not
clear the schema flag. Runtime raw-button edits do not perform migration.

Added controller keys: `bind_pad_walk`, `bind_pad_tilt`, `bind_pad_gyro_up`, `bind_pad_gyro_down`, `bind_pad_gyro_left`,
`bind_pad_gyro_right`, `bind_pad_gyro_turn_left`, `bind_pad_gyro_turn_right`, `bind_pad_gyro_center`. These and existing
raw controller bindings accept `none`. All existing keyboard, action and raw-button ini names remain unchanged.

## How it works

The game asks about an action in exactly two places: `isHold(pad, id)` (is it held) and `isTrig(pad, id)` (was it
pressed this frame). Each looks the action's pad mask up in a table of 41 and tests it against the pad object's held
or pressed word, which the game fills from the Switch-style state the runtime hands it (runtime/hle/input.c).

`tools/patches.py` `_act_query` puts a call in front of both functions (sites `act_hold`, `act_trig`; the mask table
is `act_masks`; all three are found by instruction patterns in `tools/game_sites.py`, an optional group like the
others). `rt_act_query` (runtime/hle/bindings.c) answers customized actions during gameplay. It declines for actions
at factory defaults, in menus, when the window is unfocused or the runtime overlay is open, and for invalid action ids.
An atomic custom-action mask is refreshed after edits, resets and migration; only those actions are scanned and polled.

In play the game's A, B, X and Y are built by `act_game_buttons` from the actions themselves, never from the menu
rows: a bit is pressed only through the own binding of an action still at its factory binding, because only those does
the game answer from the bit. An action with a binding of its own presses nothing there, so moving one action never moves
another: Interact on another button leaves Shield bash, Speed up horse, Activate rune and Cycle accelerate where the
page shows them, and Cancel's button does not lower the shield or dismount. The bit pressed is the one the game tests,
which its Swap jump and cancel exchanges between B and X; the keyboard is never swapped. ZL and ZR are rebuilt from
Guard and Bow once those have bindings of their own, because the game also reads them as buttons (#1103). The
runtime's own features in play (the quick replace selector, sorting) read `act_gameplay_buttons` instead, where A is
Interact's button and B Cancel's or Sprint's.

Some actions follow another one. Lower shield, which puts the weapon away before Link runs, takes Sprint's press when Sprint
has a binding of its own and Lower shield is still at its factory binding on that device (#1468). Bound elsewhere, it
answers from its own binding only. The rule reads the stored binding, so it needs no extra line in savagewind.ini.
Dodge, Crouch step and Paraglider go with Jump, and Water spin attack with Attack, while they are at their factory binding
and that button now belongs to the other of the two: with only Jump and Attack exchanged, one press with the shield up
hopped and attacked (#1970).

Climb down a ledge (41, #1658) is one of Interact's prompts, not an action the game asks about: at an edge Link can
climb down from, the game asks for Interact. Nothing is bound at first, and Interact climbs down as always. Once the
row has a binding on the keyboard or the controller, Interact no longer climbs down on that device, and the row's
binding answers the game's question about Interact while that prompt is on screen, and only then: every other prompt
stays Interact's. The prompt's picture shows the row's binding, also with
Prompts follow action bindings off: Interact's button does nothing there. The prompt is
known by its words, which `runtime/prompt_text.c` reads once from the player's own game files, in the text language; only
a hash of them is kept. When they aren't found there, when another prompt of that slot has the same words, or when a mod
has changed them on screen, the row does nothing and Interact keeps the prompt.

An answered action reads host keys/mouse buttons and controller buttons directly. A device left at its factory default
uses that default host input when the other device is customized. The main thread publishes which actions each side
holds on every key or button event; the game thread freezes that once per controller poll (`act_poll`, in `fill_state`), and "pressed" is the edge between two polls. A press nobody asked about
before the next poll is kept for the next query, so a short tap is not lost.

## Known limits

- Customized actions bypass the game's own **Jump button** option; bind those actions directly. Factory-default
  actions retain the game's option.
- Raw Switch injection (`SAVAGEWIND_INPUT` or a control-endpoint button) reaches factory-default actions through the
  game, but customized actions require host key/controller injection.
- The button icons the game draws follow the Switch layer and the controller family. With Controls > Prompts follow
  action bindings, the face buttons' characters follow the actions in play (`act_prompt_host`): the button every action
  of that character's family answers to (with the game's Swap jump and cancel it draws B for Jump and X for Sprint and
  Cancel), or, when the family is split, the button of the action its prompts mostly name (Interact, Cancel, Jump,
  Attack); Activate rune's while a rune is out, Speed up horse's, Dismount's and Pet horse's on a horse (#1947), Cycle
  accelerate's and Cycle brake's on the Master Cycle Zero (#967). L, R, ZL, ZR and the stick clicks follow theirs too,
  except in a conversation or a cutscene; when the family is split they show Aim rune, Throw weapon, Guard, Bow, Crouch
  and Scope. The other buttons' icons (D-pad, +, -) show their raw inputs.
- The Controls page and the game's Key bindings page show the button an action answers to now (`act_effective`): its
  own binding in gold, grey for its factory binding (where the game's swap puts it) or, for one that follows another, that action's.
- While the HUD's A prompt or a conversation is up, any action answering on Interact's button (a main or second
  binding, either device, or a factory binding the game's swap puts there) is not pressed: the button does what the
  prompt says, as on the Switch where they are different buttons. Sprint is the exception while its button was already
  held when the HUD's prompt appeared: it goes on, with whatever else was held with it, and a new press is
  the prompt's (#733). Not in a conversation.
- The 13 ids the game never asks about (1, 4, 6, 7, 8, 16, 20 to 24, 29, 30) are not on the page. No id above 40 is used:
  all 175 query sites (157 calls and 18 tail branches, in 91 functions) pass a constant from 0 to 40.

## Naming the actions (logging build)

`SAVAGEWIND_ACTLOG=1` prints the queried action ids, callers and host-action answers. Use host input to exercise
these bindings (frame numbers must be after the save has loaded). For example:

```
SAVAGEWIND_ACTLOG=1 SAVAGEWIND_HOST_INPUT="3000:key:Space:60" SAVAGEWIND_EXIT_AT=5000 <the game's executable>
```

`tools/actlog_script.py` emits raw Switch injection for calibrating the game table with factory-default actions.
Use host injection for customized actions.

## Tests

`make test-two-button-rows` runs the Options row hooks, column routing, header geometry and capture engine against
synthetic rows (needs no game files).

`make test-actions` (no game files): the answers to the hold / pressed queries, menus falling back, two actions on one
key, factory-default fallthrough, customization on either device, legacy migration in either order, one-time schema
migration and reload idempotence, shared action/Walk/Tilt/gyro captures on both devices, preserved raw Switch swaps,
reset and ini round trips
(`tools/test_actions.c`), and the generated hook (`tools/test_act_site.py`).
`make test-pc-controls` also checks Walk scaling, shared key/pad Tilt, mouse routing, sensorless dual-stick eligibility,
and all gyro directions with menu/focus/context gates. `tools/test_game_sites.py` covers the site patterns.
