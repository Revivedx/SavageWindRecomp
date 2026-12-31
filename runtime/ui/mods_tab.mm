// The Mods tab (Settings, menu.mm tab 11): lists installed mod folders, toggles enabled state, reorders priority,
// and reports overlapping romfs files between enabled mods.
#include <SDL3/SDL.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <string>
#include <vector>

#include "i18n.h"
#include "imgui.h"
#include "mods_tab.h"
#include "option_rows.h"
#include "ui_theme.h"

extern "C" {
#include "../kernel.h"
#include "../mods.h"
#include "../settings.h"
}
void reveal_folder(const std::string &dir);  // launcher.mm: Explorer / Finder / the file manager
extern "C" const char *launcher_swmm_mods_dir(void);  // launcher.mm: where SWMM+ deployed its mods ("" when none)

namespace {

ModList g_list = {};
bool g_has_list = false;
std::string g_selected_id;
bool g_dirty = true;
int g_last_frame = -100;
bool g_atexit_registered = false;

// The mods SWMM+ deployed into a folder: the lines of its savagewind-mods.txt (runtime/mods.c), notes left out. In
// Configuration that is SWMM+'s own folder (Play loads it); in game, the overlay this run loaded.
std::vector<std::string> swmm_list(const char *dir) {
    std::vector<std::string> out;
    if (!dir || !*dir) return out;
    std::string path = std::string(dir) + "/savagewind-mods.txt";  // (i18n-skip: a file)
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return out;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        std::string l = line;
        while (!l.empty() && (unsigned char)l.back() <= ' ') l.pop_back();
        size_t a = l.find_first_not_of(' ');
        if (a != std::string::npos && l[a] != '#') out.push_back(l.substr(a));
    }
    fclose(f);
    return out;
}

std::string fmt(const char *p, ...) {
    va_list ap;
    va_start(ap, p);
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, p, ap);
    va_end(ap);
    if (n <= 0) {
        va_end(ap2);
        return "";
    }
    std::string out((size_t)n, '\0');
    vsnprintf(&out[0], (size_t)n + 1, p, ap2);
    va_end(ap2);
    return out;
}

void free_cached_list(void) {
    mods_list_free(&g_list);
    g_has_list = false;
}

int find_selected_index(void) {
    if (!g_has_list || g_list.count <= 0 || g_selected_id.empty()) return -1;
    for (int i = 0; i < g_list.count; i++) {
        if (strcmp(g_list.items[i].id, g_selected_id.c_str()) == 0) return i;
    }
    return -1;
}

void register_mod_glyphs(const ModEntry &m) {
    ui_register_glyphs(m.id);
    ui_register_glyphs(m.name);
    if (m.version[0]) ui_register_glyphs(m.version);
    if (m.author[0]) ui_register_glyphs(m.author);
    if (m.description[0]) ui_register_glyphs(m.description);
    if (m.rel_dir[0]) ui_register_glyphs(m.rel_dir);
    for (int s = 0; s < m.sample_count; s++) {
        if (m.samples[s][0]) ui_register_glyphs(m.samples[s]);
    }
}

void rescan_mods(void) {
    if (!g_atexit_registered) {
        atexit(free_cached_list);
        g_atexit_registered = true;
    }
    mods_list_free(&g_list);
    mods_scan(NULL, &g_list, true);
    g_has_list = true;
    g_dirty = false;

    for (int i = 0; i < g_list.count; i++) register_mod_glyphs(g_list.items[i]);

    char env_dir[1024];
    if (mods_env_override(env_dir, sizeof env_dir)) ui_register_glyphs(env_dir);

    if (g_list.count <= 0) {
        g_selected_id.clear();
    } else if (find_selected_index() < 0) {
        g_selected_id = g_list.items[0].id;
    }
}

std::string format_bytes(uint64_t bytes) {
    if (bytes < 1024ULL) return fmt(tr("%llu B"), (unsigned long long)bytes);
    if (bytes < 1024ULL * 1024ULL) return fmt(tr("%.1f KB"), (double)bytes / 1024.0);
    if (bytes < 1024ULL * 1024ULL * 1024ULL) return fmt(tr("%.1f MB"), (double)bytes / (1024.0 * 1024.0));
    return fmt(tr("%.2f GB"), (double)bytes / (1024.0 * 1024.0 * 1024.0));
}

