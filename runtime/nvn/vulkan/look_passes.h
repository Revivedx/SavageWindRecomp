// The passes of Video > Colour's looks (runtime/looks.h), in GLSL: hdr.c puts them into the scene's tone map in place of the
// game's own curve. Each file that includes this says what LOOK_GLSL makes of its text: a string for the shader compiler
// (hdr.c), or the code itself, which tests/test_looks.cpp runs on the CPU against the looks' reference numbers. So: only what
// GLSL and C++ read alike (no swizzles, no preprocessor lines, no commas outside brackets).
//
// The names lk_* are the look's own numbers (looks.h Look): constants in the shader, so the passes it leaves off go away.
// film_pass is film_pass.h's, which goes before this.
// lk_scene(uv) is the scene's light, lk_px the size of one of its pixels.
//
// look_sharpen, look_levels, look_curve and look_vibrance are ports of SweetFX's LumaSharpen, Levels, Curves and Vibrance
// (https://github.com/CeeJayDK/SweetFX):
//   The MIT License (MIT). Copyright (c) 2014 CeeJayDK. The licence's text: third_party/sweetfx/LICENSE.
// The others are this project's own, written from what each effect computes.

LOOK_GLSL(
float look_luma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }
float look_max(vec3 c) { return max(c.r, max(c.g, c.b)); }
float look_min(vec3 c) { return min(c.r, min(c.g, c.b)); }
)

// ---- on the scene's light, before the bloom is added

LOOK_GLSL(
// Eight reads around the pixel: four on the diagonals, four further out on the axes
vec3 look_ring(vec2 uv, float radius) {
    vec2 s = lk_px * radius;
    vec3 sum = lk_scene(uv + s * vec2(1.5, 1.5)) + lk_scene(uv - s * vec2(1.5, 1.5));
    sum = sum + lk_scene(uv + s * vec2(1.5, -1.5)) + lk_scene(uv - s * vec2(1.5, -1.5));
    sum = sum + lk_scene(uv + s * vec2(2.5, 0.0)) + lk_scene(uv - s * vec2(2.5, 0.0));
    return sum + lk_scene(uv + s * vec2(0.0, 2.5)) + lk_scene(uv - s * vec2(0.0, 2.5));
}
// "Fake HDR": the pixel against two rings around it, then a power
vec3 look_local_contrast(vec3 c, vec2 uv) {
    vec3 around = look_ring(uv, lk_ring_outer) * 0.010 - look_ring(uv, lk_ring_inner) * 0.005;
    vec3 more = (c + around) * (lk_ring_outer - lk_ring_inner);
    return pow(abs(c + more), vec3(lk_ring_power)) + more;
}
)

LOOK_GLSL(
// LumaSharpen (SweetFX, "Normal" pattern): the pixel less a 9 tap blur, as a change of brightness, limited
float look_sharpen(vec3 c, vec2 uv) {
    vec2 s = lk_px * (0.5 * lk_sharp_offset);
    vec3 blur = lk_scene(uv + vec2(s.x, -s.y)) + lk_scene(uv - s) + lk_scene(uv + s) + lk_scene(uv + vec2(-s.x, s.y));
    float d = look_luma(c - blur * 0.25) * lk_sharp_strength;
    return clamp(d, -lk_sharp_limit, lk_sharp_limit);
}
)

// ---- tone maps

LOOK_GLSL(
// The game's own curve: 1 - e^-x by brightness, going over to each channel's own as it nears white (hdr.c's sw_sdr_c)
vec3 look_tone_game(vec3 x) {
    float y = dot(x, vec3(0.2989, 0.5866, 0.1144));
    float t = 1.0 - exp(-y);
    vec3 by_light = x * (y > 0.0 ? t / y : 1.0);
    return mix(by_light, vec3(1.0) - exp(-x), vec3(t * t));
}
// A photograph-like curve with bleach (dark and bright parts blended with themselves) and saturation
vec3 look_tone_bleach(vec3 x) {
    vec3 c = clamp(x - lk_fog * (2.55 * lk_defog), 0.0, 1.0);
    c = pow(c * lk_exposure / (vec3(1.0) + c / lk_exposure), vec3(1.0 / lk_gamma));
    float y = look_luma(c);
    vec3 dark = c * (2.0 * y);
    vec3 bright = vec3(1.0) - (vec3(1.0) - c) * (2.0 * (1.0 - y));
    vec3 b = c * lk_bleach;
    c = c + (vec3(1.0) - b) * b * mix(dark, bright, vec3(clamp(10.0 * (y - 0.45), 0.0, 1.0)));
    vec3 d = (c - vec3((c.r + c.g + c.b) / 3.0)) * lk_tone_saturation;
    return (c + d) / (vec3(1.0) + d);
}
// Reinhard's curve on the brightness alone
vec3 look_tone_reinhard(vec3 x) { return pow(x / (1.0 + look_luma(x)), vec3(1.0 / lk_gamma)); }
// John Hable's filmic curve (Uncharted 2), exposure 2, white at 11.2, from the formula he published
vec3 look_hable(vec3 x) {
    vec3 up = x * (x * 0.15 + vec3(0.10 * 0.50)) + vec3(0.20 * 0.02);
    vec3 down = x * (x * 0.15 + vec3(0.50)) + vec3(0.20 * 0.30);
    return up / down - vec3(0.02 / 0.30);
}
vec3 look_tone_hable(vec3 x) {
    return pow(max(look_hable(x * 2.0) / look_hable(vec3(11.2)), vec3(0.0)), vec3(1.0 / lk_gamma));
}
)

// ---- on the picture

