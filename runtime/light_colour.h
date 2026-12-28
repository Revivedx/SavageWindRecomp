// Video > Colour > Light colours: the player's colour for each kind of light the game draws, off by default (the game's
// own colours, exactly). The kinds are the ones the game itself tells apart by the colour it gives the light in its
// local light pass (docs/research/ray-tracing.md): lamps and lanterns (LIGHT_LAMP_COLOURS), fires (campfires and
// standing torches, 1 : 0.36 : 0.032 exactly: their light, their flames and their sparks) and the Master Cycle Zero's
// headlight (its own shader). Any other light keeps the game's colour: a fire arrow's burst, burning grass, a cooking
// fire, a blue flame. Lantern glass, paper lanterns, windows and embers are materials and stay too. A colour is one
// 3x3 matrix a kind: for the warm kinds the orange part of the light's colour is swapped for the colour chosen, with a
// saturation and a strength; for the headlight, a white light, a plain tint. A flame takes the hue and keeps its
// shape, a pale core and an edge of the colour. The shaders that draw those lights and flames read it all from a
// small uniform block (maxwell/shader.h LC_BINDING). Live.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { LIGHT_KIND_LAMP, LIGHT_KIND_FIRE, LIGHT_KIND_CYCLE, LIGHT_KIND_COUNT };

// The ready colours: 0 the game's own, then these, then Custom (the kind's own hue and saturation)
typedef struct { const char *name; int hue, saturation; } LightColour;
extern const LightColour g_light_colours[];
extern const int g_light_colour_count;  // (the game's own and Custom included)
#define LIGHT_COLOUR_CUSTOM (g_light_colour_count - 1)

// The colours of the lamps' and lanterns' lights in 1.9.0, as shares of the red: green, blue, and how far off each may
// be. Every people has its own, exactly, and a carried lantern wavers. Read from the light passes at night in every
// village, four stables, Goron City's mines, a shrine and the castle's gate, each light matched with what the map has
// there (docs/research/ray-tracing.md); the nearest other light is the fireflies' 0.786 : 0.087. The Zora's lamps are
// blue and stay. X(green, blue, green's tolerance, blue's): light_colour.c, and the shader's text in
// maxwell/translate.c, whose cache key has the table in it (vulkan/shaders.c xlate_id)
#define LIGHT_LAMP_COLOURS(X)                                                                \
    X(0.5f, 0.2f, 0.03f, 0.03f)      /* Kakariko Village, Lurelin Village, Goron City */      \
    X(0.65f, 0.35f, 0.005f, 0.005f)  /* Hateno Village and its laboratory */                  \
    X(0.78f, 0.4f, 0.005f, 0.005f)   /* Rito Village, the laboratory in Akkala */             \
    X(0.8f, 0.4f, 0.005f, 0.005f)    /* Tarrey Town, the glowing beans in the Deku Tree */    \
    X(0.65f, 0.25f, 0.005f, 0.005f)  /* Gerudo Town, Kara Kara Bazaar */                      \
    X(0.55f, 0.1f, 0.005f, 0.005f)   /* the stables */                                        \
    X(0.6f, 0.2f, 0.005f, 0.005f)    /* Goron City, some of them */                           \
    X(0.8f, 0.1f, 0.005f, 0.005f)    /* the Yiga Clan Hideout, a few in Goron City */         \
    X(0.701f, 0.304f, 0.01f, 0.018f) /* lanterns people carry, Kilton's shop */

// The kind's setting fields (settings.h lamp_colour ..., fire_..., cycle_...): colour, hue, saturation, strength
int *light_colour_fields(int kind);
void light_colour_pick(int kind, int colour);  // (a ready colour sets the kind's hue and saturation; Custom keeps them)
void light_colour_reset(int kind);  // (kind < 0: all)
bool light_colour_any(void);
// The kind's matrix, row-major; false and the identity with the game's own colour
bool light_colour_matrix(int kind, float m[9]);
// The lamps' or the fires' matrix on a light's own colour as the local light pass has it (raytrace.c's list)
void light_colour_apply(float rgb[3]);
// Same, also recognising the torch held in Link's hand by its reach, source size and position relative to Link's feet
// (docs/research/ray-tracing.md). link may be NULL when Link's position isn't available.
void light_colour_apply_at(float rgb[3], const float pos[3], float radius, float size, const float link[3]);
// The block the shaders read: three vec4 rows a kind (xyz the matrix's row); a vec4 a kind for what glows (xyz the
// colour chosen at full strength, w the saturation's scale, below 0 with the game's own colour); a vec4 of the kinds'
// strengths (w: LIGHT_FLAME_PALE); uvec4 (.x: bit k set = kind k has a colour or a strength); then vec4 lc_link
// (xyz: Link's world position, w: 1 when valid, 0 otherwise — used to tell the held torch apart from fire arrows).
// How pale a flame's hot core is under a chosen colour, at 100 % saturation: 0 = the pure colour, 1 = white
#define LIGHT_FLAME_PALE 0.6f
#define LIGHT_COLOUR_BLOCK_BYTES ((LIGHT_KIND_COUNT * 4 + 3) * 16)
void light_colour_block(void *out);
// A number that changes when one of the kinds' settings has: the block is built again only then
uint32_t light_colour_serial(void);

#ifdef __cplusplus
}
#endif