// Truncate only if needed so long mod names don't collide with row values or arrows; pops whole UTF-8 codepoints.
std::string ellipsize_to_width(const std::string &text, float max_w) {
    if (max_w <= 0.0f || ImGui::CalcTextSize(text.c_str()).x <= max_w) return text;
    std::string out = text;
    while (!out.empty()) {
        while (!out.empty()) {
            unsigned char c = (unsigned char)out.back();
            out.pop_back();
            if ((c & 0xC0) != 0x80) break;
        }
        if (!out.empty() && ImGui::CalcTextSize((out + "...").c_str()).x <= max_w) return out + "...";
    }
    return "...";
}

std::string format_mod_desc(const ModEntry &m, int idx, const ModList &list, bool in_game, bool pending_restart) {
    std::string d = m.name[0] ? m.name : m.id;
    if (m.name[0] && strcmp(m.name, m.id) != 0) d += fmt(" (%s)", m.id);

    if (m.enabled) {
        d += "\n" + fmt(tr("Status: Enabled (priority #%d of %d)"), idx + 1, list.count);
    } else {
        d += std::string("\n") + tr("Status: Disabled");
    }

    if (m.version[0]) d += fmt("\n%s: %s", tr("Version"), m.version);
    if (m.author[0]) d += fmt("\n%s: %s", tr("Author"), m.author);

    d += "\n" + fmt(tr("Files: %d (%s)"), m.file_count, format_bytes(m.total_bytes).c_str());
    d += fmt("\n%s: %s", tr("Folder"), m.rel_dir[0] ? m.rel_dir : m.id);

    if (m.enabled) {
        int total_c = m.wins_conflicts + m.loses_conflicts;
        if (total_c == 0) {
            d += std::string("\n") + tr("Conflicts: None with other enabled mods");
        } else {
            if (m.wins_conflicts > 0 && m.loses_conflicts > 0) {
                d += "\n" + fmt(tr("Conflicts: %d (%d overrides lower priority, %d overridden by higher priority)"),
                                total_c, m.wins_conflicts, m.loses_conflicts);
            } else if (m.wins_conflicts > 0) {
                d += "\n" + fmt(tr("Conflicts: Overrides %d file(s) from lower-priority mods"), m.wins_conflicts);
            } else {
                d += "\n" + fmt(tr("Conflicts: %d file(s) overridden by higher-priority mods"), m.loses_conflicts);
            }
            for (int s = 0; s < m.sample_count; s++) {
                if (m.samples[s][0]) d += fmt("\n- %s", m.samples[s]);
            }
            if (total_c > m.sample_count) {
                d += "\n" + fmt(tr("... and %d more"), total_c - m.sample_count);
            }
        }
    }

    if (m.description[0]) {
        d += "\n\n";
        d += m.description;
    }

    d += "\n\n";
    if (!in_game) {
        d += tr("Starts game with these mods when you press Play.");
    } else if (pending_restart) {
        d += tr("Pending change: Choose Restart now above (or close and relaunch) to apply.");
    } else {
        d += tr("Mod changes take effect when the game restarts.");
    }
    d += std::string("\n\n") + tr("The arrows on the right move it up or down the list (LB / RB with a controller): where two "
                                   "mods change the same file, the one higher up wins.");
    return d;
}

}  // namespace

void mods_tab_invalidate(void) { g_dirty = true; }

