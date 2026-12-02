// Sun contact shadows (contact.c, Video > Advanced > Sun contact shadows): a short screen-space march toward the sun
// after the scene's lighting, so things that touch the ground or each other get the small shadows the cascades are
// too coarse for.
#pragma once
#include <stdbool.h>

// Every draw, before its pass begins (exec.c draw_): notes the frame's G-buffer, sun shadow mask and lighting
// composite from the bound targets, and darkens the lit scene at the first draw after that composite. flip_y and
// depth_minus_one: the draw's ShaderKey (how its targets hold the picture and its depth).
void contact_draw(bool flip_y, bool depth_minus_one);
// Before a dispatch or a copy (outside any pass): the march, if the composite was the last thing drawn.
void contact_flush(void);
