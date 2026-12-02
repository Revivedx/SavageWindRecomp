#include "durability_numbers.h"
#include <math.h>
#include <stdio.h>
extern "C" {
#include "../durability_numbers.h"
}

static bool text_occluded(const DurabilitySnapshot &s, float scale, const ImVec2 &display, float tx0, float ty0,
                          float tx1, float ty1) {
    for (int i = 0; i < s.occlude_count && i < DURA_OCCLUDE_MAX; i++) {
        const float *r = s.occlude[i];
        if (!(r[2] > r[0] && r[3] > r[1])) continue;
        float ox0 = display.x * .5f + r[0] * scale;
        float oy0 = display.y * .5f - r[3] * scale;
        float ox1 = display.x * .5f + r[2] * scale;
        float oy1 = display.y * .5f - r[1] * scale;
        if (tx1 > ox0 && tx0 < ox1 && ty1 > oy0 && ty0 < oy1) return true;
    }
    return false;
}

void durability_numbers_draw(const ImGuiIO &io, ImFont *font) {
    if (!font) return;
    DurabilitySnapshot snapshot;
    if (!durability_numbers_read(&snapshot) || snapshot.count <= 0) return;
    float scale = fminf(io.DisplaySize.x / 1280.f, io.DisplaySize.y / (720.f + 2.f * snapshot.extra_y));
    if (!(scale > 0)) return;
    ImDrawList *draw = ImGui::GetForegroundDrawList();
    bool clip = snapshot.clip[2] > snapshot.clip[0] && snapshot.clip[3] > snapshot.clip[1];
    if (clip)
        draw->PushClipRect(ImVec2(io.DisplaySize.x * .5f + snapshot.clip[0] * scale,
                                  io.DisplaySize.y * .5f - snapshot.clip[3] * scale),
                           ImVec2(io.DisplaySize.x * .5f + snapshot.clip[2] * scale,
                                  io.DisplaySize.y * .5f - snapshot.clip[1] * scale),
                           true);
    uint8_t alpha = snapshot.text_alpha ? snapshot.text_alpha : 255;
    ImU32 shadow_col = IM_COL32(8, 10, 8, (170u * (unsigned)alpha) / 255u);
    ImU32 text_col = IM_COL32(245, 246, 232, alpha);
    for (int i = 0; i < snapshot.count; i++) {
        const DurabilityCell &cell = snapshot.cells[i];
        float icon = (cell.y1 - cell.y0) * scale;  // (the icon's height on screen)
        float size = icon * .18f;                  // (a little under the game's own count text in a cell, .28 of its icon)
        if (!(size >= 5.f && size <= 160.f)) continue;
        char text[8];
        if (cell.points % 100 == 0)  // (whole points: "17"; the Master Sword's fractional ones: "9.4")
            snprintf(text, sizeof text, "%d", cell.points / 100);
        else
            snprintf(text, sizeof text, "%d.%d", cell.points / 100, (cell.points % 100) / 10);
        ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0, text);
        float right = io.DisplaySize.x * .5f + cell.x1 * scale - icon * .03f;
        float top = io.DisplaySize.y * .5f - cell.y1 * scale + icon * .02f;
        ImVec2 at(right - extent.x, top);  // (right-aligned: "188" grows to the left, never over the next cell)
        float shadow = size * .06f;
        if (text_occluded(snapshot, scale, io.DisplaySize, at.x, at.y, at.x + extent.x + shadow,
                          at.y + extent.y + shadow))
            continue;
        draw->AddText(font, size, ImVec2(at.x + shadow, at.y + shadow), shadow_col, text);
        draw->AddText(font, size, at, text_col, text);
    }
    if (clip) draw->PopClipRect();
}
