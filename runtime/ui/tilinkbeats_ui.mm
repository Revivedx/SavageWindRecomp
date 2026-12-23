// Tilink Beats on screen (runtime/tilinkbeats.h): the station selector while R is held on the Master Cycle Zero, and
// the notice of the track that plays. Draw-only: the selector's input is the game controller's (runtime/hle/input.c).
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <vector>

#include "i18n.h"
#include "imgui.h"
#include "tilinkbeats_ui.h"
extern "C" {
#include "../settings.h"
#include "../tilinkbeats.h"
#ifndef SW_METAL
uint64_t vk_imgui_texture_rgba(const void *rgba, int w, int h);  // runtime/nvn/vulkan/imgui_glue.cpp
void vk_imgui_texture_free(uint64_t tex);
#endif
}

namespace {
// A station picture as a texture, made again when its generation changes. The old texture may still be in a frame the
// GPU hasn't finished: it is freed a few seconds later.
struct Picture {
    unsigned gen = 0;
    ImTextureID tex = 0;
    float u0 = 0, v0 = 0, u1 = 1, v1 = 1;   // the centred square of it
};
struct Old { ImTextureID tex; double at; };
std::vector<Old> g_old;
Picture g_track, g_playlist;

void picture_set(Picture &p, unsigned gen, uint8_t *px, int w, int h) {
#ifndef SW_METAL
    if (p.tex) g_old.push_back({p.tex, ImGui::GetTime()});
    p.tex = px && w > 0 && h > 0 && w <= 2048 && h <= 2048 ? (ImTextureID)vk_imgui_texture_rgba(px, w, h) : 0;
    if (p.tex) {
        float side = (float)(w < h ? w : h);
        // (a video thumbnail is 4:3 with bars above and below its 16:9 picture: the square inside those)
        if (w * 3 == h * 4) side = h * 0.75f;
        p.u0 = (w - side) / 2 / w, p.u1 = 1 - p.u0, p.v0 = (h - side) / 2 / h, p.v1 = 1 - p.v0;
    }
#endif
    p.gen = gen;
    free(px);
}

void pictures_update(const TilinkBeatsView &v) {
#ifndef SW_METAL
    for (size_t i = 0; i < g_old.size();)
        if (ImGui::GetTime() - g_old[i].at > 3.0) vk_imgui_texture_free((uint64_t)g_old[i].tex), g_old.erase(g_old.begin() + i);
        else i++;
#endif
    int w = 0, h = 0;
    unsigned gen = 0;
    bool tilink = false;
    for (int i = 0; i < v.count; i++) tilink |= v.entry[i] == ST_LIST;
    if (tilink) {
        st_media_playlist_cover(g_settings.tilinkbeats_playlist, NULL, NULL, &gen);
        if (gen != g_playlist.gen) {
            uint8_t *px = gen ? st_media_playlist_cover(g_settings.tilinkbeats_playlist, &w, &h, &gen) : NULL;
            picture_set(g_playlist, gen, px, w, h);
        }
    }
    unsigned track = v.station == ST_YTM ? v.cover_gen : 0;
    if (track != g_track.gen) picture_set(g_track, track, track ? st_media_cover(&w, &h) : NULL, w, h);
}

ImU32 rgba(int r, int g, int b, float a) { return IM_COL32(r, g, b, (int)(255 * (a < 0 ? 0 : a > 1 ? 1 : a))); }

// A station's tile: its picture when it has one, else an emblem drawn here (no service's logo is used)
void tile(ImDrawList *dl, int station, ImVec2 c, float half, float a, bool tuned_track) {
    ImVec2 p0(c.x - half, c.y - half), p1(c.x + half, c.y + half);
    float round = half * 0.18f;
    const Picture *pic = station == ST_LIST ? &g_playlist : station == ST_YTM && tuned_track ? &g_track : NULL;
    if (pic && pic->tex) {
        dl->AddImageRounded(pic->tex, p0, p1, ImVec2(pic->u0, pic->v0), ImVec2(pic->u1, pic->v1), rgba(255, 255, 255, a), round);
        return;
    }
    float t = half * 0.09f;
    switch (station) {
    case ST_FM: {   // Hyrule FM: two peaks, and a signal over them
        dl->AddRectFilled(p0, p1, rgba(16, 52, 66, a), round);
        auto P = [&](float x, float y) { return ImVec2(c.x + x * half, c.y + y * half); };
        const ImU32 sky = rgba(96, 220, 255, a);
        dl->AddTriangleFilled(P(-0.80f, 0.70f), P(-0.25f, -0.12f), P(0.32f, 0.70f), sky);
        dl->AddTriangleFilled(P(0.02f, 0.70f), P(0.38f, 0.14f), P(0.80f, 0.70f), sky);
        dl->AddTriangleFilled(P(-0.25f, -0.12f), P(-0.07f, 0.15f), P(-0.27f, 0.24f), rgba(16, 52, 66, a * 0.35f));
        for (int i = 1; i <= 2; i++) dl->PathArcTo(P(0, -0.22f), half * 0.27f * i, -2.2f, -0.94f, 24), dl->PathStroke(sky, 0, t);
        dl->AddCircleFilled(P(0, -0.30f), t * 0.9f, sky);
        break;
    }
    case ST_YTM:   // play
        dl->AddRectFilled(p0, p1, rgba(70, 20, 24, a), round);
        dl->AddCircle(c, half * 0.55f, rgba(255, 120, 110, a), 40, t);
        dl->AddTriangleFilled(ImVec2(c.x - half * 0.16f, c.y - half * 0.26f), ImVec2(c.x - half * 0.16f, c.y + half * 0.26f),
                              ImVec2(c.x + half * 0.3f, c.y), rgba(255, 120, 110, a));
        break;
    case ST_OWN: {   // a folder, a note on it
        dl->AddRectFilled(p0, p1, rgba(20, 58, 40, a), round);
        const ImU32 leaf = rgba(130, 230, 160, a), dark = rgba(20, 58, 40, a);
        dl->AddRectFilled(ImVec2(c.x - half * 0.62f, c.y - half * 0.50f), ImVec2(c.x - half * 0.08f, c.y), leaf, half * 0.1f);
        dl->AddRectFilled(ImVec2(c.x - half * 0.62f, c.y - half * 0.36f), ImVec2(c.x + half * 0.62f, c.y + half * 0.50f), leaf, half * 0.1f);
        dl->AddCircleFilled(ImVec2(c.x - half * 0.08f, c.y + half * 0.24f), half * 0.13f, dark);
        dl->AddLine(ImVec2(c.x + half * 0.04f, c.y + half * 0.24f), ImVec2(c.x + half * 0.04f, c.y - half * 0.20f), dark, t);
        dl->AddLine(ImVec2(c.x + half * 0.04f, c.y - half * 0.20f), ImVec2(c.x + half * 0.26f, c.y - half * 0.10f), dark, t * 1.3f);
        break;
    }
    case ST_LIST:   // a note
        dl->AddRectFilled(p0, p1, rgba(52, 30, 78, a), round);
        dl->AddCircleFilled(ImVec2(c.x - half * 0.15f, c.y + half * 0.3f), half * 0.2f, rgba(200, 160, 255, a));
        dl->AddLine(ImVec2(c.x + half * 0.03f, c.y + half * 0.3f), ImVec2(c.x + half * 0.03f, c.y - half * 0.45f), rgba(200, 160, 255, a), t);
        dl->AddLine(ImVec2(c.x + half * 0.03f, c.y - half * 0.45f), ImVec2(c.x + half * 0.38f, c.y - half * 0.3f), rgba(200, 160, 255, a), t * 1.4f);
        break;
    default:   // off: the power sign
        dl->AddRectFilled(p0, p1, rgba(40, 42, 46, a), round);
        dl->PathArcTo(c, half * 0.42f, -1.05f, 4.19f, 32), dl->PathStroke(rgba(190, 195, 200, a), 0, t);
        dl->AddLine(ImVec2(c.x, c.y - half * 0.55f), ImVec2(c.x, c.y - half * 0.05f), rgba(190, 195, 200, a), t);
    }
}

// Tilink Beats' emblem, drawn here: a little dancer in a green pointed cap, one arm thrown forward, one leg kicked
// out (a plain figure of our own: no face, no gear, nobody's drawing)
void logo(ImDrawList *dl, ImVec2 c, float u, float a) {
    auto P = [&](float x, float y) { return ImVec2(c.x + x * u, c.y + y * u); };
    const ImU32 green = rgba(72, 190, 96, a), dark = rgba(34, 120, 62, a), skin = rgba(255, 232, 190, a), boot = rgba(150, 98, 56, a);
    float t = u * 0.15f;
    auto limb = [&](ImVec2 p0, ImVec2 p1, ImVec2 p2, ImU32 col) {
        dl->AddLine(p0, p1, col, t), dl->AddLine(p1, p2, col, t);
        dl->AddCircleFilled(p0, t / 2, col), dl->AddCircleFilled(p1, t / 2, col), dl->AddCircleFilled(p2, t / 2, col);
    };
    limb(P(-0.10f, 0.22f), P(-0.26f, 0.58f), P(-0.16f, 0.92f), skin);    // the leg he stands on
    limb(P(0.14f, 0.22f), P(0.50f, 0.50f), P(0.88f, 0.44f), skin);       // the one kicked out
    dl->AddCircleFilled(P(-0.12f, 0.95f), t * 0.75f, boot), dl->AddCircleFilled(P(0.92f, 0.43f), t * 0.75f, boot);
    limb(P(-0.16f, -0.24f), P(-0.56f, -0.10f), P(-0.50f, -0.50f), skin); // the arm bent back
    limb(P(0.18f, -0.26f), P(0.58f, -0.30f), P(0.96f, -0.38f), skin);    // the one thrown forward
    ImVec2 tunic[4] = {P(-0.20f, -0.34f), P(0.22f, -0.36f), P(0.34f, 0.28f), P(-0.32f, 0.30f)};
    dl->AddConvexPolyFilled(tunic, 4, green);
    dl->AddLine(P(-0.26f, 0.02f), P(0.28f, 0.0f), dark, u * 0.07f);      // (a belt)
    dl->AddCircleFilled(P(0.02f, -0.56f), u * 0.21f, skin);              // the head
    dl->AddTriangleFilled(P(0.26f, -0.66f), P(-0.20f, -0.60f), P(0.02f, -0.92f), green);   // the cap, its tip trailing
    dl->AddTriangleFilled(P(-0.20f, -0.60f), P(0.02f, -0.92f), P(-0.78f, -0.96f), green);
    dl->AddLine(P(0.26f, -0.66f), P(-0.20f, -0.60f), dark, u * 0.08f);
}

void text_centered(ImDrawList *dl, ImFont *f, float size, float cx, float y, ImU32 col, const char *s, float max_w) {
    ImVec2 sz = f->CalcTextSizeA(size, FLT_MAX, 0, s);
    float w = sz.x > max_w ? max_w : sz.x;
    dl->PushClipRect(ImVec2(cx - w / 2, y), ImVec2(cx + w / 2, y + sz.y), true);
    dl->AddText(f, size, ImVec2(cx - w / 2, y), col, s);
    dl->PopClipRect();
}

const char *note_text(int note) {
    return note == ST_NOTE_TUNING ? tr("Tuning...") : note == ST_NOTE_STARTING ? tr("Starting YouTube Music...")
         : note == ST_NOTE_WAITING ? tr("Waiting for YouTube Music") : "";
}
}  // namespace

