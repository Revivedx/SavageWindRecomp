// The words of the game's ledge prompt (climbing down from an edge) in the text language, read from the player's own game
// files, for the binding of its own it can have (runtime/hle/bindings.c, D1658). Only a number made from them is kept.
// While they are not known, or when two prompts share them, Interact keeps the prompt.
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "input_bind.h"
#include "rt.h"
#include "services/archive.h"
#include "services/msbt.h"

uint8_t *fs_game_file(const char *path, size_t *out_n);  // runtime/services/fs.c
bool fs_game_files_open(void);
const char *language_text_folder(void);  // runtime/language.c

#define PROMPTS "LayoutMsg/DoCommand_00.msbt"
#define CLIMB_DOWN "0011"  // (the message's label there)

typedef struct { uint32_t climb, all[256]; int n; } Labels;

static void label_add(void *ctx, const char *label, size_t len, const char *text) {
    Labels *l = ctx;
    uint16_t u[65];
    int n = 0;
    for (const uint8_t *s = (const uint8_t *)text; *s && n < 64;) {  // UTF-8 back to the screen's UTF-16
        uint32_t c = *s++;
        int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
        if (more) c &= 0x3f >> more;
        while (more-- && *s) c = c << 6 | (*s++ & 0x3f);
        if (c >= 0x10000) {
            u[n++] = (uint16_t)(0xd800 + ((c - 0x10000) >> 10));
            if (n < 64) u[n++] = (uint16_t)(0xdc00 + ((c - 0x10000) & 0x3ff));
        } else u[n++] = (uint16_t)c;
    }
    u[n] = 0;
    const uint32_t h = n ? act_label_hash(u) : 0;
    if (len == sizeof CLIMB_DOWN - 1 && !memcmp(label, CLIMB_DOWN, len)) l->climb = h;
    else if (l->n < 256) l->all[l->n++] = h;
}

static uint32_t climb_label_read(const char *folder) {
    char path[64], inner[64];
    snprintf(path, sizeof path, "Pack/Bootup_%s.pack", folder);
    snprintf(inner, sizeof inner, "Message/Msg_%s.product.ssarc", folder);
    size_t pn = 0, mn = 0;
    uint8_t *pack = fs_game_file(path, &pn), *msg = NULL;
    uint32_t doff, s, e;
    if (pack && sarc_find(pack, pn, inner, &doff, &s, &e) >= 0 && e >= s && doff + (size_t)e <= pn)
        msg = yaz0_unpack(pack + doff + s, e - s, &mn);
    Labels l = {0};
    if (msg && sarc_find(msg, mn, PROMPTS, &doff, &s, &e) >= 0 && e >= s && doff + (size_t)e <= mn)
        msbt_each(msg + doff + s, e - s, label_add, &l);
    free(msg), free(pack);
    for (int i = 0; i < l.n; i++)
        if (l.all[i] == l.climb) return 0;
    return l.climb;
}

static _Atomic(const char *) wanted;
static atomic_bool busy;

static void *read_thread(void *arg) {
    (void)arg;
    const char *folder = wanted;
    uint32_t label = climb_label_read(folder);
    if (folder == wanted) act_climb_label(label);
    LOG("[act] the ledge prompt's words in %s: %s\n", folder, label ? "found" : "not found, Interact keeps the prompt");
    busy = false;
    return NULL;
}

// Each controller poll. Nothing is read until the prompt has a binding, and then once per text language.
void prompt_text_poll(void) {
    if (!act_climb_bound() || busy || !fs_game_files_open()) return;
    const char *folder = language_text_folder(), *had = wanted;
    if (!folder || (had && !strcmp(had, folder))) return;
    act_climb_label(0);
    wanted = folder;
    busy = true;
    pthread_t t;
    if (pthread_create(&t, NULL, read_thread, NULL) == 0) pthread_detach(t);
    else busy = false;
}
