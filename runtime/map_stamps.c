// Cheats > Map > More map stamps (settings.h more_stamps): up to 99,999 stamps on the map instead of the game's 100.
//
// The game's map makes an object per marker it can show, 100 of them for the stamps. Those on the map are in a list,
// which the game writes to two flags of the save at each change (MapApp_MapIconNo and MapApp_MapIconPos) and reads back
// when the world loads. The flags are arrays of 200: 100 stamps, the 5 pins and the travel medallion fit.
//   - Every stamp is kept here (all). The map gets more objects when it needs them (grow), but it looks through all of
//     them several times per frame, and the map screen has a fixed number of icons for them (STAMPS_ICONS). So with more
//     stamps than icons, the objects stand for those nearest to the middle of the view and change stamp as it moves
//     (rt_stamps_view). The order of the stamps means nothing.
//   - Saving: what the save's 200 places didn't take (extra) is written to STAMPS_FILE next to the slot's game_data.sav
//     when the game writes that, and read back with it. The file says which 200 it continues (a hash of the two arrays),
//     so it is left aside when the slot holds another save.
// The option only moves the limit for placing one more and the stamp window's two numbers. Those already placed load
// and save whole with it off; the game without Savage Wind keeps the first 100 when its map is next edited.
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "game_sites.h"
#include "hle.h"
#include "map_stamps.h"
#include "rt.h"
#include "services/save_convert.h"
#include "settings.h"

// The map: arrays are count, capacity (+4), pointer (+8); lists are {last, first, count, free node, buffer, capacity}
// with nodes of {object, previous, next}, linked at their second word.
enum { ALL = 0x240, STAMPS = 0x610, SAVED = 0x6a0, NEXT = 0x650, SAVE_PLACES = 0x6d0, ICONS = 0x228, VIEW = 0x850 };
static const uint32_t LISTS[] = {0x250, 0x280, 0x2b0, 0x620, SAVED};  // (those a stamp can be in)
#define NLISTS (sizeof LISTS / sizeof *LISTS)
// VIEW, how the map is shown: where the world's origin is on screen (+0x20, +0x24; the middle of the screen is 0, 0),
// zoom (+0x28) and screen units per world unit without it (+0x60, +0x64)
// A stamp: its icon, position, flags (ON_MAP: placed; the two MOVED ones depend on where), number among the stamps
enum { OBJ_SIZE = 0x50, WIDGET = 8, ICON = 0x1c, POS = 0x28, FLAGS = 0x3c, INDEX = 0x40, ON_MAP = 0x10, MOVED = 0x3000 };
#define ICON_FIRST 27  // the nine figures; the others in the list are the pins and the medallion
#define ICON_LAST 35
#define SET_POS 0xb8  // (in a marker's class: place it there)

typedef struct { int32_t icon; float pos[3]; } Stamp;

static pthread_mutex_t lock;  // (recursive: the game's code called here may come back)
__attribute__((constructor)) static void lock_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&lock, &a);
    pthread_mutexattr_destroy(&a);
}

static Stamp *extra;  // what the save's places didn't take (pins too), as the game last stored or read them
static uint32_t nextra, cap_extra;
static bool loading;  // the game is putting the save's markers on the map

static Stamp *all;        // every stamp
static int32_t *obj_of;   // the object that stands for each: its number among the map's, or -1
static uint32_t nall, cap_all;
static int32_t *stamp_of;  // the stamp each object stands for, or -1
static uint32_t nobjs;
static double mid_x, mid_z, reach;  // the view the objects were chosen for, and how far from its middle they go
static uint32_t seen_all;  // how many stamps there were then
static bool chosen;

static uint8_t blank[OBJ_SIZE];  // a stamp not on the map
static bool have_blank;
static struct { uint64_t map, all, stamps; uint32_t nall, nstamps; } own;  // the game's own arrays, once replaced

