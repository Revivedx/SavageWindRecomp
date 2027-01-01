# Controls

[Back to the README](../README.md)

Any controller SDL knows works, by button position; one with a gyroscope (DualSense, DualShock 4, Switch controllers,
Steam Deck) also aims and tilts by motion.

Controller buttons, sticks and motion only control the game while its window has focus. Switching away releases held
inputs; returning reads the controller's current state. Controls > Allow Controller in background changes this so the
controller keeps working when you switch away; keyboard and mouse still need the window's focus.

Controls > Letters on this controller is for a controller whose letters aren't the ones shown, such as an 8BitDo or a
Flydigi with Xbox letters in its Switch mode, which says it is Nintendo's. Choose Xbox or Nintendo and press the bottom
button: from then on the button names and icons are the ones on the controller, and every button works by its place,
also when the controller sends its A as Nintendo's. It is kept for all controllers of that model (`pad_<vendor>_<product>_letters`
in savagewind.ini). With Automatic, the default, nothing changes. Which button confirms is a separate setting, the next one. The
drawings on the game's Controls page and the places of the HUD's buttons follow at the next start.

Controls > Confirm button says which button confirms, in play, in the game's menus and in Savage Wind's: Right (the
default, as on Nintendo's controllers) or Bottom (as on Xbox and PlayStation ones). The other one of the two goes back, and
the actions on both move with them. It goes by the button's place, so on a controller whose letters aren't the ones shown,
set Letters on this controller first. It takes the place of "Swap A and B", "Swap A and B in game menus", "Xbox menu
confirm/back" and "HUD button layout": an older settings file keeps working as it did, and one whose four settings or
bindings don't say the same shows Custom until you choose Right or Bottom. `button_layout` in savagewind.ini (`auto`,
`nintendo`, `swap_ab`, `xbox`, `swap_xy`, `gamecube`) still draws the HUD's four buttons in other places.

Controls > Pause when the controller disconnects (off by default) opens the game's pause menu when the controller you
are playing with goes away: an empty battery, a pulled cable, or out of range. It waits a second for the controller to
come back, as when it goes from wireless to its cable. In a cutscene or a talk, or with the F1 menu open, it waits for
the end, and play goes on if a controller has connected again by then. It also pauses while the window is in the
background. The system has to notice that the controller is gone: a wireless USB receiver that stays connected as a
controller after the controller has turned off can't be told from one lying still.

Controls > Input source chooses which devices control the game. Automatic (the default) takes them all. Keyboard/Mouse
ignores controllers: buttons, sticks, motion sensors and rumble. Controller ignores the keyboard and the mouse, and the
pointer can leave the window. Controller and mouse ignores only the keyboard; it is what "Disable keyboard in play" did in
earlier versions, and a settings file with that on gets it. With Keyboard/Mouse or Controller, automatic button prompts
stay on that device. Savage Wind's menu (F1, Guide, Back + Start) takes every device whatever is chosen, and the
shortcuts for fullscreen and screenshots go on working.

Controls > Adaptive triggers (off by default): on a DualSense, the trigger that draws the bow gets heavier like a
string while the bow is drawn. It needs Steam Input off for the game: with it on, the game sees an Xbox controller.

Controls > DualSense haptics (off by default): on a DualSense, the game's HD rumble plays on the controller's own
actuators, left and right, with its own frequencies. Over USB the controller must show up as a four-channel sound device
(as Windows and Linux expose over USB). Over Bluetooth a background worker streams 3 kHz HID output report `0x32`
packets directly to that controller, leaving normal SDL rumble active until a write actually succeeds (and falling back
with exponential backoff if another program holds write access). During pre-rendered movies and rumble-less cutscenes
(never in gameplay, dialogue, menus or on the title screen), it also turns the 5.1 soundtrack's LFE and stereo sub-bass
(24–85 Hz, ignoring center-channel dialogue) into directional actuator rumble, yielding automatically whenever the game
sends its own vibration.

