// Control remapping editor (runtime/input_bind.h), shared by the in-game menu's Controls tab (menu.mm) and the start
// screen's Controls page (launcher.mm). First a table of the game's own actions (Jump, Attack...), each with a
// controller button and a key of its own: two actions can share one, and an action keeps the button of its Switch
// input until it is given a binding. Below it the inputs no action covers (sticks, camera, motion, menus), and, folded,
// the Switch buttons the actions follow. Select a binding, then press the new button / key (Esc or 5 s without a
// press cancels; a Switch input's button already in use swaps over). Drawn in whichever ImGui context is current.
#include <SDL3/SDL.h>
#include <stdio.h>
#include <string.h>

#include "i18n.h"
#include "imgui.h"
#include "ui_theme.h"

extern "C" {
#include "../input_bind.h"
#include "../nvn/glyphs.h"
#include "../settings.h"
}
extern "C" bool control_enabled(void);  // runtime/control.c: is the test endpoint on (SAVAGEWIND_CONTROL)?

// A binding's button. The menu under it (Unbind, Use default) opens with a right click, and without a mouse with Delete
// or the controller's top face button. ImGui presses the button too with that one: such a press doesn't count.
static bool binding_button(const char *lbl, ImVec2 size) {
    const bool pressed = ImGui::Button(lbl, size), top = ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp, false);
    if (ImGui::IsItemFocused() && !bind_capture_active(NULL, NULL, NULL) &&
        (top || ImGui::IsKeyPressed(ImGuiKey_Delete, false))) ImGui::OpenPopup(ImGui::GetItemID());
    return pressed && !top;
}

// (### in their labels: the button is the same one whatever it says, so the cursor stays on it when its binding changes)
static void cell(int dev, int slot, int fam, int cap_dev, int cap_slot, int ms_left) {
    char lbl[96], lbl2[96];
    const bool cap_alt = bind_capture_is_alt();
    const bool waiting = cap_dev == dev && cap_slot == slot && !cap_alt;
    const bool waiting2 = cap_dev == dev && cap_slot == slot && cap_alt;
    if (waiting) snprintf(lbl, sizeof lbl, "%s  %d###%d_%d", tr(dev == BIND_DEV_PAD ? "Press a button..." : "Press a key..."),
                          (ms_left + 999) / 1000, dev, slot);
    else snprintf(lbl, sizeof lbl, "%s###%d_%d", tr(dev == BIND_DEV_PAD ? bind_pad_label(bind_host(dev, slot, false), fam) :
                                                    bind_key_label(bind_host(dev, slot, false))), dev, slot);
    // changed from the default: gold text; the same button / key on two inputs (a hand-edited savagewind.ini): red
    const int16_t *t = dev == BIND_DEV_PAD ? g_bind_pad : g_bind_key;
    int pushed = 0;
    bool dup = false;
    for (int i = 0; i < BIND_KEY_COUNT; i++)
        dup |= i != slot && !bind_slot_shares(i) && !bind_slot_shares(slot) &&
               (dev == BIND_DEV_KEY ? bind_key_same_context(i, slot) : bind_pad_slot(i)) && t[i] == t[slot] &&
               t[slot] > (dev == BIND_DEV_PAD ? -1 : 0);
    if (waiting) { ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.42f, 0.12f, 1)); pushed++; }
    else if (dup) { ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.16f, 0.12f, 1)); pushed++; }
    if (!bind_is_default_slot(dev, slot)) { ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.82f, 0.38f, 1)); pushed++; }
    float avail = ImGui::GetContentRegionAvail().x;
    float gap = ImGui::GetStyle().ItemSpacing.x;
    float w2 = avail * 0.34f;
    float w1 = avail - w2 - gap;
    if (w1 < 1) w1 = avail * 0.6f;
    if (binding_button(lbl, ImVec2(w1, 0))) {
        if (waiting) bind_capture_cancel();
        else bind_capture_begin(dev, slot);
    }
    ImGui::PopStyleColor(pushed);
    if (ImGui::BeginPopupContextItem()) {  // (#1492: only the action rows had one)
        const int h = bind_host(dev, slot, false);
        if (ImGui::MenuItem(tr("Use default"), NULL, false, !bind_is_default_slot(dev, slot))) { bind_set1(dev, slot, BIND_HOST_DEFAULT); settings_save(); }
        if (ImGui::MenuItem(tr("Unbind"), NULL, false, dev == BIND_DEV_PAD ? h >= 0 : h > 0)) { bind_set1(dev, slot, dev == BIND_DEV_PAD ? -1 : 0); settings_save(); }
        ImGui::EndPopup();
    }
    if (waiting && !ImGui::IsItemVisible()) ImGui::SetScrollHereY(0.5f);  // (a capture started by a test hook)
    ImGui::SameLine();
    int h2 = dev == BIND_DEV_PAD ? g_bind_pad2[slot] : g_bind_key2[slot];
    bool has2 = dev == BIND_DEV_PAD ? (h2 >= 0) : (h2 > 0);
    if (waiting2) snprintf(lbl2, sizeof lbl2, "... %d###2_%d_%d", (ms_left + 999) / 1000, dev, slot);
    else if (has2) snprintf(lbl2, sizeof lbl2, "%s###2_%d_%d", tr(dev == BIND_DEV_PAD ? bind_pad_label(h2, fam) : bind_key_label(h2)), dev, slot);
    else snprintf(lbl2, sizeof lbl2, "+###2_%d_%d", dev, slot);
    int p2 = 0;
    if (waiting2) { ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.42f, 0.12f, 1)); p2++; }
    if (has2) { ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.82f, 0.38f, 1)); p2++; }
    else if (!waiting2) { ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled)); p2++; }
    if (binding_button(lbl2, ImVec2(-FLT_MIN, 0))) {
        if (waiting2) bind_capture_cancel();
        else bind_capture_begin_alt(dev, slot, true);
    }
    ImGui::PopStyleColor(p2);
    if (ImGui::BeginPopupContextItem()) {
        if (ImGui::MenuItem(tr("Unbind"), NULL, false, has2)) { bind_set2(dev, slot, dev == BIND_DEV_PAD ? -1 : 0); settings_save(); }
        ImGui::EndPopup();
    }
}

