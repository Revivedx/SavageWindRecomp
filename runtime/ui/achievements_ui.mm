// Achievements in the overlay: toasts and the menu page (runtime/ui/achievements_ui.h).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <float.h>
#include <math.h>

#include <algorithm>
#include <deque>
#include <vector>
#include <string>

#include <SDL3/SDL.h>

#include "i18n.h"
#include "imgui.h"
#include "imgui_internal.h"  // (ImTextCharFromUtf8)
#include "../achievements.h"
#include "../achievements_report.h"
#include "achievements_ui.h"
#include "ach_icon.h"
#include "quick_hint_font.h"
#include "ui_theme.h"
extern "C" {
#include "../rt.h"  // (g_romfs_dir)
#include "../settings.h"
}

namespace {
// A panel in the game's own look (its item-get box and its buttons) fades in near the top of the screen (centered),
// holds, and fades out.
const double TOAST_SECONDS = 5.5, FADE_IN = 0.30, FADE_OUT = 0.40;
struct Toast { int index, kind; double start; bool is_progress; unsigned prog_cur, prog_target; };  // kind: 0 the achievement, 1 its reward given, 2 no room for it,
                                                                                              // 3 in a chest in front of Link, 4 this session reports (index 0, unused)
std::deque<Toast> shown;  // render thread only
const ImVec4 GOLD(0.93f, 0.76f, 0.33f, 1), GREY(0.62f, 0.62f, 0.60f, 1);
ImFont *g_title_font, *g_body_font;  // (ach_ui_fonts)
ImFont *g_game_title, *g_game_body;  // (ach_ui_game_fonts: the game's own, when the romfs has them)

// The game's font when it has every character of s (a language whose letters it lacks: the overlay's font)
ImFont *pick(ImFont *game, ImFont *other, const char *s) {
    if (!game) return other;
    for (unsigned c; *s;) {
        int n = ImTextCharFromUtf8(&c, s, nullptr);
        if (!n) break;
        s += n;
        if (c >= 32 && !game->FindGlyphNoFallback((ImWchar)c)) return other;
    }
    return game;
}

void pull_new(double now) {
    int i;
    bool any = false, last = false;
    // SAVAGEWIND_ACH_DEMO=<seconds>[:<id>,<id>...]: then the toast of those achievements (the first one's without
    // ids), to see them
    static double demo = -1;
    static std::deque<int> demo_ids;
    if (demo < 0) {
        const char *v = getenv("SAVAGEWIND_ACH_DEMO"), *ids = v ? strchr(v, ':') : NULL;
        demo = v ? atof(v) : 0;
        for (const char *p = ids; p && *p;) {
            const char *q = strchr(++p, ',');
            size_t n = q ? (size_t)(q - p) : strlen(p);
            for (int k = 0; k < g_ach_count; k++)
                if (strlen(g_ach_defs[k].id) == n && !strncmp(g_ach_defs[k].id, p, n)) demo_ids.push_back(k);
            p = q;
        }
        if (demo > 0 && demo_ids.empty()) demo_ids.push_back(0);
    }
    bool demo_due = demo > 0 && now >= demo;
    auto progress_one = [] { return std::find_if(shown.begin(), shown.end(), [](const Toast &t) { return t.is_progress; }); };
    auto due = [&] { return (demo_due && !demo_ids.empty()) || ach_toast_pending() > 0; };
    const bool none = g_settings.ach_popup_style == ACH_POPUP_NONE;
    // (at most 3 at once; an achievement doesn't wait for a progress notice to leave: it takes its place, #1654)
    while ((shown.size() < 3 || progress_one() != shown.end()) && due()) {
        if (!(demo_due && !demo_ids.empty()) && !ach_toast_take(&i)) break;
        if (demo_due && !demo_ids.empty()) i = demo_ids.front(), demo_ids.pop_front(), fprintf(stderr, "[achievements] demo toast\n");
        if (none && !ach_toast_kept(i)) continue;
        if (shown.size() >= 3) shown.erase(progress_one());
        int kind = i >= ACH_TOAST_REPORT ? 4 : i >= ACH_TOAST_CHEST ? 3 : i >= ACH_TOAST_WAITING ? 2 : i >= ACH_TOAST_REWARD ? 1 : 0;
        shown.push_back({i - kind * ACH_TOAST_REWARD, kind, now, false, 0, 0});
        any |= kind != 4 && !none;  // (the report's notice has no sound)
        last |= i >= 0 && i < g_ach_count && g_ach_defs[i].kind == ACH_META;
    }
    if (last) ach_sound_play_final();  // (once for the batch: the last achievement's own, else the game's "Yahaha!")
    else if (any) ach_sound_play();
}

// Counts that went up since the last look, twice a second. Looked at with nothing on screen too (ach_ui_active): only
// looking while something was drawn held each notice back until then (F1, another toast, #1654).
struct Progress { int index; unsigned cur, target; };
std::vector<Progress> g_progress;  // (render thread only) not shown yet

void look_progress() {
    static std::vector<int> prev_cur;
    static uint64_t last_look;
    if (!g_settings.achievements || !g_settings.ach_progress_popups) {
        prev_cur.clear(), g_progress.clear();
        return;
    }
    uint64_t now = SDL_GetTicks();
    if (!prev_cur.empty() && now - last_look < 500) return;
    last_look = now;
    if ((int)prev_cur.size() != g_ach_count) prev_cur.assign(g_ach_count, -1);
    for (int i = 0; i < g_ach_count; i++) {
        AchInfo in;
        ach_info(i, &in);
        if (!in.def || in.target <= 1 || in.unlocked) { prev_cur[i] = -1; continue; }
        int c = (int)in.cur;
        if (prev_cur[i] >= 0 && c > prev_cur[i]) g_progress.push_back({i, in.cur, in.target});
        prev_cur[i] = c;
    }
}

void show_progress(double now) {
    for (const Progress &p : g_progress) {
        auto same = std::find_if(shown.begin(), shown.end(), [&](const Toast &t) { return t.is_progress && t.index == p.index; });
        if (same != shown.end()) same->prog_cur = p.cur, same->prog_target = p.target;  // (still up: its count goes on)
        else if (shown.size() < 3) shown.push_back({p.index, 0, now, true, p.cur, p.target});
    }
    g_progress.clear();
}
float ease_out(float t) { t = 1 - t; return 1 - t * t * t; }
ImU32 col(float r, float g, float b, float a) { return ImGui::ColorConvertFloat4ToU32(ImVec4(r, g, b, a)); }

uint32_t hash32(uint32_t x) {
    x ^= x >> 16, x *= 0x7feb352du, x ^= x >> 15, x *= 0x846ca68bu, x ^= x >> 16;
    return x;
}

// One made-up glyph (blocky strokes picked by h, never the game's letters) in the box at x, y, w by h
void glyph(ImDrawList *dl, float x, float y, float w, float gh, uint32_t h, ImU32 c, float th) {
    float mx = x + w * 0.5f, my = y + gh * 0.5f;
    int strokes = 0;
    for (int tries = 0; strokes < 2 && tries < 2; tries++, h = hash32(h)) {
        if (h & 1) dl->AddLine(ImVec2(x, y), ImVec2(x + w, y), c, th), strokes++;
        if (h & 2) dl->AddLine(ImVec2(x, y + gh), ImVec2(x + w, y + gh), c, th), strokes++;
        if (h & 4) dl->AddLine(ImVec2(x, y), ImVec2(x, y + gh), c, th), strokes++;
        if (h & 8) dl->AddLine(ImVec2(x + w, y), ImVec2(x + w, y + gh), c, th), strokes++;
        if (h & 16) dl->AddLine(ImVec2(x, my), ImVec2(x + w, my), c, th), strokes++;
        if (h & 32) dl->AddLine(ImVec2(mx, y), ImVec2(mx, (h & 64) ? my : y + gh), c, th), strokes++;
        if (h & 128) dl->AddRectFilled(ImVec2(mx - th, my - th), ImVec2(mx + th, my + th), c), strokes++;
    }
}

// The panel's background: a blue column of light with made-up glyphs streaming down it in columns, brighter where it
// lands at the bottom (as a Sheikah Tower pours its information onto the Slate's pedestal; drawn here, nothing of the
// game's). p0-p1: the panel, age: seconds since the toast came, a: its fade.
void glyph_rain(ImDrawList *dl, ImVec2 p0, ImVec2 p1, float age, float a, float scale) {
    float h = p1.y - p0.y;
    dl->PushClipRect(p0, p1, true);
    dl->AddRectFilledMultiColor(p0, p1, col(0.01f, 0.03f, 0.08f, 0.80f * a), col(0.01f, 0.03f, 0.08f, 0.80f * a),
                                col(0.03f, 0.10f, 0.24f, 0.82f * a), col(0.03f, 0.10f, 0.24f, 0.82f * a));
    const float colw = 15 * scale, gw = 8 * scale, gh = 10 * scale, step = 14 * scale, th = std::max(1.0f, 1.4f * scale);
    int ncols = (int)((p1.x - p0.x) / colw) + 1, rows = (int)(h / step) + 2;
    for (int ci = 0; ci < ncols; ci++) {
        uint32_t ch = hash32((uint32_t)ci * 2654435761u + 17);
        float speed = (16 + (ch % 26)) * scale, depth = 0.45f + (float)((ch >> 8) % 55) / 100;  // (some nearer, brighter)
        float scroll = age * speed + (float)(ch % 97) * step;
        int first = (int)floorf(scroll / step);
        float shift = scroll - first * step;
        float x = p0.x + 6 * scale + ci * colw;
        for (int j = -1; j < rows; j++) {
            int m = first - j;  // (the glyph's place in its column's endless run: they move down)
            uint32_t run = hash32(ch ^ (uint32_t)(m >= 0 ? m / 5 : (m - 4) / 5) * 0x9e3779b9u);
            if (run % 3 == 0) continue;  // (gaps between the runs)
            float y = p0.y + j * step + shift - step;
            float edge = std::min(1.0f, std::min((y - p0.y + gh) / (h * 0.25f), 1.0f));  // (fading in at the top)
            uint32_t gh32 = hash32(ch + (uint32_t)m * 0x85ebca6bu);
            float flick = 0.85f + 0.15f * sinf(age * 6 + (float)(gh32 % 628) / 100);
            glyph(dl, x, y, gw, gh, gh32, col(0.55f, 0.82f, 0.95f, 0.20f * depth * edge * flick * a), th);
        }
    }
    // where it lands: a brighter band and a bright line along the bottom
    dl->AddRectFilledMultiColor(ImVec2(p0.x, p1.y - h * 0.35f), p1, col(0.3f, 0.75f, 1, 0), col(0.3f, 0.75f, 1, 0),
                                col(0.3f, 0.7f, 1, 0.10f * a), col(0.3f, 0.7f, 1, 0.10f * a));
    dl->AddLine(ImVec2(p0.x, p1.y - 1.5f * scale), ImVec2(p1.x, p1.y - 1.5f * scale), col(0.7f, 0.92f, 1, 0.30f * a), 1.5f * scale);
    dl->PopClipRect();
}

// Text slanted as the game's titles are (about 12 degrees: each vertex moved right by its height over the baseline)
void slanted_text(ImDrawList *dl, ImFont *f, float size, ImVec2 at, ImU32 c, const char *s) {
    int first = dl->VtxBuffer.Size;
    dl->AddText(f, size, at, c, s);
    float base = at.y + size * 0.8f;
    for (int i = first; i < dl->VtxBuffer.Size; i++) dl->VtxBuffer[i].pos.x += (base - dl->VtxBuffer[i].pos.y) * 0.21f;
}

}  // namespace

