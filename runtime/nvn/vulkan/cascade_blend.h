// The sun shadow cascades blended over a band past each cut (cascade_blend.c, #1282)
#pragma once

// A translated fragment shader with the blend, or NULL when it isn't a sun shadow mask with the game's resample block
// (malloc'd: the caller frees it)
char *cascade_blend_glsl(const char *glsl);