// ---- what a binding says: a Switch input, or an action (slot BIND_ACTION + id)
static void action_name(int id, char *out, size_t n) {
    if (act_name(id)) snprintf(out, n, "%s", tr(act_name(id)));
    else snprintf(out, n, tr("Action %d"), id);
}
static void slot_name(int slot, char *out, size_t n) {
    if (bind_slot_is_action(slot)) action_name(slot - BIND_ACTION, out, n);
    else snprintf(out, n, "%s", tr(bind_input_name(slot)));
}
static const char *host_name(int dev, int host, int fam) {
    return tr(dev == BIND_DEV_PAD ? bind_pad_label(host, fam) : bind_key_label(host));
}
// what the slot is bound to now
static const char *slot_binding(int dev, int slot, int fam) {
    if (!bind_slot_is_action(slot)) return host_name(dev, bind_host(dev, slot, false), fam);
    const int h = act_effective(dev, slot - BIND_ACTION, NULL);  // (where it acts: the game's jump swap, a follow)
    return h == ACT_NONE ? tr("Unbound") : host_name(dev, h, fam);
}

// An action's cell: the button it answers to now (act_effective), in gold when that is a binding of its own, grey when
// it is its factory binding (where the game's Swap jump and cancel puts it) or that of an action it follows (bindings.c).
// Its menu (binding_button): back to the factory binding, or nothing.
static void action_cell(int dev, int id, int fam, int cap_dev, int cap_slot, int ms_left) {
    const int slot = BIND_ACTION + id;
    int how;
    act_effective(dev, id, &how);
    const bool own = how == 0;
    const int host2 = act_bound(dev, id, true);
    const bool cap_alt = bind_capture_is_alt();
    const bool waiting = cap_dev == dev && cap_slot == slot && !cap_alt;
    const bool waiting2 = cap_dev == dev && cap_slot == slot && cap_alt;
    char lbl[96], lbl2[96];
    if (waiting) snprintf(lbl, sizeof lbl, "%s  %d###a%d_%d", tr(dev == BIND_DEV_PAD ? "Press a button..." : "Press a key..."),
                          (ms_left + 999) / 1000, dev, id);
    else snprintf(lbl, sizeof lbl, "%s###a%d_%d", slot_binding(dev, slot, fam), dev, id);
    int pushed = 0;
    if (waiting) { ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.42f, 0.12f, 1)); pushed++; }
    if (own) { ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.82f, 0.38f, 1)); pushed++; }
    else if (!waiting) { ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled)); pushed++; }
    float avail = ImGui::GetContentRegionAvail().x;
    float gap = ImGui::GetStyle().ItemSpacing.x;
    float w2 = avail * 0.34f;
    float w1 = avail - w2 - gap;
    if (w1 < 1) w1 = avail * 0.6f;
    if (binding_button(lbl, ImVec2(w1, 0))) {
        if (waiting) bind_capture_cancel();
        else bind_capture_begin(dev, slot);
    }
    ImGui::PopStyleColor(pushed);
    if (ImGui::BeginPopupContextItem()) {
        if (ImGui::MenuItem(tr("Use default"), NULL, false, own)) { act_set(dev, id, ACT_FOLLOW); settings_save(); }
        if (ImGui::MenuItem(tr("Unbind"), NULL, false, act_bound(dev, id, false) != ACT_NONE)) {
            act_set(dev, id, ACT_NONE);
            settings_save();
        }
        ImGui::EndPopup();
    }
    if (waiting && !ImGui::IsItemVisible()) ImGui::SetScrollHereY(0.5f);
    ImGui::SameLine();
    bool has2 = host2 >= 0;
    if (waiting2) snprintf(lbl2, sizeof lbl2, "... %d###a2_%d_%d", (ms_left + 999) / 1000, dev, id);
    else if (has2) snprintf(lbl2, sizeof lbl2, "%s###a2_%d_%d", host_name(dev, host2, fam), dev, id);
    else snprintf(lbl2, sizeof lbl2, "+###a2_%d_%d", dev, id);
    int p2 = 0;
    if (waiting2) { ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.42f, 0.12f, 1)); p2++; }
    if (has2) { ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.82f, 0.38f, 1)); p2++; }
    else if (!waiting2) { ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled)); p2++; }
    if (binding_button(lbl2, ImVec2(-FLT_MIN, 0))) {
        if (waiting2) bind_capture_cancel();
        else bind_capture_begin_alt(dev, slot, true);
    }
    ImGui::PopStyleColor(p2);
    if (ImGui::BeginPopupContextItem()) {
        if (ImGui::MenuItem(tr("Unbind"), NULL, false, has2)) { act_set2(dev, id, ACT_NONE); settings_save(); }
        ImGui::EndPopup();
    }
}

