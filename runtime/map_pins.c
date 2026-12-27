// Cheats > Map > More light beacons (settings.h map_pins, #1729): beacons of our own beside the game's five, placed on the
// game's map at its cursor and drawn by the overlay (ui/menu.mm: on the map, and as columns of light in the world).
// They are kept in PINS_FILE in the save folder (one list for its slots), a line of text each: x, z and the colour. The
// game's own save knows nothing of them.
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "map_pins.h"
#include "rt.h"
#include "services/save_profiles.h"

#define PINS_FILE "savagewind_beacons.txt"

static MapPin pins[MAP_PINS_MAX];
static int npins;
static char from[1024];  // the file they were read from

static void write_file(void) {
    char part[1040];
    if (!from[0]) return;
    if (!npins) {
        remove(from);
        return;
    }
    snprintf(part, sizeof part, "%s.part", from);
    FILE *f = fopen(part, "w");
    bool ok = f != NULL;
    for (int i = 0; ok && i < npins; i++) ok = fprintf(f, "%.1f %.1f %d\n", pins[i].x, pins[i].z, pins[i].colour) > 0;
    if (f && fclose(f)) ok = false;
    if (ok) {
#ifdef _WIN32
        remove(from);  // (rename doesn't replace there)
#endif
        ok = !rename(part, from);
    }
    if (!ok) fprintf(stderr, "[beacons] %d could not be written to %s\n", npins, from);
}

int map_pins(const MapPin **out) {
    const char *dir = sp_session_save_dir();
    char path[sizeof from];
    if (dir && snprintf(path, sizeof path, "%s/" PINS_FILE, dir) < (int)sizeof path && strcmp(path, from)) {
        memcpy(from, path, sizeof from);
        npins = 0;
        FILE *f = fopen(from, "r");
        MapPin p;
        while (f && npins < MAP_PINS_MAX && fscanf(f, "%f %f %d", &p.x, &p.z, &p.colour) == 3)
            if (isfinite(p.x) && isfinite(p.z) && fabsf(p.x) < 20000 && fabsf(p.z) < 20000 && p.colour >= 0)
                p.colour %= MAP_PIN_COLOURS, pins[npins++] = p;
        if (f) fclose(f), LOG("[beacons] %d read\n", npins);
    }
    if (out) *out = pins;
    return npins;
}

int map_pins_near(float x, float z, float reach) {
    int best = -1;
    float d2 = reach * reach;
    for (int i = 0, n = map_pins(NULL); i < n; i++) {
        float dx = pins[i].x - x, dz = pins[i].z - z, d = dx * dx + dz * dz;
        if (d <= d2) d2 = d, best = i;
    }
    return best;
}

bool map_pins_add(float x, float z) {
    int n = map_pins(NULL);
    if (n >= MAP_PINS_MAX || !isfinite(x) || !isfinite(z) || fabsf(x) >= 20000 || fabsf(z) >= 20000) return false;
    pins[n] = (MapPin){x, z, n ? (pins[n - 1].colour + 1) % MAP_PIN_COLOURS : 0};
    npins++;
    write_file();
    return true;
}

void map_pins_remove(int i) {
    if (i < 0 || i >= map_pins(NULL)) return;
    memmove(pins + i, pins + i + 1, (size_t)(npins - i - 1) * sizeof *pins);
    npins--;
    write_file();
}