LOOK_GLSL(
// Levels (SweetFX): a new black and a new white
vec3 look_levels(vec3 c) { return (c - vec3(lk_black / 255.0)) * (255.0 / (lk_white - lk_black)); }

// Vibrance (SweetFX): more colour, most where there is little
vec3 look_vibrance(vec3 c) {
    vec3 k = lk_vibrance_rgb * lk_vibrance;
    return mix(vec3(look_luma(c)), c, vec3(1.0) + k * (vec3(1.0) - sign(k) * (look_max(c) - look_min(c))));
}

// Curves (SweetFX, "Abs split" on luma and chroma): an S-curve, mixed in at one and a half times its amount as the pack does
vec3 look_curve(vec3 c) {
    vec3 x = c - vec3(0.5);
    return mix(c, x / (vec3(0.5) + abs(x)) + vec3(0.5), vec3(lk_curve * 1.5));
}

// The game's own saturation with the look's amount in place of the scene's (hdr.c's sw_vg)
vec3 look_saturation(vec3 c) {
    float t = (c.r + c.g + c.b) * (2.0 / 3.0) - 1.0;
    return mix(vec3(look_max(c)), c, vec3(1.0 + lk_saturation * (1.0 - t * t)));
}

// Exposure, gamma and vibrance in place of it
vec3 look_exposed(vec3 c) {
    c = clamp(max(c - vec3(lk_crush), vec3(0.0)) * lk_exposure, 0.0, 1.0);
    return look_vibrance(pow(c, vec3(1.0 / lk_gamma)));
}
)

LOOK_GLSL(
// Two-strip Technicolor: three negatives of two channels each, printed over one another through their dyes
vec3 look_technicolor(vec3 c) {
    float r = (c.r * 1.05 + c.g * 0.62) / (lk_strip_negative * lk_strip_power);
    float g = (c.r * 0.30 + c.g) / (lk_strip_negative * lk_strip_power);
    float b = (c.r + c.b * 1.05) / (lk_strip_negative * lk_strip_power);
    vec3 print = (vec3(r) + vec3(0.0, 1.30, 1.0)) * (vec3(g) + vec3(1.0, 0.0, 1.05)) * (vec3(b) + vec3(1.6, 1.6, 0.05));
    return mix(c, print, vec3(lk_strip_amount));
}

// Technicolor by what each channel lacks in the other two
vec3 look_dyes(vec3 c) {
    vec3 n = vec3(1.0) - c;
    vec3 t = c * vec3(n.g * n.b, n.r * n.b, n.g * n.r);
    vec3 s = t * lk_dye_rgb;
    vec3 d = c - vec3(s.g + s.b, s.r + s.b, s.g + s.r) + t * lk_dye_light;
    d = mix(c, d, vec3(lk_dye_amount));
    return mix(vec3((d.r + d.g + d.b) * 0.333), d, vec3(lk_dye_saturation));
}

// Film scan (Cineon): an S-curve for each channel, then the colours. Cemu's pack multiplies the colour by itself where the
// effect it is based on goes to another colour space and back; the looks were made with that, so it is kept.
vec3 look_logistic(vec3 x) { return vec3(1.0) / (vec3(1.0) + exp(-x)); }
vec3 look_film_scan(vec3 c) {
    vec3 at = c * (1.0 - lk_scan_contrast) + vec3(0.5 * lk_scan_contrast);
    float foot = 1.0 / (1.0 + exp(4.0));
    vec3 s = (look_logistic((at - vec3(0.36, 0.36, 0.34)) * 8.0) - vec3(foot)) / (1.0 - 2.0 * foot);
    s = s * s;
    s = mix(vec3(dot(s, vec3(0.30, 0.59, 0.11))), s, vec3(lk_scan_saturation));
    return mix(pow(abs(c), vec3(1.0 / lk_scan_colour)), s * s, vec3(lk_scan_amount));
}

// Shadows, highlights and midtones of each channel
vec3 look_lift_gamma_gain(vec3 c) {
    c = clamp(c * (vec3(1.5) - lk_lift * 0.5) + lk_lift * 0.5 - vec3(0.5), 0.0, 1.0);
    return clamp(pow(c * lk_gain, vec3(1.0) / lk_mid), 0.0, 1.0);
}
)

LOOK_GLSL(
// The whole look: bloom is the bloom's light at the player's strength; sharp: the look's own sharpening may run
vec3 look_picture(vec2 uv, vec3 bloom, bool sharp) {
    vec3 c = lk_scene(uv);
    float edge = 0.0;
    if (lk_sharp_strength > 0.0 && sharp) edge = look_sharpen(c, uv);
    if (lk_ring_on) c = look_local_contrast(c, uv);
    c = c + vec3(edge) + bloom * lk_bloom;
    if (lk_tone == 0) c = look_tone_game(c);
    if (lk_tone == 1) c = look_tone_bleach(c);
    if (lk_tone == 2) c = look_tone_reinhard(c);
    if (lk_tone == 3) c = look_tone_hable(c);
    if (lk_levels_on) c = look_levels(c);
    if (lk_strip_amount > 0.0) c = look_technicolor(c);
    if (lk_dye_amount > 0.0) c = look_dyes(c);
    if (lk_exposed_on) c = look_exposed(c);
    else c = look_saturation(c);
    if (lk_scan_amount > 0.0) c = look_film_scan(c);
    if (lk_film_on) c = film_pass(c, lk_film_power, lk_film_contrast, lk_film_gamma, lk_film_curve, lk_film_tone, lk_film_amount, lk_film_spread, lk_film_fade);
    if (lk_lift_on) c = look_lift_gamma_gain(c);
    if (lk_curve_on) c = look_curve(c);
    if (lk_vibrance_on) c = look_vibrance(c);
    return clamp(c, 0.0, 1.0);
}
)