void tilinkbeats_ui_draw(float W, float H) {
    if (!tilinkbeats_draws()) return;
    TilinkBeatsView v;
    tilinkbeats_view(&v);
    pictures_update(v);
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    ImFont *font = ImGui::GetFont();
    float s = fminf(W / 1280.f, H / 720.f);
    const ImU32 cyan = rgba(96, 220, 255, 1), white = rgba(245, 245, 235, 1), dim = rgba(200, 205, 205, 0.85f);

    if (v.selector && v.count > 0) {
        // the stations in a row, the highlighted one bigger, over a band across the lower part of the screen
        float half = 44 * s, big = 56 * s, gap = 26 * s, cy = H * 0.66f;
        float width = v.count * half * 2 + (v.count - 1) * gap;
        float x = W / 2 - width / 2 + half;
        // (the band fades in above the row and out under the last line of text: no edge shows)
        const ImU32 clear = rgba(0, 0, 0, 0), shade = rgba(0, 0, 0, 0.72f);
        dl->AddRectFilledMultiColor(ImVec2(0, cy - 150 * s), ImVec2(W, cy - 40 * s), clear, clear, shade, shade);
        dl->AddRectFilled(ImVec2(0, cy - 40 * s), ImVec2(W, cy + 170 * s), shade);
        dl->AddRectFilledMultiColor(ImVec2(0, cy + 170 * s), ImVec2(W, cy + 230 * s), shade, shade, clear, clear);
        {   // the radio's emblem and name
            const char *radio = "TILINK BEATS";
            float tw = font->CalcTextSizeA(18 * s, FLT_MAX, 0, radio).x, u = 17 * s, lw = u * 2.3f;
            float x0 = W / 2 - (lw + tw) / 2, ty = cy - 100 * s;
            logo(dl, ImVec2(x0 + u * 0.95f, ty + 10 * s), u, 1);
            dl->AddText(font, 18 * s, ImVec2(x0 + lw, ty), cyan, radio);
        }
        for (int i = 0; i < v.count; i++, x += half * 2 + gap) {
            bool sel = i == v.cursor;
            float h = sel ? big : half;
            ImVec2 c(x, cy);
            tile(dl, v.entry[i], c, h, sel ? 1.0f : 0.55f, v.entry[i] == v.station);
            if (sel) dl->AddRect(ImVec2(c.x - h - 4 * s, c.y - h - 4 * s), ImVec2(c.x + h + 4 * s, c.y + h + 4 * s), cyan, h * 0.2f, 0, 3 * s);
            if (v.entry[i] == v.station && v.station != ST_OFF)   // the tuned one: a dot under it
                dl->AddCircleFilled(ImVec2(c.x, c.y + h + 14 * s), 4 * s, cyan);
        }
        int pick = v.entry[v.cursor];
        const char *name = pick == ST_OFF ? tr("Off") : tilinkbeats_name(pick);
        text_centered(dl, font, 26 * s, W / 2, cy + big + 28 * s, white, name, W * 0.8f);
        if (pick == v.station && pick != ST_OFF) {
            const char *line = v.title[0] ? v.title : note_text(v.note);
            text_centered(dl, font, 18 * s, W / 2, cy + big + 62 * s, dim, line, W * 0.7f);
            if (v.title[0] && v.artist[0]) text_centered(dl, font, 15 * s, W / 2, cy + big + 86 * s, dim, v.artist, W * 0.7f);
        }
        return;
    }

    if (v.toast <= 0 || v.station == ST_OFF) return;
    // the notice: the station and its track, at the left over the bottom of the screen
    float a = v.toast, half = 30 * s, pad = 12 * s;
    const char *line = v.title[0] ? v.title : note_text(v.note);
    float tw = font->CalcTextSizeA(20 * s, FLT_MAX, 0, line).x;
    float aw = v.artist[0] ? font->CalcTextSizeA(15 * s, FLT_MAX, 0, v.artist).x : 0;
    float nw = font->CalcTextSizeA(14 * s, FLT_MAX, 0, tilinkbeats_name(v.station)).x;
    float text_w = fminf(fmaxf(fmaxf(tw, aw), nw), 420 * s);
    ImVec2 p0(28 * s, H - 190 * s), p1(p0.x + pad * 3 + half * 2 + text_w, p0.y + half * 2 + pad * 2);
    dl->AddRectFilled(p0, p1, rgba(8, 14, 18, 0.78f * a), 10 * s);
    dl->AddRect(p0, p1, rgba(96, 220, 255, 0.55f * a), 10 * s, 0, 1.5f * s);
    tile(dl, v.station, ImVec2(p0.x + pad + half, p0.y + pad + half), half, a, true);
    float tx = p0.x + pad * 2 + half * 2, ty = p0.y + pad - 2 * s;
    dl->PushClipRect(ImVec2(tx, p0.y), ImVec2(p1.x - pad, p1.y), true);
    dl->AddText(font, 14 * s, ImVec2(tx, ty), rgba(96, 220, 255, a), tilinkbeats_name(v.station));
    dl->AddText(font, 20 * s, ImVec2(tx, ty + 18 * s), rgba(245, 245, 235, a), line);
    if (v.artist[0]) dl->AddText(font, 15 * s, ImVec2(tx, ty + 44 * s), rgba(200, 205, 205, 0.85f * a), v.artist);
    dl->PopClipRect();
    if (v.volume >= 0) {   // a volume key: the level, as a bar under the notice
        ImVec2 b0(p0.x, p1.y + 6 * s), b1(p1.x, p1.y + 14 * s);
        dl->AddRectFilled(b0, b1, rgba(8, 14, 18, 0.78f * a), 4 * s);
        dl->AddRectFilled(b0, ImVec2(b0.x + (b1.x - b0.x) * v.volume / 100.f, b1.y), rgba(96, 220, 255, a), 4 * s);
    }
}
