#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float x, y;     // weak-point screen coordinates in pixels
    float radius;   // projected weak-point radius in pixels
    float dist;     // distance to weak point in metres
    bool locked;    // true for the target currently inside the lock cone
} BowAimMarker;

enum { BOW_AIM_MAX_MARKERS = 32 };

// True when any bow headshot assist sub-option is enabled.
bool bow_aim_any_enabled(void);

// Renderer hook (runtime/nvn/vulkan/exec.c): capture the world camera's 4x4 row-major view-projection and proj[5]
// (1 / tan(fovy/2)) while aiming a bow.
void bow_aim_set_camera(const float vp[16], float focal_y);

// UI overlay helpers (runtime/ui/menu.mm).
bool bow_aim_overlay_needed(void);
int bow_aim_overlay_markers(float screen_w, float screen_h, BowAimMarker out[BOW_AIM_MAX_MARKERS]);

// Camera auto-aim pull (runtime/hle/input.c): returns true and writes desired camera stick turn
// (+x = turn right, +y = turn up) to glide the reticle onto the locked enemy weak point while drawing a bow.
bool bow_aim_camera_pull(float *out_vx, float *out_vy);

#ifdef __cplusplus
}
#endif