RT_ON_RESET(stamps_reset) {
    nextra = nall = nobjs = 0;
    loading = have_blank = chosen = false;
    memset(&own, 0, sizeof own);
}

static bool extra_room(uint32_t n) {
    if (n <= cap_extra) return true;
    Stamp *p = realloc(extra, n * sizeof *p);
    if (!p) return false;
    extra = p, cap_extra = n;
    return true;
}

// ------------------------------------------------------------------ the map's objects
static bool on_map(uint64_t obj) { return LD32(obj + FLAGS) & ON_MAP; }

// The array at `at` with room for n more, in new memory
static uint64_t array_more(uint64_t at, uint32_t n) {
    uint32_t count = LD32(at);
    uint64_t p = (uintptr_t)hle_alloc(8ull * (count + n));
    memcpy((void *)(uintptr_t)p, (void *)(uintptr_t)LD64(at + 8), 8ull * count);
    return p;
}

// At least `want` stamp objects (up to STAMPS_MAX); more than that, so that placing one rarely comes here.
static void grow(uint64_t map, uint32_t want) {
    uint32_t made = LD32(map + STAMPS), to = made + made / 2 + 100;
    if (want <= made || !have_blank) return;
    if (to < want) to = want;
    if (to > STAMPS_MAX) to = STAMPS_MAX;
    if (to <= made) return;
    uint32_t n = to - made, nall = LD32(map + ALL);
    if (own.map != map) {
        own.map = map, own.all = LD64(map + ALL + 8), own.nall = nall;
        own.stamps = LD64(map + STAMPS + 8), own.nstamps = made;
    }
    uint64_t all = array_more(map + ALL, n), stamps = array_more(map + STAMPS, n);
    uint64_t objs = (uintptr_t)hle_alloc((uint64_t)n * OBJ_SIZE);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t o = objs + (uint64_t)i * OBJ_SIZE;
        memcpy((void *)(uintptr_t)o, blank, OBJ_SIZE);
        ST32(o + INDEX, made + i);
        ST64(all + 8ull * (nall + i), o);
        ST64(stamps + 8ull * (made + i), o);
    }
    for (unsigned l = 0; l < NLISTS; l++) {
        uint64_t list = map + LISTS[l], nodes = (uintptr_t)hle_alloc(24ull * n), free_was = LD64(list + 0x18);
        for (uint32_t i = 0; i < n; i++) ST64(nodes + 24ull * i, i + 1 < n ? nodes + 24ull * (i + 1) : free_was);
        ST64(list + 0x18, nodes);
        ST32(list + 0x28, LD32(list + 0x28) + n);
    }
    ST64(map + ALL + 8, all), ST32(map + ALL + 4, nall + n), ST32(map + ALL, nall + n);
    ST64(map + STAMPS + 8, stamps), ST32(map + STAMPS + 4, to), ST32(map + STAMPS, to);
    LOG("[stamps] %u stamp objects (were %u)\n", to, made);
}

// The first stamp from *from on that isn't on the map (0: none)
static uint64_t free_stamp(uint64_t map, uint32_t *from) {
    uint64_t list = LD64(map + STAMPS + 8);
    for (uint32_t made = LD32(map + STAMPS); *from < made; ++*from) {
        uint64_t o = LD64(list + 8ull * *from);
        if (!on_map(o)) return o;
    }
    return 0;
}

static bool in_list(uint64_t list, uint64_t obj) {
    for (uint64_t k = LD64(list + 8); k && k != list; k = LD64(k + 8))
        if (LD64(k - 8) == obj) return true;
    return false;
}

static void list_add(uint64_t list, uint64_t obj) {  // (the game's 1.9.0 0x7000d89f5c, 0x7000e8c95c)
    uint64_t node = LD64(list + 0x18);
    if (!node || (int32_t)LD32(list + 0x10) >= (int32_t)LD32(list + 0x28)) return;
    uint64_t last = LD64(list);
    ST64(list + 0x18, LD64(node));
    ST64(node, obj), ST64(node + 8, last), ST64(node + 16, list);
    ST64(list, node + 8);
    ST64(last + 8, node + 8);
    ST32(list + 0x10, LD32(list + 0x10) + 1);
}