void ach_ui_fonts(ImFont *title, ImFont *body) { g_title_font = title, g_body_font = body; }

bool ach_ui_game_fonts(ImFontAtlas *atlas) {
    g_game_title = g_game_body = nullptr;
    if (!g_romfs_dir) return false;
    // the characters the toasts write: ASCII, the Latin-1 letters, and whatever the texts in this language add
    std::vector<unsigned> chars;
    for (unsigned c = 32; c < 127; c++) chars.push_back(c);
    for (unsigned c = 0xa1; c <= 0xff; c++) chars.push_back(c);
    auto add = [&](const char *s) {
        for (unsigned c; s && *s;) {
            int n = ImTextCharFromUtf8(&c, s, nullptr);
            if (!n) break;
            s += n;
            if (c >= 0x100 && c <= 0xffff && std::find(chars.begin(), chars.end(), c) == chars.end()) chars.push_back(c);
        }
    };
    add(tr("Achievement Obtained")), add(tr("Reward Obtained")), add(tr("Reward Waiting")), add(tr("Reward: %s"));
    add(tr("No room in the pouch: make some and the reward comes by itself."));
    add(tr("Reward in a Chest")), add(tr("No room in the pouch: the reward is in the chest in front of you."));
    add(tr("Report to RecompLauncher")), add(tr("Your achievements are reported")), add(tr("From now on this session. To stop it: Options > Gameplay."));
    for (int i = 0; i < g_ach_count; i++) add(tr(g_ach_defs[i].name)), add(tr(g_ach_defs[i].desc));
    // Normal_00: the game's text; its titles (item names, the option rows) are the same font, slanted (slanted_text)
    static const char *const fonts[] = {"Normal_00.bffnt"};
    ImFont *got[1];
    game_fonts_add(atlas, fonts, 1, chars.data(), (int)chars.size(), got);
    g_game_title = g_game_body = got[0];
    return true;
}