// A table's header row, which the controller's cursor skips: its cells do nothing, and Down stopped on "Action" on the
// left before it went on to the bindings on the right
static void headers_row(void) {
    ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
    ImGui::TableHeadersRow();
    ImGui::PopItemFlag();
}

// The table of actions: every one the game asks about (the ones no code in the game reaches are left out)
static void action_table(const char *id, int fam, int cd, int cs, int ms) {
    if (!ImGui::BeginTable(id, 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX)) return;
    ImGui::TableSetupColumn(tr("Action"), ImGuiTableColumnFlags_WidthStretch, 1.0f);
    ImGui::TableSetupColumn(tr("Controller"), ImGuiTableColumnFlags_WidthStretch, 1.3f);
    ImGui::TableSetupColumn(tr("Keyboard"), ImGuiTableColumnFlags_WidthStretch, 1.3f);
    headers_row();
    for (int row = 0; row <= ACT_COUNT; row++) {
        const int a = act_row(row);
        if (act_hidden(a)) continue;
        char name[64];
        action_name(a, name, sizeof name);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(name);
        if (a == ACT_CLIMB_DOWN) {
            ImGui::PushTextWrapPos(0);
            ImGui::TextDisabled("%s", tr("Once bound, Interact no longer climbs down on that device."));
            ImGui::PopTextWrapPos();
        }
        ImGui::TableNextColumn();
        action_cell(BIND_DEV_PAD, a, fam, cd, cs, ms);
        ImGui::TableNextColumn();
        action_cell(BIND_DEV_KEY, a, fam, cd, cs, ms);
    }
    ImGui::EndTable();
}

enum { FIXED_ESC = -1, FIXED_F2 = -2, FIXED_F1 = -3 };  // (rows of switch_table that are not a slot)