static void call_game(const Cpu *c, uint64_t fn, uint64_t x0, uint64_t x1, uint64_t x2) {
    Cpu call = *c;
    call.x[0] = x0, call.x[1] = x1, call.x[2] = x2;
    guest_call(&call, fn);
}

// ------------------------------------------------------------------ every stamp
static bool is_stamp(int32_t icon) { return icon >= ICON_FIRST && icon <= ICON_LAST; }

static uint64_t object(uint64_t map, uint32_t i) { return LD64(LD64(map + STAMPS + 8) + 8ull * i); }

static bool objects_room(uint32_t n) {
    if (n <= nobjs) return true;
    int32_t *p = realloc(stamp_of, n * sizeof *p);
    if (!p) return false;
    stamp_of = p;
    while (nobjs < n) stamp_of[nobjs++] = -1;
    return true;
}

static bool all_add(const Stamp *s, int32_t obj) {
    if (nall == cap_all) {
        uint32_t cap = cap_all ? cap_all * 2 : 256;
        Stamp *p = realloc(all, cap * sizeof *p);
        if (p) all = p;
        int32_t *q = realloc(obj_of, cap * sizeof *q);
        if (q) obj_of = q;
        if (!p || !q) return false;
        cap_all = cap;
    }
    all[nall] = *s, obj_of[nall] = obj;
    if (obj >= 0) stamp_of[obj] = (int32_t)nall;
    nall++;
    return true;
}

static void all_remove(uint32_t i) {
    if (obj_of[i] >= 0) stamp_of[obj_of[i]] = -1;
    if (i != --nall) {
        all[i] = all[nall], obj_of[i] = obj_of[nall];
        if (obj_of[i] >= 0) stamp_of[obj_of[i]] = (int32_t)i;
    }
}

static Stamp read_object(uint64_t o) {
    Stamp s = {.icon = (int32_t)LD32(o + ICON)};
    memcpy(s.pos, (void *)(uintptr_t)(o + POS), 12);
    return s;
}

// What the player did to the map's objects goes to `all`; what its list holds past the save's places, and the stamps no
// object stands for, to `extra`.
static void take_from_map(uint64_t map) {
    uint32_t n = LD32(map + STAMPS), places = LD32(map + SAVE_PLACES), count = LD32(map + SAVED + 0x10), k = 0, pins = 0;
    if ((int32_t)n <= 0 || !objects_room(n)) return;
    uint8_t *where = calloc(n, 1);  // of each object: 1 in the list, 2 and in the save's places
    Stamp *other = count ? malloc(count * sizeof *other) : NULL;
    if (!where || (count && !other)) {
        free(where), free(other);
        return;
    }
    uint64_t list = map + SAVED;
    for (uint64_t e = LD64(list + 8); e && e != list && k < count; e = LD64(e + 8), k++) {
        uint64_t o = LD64(e - 8);
        Stamp s = read_object(o);
        uint32_t i = LD32(o + INDEX);
        if (!is_stamp(s.icon) || i >= n || object(map, i) != o) {
            if (k >= places) other[pins++] = s;
            continue;
        }
        where[i] = k < places ? 2 : 1;
        if (stamp_of[i] < 0) all_add(&s, (int32_t)i);
        else all[stamp_of[i]] = s;
    }
    for (uint32_t i = 0; i < nobjs; i++)
        if (stamp_of[i] >= 0 && (i >= n || !where[i])) all_remove((uint32_t)stamp_of[i]);
    if (extra_room(nall + pins)) {
        nextra = 0;
        for (uint32_t i = 0; i < pins; i++) extra[nextra++] = other[i];
        for (uint32_t i = 0; i < nall; i++)
            if (obj_of[i] < 0 || where[obj_of[i]] != 2) extra[nextra++] = all[i];
    }
    free(where), free(other);
}