bool ach_ui_active(void) {
    if (!g_settings.achievements) return false;
    static int demo = -1;  // (SAVAGEWIND_ACH_DEMO: its toasts have to be drawn too, before they are taken; 10 minutes)
    static time_t demo_until;
    if (demo < 0) demo = getenv("SAVAGEWIND_ACH_DEMO") != NULL, demo_until = time(NULL) + 600;
    look_progress();
    return !shown.empty() || !g_progress.empty() || ach_toast_pending() > 0 || (demo && time(NULL) < demo_until);
}

void ach_ui_toasts(float display_w, float display_h, float scale) {
    ach_set_enabled(g_settings.achievements);
    if (!g_settings.achievements) {
        shown.clear();
        look_progress();  // (forgets its counts)
        return;
    }
    double now = ImGui::GetTime();
    while (!shown.empty() && now - shown.front().start > TOAST_SECONDS) {
        if (shown.front().kind == 4) ach_report_noticed();  // (it was up for its whole time)
        shown.pop_front();
    }
    pull_new(now);
    look_progress();
    show_progress(now);
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    ImFont *font = ImGui::GetFont(), *tf = g_title_font ? g_title_font : font, *bf = g_body_font ? g_body_font : font;
    const float base = ImGui::GetFontSize();
    const float s_head = base * 0.62f, s_name = base * 1.12f, s_desc = base * 0.70f;
    int style = g_settings.ach_popup_style;
    if (style < ACH_POPUP_CLASSIC || style >= ACH_POPUP_NONE) style = ACH_POPUP_CLASSIC;  // (None: the notices it keeps)
    bool bottom_up = style == ACH_POPUP_STEAM || style == ACH_POPUP_XBOX;
    float y = style == ACH_POPUP_STEAM ? display_h - 24 * scale
            : style == ACH_POPUP_XBOX ? display_h - 40 * scale
            : style == ACH_POPUP_PLAYSTATION ? 32 * scale
            : 64 * scale;
    // a toast's texts: its header, the achievement's name and description (or progress counter), and its reward
    auto texts = [](const Toast &t, const AchInfo &in, const char **head, const char **name, std::string &desc,
                    std::string &rew) {
        if (t.is_progress) {
            *head = tr("Achievement Progress");
            *name = tr(in.def->name);
            char pbuf[64];
            snprintf(pbuf, sizeof pbuf, "%u / %u: %s", t.prog_cur, t.prog_target, tr(in.def->desc));
            desc = pbuf;
            rew.clear();
            return;
        }
        if (t.kind == 4) {
            *head = tr("Report to RecompLauncher");
            *name = tr("Your achievements are reported");
            desc = tr("From now on this session. To stop it: Options > Gameplay.");
            rew.clear();
            return;
        }
        *head = tr(t.kind == 3 ? "Reward in a Chest" : t.kind == 2 ? "Reward Waiting" : t.kind == 1 ? "Reward Obtained"
                                                                                               : "Achievement Obtained");
        *name = tr(in.def->name), desc = tr(in.def->desc);
        char items[256];
        rew.clear();
        if (t.kind == 2) rew = tr("No room in the pouch: make some and the reward comes by itself.");
        else if (t.kind == 3) rew = tr("No room in the pouch: the reward is in the chest in front of you.");
        else if (ach_reward_text(t.index, items, sizeof items)) {
            char line[320];
            snprintf(line, sizeof line, tr("Reward: %s"), items);
            rew = line;
        }
    };
    // the panels on screen are all as wide as the widest one: their pictures and texts line up in a column
    float all_w = 480 * scale;
    for (size_t k = 0; k < shown.size(); k++) {
        AchInfo in;
        ach_info(shown[k].index, &in);
        if (!in.def) continue;
        const char *head, *name;
        std::string desc, rew;
        texts(shown[k], in, &head, &name, desc, rew);
        float tw = std::max(pick(g_game_body, bf, head)->CalcTextSizeA(s_head, FLT_MAX, 0, head).x,
                            std::max(pick(g_game_title, tf, name)->CalcTextSizeA(s_name, FLT_MAX, 0, name).x,
                                     pick(g_game_body, bf, desc.c_str())->CalcTextSizeA(s_desc, FLT_MAX, 0, desc.c_str()).x));
        if (!rew.empty()) tw = std::max(tw, pick(g_game_body, bf, rew.c_str())->CalcTextSizeA(s_desc, FLT_MAX, 0, rew.c_str()).x);
        all_w = std::max(all_w, (16 + 76 + 18) * scale + tw + 16 * 1.6f * scale);
    }
    for (size_t k = 0; k < shown.size(); k++) {
        AchInfo in;
        ach_info(shown[k].index, &in);
        if (!in.def) continue;
        const char *head, *name;
        std::string desc, rew;
        texts(shown[k], in, &head, &name, desc, rew);
        ImFont *hf = pick(g_game_body, bf, head), *nf = pick(g_game_title, tf, name), *df = pick(g_game_body, bf, desc.c_str());
        ImFont *rf = pick(g_game_body, bf, rew.c_str());
        ImVec2 sh = hf->CalcTextSizeA(s_head, FLT_MAX, 0, head), sn = nf->CalcTextSizeA(s_name, FLT_MAX, 0, name),
               sd = df->CalcTextSizeA(s_desc, FLT_MAX, 0, desc.c_str());
        ImVec2 sr = rew.empty() ? ImVec2(0, 0) : rf->CalcTextSizeA(s_desc, FLT_MAX, 0, rew.c_str());
        float rgap = rew.empty() ? 0 : 4 * scale;  // (the reward line, under the description)
        ImTextureID pic = shown[k].kind == 4 ? (ImTextureID)0 : ach_icon(in.def->id);  // (the player's picture for it, if there is one)
        float pad = 16 * scale, icon = 76 * scale, gap = 18 * scale;
        float text_w = std::max(std::max(sh.x, sr.x), std::max(sn.x, sd.x));
        float w = std::max(pad + icon + gap + text_w + pad * 1.6f, all_w);
        float h = std::max(pad + sh.y + 2 * scale + sn.y + 4 * scale + sd.y + rgap + sr.y + pad, icon + 2 * pad);

        // in: a fade, coming down/up a little; out: a fade
        double age = now - shown[k].start, left = TOAST_SECONDS - age;
        float a = age < FADE_IN ? ease_out((float)(age / FADE_IN)) : left < FADE_OUT ? (float)(left / FADE_OUT) : 1.0f;
        a = std::clamp(a, 0.0f, 1.0f);
        float slide = age < FADE_IN ? (1 - ease_out((float)(age / FADE_IN))) * 10 * scale : 0;
        float x0 = style == ACH_POPUP_STEAM ? floorf(display_w - w - 24 * scale)
                 : style == ACH_POPUP_PLAYSTATION ? floorf(24 * scale)
                 : floorf((display_w - w) * 0.5f);
        float base_y = bottom_up ? y - h : y;
        float y0 = floorf(bottom_up ? base_y + slide : base_y - slide);
        float x1 = x0 + w, y1 = y0 + h;

        float th = std::max(1.0f, 1.2f * scale);
        if (style == ACH_POPUP_STEAM) {
            dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), col(0.11f, 0.16f, 0.22f, 0.94f * a), 4 * scale);
            dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + 4 * scale, y1), col(0.40f, 0.75f, 0.96f, a), 2 * scale);
            dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), col(0.32f, 0.44f, 0.58f, 0.65f * a), 4 * scale, 0, th);
        } else if (style == ACH_POPUP_PLAYSTATION) {
            float r = h * 0.45f;
            dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), col(0.10f, 0.11f, 0.14f, 0.92f * a), r);
            dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), col(0.75f, 0.85f, 1.0f, 0.45f * a), r, 0, th);
        } else if (style == ACH_POPUP_XBOX) {
            float r = h * 0.48f;
            dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), col(0.08f, 0.10f, 0.09f, 0.94f * a), r);
            dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), col(0.06f, 0.49f, 0.06f, 0.85f * a), r, 0, th * 1.4f);
        } else {
            // Classic: translucent black with square corners, Sheikah glyph rain, double frame, corner marks
            float r = 2 * scale;
            dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), col(0, 0, 0, 0.72f * a), r);
            dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(x1, y0 + h * 0.5f), col(1, 1, 1, 0.035f * a),
                                        col(1, 1, 1, 0.035f * a), col(1, 1, 1, 0), col(1, 1, 1, 0));
            glyph_rain(dl, ImVec2(x0, y0), ImVec2(x1, y1), (float)age, a, scale);
            dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), col(0.86f, 0.85f, 0.78f, 0.55f * a), r, 0, th);
            float in4 = 4 * scale;
            dl->AddRect(ImVec2(x0 + in4, y0 + in4), ImVec2(x1 - in4, y1 - in4), col(0.86f, 0.85f, 0.78f, 0.16f * a), 0, 0, th);
            ImU32 mark = col(0.97f, 0.96f, 0.90f, 0.85f * a);
            float m = 9 * scale, mt = std::max(1.0f, 1.6f * scale);
            const ImVec2 corner[4] = {{x0, y0}, {x1, y0}, {x0, y1}, {x1, y1}};
            for (int c = 0; c < 4; c++) {
                float dx = c & 1 ? -m : m, dy = c & 2 ? -m : m;
                ImVec2 p = corner[c];
                dl->AddLine(p, ImVec2(p.x + dx, p.y), mark, mt);
                dl->AddLine(p, ImVec2(p.x, p.y + dy), mark, mt);
            }
        }

        // the picture on the left, on a soft glow
        // (the picture on the left, the text on its right, centred on it from top to bottom)
        float text_h = sh.y + 2 * scale + sn.y + 4 * scale + sd.y + rgap + sr.y, gx = x0 + pad;
        float cx = gx + icon * 0.5f, cy = y0 + h * 0.5f, ir = icon * 0.5f;
        float pulse = 0.5f + 0.5f * sinf((float)age * 2.4f);
        ImVec4 glow_c = style == ACH_POPUP_XBOX ? ImVec4(0.15f, 0.78f, 0.25f, (0.14f + 0.03f * pulse) * a)
                      : style == ACH_POPUP_STEAM ? ImVec4(0.40f, 0.75f, 0.96f, (0.10f + 0.02f * pulse) * a)
                      : ImVec4(0.62f, 0.90f, 1.0f, (0.05f + 0.015f * pulse) * a);
        for (int i = 6; i >= 1; i--)
            dl->AddCircleFilled(ImVec2(cx, cy), ir * (0.35f + 0.13f * i), ImGui::ColorConvertFloat4ToU32(glow_c), 40);
        if (pic) {
            float pr = ir * 0.86f;
            dl->AddImage(pic, ImVec2(cx - pr, cy - pr), ImVec2(cx + pr, cy + pr), ImVec2(0, 0), ImVec2(1, 1), col(1, 1, 1, a));
        } else if (shown[k].kind == 4) {  // (the report's notice: an arrow going out)
            float r = ir * 0.5f;
            ImU32 c = col(0.98f, 0.84f, 0.45f, a);
            dl->AddRectFilled(ImVec2(cx - r * 0.3f, cy - r * 0.1f), ImVec2(cx + r * 0.3f, cy + r), c);
            dl->AddTriangleFilled(ImVec2(cx - r, cy), ImVec2(cx, cy - r), ImVec2(cx + r, cy), c);
        } else {  // (no picture: three triangles in gold)
            ImU32 gold = col(0.98f, 0.84f, 0.45f, a);
            float t = ir * 0.62f, hgt = t * 0.866f, bx = cx - t, by = cy + hgt;
            auto tri = [&](float x, float y2) { dl->AddTriangleFilled(ImVec2(x, y2), ImVec2(x + t, y2), ImVec2(x + t * 0.5f, y2 - hgt), gold); };
            tri(bx, by), tri(bx + t, by), tri(bx + t * 0.5f, by - hgt);
        }

        // the text: a small header, the name large in the game's slanted title face, the description in its body text
        float tx = gx + icon + gap, ty = y0 + floorf((h - text_h) * 0.5f);
        ImU32 head_col = style == ACH_POPUP_XBOX ? col(0.50f, 0.92f, 0.50f, a)
                       : style == ACH_POPUP_STEAM ? col(0.45f, 0.80f, 0.98f, a)
                       : col(0.93f, 0.85f, 0.55f, a);
        dl->AddText(hf, s_head, ImVec2(tx, ty), head_col, head);
        float ny = ty + sh.y + 2 * scale;
        slanted_text(dl, nf, s_name, ImVec2(tx + 1.5f * scale, ny + 1.5f * scale), col(0, 0, 0, 0.8f * a), name);  // (shadow)
        slanted_text(dl, nf, s_name, ImVec2(tx, ny), col(1, 1, 1, a), name);
        dl->AddText(df, s_desc, ImVec2(tx, ny + sn.y + 4 * scale), col(0.90f, 0.90f, 0.86f, a), desc.c_str());
        if (!rew.empty())  // (in the header's gold)
            dl->AddText(rf, s_desc, ImVec2(tx, ny + sn.y + 4 * scale + sd.y + rgap), col(0.93f, 0.85f, 0.55f, a), rew.c_str());
        if (shown[k].is_progress && shown[k].prog_target > 0) {
            float frac = std::clamp((float)shown[k].prog_cur / (float)shown[k].prog_target, 0.0f, 1.0f);
            float pad_b = (style == ACH_POPUP_PLAYSTATION || style == ACH_POPUP_XBOX) ? h * 0.35f : 6 * scale;
            float bw = (x1 - x0) - 2 * pad_b;
            if (bw > 4 * scale) {
                dl->AddRectFilled(ImVec2(x0 + pad_b, y1 - 5 * scale), ImVec2(x0 + pad_b + bw, y1 - 2 * scale), col(1, 1, 1, 0.14f * a), 1 * scale);
                dl->AddRectFilled(ImVec2(x0 + pad_b, y1 - 5 * scale), ImVec2(x0 + pad_b + bw * frac, y1 - 2 * scale), head_col, 1 * scale);
            }
        }
        y = bottom_up ? base_y - 10 * scale : base_y + h + 10 * scale;
    }
}

