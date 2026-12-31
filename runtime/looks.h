// Video > Colour > Clarity: ready-made pictures in place of the game's own tone map, from the presets of Cemu's Clarity graphic
// pack for this game (CC0 1.0; each by its named creator). nvn/vulkan/look_passes.h has the passes, hdr.c puts them into the
// shader, and exec.c picks it for the draw. Off (0) is the game's own picture: nothing of this runs.
#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { LOOK_TONE_GAME, LOOK_TONE_BLEACH, LOOK_TONE_REINHARD, LOOK_TONE_HABLE };

typedef struct {
    const char *id, *name;  // the ini's name (clarity), the one shown
    float bloom;            // times the game's
    float ring_power, ring_inner, ring_outer;  // local contrast ("fake HDR"); power 0: off
    float sharp_strength, sharp_limit, sharp_offset;  // LumaSharpen; strength 0: off
    int tone;               // LOOK_TONE_*
    float exposure, gamma, bleach, defog, fog[3], tone_saturation;
    float black, white;     // Levels, 0..255; white 0: off
    float strip_amount, strip_power, strip_negative;  // Technicolor
    float dye_amount, dye_rgb[3], dye_light, dye_saturation;  // Technicolor 2
    bool exposed;           // exposure, gamma and vibrance (with crush) in place of the game's saturation
    float crush, saturation;
    float scan_amount, scan_contrast, scan_saturation, scan_colour;  // DPX
    bool film;              // the film pass
    float film_power, film_contrast, film_gamma, film_curve, film_tone, film_amount, film_spread, film_fade;
    float lift[3], mid[3], gain[3];  // Lift Gamma Gain; gain[0] 0: off
    float curve;            // Curves; 0: off
    bool vibrant;           // Vibrance at the end
    float vibrance, vibrance_rgb[3];
} Look;

enum { LOOK_MOST = 20 };  // (the last one's number)

int look_count(void);          // Off included
const Look *look_at(int i);    // NULL for Off and past the end
const char *look_name(int i);  // as shown ("Off" is translated by the caller)
const char *look_id(int i);    // as stored ("off")
int look_index(const char *id);  // 0 (Off) when not known

// The look's numbers as the shader's constants, lk_*. The length, or -1 when it doesn't fit.
int look_constants(const Look *l, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
