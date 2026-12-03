// Live read of the game's hidden scaling score (ksys::eco::LevelSensor).
//
// BOTW does not store the scaling score in the save file; instead, ksys::gdt::Manager's flag sync
// calls LevelSensor::calc(), which sums (point * count) over the flags listed in
// Ecosystem/LevelSensor.byml and caches the results on LevelSensor:
//   +0x08  float mPoints        (raw hidden score)
//   +0x0c  float mWeaponPoints  (mPoints * Level2WeaponPower)
//   +0x10  float mEnemyPoints   (mPoints * Level2EnemyPower)
// Reading those fields directly from Ecosystem::sInstance->mLevelSensor stays accurate across
// enemy kills, save loads, and mods that customize LevelSensor.byml.
#include <math.h>
#include <stdint.h>

#include "game_sites.h"
#include "kernel.h"
#include "level_sensor.h"
#include "rt.h"

bool level_sensor_read(float *points_out, float *weapon_out, float *enemy_out) {
    uint64_t ls_off = g_site.level_sensor_off;
    if (g_rt_unwind || !g_site.ecosystem_mgr || !ls_off || (ls_off & 7) || ls_off > 0x10000)
        return false;
    uint64_t size = kernel_heap_size();
    if (size < ls_off + 8 || size < 0x14) return false;

    uint64_t eco = *(volatile uint64_t *)(uintptr_t)g_site.ecosystem_mgr;
    if ((eco & 7) || eco < HEAP_BASE || eco - HEAP_BASE > size - (ls_off + 8)) return false;

    uint64_t ls = *(volatile uint64_t *)(uintptr_t)(eco + ls_off);
    if ((ls & 7) || ls < HEAP_BASE || ls - HEAP_BASE > size - 0x14) return false;

    float pts = *(volatile float *)(uintptr_t)(ls + 0x08);
    float wpn = *(volatile float *)(uintptr_t)(ls + 0x0c);
    float enm = *(volatile float *)(uintptr_t)(ls + 0x10);
    if (!isfinite(pts) || pts < 0.0f || !isfinite(wpn) || wpn < 0.0f || !isfinite(enm) || enm < 0.0f)
        return false;

    if (points_out) *points_out = pts;
    if (weapon_out) *weapon_out = wpn;
    if (enemy_out) *enemy_out = enm;
    return true;
}