void ach_ui_tab(void) {
    ImGui::TextColored(GOLD, "%s  %d / %d", tr("Achievements unlocked"), ach_unlocked_total(), ach_total());
    ImGui::TextColored(GREY, "%s", tr("They unlock as you play. Each save has its own and they're only announced once: a new game starts from zero. Some give a reward, once for each save."));
    ImGui::Spacing();
    if (!g_settings.achievements) {
        ImGui::TextColored(GREY, "%s", tr("Achievements are turned off in Gameplay settings."));
        ImGui::Spacing();
    } else if (ach_paused_by_cheats()) {
        ImGui::TextColored(GOLD, "%s", tr("Achievements paused for this session (cheats were used). Restart the game to resume."));
        ImGui::Spacing();
    }
    bool first = true;
    for (int i = 0; i < g_ach_count; i++) {
        AchInfo in;
        ach_info(i, &in);
        if (!in.def) continue;
        ImGui::PushID(i);
        ImGui::Separator();
        ImVec2 row = ImGui::GetCursorScreenPos();
        float row_w = ImGui::GetContentRegionAvail().x;
        bool claimable = false;
        ImTextureID pic = ach_icon(in.def->id);
        float side = ImGui::GetFontSize() * 3.2f;
        if (pic) {  // the picture on the left (dimmed while locked), the text in a group on its right
            ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::Dummy(ImVec2(side, side));
            ImGui::GetWindowDrawList()->AddImageRounded(pic, p, ImVec2(p.x + side, p.y + side), ImVec2(0, 0), ImVec2(1, 1),
                                                        in.unlocked ? IM_COL32_WHITE : IM_COL32(110, 110, 110, 255), 6.0f);
            ImGui::SameLine();
        }
        ImGui::BeginGroup();
        ImGui::TextColored(in.unlocked ? GOLD : GREY, "%s%s", in.unlocked ? "[x] " : "[ ] ", tr(in.def->name));
        ImGui::TextColored(GREY, "    %s", tr(in.def->desc));
        char items[256];
        if (ach_reward_text(i, items, sizeof items)) {
            char line[320];
            snprintf(line, sizeof line, tr("Reward: %s"), items);
            ImGui::TextColored(GOLD, "    %s", line);
            claimable = ach_reward_claimable(i);
            if (claimable) {
                ImGui::SameLine();
                ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);  // (the mouse's: with the controller, A on the row)
                if (ImGui::SmallButton(tr("Claim reward"))) ach_reward_claim(i);
                ImGui::PopItemFlag();
            }
        }
        if (in.unlocked && in.at > 0) {
            char when[64] = "";
            time_t t = in.at;
            struct tm tmv;
#ifdef _WIN32
            localtime_s(&tmv, &t);
#else
            localtime_r(&t, &tmv);
#endif
            strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tmv);
            ImGui::TextColored(GREY, "    %s %s", tr("Unlocked"), when);
        } else if (!in.unlocked && in.target > 1) {
            char buf[32];
            snprintf(buf, sizeof buf, "%u / %u", in.cur, in.target);
            ImGui::ProgressBar(in.target ? (float)in.cur / (float)in.target : 0.0f, ImVec2(ImGui::GetContentRegionAvail().x * 0.5f, 0), buf);
        }
        ImGui::EndGroup();
        // (the whole entry is an item for the controller's cursor, not for the mouse: text alone can't be selected, and
        //  the page scrolls with the selection)
        ImGuiID id = ImGui::GetID("##entry");
        ImRect r(row, ImVec2(row.x + row_w, ImGui::GetCursorScreenPos().y - ImGui::GetStyle().ItemSpacing.y));
        ImGui::ItemAdd(r, id);
        if (ImGui::IsItemFocused() && GImGui->NavCursorVisible) {
            ImGui::GetWindowDrawList()->AddRect(r.Min, r.Max, UI_ACCENT_LIGHT, ImGui::GetStyle().FrameRounding);
            if (claimable && GImGui->NavActivatePressedId == id) ach_reward_claim(i);
            if (first && GImGui->NavJustMovedToId == id) ImGui::SetScrollY(0);  // (the text over the list, too)
            // left / right do nothing here (navigation would otherwise go to the sidebar's frame)
            for (ImGuiKey k : {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_LeftArrow, ImGuiKey_RightArrow})
                ImGui::SetKeyOwner(k, id);
        }
        first = false;
        ImGui::PopID();
    }
}