// The game writes the list to the save's flags: keep what they have no room for.
void rt_stamps_store(uint64_t map) {
    pthread_mutex_lock(&lock);
    if (!loading) take_from_map(map);
    pthread_mutex_unlock(&lock);
}

// ------------------------------------------------------------------ the world loads: the markers in the save go on the map
static uint32_t icons(uint64_t map) { return LD32(map + ICONS); }

// Before the game reads the 200 places (every stamp has just been taken off): objects for what the save holds, as far
// as there are icons for them.
void rt_stamps_load(Cpu *c, uint64_t map) {
    (void)c;
    if ((int32_t)LD32(map + STAMPS) <= 0) return;
    pthread_mutex_lock(&lock);
    memcpy(blank, (void *)(uintptr_t)object(map, 0), OBJ_SIZE);
    have_blank = true;
    loading = true;
    uint32_t places = LD32(map + SAVE_PLACES), want = places + nextra;
    if (want > icons(map)) want = icons(map);
    if (want < places) want = places;
    grow(map, want);
    pthread_mutex_unlock(&lock);
}

// ... and after: the rest. The first goes on the map the game's way; the others get its flags and its places in the
// lists, because the game looks through all of those, and writes the whole save again, for each one it adds.
void rt_stamps_loaded(Cpu *c, uint64_t map) {
    pthread_mutex_lock(&lock);
    if (!loading || !objects_room(LD32(map + STAMPS))) {
        loading = false;
        pthread_mutex_unlock(&lock);
        return;
    }
    if (LD32(map + SAVED + 0x10) != LD32(map + SAVE_PLACES)) nextra = 0;  // (a save with room left)
    uint32_t at = 0, made = 0, flags = 0, left = icons(map), n = g_site.stamp_add ? nextra : 0;
    bool in[NLISTS] = {0};
    nall = 0, chosen = false;
    for (uint32_t i = 0; i < nobjs; i++) stamp_of[i] = -1;
    for (uint32_t i = 0; i < LD32(map + STAMPS); i++) left -= left && on_map(object(map, i));
    for (uint32_t i = 0; i < n; i++) {
        const Stamp *s = &extra[i];
        uint64_t pos = (uintptr_t)s->pos;
        if (!is_stamp(s->icon)) {
            call_game(c, g_site.stamp_add, map, (uint32_t)s->icon, pos);
            continue;
        }
        uint64_t o = left ? free_stamp(map, &at) : 0;
        if (o && !made) {
            ST64(map + NEXT, o);
            call_game(c, g_site.stamp_add, map, (uint32_t)s->icon, pos);
            flags = LD32(o + FLAGS) & ~MOVED;
            for (unsigned l = 0; l < NLISTS; l++) in[l] = in_list(map + LISTS[l], o);
        } else if (o) {
            call_game(c, LD64(LD64(o) + SET_POS), o, pos, 0);
            ST32(o + ICON, (uint32_t)s->icon);
            ST32(o + FLAGS, (LD32(o + FLAGS) & MOVED) | flags);
            for (unsigned l = 0; l < NLISTS; l++)
                if (in[l]) list_add(map + LISTS[l], o);
        }
        if (o && on_map(o)) made++, left--;
        else all_add(s, -1);
    }
    if (n) ST64(map + NEXT, free_stamp(map, &at));
    loading = false;
    take_from_map(map);
    if (n) LOG("[stamps] %u stamps, %u of them past the save's places (%u to put)\n", nall, nextra, n);
    pthread_mutex_unlock(&lock);
}

