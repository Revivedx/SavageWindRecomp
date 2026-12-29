// Video > Automatic (benchmark): the button, and its result - before and after, what stayed the player's, Undo. What it
// measures is in runtime/benchmark.c (BENCH_MODE_CHOOSE), what it decides in auto_quality.h and auto_quality_plan.h.
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <string>

#include "imgui.h"
#include "i18n.h"
#include "option_rows.h"
#include "auto_quality_ui.h"

extern "C" {
#include "../auto_quality_plan.h"
#include "../benchmark.h"
#include "../control.h"
#include "../framepace.h"
#include "../settings.h"
bool game_options_value(const char *title, char *out, size_t size);  // game_options.mm
extern const char *const g_auto_quality_names[5];
const char *const g_auto_quality_names[5] = {"Potato", "Original + Dynamic", "Original", "High", "Savage"};
}
void menu_notice_show(const char *text, unsigned ms);  // menu.mm

static std::string g_before[AQF_COUNT];  // the rows' values before the run
static bool g_noted;
static int g_answered;                   // the last result kept or undone (BenchChoice.serial)

static void note_values(std::string *to) {
    char v[128];
    for (int f = 0; f < AQF_COUNT; f++) to[f] = game_options_value(g_auto_quality_titles[f], v, sizeof v) ? v : "";
}

void auto_quality_frame(void) {
    if (!bench_active()) { g_noted = false; return; }
    if (g_noted) return;
    static BenchSnapshot s;
    bench_snapshot(&s);
    g_noted = true;  // (on the way to the first place: no level is set before it has been measured)
    if (s.cfg.mode == BENCH_MODE_CHOOSE) note_values(g_before);
}

const char *auto_quality_row_name(void) {
    int l = auto_quality_shown();
    if (l < 0) return "Custom";
    static char s[96];
    snprintf(s, sizeof s, tr("%s (automatic)"), tr(g_auto_quality_names[l]));
    return s;
}

static void line(const char *text, bool dim = false) {
    ImGui::Indent(opt_label_margin());
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(dim ? ImGuiCol_TextDisabled : ImGuiCol_Text));
    ImGui::TextWrapped("%s", text);
    ImGui::PopStyleColor();
    ImGui::Unindent(opt_label_margin());
}

static bool start(bool all) {  // true: under way, close the menu (over the pause menu it stays, to say what it waits for)
    const BenchConfig cfg = {BENCH_MODE_CHOOSE, 0, 6, 5, true, false, true, true, all};
    return bench_start(&cfg) && !framepace_menu_ui();
}

static bool result(const BenchChoice &c) {
    char s[256];
    if (!c.ok) {
        line(tr("Nothing was changed: the measurement was cancelled, or it can't be done here. Try again in the open world."));
        if (opt_action_button(tr("Close"), "", "", OPT_BUTTON_SECONDARY)) g_answered = c.serial;
        return false;
    }
    if (c.changed) snprintf(s, sizeof s, tr("Quality set to %s for this PC."), tr(g_auto_quality_names[c.after]));
    else snprintf(s, sizeof s, tr("Your settings already suit this PC (%s)."), tr(g_auto_quality_names[c.after]));
    line(s);

    // (above the table: Potato's is longer than the page)
    if (opt_action_button(tr(c.changed ? "Keep" : "Close"), "", "", OPT_BUTTON_PRIMARY)) {
        g_answered = c.serial, settings_save();
        if (c.changed) menu_notice_show(s, 5000);
    }
    if (c.changed && opt_action_button(tr("Undo"), "", tr("Puts back the settings as they were before."), OPT_BUTTON_SECONDARY)) {
        auto_quality_undo();
        g_answered = c.serial, settings_save();
    }

    const ImGuiTableFlags tf = ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp;
    ImGui::Indent(opt_label_margin());
    if (ImGui::BeginTable("##aq", 3, tf, ImVec2(ImGui::GetContentRegionAvail().x - opt_label_margin(), 0))) {
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch, 1.6f);
        ImGui::TableSetupColumn(tr("Before"));
        ImGui::TableSetupColumn(tr("Now"));
        ImGui::TableHeadersRow();
        auto row = [](const char *name, const char *a, const char *b) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn(); ImGui::TextUnformatted(name);
            ImGui::TableNextColumn(); ImGui::TextUnformatted(a);
            ImGui::TableNextColumn(); ImGui::TextUnformatted(b);
        };
        for (int i = 0; i < c.places; i++) {
            char a[24] = "-", b[24] = "-";
            if (c.fps_before[i] >= 1) snprintf(a, sizeof a, "%.0f", c.fps_before[i]);
            if (c.fps_after[i] >= 1) snprintf(b, sizeof b, "%.0f", c.fps_after[i]);
            row((std::string(tr(c.place[i])) + ", " + tr("FPS")).c_str(), a, b);
        }
        std::string now[AQF_COUNT];
        note_values(now);
        for (int f = 0; f < AQF_COUNT; f++)  // (the game's FXAA and the anti-aliasing are one row)
            if ((c.changed & AQF_BIT(f)) && now[f] != g_before[f] &&
                !(f && !strcmp(g_auto_quality_titles[f], g_auto_quality_titles[f - 1])))
                row(tr(g_auto_quality_titles[f]), g_before[f].c_str(), now[f].c_str());
        ImGui::EndTable();
    }
    ImGui::Unindent(opt_label_margin());
    if (c.kept) {
        std::string left = std::string(tr("Left as you set them:")) + " ";
        const char *last = "";
        for (int f = 0; f < AQF_COUNT; f++)
            if ((c.kept & AQF_BIT(f)) && strcmp(g_auto_quality_titles[f], last))
                left += std::string(*last ? ", " : "") + tr(g_auto_quality_titles[f]), last = g_auto_quality_titles[f];
        line(left.c_str(), true);
    }

    if (!c.kept) return false;
    // (measured again: what the player had set can be what made the level fast, as lower shadows do in a forest)
    if (!bench_settled()) opt_disable_next();
    if (opt_action_button(tr("Change them too"), "",
                          tr("Measures again, and also changes what you had set by hand."),
                          OPT_BUTTON_SECONDARY) && bench_settled()) {
        auto_quality_undo();
        g_answered = c.serial;
        return start(true);
    }
    return false;
}

bool auto_quality_row(void) {
    static BenchSnapshot snap;
    bench_snapshot(&snap);
    if (!bench_active() && snap.choice.serial != g_answered) return result(snap.choice);
    float pos[3];
    const bool in_world = control_tp_link_pos(pos) && !framepace_title_ui() && !framepace_loading_ui();
    const bool busy = bench_active() || !bench_settled(), waiting = bench_waiting_for_play();
    if (!in_world || busy || waiting) opt_disable_next();
    if (opt_action_button("Automatic (benchmark)",
                          !in_world ? tr("In world only") : waiting ? tr("Waiting") : busy ? tr("Running...") : "",
                          "Runs the benchmark in two places, in a minute or two, and sets the highest quality that holds "
                          "60 fps (or your frame rate limit, if it is lower). What you set by hand stays, and so do ray "
                          "tracing, HDR, frame generation, DLSS and XeSS. You see what changed, and can undo it.",
                          OPT_BUTTON_SECONDARY) && in_world && !busy && !waiting && start(false)) return true;
    if (waiting) line(tr("It starts as soon as you close this menu and the pause menu."), true);
    return false;
}