// Rows of Switch inputs: the controller button and the key bound to each
static void switch_table(const char *id, const int *order, int rows, int fam, int cd, int cs, int ms) {
    if (!ImGui::BeginTable(id, 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX)) return;
    ImGui::TableSetupColumn(tr("Action"), ImGuiTableColumnFlags_WidthStretch, 1.0f);
    ImGui::TableSetupColumn(tr("Controller"), ImGuiTableColumnFlags_WidthStretch, 1.3f);
    ImGui::TableSetupColumn(tr("Keyboard"), ImGuiTableColumnFlags_WidthStretch, 1.3f);
    headers_row();
    for (int row = 0; row < rows; row++) {
        const int slot = order[row];
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        if (slot == FIXED_ESC || slot == FIXED_F2 || slot == FIXED_F1) {  // hard-wired: shown, never changed
            ImGui::TextUnformatted(tr(slot == FIXED_ESC ? "Pause menu / back" : slot == FIXED_F2 ? "Free mouse cursor" :
                                                                                                    "Savage Wind menu"));
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", slot == FIXED_F1 ? (g_settings.guide_menu_button ? tr(bind_pad_label(5 /* guide */, fam))
                                                                                       : tr("Back + Start"))
                                                       : "-");
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", tr(bind_key_label(slot == FIXED_ESC ? SDL_SCANCODE_ESCAPE :
                                                        slot == FIXED_F2 ? SDL_SCANCODE_F2 : SDL_SCANCODE_F1)));
            continue;
        }
        ImGui::TextUnformatted(tr(bind_input_name(slot)));
        if (slot == BIND_L || slot == BIND_MENU_SUBTAB_PREV) {  // (once, on the first row of each kind)
            ImGui::PushTextWrapPos(0);
            ImGui::TextDisabled("%s", tr(bind_tab_help(slot)));
            ImGui::PopTextWrapPos();
        }
        ImGui::TableNextColumn();
        if (bind_pad_slot(slot)) cell(BIND_DEV_PAD, slot, fam, cd, cs, ms);
        else ImGui::TextDisabled("%s", tr(slot == BIND_WALK ? "Tilt the stick" : slot == BIND_TILT ? "Motion sensors" :
                                          bind_key_gyro(slot) ? "Motion sensors" : slot < BIND_RS_UP ? "Left stick" : "Right stick"));
        ImGui::TableNextColumn();
        cell(BIND_DEV_KEY, slot, fam, cd, cs, ms);
    }
    ImGui::EndTable();
}

// ---- the Simple mode: whole buttons, each with everything it does (bind_move_whole)
// The actions on a Switch input ("Jump, Dodge, Paraglider"), or what it does in the menus; first: the first one only
static void whole_name(int slot, bool first, char *out, size_t n) {
    size_t at = 0;
    out[0] = 0;
    for (int id = 0; id < ACT_COUNT && at < n; id++) {
        if (act_hidden(id) || act_switch_button(id) != slot) continue;
        char name[64];
        action_name(id, name, sizeof name);
        at += (size_t)snprintf(out + at, n - at, "%s%s", at ? ", " : "", name);
        if (first) return;
    }
    if (!out[0]) slot_name(slot, out, n);
}
static void whole_cell(int dev, int slot, int fam, int cap_dev, int cap_slot, int ms_left) {
    char lbl[96];
    const bool waiting = cap_dev == dev && cap_slot == slot;
    const int host = dev == BIND_DEV_PAD ? g_bind_pad[slot] : g_bind_key[slot];
    if (waiting) snprintf(lbl, sizeof lbl, "%s  %d###w%d_%d", tr(dev == BIND_DEV_PAD ? "Press a button..." : "Press a key..."),
                          (ms_left + 999) / 1000, dev, slot);
    else snprintf(lbl, sizeof lbl, "%s###w%d_%d", host_name(dev, host, fam), dev, slot);
    int pushed = 0;
    if (waiting) { ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.42f, 0.12f, 1)); pushed++; }
    if (!bind_is_default_slot(dev, slot)) { ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.82f, 0.38f, 1)); pushed++; }
    if (binding_button(lbl, ImVec2(-FLT_MIN, 0))) {
        if (waiting) bind_capture_cancel();
        else bind_capture_begin_whole(dev, slot);
    }
    ImGui::PopStyleColor(pushed);
    if (ImGui::BeginPopupContextItem()) {
        if (ImGui::MenuItem(tr("Use default"), NULL, false, !bind_is_default_slot(dev, slot))) {
            bind_capture_cancel();
            bind_move_whole(dev, slot, BIND_HOST_DEFAULT);
            settings_save();
        }
        ImGui::EndPopup();
    }
}
static void whole_table(const char *id, const int *order, int rows, int fam, int cd, int cs, int ms) {
    if (!ImGui::BeginTable(id, 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX)) return;
    ImGui::TableSetupColumn(tr("Action"), ImGuiTableColumnFlags_WidthStretch, 2.0f);
    ImGui::TableSetupColumn(tr("Controller"), ImGuiTableColumnFlags_WidthStretch, 1.0f);
    ImGui::TableSetupColumn(tr("Keyboard"), ImGuiTableColumnFlags_WidthStretch, 1.0f);
    headers_row();
    for (int row = 0; row < rows; row++) {
        const int slot = order[row];
        char name[400];
        whole_name(slot, false, name, sizeof name);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextWrapped("%s", name);
        if (strcmp(name, tr(bind_input_name(slot))) && slot != BIND_LSTICK)  // (and in the menus)
            ImGui::TextDisabled("%s", tr(bind_input_name(slot)));
        ImGui::TableNextColumn();
        whole_cell(BIND_DEV_PAD, slot, fam, cd, cs, ms);
        ImGui::TableNextColumn();
        whole_cell(BIND_DEV_KEY, slot, fam, cd, cs, ms);
    }
    ImGui::EndTable();
}