// ------------------------------------------------------------------ more stamps than the map screen has icons for
static float nth(float *v, uint32_t n, uint32_t k) {  // the k-th smallest (v is reordered)
    uint32_t lo = 0, hi = n - 1;
    while (lo < hi) {
        float p = v[lo + (hi - lo) / 2];
        uint32_t i = lo, j = hi;
        for (;;) {
            while (v[i] < p) i++;
            while (v[j] > p) j--;
            if (i >= j) break;
            float t = v[i];
            v[i++] = v[j], v[j--] = t;
        }
        if (k <= j) hi = j;
        else lo = j + 1;
    }
    return v[k];
}

static uint64_t next_free(uint64_t map) {
    uint64_t next = LD64(map + NEXT);
    if (!next) {
        uint32_t made = LD32(map + STAMPS);
        grow(map, made + 1);
        ST64(map + NEXT, next = free_stamp(map, &made));
    }
    return next;
}

// This object stands for another stamp from now on (its icon is given again by the map screen).
static void stand_for(Cpu *c, uint64_t map, uint32_t obj, uint32_t stamp) {
    uint64_t o = object(map, obj);
    if (LD64(o + WIDGET)) call_game(c, g_site.stamp_icon, o, 0, 0);
    Stamp *tmp = &all[stamp];
    call_game(c, LD64(LD64(o) + SET_POS), o, (uintptr_t)tmp->pos, 0);
    ST32(o + ICON, (uint32_t)tmp->icon);
    ST32(o + FLAGS, LD32(o + FLAGS) | 0x4000);
    stamp_of[obj] = (int32_t)stamp, obj_of[stamp] = (int32_t)obj;
}

// The map screen, each frame, before it gives icons to the stamps that have none.
void rt_stamps_view(Cpu *c, uint64_t map) {
    uint32_t have = icons(map), placed = 0;
    pthread_mutex_lock(&lock);
    uint32_t n = LD32(map + STAMPS);
    if (n > nobjs) n = nobjs;
    for (uint32_t i = 0; i < n; i++)
        placed += stamp_of[i] >= 0;
    if ((nall <= have && placed >= nall) || !have || !g_site.stamp_icon || !g_site.stamp_add || loading) {
        chosen = false;
        pthread_mutex_unlock(&lock);
        return;
    }
    if (have > nall) have = nall;
    const float *v = (const float *)(uintptr_t)(map + VIEW);
    double sx = v[0x28 / 4] * v[0x60 / 4], sz = v[0x28 / 4] * v[0x64 / 4];
    double x = sx ? -v[0x20 / 4] / sx : 0, z = sz ? v[0x24 / 4] / sz : 0;
    // (looked at again when one is placed or removed too: the one placed takes the icon of the farthest)
    bool same = chosen && nall == seen_all &&
                fabs(x - mid_x) < reach / 8 && fabs(z - mid_z) < reach / 8 * 9 / 16;
    seen_all = nall;
    float *far = same ? NULL : malloc(2ull * nall * sizeof *far);
    uint8_t *near = same ? NULL : calloc(nall, 1);
    if (far && near) {
        for (uint32_t i = 0; i < nall; i++)
            far[i] = (float)fmax(fabs(all[i].pos[0] - x), fabs(all[i].pos[2] - z) * 16 / 9);
        memcpy(far + nall, far, nall * sizeof *far);
        float most = nth(far + nall, nall, have - 1);
        uint32_t got = 0, next = 0;
        for (uint32_t i = 0; i < nall; i++) if (far[i] < most) near[i] = 1, got++;
        for (uint32_t i = 0; i < nall && got < have; i++) if (far[i] == most) near[i] = 1, got++;
        // The near ones without an icon go to the objects that have one and stand for a far stamp
        for (uint32_t i = 0; i < n; i++) {
            if (stamp_of[i] < 0 || near[stamp_of[i]] || !LD64(object(map, i) + WIDGET)) continue;
            while (next < nall && !(near[next] && (obj_of[next] < 0 || !LD64(object(map, (uint32_t)obj_of[next]) + WIDGET)))) next++;
            if (next == nall) break;
            uint32_t was = (uint32_t)stamp_of[i];
            int32_t other = obj_of[next];
            obj_of[was] = -1;
            stand_for(c, map, i, next);
            if (other >= 0) stand_for(c, map, (uint32_t)other, was);
            next++;
        }
        // ... those still without an object, to any other that stands for a far one
        next = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (stamp_of[i] < 0 || near[stamp_of[i]]) continue;
            while (next < nall && !(near[next] && obj_of[next] < 0)) next++;
            if (next == nall) break;
            obj_of[stamp_of[i]] = -1;
            stand_for(c, map, i, next++);
        }
        // ... and when there are fewer objects than icons (some stamps were removed), to new ones, a few at a time
        uint32_t added = 0;
        loading = true;
        for (next = 0; next < nall && placed < have && added < 32; next++) {
            if (!near[next] || obj_of[next] >= 0) continue;
            uint64_t o = next_free(map);
            uint32_t i = o ? LD32(o + INDEX) : 0;
            if (!o || !objects_room(LD32(map + STAMPS)) || object(map, i) != o) break;
            Stamp s = all[next];
            call_game(c, g_site.stamp_add, map, (uint32_t)s.icon, (uintptr_t)s.pos);
            if (!on_map(o)) break;
            stamp_of[i] = (int32_t)next, obj_of[next] = (int32_t)i;
            placed++, added++;
        }
        loading = false;
        if (added) take_from_map(map);
        mid_x = x, mid_z = z, reach = most, chosen = placed >= have || !added;
    }
    free(far), free(near);
    pthread_mutex_unlock(&lock);
}

