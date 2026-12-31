// The film pass of eight of the Clarity looks (Video > Colour): an S-curve with a toning layer under it, a spread between
// the channels and a second soft light. Our own code, written from a description of the maths only: the effect it stands
// for has no known author or licence, and whoever wrote this never read it. tests/test_film_pass.cpp compares it with
// 4,080 colours of the original's output.
//
// GLSL, as a string. The test defines FILM_PASS_SOURCE to compile the same lines as C++.
#pragma once
#ifndef FILM_PASS_SOURCE
// (one step: through a second macro, a C macro such as windows.h's max would be expanded into the shader)
#define FILM_PASS_SOURCE(...) static const char k_film_pass_glsl[] = #__VA_ARGS__ "\n";
#endif

FILM_PASS_SOURCE(
// 0 at 0, 1 at 1, steeper in the middle with a bigger n; not clamped outside
float film_curve(float n, float t) {
    float low = 1.0 / (1.0 + exp(0.5 * n));
    return (1.0 / (1.0 + exp(n * (0.5 - t))) - low) / (1.0 - 2.0 * low);
}

// (a root of less than 0 counts as 0: film_pass puts those channels right)
vec3 film_soft_light(float layer, vec3 base) {
    vec3 lift = layer < 0.5 ? base - base * base : sqrt(max(base, vec3(0.0))) - base;
    return base + (2.0 * layer - 1.0) * lift;
}

float film_luminance(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }

// power: of the space it works in; contrast; base_gamma; steepness: of the main curve; layer_gamma: of the toning layer;
// amount: how much of it all is mixed in; spread: between the channels; fade: green and blue drawn together.
// The result isn't clamped: up to about 1.6 in some looks
vec3 film_pass(vec3 colour, float power, float contrast, float base_gamma, float steepness, float layer_gamma, float amount,
               float spread, float fade) {
    vec3 work = contrast * pow(clamp(colour, vec3(0.0), vec3(1.0)), vec3(power));
    vec3 base = pow(work, vec3(1.0 / base_gamma));
    float layer = pow(max(film_curve(1.0, film_luminance(work)), 0.0), 1.0 / layer_gamma);
    vec3 toned = mix(base, film_soft_light(layer, base), amount);
    vec3 f = vec3(film_curve(steepness, toned.x), film_curve(steepness, toned.y), film_curve(steepness, toned.z));
    float cross = fade * (f.z - f.y);
    vec3 mixed = f + spread * (vec3(f.x + f.y + f.z) - 2.0 * f) + vec3(0.0, cross, -cross);
    float top = film_luminance(mixed);
    vec3 lit = film_soft_light(top, mixed);
    if (top >= 0.5) lit = lit * step(vec3(0.0), mixed);
    vec3 back = pow(max(lit, vec3(0.0)), vec3(1.0 / power));
    return mix(base, back, amount);
}
)