void mods_tab_draw(bool in_game, bool *want_restart) {
    if (want_restart) *want_restart = false;

    int frame = ImGui::GetFrameCount();
    if (g_dirty || !g_has_list || frame != g_last_frame + 1) rescan_mods();
    g_last_frame = frame;

    opt_begin("##mods", ImGui::GetFontSize() / 34);

    bool pending_restart = in_game && mods_session_pending_restart(NULL);
    if (pending_restart) {
        opt_section("Pending changes");
        if (opt_action_button("Restart now", "",
                              "Mod changes apply the next time the game starts. Restarts now with your enabled mods. "
                              "Progress since your last save is lost.", OPT_BUTTON_PRIMARY)) {
            if (want_restart) *want_restart = true;
        }
    }

    // SWMM+'s: in game, what this run's overlay holds; in Configuration, what Play will load (launcher.mm)
    char env_dir[1024];
    bool env = mods_env_override(env_dir, sizeof env_dir);
    std::vector<std::string> swmm = swmm_list(env ? env_dir : in_game ? "" : launcher_swmm_mods_dir());
    if (env && swmm.empty()) {  // (a folder named by hand, not SWMM+'s)
        opt_section("Launch flag overlay");
        opt_disable_next();
        std::string env_desc = fmt(
            tr("Override folder: %s\n\nThis folder loads at top priority ahead of enabled mods. Edit or remove it "
               "in Prelaunch > Launch options (or your environment)."),
            env_dir);
        opt_action("SAVAGEWIND_ROMFS_OVERLAY", "Active", env_desc.c_str(), false);
    }

    opt_section("Mods");
    // (what Savage Wind takes on for mods and what it doesn't: always the first row)
    opt_disable_next();
    opt_action("About mods", "",
               "Mods are made by other people, not by Savage Wind. We don't check, test or support them, and we aren't "
               "responsible for what they do, including if they break the game or your saves. Back up your saves "
               "before trying one, and turn mods off before reporting a bug: a report of a bug a mod causes is closed right "
               "away. Savage Wind releases never include mods.",
               true);
    if (g_list.count == 0 && swmm.empty()) {
        opt_disable_next();
        opt_action("No mods installed", "",
                   "Put mod folders in the mods folder next to Savage Wind.\n\nSupported layouts:\n"
                   "- mods/<name>/romfs/Actor/... (or Pack, System, etc.)\n- mods/<name>/Actor/... directly\n\n"
                   "Use Open mods folder below, then Refresh mod list.",
                   true);
    } else {
        std::string pending_toggle_id;
        bool pending_toggle_val = false;
        bool has_pending_toggle = false;

        float fs = ImGui::GetFontSize();
        float pad = 16.0f * (fs / 34.0f);
        float avail_w = ImGui::GetContentRegionAvail().x;

        std::string move_id;
        int move_dir = 0;
        for (int i = 0; i < g_list.count; i++) {
            const ModEntry &m = g_list.items[i];
            bool en = m.enabled;
            int conflicts = m.wins_conflicts + m.loses_conflicts;
            std::string val_str;
            const char *val_override = NULL;
            if (en && conflicts > 0) {
                val_str = fmt("%s (%d!)", tr("On"), conflicts);
                val_override = val_str.c_str();
            }
            const char *shown_val = val_override ? val_override : tr(en ? "On" : "Off");
            float max_label_w = avail_w - 2.0f * pad - ImGui::CalcTextSize(shown_val).x - fs * 3.2f;  // (and the arrows)
            std::string row_label = ellipsize_to_width(fmt("#%d  %s", i + 1, m.name), max_label_w);
            std::string desc = format_mod_desc(m, i, g_list, in_game, pending_restart);

            ImGui::PushID(m.id);
            int act = opt_order_item(row_label.c_str(), &en, val_override, i > 0, i < g_list.count - 1, desc.c_str());
            if (act == OPT_ORDER_TOGGLED) {
                pending_toggle_id = m.id;
                pending_toggle_val = en;
                has_pending_toggle = true;
            } else if (act == OPT_ORDER_UP || act == OPT_ORDER_DOWN) {
                move_id = m.id;
                move_dir = act == OPT_ORDER_UP ? -1 : 1;
            }
            ImGui::PopID();
        }
        if (move_dir && mods_move(NULL, move_id.c_str(), move_dir)) {
            g_selected_id = move_id;
            rescan_mods();
            pending_restart = in_game && mods_session_pending_restart(NULL);
        }

        if (has_pending_toggle) {
            if (mods_set_enabled(NULL, pending_toggle_id.c_str(), pending_toggle_val)) {
                g_selected_id = pending_toggle_id;
                rescan_mods();
                pending_restart = in_game && mods_session_pending_restart(NULL);
            }
        }
    }

    if (!swmm.empty()) {  // (read only here: SWMM+ turns them on and off, and orders them)
        opt_section("From SWMM+");
        if (opt_toggle("Load SWMM+'s mods", &g_settings.swmm_mods, true,
                       "On: Play loads the mods SWMM+ deployed, listed below. Off: the game starts without them, and SWMM+ "
                       "keeps them. SWMM+ merges them into one folder, so here they go on or off together; one by one, "
                       "in SWMM+."))
            settings_save();
        // As SWMM+ shows them (#8 on SWMMPlus): its load order, the mod that wins last, with its numbers. The file
        // lists the mod that wins first, each line from SWMM+ 1.0.6 on starting with its number there ("4. Linkle
        // Mod ..."); an older file has none, and the mods are numbered by their place here.
        for (size_t k = 0; k < swmm.size(); k++) {
            size_t i = swmm.size() - 1 - k;
            std::string line = swmm[i];
            int number = (int)k + 1;
            size_t digits = line.find_first_not_of("0123456789");
            if (digits > 0 && digits != std::string::npos && line.compare(digits, 2, ". ") == 0) {
                number = atoi(line.c_str());
                line.erase(0, digits + 2);
            }
            std::string name = line;
            size_t cut = std::min(name.find(" ("), name.find(" ["));  // ("Linkle Mod 1.0.1 (packaged, Switch) [...]")
            if (cut != std::string::npos) name.resize(cut);
            std::string desc = line + "\n\n" +
                               tr("Turned on in SWMM+, which deployed it for Savage Wind: Play loads it. To turn it off or "
                                  "change it, open SWMM+.") +
                               " " +
                               tr("Listed in SWMM+'s load order, with SWMM+'s numbers: a mod lower in the list wins over "
                                  "the ones above it.");
            ImGui::PushID((int)i);
            if (!g_settings.swmm_mods) opt_disable_next();
            opt_action(fmt("#%d  %s", number, name.c_str()).c_str(), tr(g_settings.swmm_mods ? "On" : "Off"),
                       desc.c_str(), false);
            ImGui::PopID();
        }
    }

    // Versions of Savage Wind other people make, each a program of its own (Configuration only). Only links: nothing of
    // them is downloaded or started from here.
    if (!in_game) {
        static const struct { const char *name, *what, *page; } k_community[] = {
            {"BOTW VR Recomp",  // (i18n-skip: its name)
             "Play in PC VR, with motion controls, in first or third person. By guideahon.",
             "https://github.com/guideahon/BOTW-VR-RECOMP"},  // (i18n-skip: a URL)
            {"Savage Wind Co-op",  // (i18n-skip: its name)
             "Play online with up to 8 players, or in split screen. By Jaumjvrs.",
             "https://github.com/Jaumjvrs/SavageWind-Coop"},  // (i18n-skip: a URL)
        };
        opt_section("Made by the community");
        for (const auto &c : k_community) {
            std::string desc = std::string(tr(c.what)) + "\n\n" +
                               tr("A version of Savage Wind made by someone else, with its own download. It can be behind "
                                  "the latest Savage Wind. Report its problems on its own page. Selecting it opens that "
                                  "page.");
            if (opt_action(c.name, tr("Experimental"), desc.c_str(), false)) SDL_OpenURL(c.page);
        }
    }

    // game_memory_mb (runtime/game_memory.h): the game's heap at 6144 MB (On) or 8192 (Maximum) instead of its own 3120,
    // read once when the game starts. Off by default; under 12 GB of RAM it can only be turned off.
    opt_section("HD texture packs");
    {
        static const char *const names[] = {"Off", "On", "Maximum"};
        static const char *const whys[] = {
            NULL,
            "Maximum is only on Windows for now.",
            "Maximum is only for NVIDIA graphics cards for now.",
            "Maximum needs a PC with 32 GB of RAM.",
            "Maximum needs a graphics card with 8 GB of memory.",
            "Maximum needs a newer NVIDIA driver.",
            "Maximum doesn't work together with Use less RAM: turn that off first, then restart.",
            "When Savage Wind started, %.1f GB of memory was free and Maximum needs 18.5: it runs as On. Close other programs "
            "and start it again.",
        };
        static_assert(GAME_MEMORY_MAXIMUM_FREE_MB == 18944, "18.5 GB, in the texts");
        static int shown = -1;
        GameMemoryWhy why = kernel_memory_maximum_why();
        bool low_ram = SDL_GetSystemRAM() < 12 * 1024;
        const bool avail[] = {true, !low_ram, why == GAME_MEMORY_FITS || why == GAME_MEMORY_FREE};  // (free: it can be picked for the next start)
        int step = g_settings.game_memory_mb <= 0 ? 0 : g_settings.game_memory_mb < GAME_MEMORY_MAXIMUM_MB ? 1 : 2;
        std::string desc =
            low_ram ? tr("Needs a PC with 16 GB of RAM: it gives the game 6 GB of memory instead of its own 3 GB, "
                         "for big HD texture packs.")
            : (shown < 0 ? step : shown) == 2
                ? tr("Gives the game 8 GB of memory, up to 3.5 GB of it for textures. For an HD texture pack whose textures "
                     "still go missing with On. The game then takes 13 to 15 GB of RAM and up to 5 GB of video memory, "
                     "and makes a few of its shaders again once. Close other programs first: with less than 18.5 GB of memory "
                     "free it starts as On. New and little tested. Takes effect the next time the game starts.")
                : tr("Gives the game 6 GB of memory instead of its own 3 GB, so big HD texture packs load. It "
                     "uses about 3 GB more RAM, with or without a pack: leave it off if you don't use one. "
                     "Takes effect the next time the game starts.");
        if (!low_ram && whys[why] && (shown < 0 ? step : shown) == 2) {
            char because[512];
            if (why == GAME_MEMORY_FREE) snprintf(because, sizeof because, tr(whys[why]), kernel_memory_free_mb() / 1024.0);
            else snprintf(because, sizeof because, "%s", tr(whys[why]));
            desc = std::string(because) + "\n\n" + desc;
        }
        if (opt_choice_avail("More memory for HD textures", &step, &shown, names, avail, 3, 0, desc.c_str())) {
            g_settings.game_memory_mb = step == 2 ? GAME_MEMORY_MAXIMUM_MB : step ? GAME_MEMORY_ON_MB : 0;
            settings_save();
        }
        // Said under the row, not only in its help: Maximum that runs as On (#1861; in the game only if it started with
        // Maximum); and left on from a pack since taken out, or turned on hoping for more speed: it only takes RAM the
        // PC may be short of (#1961)
        const char *note = NULL;
        char refused[512];
        if (step == 2 && why == GAME_MEMORY_FREE && !(in_game && kernel_memory_changed(g_settings.game_memory_mb))) {
            snprintf(refused, sizeof refused, tr(whys[why]), kernel_memory_free_mb() / 1024.0);
            note = refused;
        } else if (!in_game && step && !g_list.enabled_count && (swmm.empty() || !g_settings.swmm_mods))
            note = tr(step == 2 ? "No mod is on. Without an HD texture pack this only uses more RAM."
                                : "No mod is on. Without an HD texture pack this only uses about 3 GB more RAM.");
        if (note && !env && !opt_section_collapsed()) {
            float pad = ImGui::GetFontSize() * 32 / 34;  // (where the rows' labels start)
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + pad);
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - pad);
            ImGui::PushStyleColor(ImGuiCol_Text, UI_YELLOW);
            ImGui::TextUnformatted(note);
            ImGui::PopStyleColor();
            ImGui::PopTextWrapPos();
        }
    }

    opt_section("Actions");
    if (opt_button("Open mods folder",
                   "Opens the mods folder in your file manager. Put mod folders inside it, then choose Refresh mod list.")) {
        SDL_CreateDirectory("mods");
        reveal_folder("mods");
    }

    std::string refresh_desc =
        g_list.count == 0
            ? std::string(tr("Scans the mods folder again for added, removed, or edited mods."))
            : fmt(tr("Enabled: %d of %d, %d %s\n\nScans the mods folder again for added, removed, or edited mods."),
                  g_list.enabled_count, g_list.count, g_list.total_conflicts,
                  tr(g_list.total_conflicts == 1 ? "conflict" : "conflicts"));
    if (opt_button("Refresh mod list", refresh_desc.c_str())) rescan_mods();

    if (g_list.count > 0) {
        bool all_on = g_list.enabled_count >= g_list.count;
        if (all_on) opt_disable_next();
        if (opt_button("Enable all mods", "Enables every installed mod in the current load order.") && !all_on) {
            if (mods_set_all_enabled(NULL, true)) rescan_mods();
        }

        bool all_off = g_list.enabled_count == 0;
        if (all_off) opt_disable_next();
        if (opt_button("Disable all mods",
                       "Disables all installed mods without deleting any mod folders or changing load order.") &&
            !all_off) {
            if (mods_set_all_enabled(NULL, false)) rescan_mods();
        }
    }

    opt_end();
}