// The letters printed on the controller in use, which one in Switch mode may not say truly (#807)
static void letters_row(int vendor, int product) {
    if (!vendor && !product) return;  // (nothing to know it by the next time)
    static const char *const names[PAD_LETTERS_COUNT] = {"Automatic", "Nintendo", "Xbox"};
    int ms = 0;
    const int asking = bind_pad_letters_asking(&ms);
    const int now = asking ? asking : bind_pad_letters(vendor, product);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(tr("Letters on this controller"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 11);
    if (ImGui::BeginCombo("##letters", tr(names[now]))) {
        for (int i = 0; i < PAD_LETTERS_COUNT; i++)
            if (ImGui::Selectable(tr(names[i]), i == now)) bind_capture_cancel(), bind_pad_letters_choose(vendor, product, i);
        ImGui::EndCombo();
    }
    ImGui::PushTextWrapPos(0);
    if (asking) ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(UI_ACCENT_LIGHT), "%s  %d", tr("Press the bottom button."), (ms + 999) / 1000);
    else ImGui::TextDisabled("%s", tr("For a controller whose letters aren't the ones shown here, like an Xbox one in Switch mode. For all controllers of this model."));
    ImGui::PopTextWrapPos();
}

extern "C" void controls_bindings_draw(float scale) {
    (void)scale;
    int fam = glyphs_pad_family();
    static const char *const fam_name[] = {"Nintendo", "Xbox", "PlayStation", "Steam Deck"};
    const SDL_JoystickID pad = bind_pad_current();
    const int n = pad ? 1 : 0;
    const char *pad_name = pad ? SDL_GetGamepadNameForID(pad) : NULL;
    char line[600];  // (Thai: three bytes a letter)
    if (n > 0) snprintf(line, sizeof line, tr("Controller: %s  (%s button names)"), pad_name ? pad_name : tr("connected"), fam_name[fam % 4]);
    else snprintf(line, sizeof line, tr("No controller connected  (%s button names shown)"), fam_name[fam % 4]);
    ImGui::TextUnformatted(line);
    if (pad) letters_row(SDL_GetGamepadVendorForID(pad), SDL_GetGamepadProductForID(pad));
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("%s", tr("Select a binding, then press the new button or key. Esc (or 5 seconds) cancels. A button "
                                 "that's already in use swaps with the old one."));
    char keys[96];
    if (n > 0) snprintf(keys, sizeof keys, "%s / %s", bind_key_label(SDL_SCANCODE_DELETE), tr(bind_pad_label(SDL_GAMEPAD_BUTTON_NORTH, fam)));
    else snprintf(keys, sizeof keys, "%s", bind_key_label(SDL_SCANCODE_DELETE));
    snprintf(line, sizeof line, tr("Right-click a binding, or press %s on it, to remove it or bring the default back."), keys);
    ImGui::TextDisabled("%s", line);
    ImGui::PopTextWrapPos();

    int cd, cs, ms;
    bind_capture_active(&cd, &cs, &ms);
    const bool follow = bind_actions_follow();
    static int mode = -1;  // 0 whole buttons, 1 every action on its own
    if (mode < 0) mode = follow ? 0 : 1;
    // a finished capture: say what happened, keep savagewind.ini current
    static int seen_serial = -1;
    static char msg[400];
    int rdev, rslot, rother, serial;
    int kind = bind_last_result(&rdev, &rslot, &rother, &serial);
    if (seen_serial < 0) seen_serial = serial;
    if (serial != seen_serial) {
        seen_serial = serial;
        const char *now = rslot < 0 ? "" : slot_binding(rdev, rslot, fam);
        char name[64] = "", other[64] = "";
        if (rslot >= 0) mode == 0 && !bind_slot_is_action(rslot) ? whole_name(rslot, true, name, sizeof name) : slot_name(rslot, name, sizeof name);
        if (rother >= 0) mode == 0 && !bind_slot_is_action(rother) ? whole_name(rother, true, other, sizeof other) : slot_name(rother, other, sizeof other);
        if (kind == 5)
            snprintf(msg, sizeof msg, "%s", tr(rdev == BIND_DEV_PAD ? "Controller bindings reset to the defaults."
                                                                     : "Keyboard bindings reset to the defaults."));
        else if (kind == 1) snprintf(msg, sizeof msg, tr("%s is now %s."), name, now);
        else if (kind == 2)
            snprintf(msg, sizeof msg, tr("%s is now %s; %s moved to %s (swapped)."), name, now, other,
                     slot_binding(rdev, rother, fam));
        else if (kind == 8) snprintf(msg, sizeof msg, tr("%s is now %s; %s is now unbound."), name, now, other);
        else if (kind == 3) snprintf(msg, sizeof msg, tr("Cancelled: %s unchanged."), name);
        else if (kind == 4) snprintf(msg, sizeof msg, tr("Nothing pressed: %s unchanged."), name);
        else if (kind == 6 || kind == 9) msg[0] = 0;  // (Confirm button's row shows it; the page's first line and every button name)
        else if (kind == 7) snprintf(msg, sizeof msg, "%s", tr("Keyboard bindings cleared."));
        if (kind == 1 || kind == 2 || kind >= 5) settings_save();
    }
    if (msg[0]) ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(UI_ACCENT_LIGHT), "%s", msg);

    bool all_default = true;
    for (int a = 0; a <= ACT_CLIMB_DOWN; a++) all_default &= act_is_default(a);

    ImGui::Spacing();
    for (int m = 0; m < 2; m++) {
        if (m) ImGui::SameLine();
        bool active = mode == m;
        if (active) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(UI_ACCENT));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(UI_ACCENT_HOT));
        }
        if (ImGui::Button(tr(m == 0 ? "Simple (Buttons)" : "Advanced (All actions)"))) {
            if (mode != m) bind_capture_cancel();
            mode = m;
        }
        if (active) ImGui::PopStyleColor(2);
    }

    if (mode == 0) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextDisabled("%s", tr("Remap whole controller buttons at once. Every game action on a button moves with it."));
        ImGui::PopTextWrapPos();
        if (!follow) {
            ImGui::PushTextWrapPos(0);
            ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(UI_ACCENT_LIGHT), "%s",
                               tr("Some individual actions have custom overrides and will not follow button swaps until cleared."));
            ImGui::PopTextWrapPos();
            if (ImGui::Button(tr("Clear per-action overrides"))) { bind_capture_cancel(); bind_actions_follow_now(); settings_save(); }
        }
        ImGui::SeparatorText(tr("Face buttons"));
        static const int face[] = {BIND_A, BIND_B, BIND_X, BIND_Y};
        whole_table("##binds_simple_face", face, (int)(sizeof face / sizeof *face), fam, cd, cs, ms);
        ImGui::SeparatorText(tr("Shoulders and triggers"));
        static const int shoulders[] = {BIND_L, BIND_R, BIND_ZL, BIND_ZR};
        whole_table("##binds_simple_shoulders", shoulders, (int)(sizeof shoulders / sizeof *shoulders), fam, cd, cs, ms);
        ImGui::SeparatorText(tr("D-pad, sticks and menu"));
        static const int nav[] = {BIND_UP, BIND_DOWN, BIND_LEFT, BIND_RIGHT, BIND_LSTICK, BIND_RSTICK, BIND_PLUS, BIND_MINUS};
        whole_table("##binds_simple_nav", nav, (int)(sizeof nav / sizeof *nav), fam, cd, cs, ms);
        ImGui::SeparatorText(tr("Menus"));  // (not a whole button of the controller: a shortcut of Savage Wind's, here too)
        static const int own[] = {BIND_MAP_PLACES, BIND_ARMOR_NEXT, BIND_ARMOR_PREV};
        switch_table("##binds_simple_menus", own, (int)(sizeof own / sizeof *own), fam, cd, cs, ms);
    } else {
        // the page: the game's actions first (they follow the Switch inputs below until given a binding of their own)
        action_table("##actions", fam, cd, cs, ms);
        ImGui::BeginDisabled(all_default);
        if (ImGui::Button(tr("Reset actions to defaults"))) { bind_capture_cancel(); act_reset(); settings_save(); }
        ImGui::EndDisabled();

        // what no action covers: the game's menus and quick menus, then movement, camera and motion. Raw Switch buttons are
        // never listed by their name, only by what they do.
        ImGui::SeparatorText(tr("Menus"));
        static const int menus[] = {BIND_PLUS, BIND_MINUS, BIND_UP, BIND_LEFT, BIND_RIGHT, BIND_DOWN, BIND_A, BIND_B, BIND_X,
                                    BIND_Y, BIND_L, BIND_R, BIND_ZL, BIND_ZR, BIND_RSTICK, BIND_MENU_SUBTAB_PREV,
                                    BIND_MENU_SUBTAB_NEXT, BIND_DURABILITY, BIND_MAP_PLACES, BIND_ARMOR_NEXT, BIND_ARMOR_PREV,
                                    BIND_CONSOLE, FIXED_ESC, FIXED_F2, FIXED_F1};
        switch_table("##binds_menus", menus, (int)(sizeof menus / sizeof *menus), fam, cd, cs, ms);
        ImGui::SeparatorText(tr("Movement, camera and motion"));
        static const int other[] = {BIND_LS_UP, BIND_LS_DOWN, BIND_LS_LEFT, BIND_LS_RIGHT, BIND_RS_UP, BIND_RS_DOWN,
                                    BIND_RS_LEFT, BIND_RS_RIGHT, BIND_WALK, BIND_TILT, BIND_GYRO_UP, BIND_GYRO_DOWN,
                                    BIND_GYRO_LEFT, BIND_GYRO_RIGHT, BIND_GYRO_TURN_LEFT, BIND_GYRO_TURN_RIGHT,
                                    BIND_GYRO_CENTER, BIND_FLY};
        const int other_rows = (int)(sizeof other / sizeof *other) - (control_enabled() ? 0 : 1);  // (the fly row: test builds only)
        switch_table("##binds_other", other, other_rows, fam, cd, cs, ms);
    }

    ImGui::Spacing();
    ImGui::BeginDisabled(bind_is_default(BIND_DEV_PAD));
    if (ImGui::Button(tr("Reset controller to defaults"))) { bind_capture_cancel(); bind_reset(BIND_DEV_PAD); }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(bind_is_default(BIND_DEV_KEY));
    if (ImGui::Button(tr("Reset keyboard to defaults"))) { bind_capture_cancel(); bind_reset(BIND_DEV_KEY); }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(bind_keyboard_cleared());
    if (ImGui::Button(tr("Clear keyboard bindings"))) { bind_capture_cancel(); bind_clear_keyboard(); }
    ImGui::EndDisabled();
    // in game: the HUD's diamond was laid out when the game started (runtime/services/fs.c) and moves at the next one
    if (glyphs_hud_positions_stale())
        ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(UI_ACCENT_LIGHT), "%s", tr("Restart the game to update the HUD buttons."));

    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("%s", tr("Bindings apply to the game only. Esc and F1 always open the in-game menu, and so do the "
                                 "controller's Back + Start held together or its Home / Guide button, so this page can't "
                                 "be locked out. The game's button icons follow the controller bindings."));
    ImGui::PopTextWrapPos();
}
