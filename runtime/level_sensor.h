// Live read of the game's hidden scaling score (ksys::eco::LevelSensor, runtime/level_sensor.c).
#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Reads the current hidden scaling points (mPoints), weapon scaling points (mWeaponPoints), and
// enemy scaling points (mEnemyPoints) from the game's live LevelSensor object. Any output pointer
// may be NULL. Returns false while the world / Ecosystem manager is not initialized or unwinding.
bool level_sensor_read(float *points_out, float *weapon_out, float *enemy_out);

#ifdef __cplusplus
}
#endif
