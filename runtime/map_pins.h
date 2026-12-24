// Cheats > Map > More light beacons: see runtime/map_pins.c.
#pragma once
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif

#define MAP_PINS_MAX 200
#define MAP_PIN_COLOURS 6
typedef struct { float x, z; int colour; } MapPin;  // (world metres, as CollectPoint)

// All on the render thread. The beacons of the save folder in use (read when it changes): how many.
int map_pins(const MapPin **out);
// The beacon nearest to (x, z) and within `reach` metres, or -1
int map_pins_near(float x, float z, float reach);
// A new one there, in the next colour (false: full), and one taken away. Both write the file at once.
bool map_pins_add(float x, float z);
void map_pins_remove(int i);

#ifdef __cplusplus
}
#endif
