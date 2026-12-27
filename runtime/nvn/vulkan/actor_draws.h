// Accessibility > Outlines: see runtime/nvn/vulkan/actor_draws.c.
#pragma once
#include <stdint.h>
enum { ACTOR_NONE, ACTOR_ENEMY, ACTOR_ITEM };
int actor_draw_kind(uint64_t vertices, uint32_t frame);
const char *actor_draw_file(uint64_t vertices);  // the model file's name, or NULL