Audio / Controls > DualSense speaker (off by default): with a DualSense on a USB cable (and Steam Input off for the game),
handheld cues (Sheikah Slate, Sensor, Korok, Champion ready, heart alert, runes: Remote Bomb, Cryonis) and tactile layers (bow release twang,
raindrops, weapon/shield/paraglider) play through the controller's built-in speaker over the same four-channel USB audio
device, shaped by a 350 Hz high-pass filter. **Layered** keeps tactile cues at full level on the main speakers and gently
ducks handheld cues (-6 dB); **Focused** lowers handheld cues further on the main speakers (-12 dB, Sheikah Sensor -18 dB,
respecting the Shrine sensor volume setting). **DualSense speaker volume** sets its loudness (10–100%, default 50%) in
both Audio and Controls. **Also on main speakers** (0–100%) says how loud the handheld cues stay on the main
speakers. It stands at the mode's own value until you move it: 50% for Layered, 25% for Focused, with the Sheikah Sensor at
12% there. Moved in Focused, the sensor stays in proportion below 25% and comes up to the others by 100%. At 0% only the
controller plays them; a cue the controller isn't playing (the speaker off, paused or not there, or one that began before)
is at full volume on the main speakers. `dualsense_speaker_main = -1` in savagewind.ini is the mode's own. During cutscenes, pre-rendered movies, dialogue, menus and pause, controller speaker playback and
main-speaker ducking turn off automatically while native HD rumble continues untouched. If the system's default playback
device is the DualSense itself (such as 3.5 mm headphones plugged into the controller), speaker routing and main-speaker
ducking turn off automatically so headphone audio is never muted.

With two DualSense on cables, the haptics and the speaker play on the one in use. Only Windows tells which sound device
belongs to which controller: on Linux and macOS, or if two of them have the same name, the first one found is used, and the
log says so.

Controls > DualSense lightbar (off by default): the light of a DualSense or a DualShock 4 shows Link's health: green from
60% up, amber from 30%, red below. It needs Steam Input off for the game.

Keyboard and mouse defaults:

| Action | Key | Action | Key |
|---|---|---|---|
| Move | W A S D | Camera | Mouse (or I J K L) |
| Walk (hold) | C | Crouch | Left Ctrl |
| Jump (X) | Space | Sprint / back (B) | Left Shift |
| Interact / confirm (A) | E | Attack (Y) | Left click |
| Shield / lock on (ZL) | Right click | Bow (ZR) | F |
| Rune (L) | Q | Throw (R) | R |
| Look (right stick press) | Middle click | Weapons / shields / runes / whistle (d-pad) | 1 / 2 / 3 / 4 |
| Inventory (Plus) | Tab | Map (Minus) | M |
| Tilt the controller (hold, motion puzzles) | T + mouse | | |

Every game action has its own key and its own controller button, set on the Key bindings page of the game's Options
(a keyboard/mouse button and a controller button per row; see [ACTIONS.md](ACTIONS.md)). A second key or button for the
same action, such as a back paddle for Sprint, is set with the **+** beside each binding on the Controls page of F1 or of
Savage Wind Configuration; the game's own page shows and sets the first one only. To remove a binding there or bring its
default back, right-click it, or go to it and press Delete or the controller's top face button. Interact and Sprint can share a
button: held, it sprints, also past a chest or an item; pressed with a prompt on screen, it does what the prompt says.
**Climb down a ledge** has a row of its own, with nothing bound at first: Interact climbs down, as in the game. Once you
bind it on the keyboard or the controller, Interact no longer climbs down there, so you can talk or pick things up near
an edge without climbing down by mistake. If a mod changes the words of that prompt, Interact goes on climbing down.
A mod that draws the HUD's buttons with its own pictures keeps them, so that prompt can show Interact's.
Mouse sensitivity (horizontal and vertical), Y inversion and motion sensitivity and inversion are on the Controls page. The game's
button prompts show the keys you bound, or your controller's own buttons (Controls > Button icons: Automatic follows
the device you use). The mouse turns the camera directly, as in a PC game: 0.022° per count at 100% sensitivity (as
Quake and Source count it), on both axes (the vertical one scaled by Controls > Mouse vertical sensitivity), with no
acceleration or top speed, the same at any frame rate. The bow's and the scope's own slower speeds stay, and so do the
game's camera speed setting and its camera axis inversion options. F2 frees the cursor (Esc, with Controls > PC mouse
pointer off), a click in the window takes it back. F10 cycles the performance overlay (off, FPS, full). Full also shows Link's XYZ coordinates from the game's
position copy, in game units, with one decimal place. The line is hidden on the title screen, while loading,
during movies and scripted events (cutscenes, talks, item pickups), or when the position is unavailable.