// The map goes away: it gets its own arrays back, to take apart only what it made.
void rt_stamps_free(uint64_t map) {
    nall = nobjs = 0, chosen = false;
    if (own.map != map) return;
    ST64(map + ALL + 8, own.all), ST32(map + ALL, own.nall), ST32(map + ALL + 4, own.nall);
    ST64(map + STAMPS + 8, own.stamps), ST32(map + STAMPS, own.nstamps), ST32(map + STAMPS + 4, own.nstamps);
    memset(&own, 0, sizeof own);
    have_blank = false;
}

// ------------------------------------------------------------------ the limit
static uint32_t limit(void) { return g_settings.more_stamps ? STAMPS_MAX : STAMPS_GAME; }

// (asked only by the stamp window, when it writes the number)
static uint32_t g_written;
uint32_t rt_stamps_max(uint32_t made) {
    (void)made;
    return g_written = limit();
}
int rt_stamps_max_moved(void) { return g_written != limit(); }

// used: of the map's objects (there may be more stamps)
uint32_t rt_stamps_left(uint32_t used) {
    if (used < nall) used = nall;
    return used < limit() ? limit() - used : 0;
}

// The object the map screen asks for before it lets a stamp be placed (0: no more).
uint64_t rt_stamp_next(uint64_t map) {
    return nall < limit() ? next_free(map) : 0;
}

// ------------------------------------------------------------------ STAMPS_FILE
// Header, then the stamps. Little endian, as the save.
typedef struct { char magic[8]; uint64_t save; uint32_t count, zero; } Header;
static const char MAGIC[8] = {'S', 'W', 'S', 'T', 'A', 'M', 'P', '1'};

// The hash of the two arrays in a game_data.sav (entries of crc32 of the flag's name, value); 0: none there
static uint64_t save_hash(const uint8_t *d, size_t size) {
    uint64_t h = 0xcbf29ce484222325ull;
    uint32_t found = 0;
    for (size_t i = 0xc; i + 8 <= size; i += 8) {
        uint32_t name;
        memcpy(&name, d + i, 4);
        if (name != 0x9383490e && name != 0xea9def3f) continue;  // MapApp_MapIconNo, MapApp_MapIconPos
        for (int b = 0; b < 8; b++) h = (h ^ d[i + b]) * 0x100000001b3ull;
        found++;
    }
    return found ? h : 0;
}

