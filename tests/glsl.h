// As much of GLSL's vectors and functions as runtime/nvn/vulkan/look_passes.h and film_pass.h use, for running its passes on the CPU
#pragma once
#include <cmath>

struct vec2 {
    float x, y;
    vec2(double a, double b) : x((float)a), y((float)b) {}
};
struct vec3 {
    union { float r, x; };
    union { float g, y; };
    union { float b, z; };
    vec3() : r(0), g(0), b(0) {}
    explicit vec3(double a) : r((float)a), g((float)a), b((float)a) {}
    vec3(double x, double y, double z) : r((float)x), g((float)y), b((float)z) {}
};
#define GLSL_OP(o)                                                                            \
    static inline vec2 operator o(vec2 a, vec2 b) { return {a.x o b.x, a.y o b.y}; }          \
    static inline vec2 operator o(vec2 a, double b) { return {a.x o (float)b, a.y o (float)b}; } \
    static inline vec3 operator o(vec3 a, vec3 b) { return {a.r o b.r, a.g o b.g, a.b o b.b}; } \
    static inline vec3 operator o(vec3 a, double b) { return a o vec3(b); }
GLSL_OP(+) GLSL_OP(-) GLSL_OP(*) GLSL_OP(/)
#undef GLSL_OP
static inline vec3 operator-(vec3 a) { return {-a.r, -a.g, -a.b}; }

static inline float abs(float a) { return fabsf(a); }
static inline float exp(float a) { return expf(a); }
static inline float max(float a, float b) { return fmaxf(a, b); }
static inline float min(float a, float b) { return fminf(a, b); }
static inline float sign(float a) { return (float)((a > 0) - (a < 0)); }
static inline float clamp(double a, double lo, double hi) { return fminf(fmaxf((float)a, (float)lo), (float)hi); }
static inline vec3 abs(vec3 a) { return {fabsf(a.r), fabsf(a.g), fabsf(a.b)}; }
static inline vec3 exp(vec3 a) { return {expf(a.r), expf(a.g), expf(a.b)}; }
static inline vec3 log(vec3 a) { return {logf(a.r), logf(a.g), logf(a.b)}; }
static inline vec3 sqrt(vec3 a) { return {sqrtf(a.r), sqrtf(a.g), sqrtf(a.b)}; }
static inline vec3 sign(vec3 a) { return {sign(a.r), sign(a.g), sign(a.b)}; }
static inline vec3 pow(vec3 a, vec3 b) { return {powf(a.r, b.r), powf(a.g, b.g), powf(a.b, b.b)}; }
static inline vec3 max(vec3 a, vec3 b) { return {fmaxf(a.r, b.r), fmaxf(a.g, b.g), fmaxf(a.b, b.b)}; }
static inline vec3 clamp(vec3 a, double lo, double hi) { return {clamp(a.r, lo, hi), clamp(a.g, lo, hi), clamp(a.b, lo, hi)}; }
static inline vec3 mix(vec3 a, vec3 b, vec3 t) { return a * (vec3(1) - t) + b * t; }
static inline float dot(vec3 a, vec3 b) { return a.r * b.r + a.g * b.g + a.b * b.b; }
static inline vec3 mix(vec3 a, vec3 b, float t) { return mix(a, b, vec3(t)); }
static inline vec3 clamp(vec3 a, vec3 lo, vec3 hi) { return {clamp(a.r, lo.r, hi.r), clamp(a.g, lo.g, hi.g), clamp(a.b, lo.b, hi.b)}; }
static inline vec3 step(vec3 edge, vec3 a) { return {a.r < edge.r ? 0.0 : 1.0, a.g < edge.g ? 0.0 : 1.0, a.b < edge.b ? 0.0 : 1.0}; }
static inline float pow(float a, double b) { return powf(a, (float)b); }
static inline vec3 operator*(double a, vec3 b) { return b * a; }
