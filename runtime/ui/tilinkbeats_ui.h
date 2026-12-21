// Tilink Beats on screen (runtime/ui/tilinkbeats_ui.mm): the station selector and the now-playing notice.
#pragma once

// Draws them over the game (the overlay's frame; display size in pixels)
#ifdef __cplusplus
extern "C" {
#endif
void tilinkbeats_ui_draw(float display_w, float display_h);
#ifdef __cplusplus
}
#endif