static uint8_t *read_all(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t *d = NULL;
    long n = fseek(f, 0, SEEK_END) ? -1 : ftell(f);
    if (n > 0 && n <= 64 << 20 && !fseek(f, 0, SEEK_SET) && (d = malloc((size_t)n)) && fread(d, 1, (size_t)n, f) != (size_t)n) {
        free(d);
        d = NULL;
    }
    fclose(f);
    *size = d ? (size_t)n : 0;
    return d;
}

// The stamps file in a folder, if it continues that save: into `extra`
static bool file_load(const char *dir, int dirlen, uint64_t save) {
    char path[1200];
    if (snprintf(path, sizeof path, "%.*s/" STAMPS_FILE, dirlen, dir) >= (int)sizeof path) return false;
    size_t size;
    uint8_t *d = read_all(path, &size);
    if (!d) return false;
    Header h;
    bool ok = size >= sizeof h && (memcpy(&h, d, sizeof h), !memcmp(h.magic, MAGIC, 8)) && h.save == save &&
              h.count <= STAMPS_MAX + 6 && size == sizeof h + h.count * sizeof(Stamp);
    if (ok && (ok = extra_room(h.count))) memcpy(extra, d + sizeof h, h.count * sizeof(Stamp)), nextra = h.count;
    if (ok) LOG("[stamps] %u read from %s\n", nextra, path);
    else LOG("[stamps] %s is not of this save\n", path);
    free(d);
    return ok;
}

static int folder_len(const char *file) {
    const char *e = strrchr(file, '/');
    return e ? (int)(e - file) : 0;
}

void map_stamps_save_read(const char *game_data, const uint8_t *data, size_t size, const char *from) {
    uint8_t *own_data = NULL;
    if (!data) data = own_data = read_all(game_data, &size);
    uint64_t save = data ? save_hash(data, size) : 0;
    free(own_data);
    int dir = folder_len(game_data);
    pthread_mutex_lock(&lock);
    nextra = 0;
    if (save && !(from && file_load(from, (int)strlen(from), save)) && !file_load(game_data, dir, save) && from && dir > 2)
        for (char slot = '0'; slot < '8'; slot++) {  // (a checkpoint that is still in a slot, loaded through another)
            char other[1200];
            if (snprintf(other, sizeof other, "%.*s/%c", dir - 2, game_data, slot) < (int)sizeof other &&
                file_load(other, (int)strlen(other), save)) break;
        }
    pthread_mutex_unlock(&lock);
}

void map_stamps_save_written(const char *game_data) {
    char path[1200], part[1210];
    int dir = folder_len(game_data);
    if (snprintf(path, sizeof path, "%.*s/" STAMPS_FILE, dir, game_data) >= (int)sizeof path) return;
    pthread_mutex_lock(&lock);
    Header h = {.count = nextra};
    Stamp *copy = nextra ? malloc(nextra * sizeof *copy) : NULL;
    if (copy) memcpy(copy, extra, nextra * sizeof *copy);
    pthread_mutex_unlock(&lock);
    if (!h.count) {
        remove(path);
        return;
    }
    size_t size;
    uint8_t *d = read_all(game_data, &size);
    h.save = d ? save_hash(d, size) : 0;
    free(d);
    memcpy(h.magic, MAGIC, 8);
    snprintf(part, sizeof part, "%s.part", path);
    FILE *f = copy && h.save ? fopen(part, "wb") : NULL;
    bool ok = f && fwrite(&h, sizeof h, 1, f) == 1 && fwrite(copy, sizeof *copy, h.count, f) == h.count;
    if (f && fclose(f)) ok = false;
    if (ok) {
#ifdef _WIN32
        remove(path);  // (rename doesn't replace there)
#endif
        ok = !rename(part, path);
    }
    if (ok) LOG("[stamps] %u written to %s\n", h.count, path);
    else fprintf(stderr, "[stamps] %u stamps could not be written to %s\n", h.count, path);
    free(copy);
}
