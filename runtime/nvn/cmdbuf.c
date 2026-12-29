// NVN command buffers: commands are recorded as CmdRec records in host memory; the guest-provided command
// memory still drives the game's own memory management and out-of-memory callbacks (see below).
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "benchopt.h"
#include "ksync.h"
#include "nvn.h"
#include "cbreg.h"

#define JUMP_RESERVE (sizeof(CmdRec) + 8)

// Short records (nvn.h CmdRec): for each command, one more than the number of x[] its readers use (0: a full record).
// From runtime/nvn/vulkan/exec.c exec_list and what it hands a record to (draw, bind_changes, lst_op); no command
// listed here reads f[]. CMD_UI_SCOPE is not listed: it carries a pane's position in f[] and the mirror's anchor in
// x[1] (short, both were the next record's bytes: the stamina wheel lost its ring, #1552 #1731). benchopt.h short_cmds
// turns them off.
#define SX(n) ((n) + 1)
static const uint8_t short_x[CMD_COUNT] = {
    [CMD_END] = SX(0), [CMD_CALL] = SX(1), [CMD_BARRIER] = SX(1),
    [CMD_BIND_PROGRAM] = SX(1), [CMD_BIND_BLEND] = SX(0), [CMD_BIND_CHANNEL_MASK] = SX(0), [CMD_BIND_COLOR] = SX(0),
    [CMD_BIND_DEPTH_STENCIL] = SX(0), [CMD_BIND_MULTISAMPLE] = SX(0), [CMD_BIND_POLYGON] = SX(0),
    [CMD_BIND_VERTEX_ATTRIB] = SX(1), [CMD_BIND_VERTEX_STREAM] = SX(1), [CMD_BIND_VERTEX_BUFFERS] = SX(2),
    [CMD_BIND_UNIFORM_BUFFERS] = SX(3), [CMD_BIND_STORAGE_BUFFERS] = SX(3), [CMD_BIND_TEXTURES] = SX(3),
    [CMD_BIND_IMAGES] = SX(3), [CMD_BIND_TEXTURES_DEFERRED] = SX(4),
    [CMD_SET_TEXTURE_POOL] = SX(1), [CMD_SET_SAMPLER_POOL] = SX(1), [CMD_SET_RENDER_TARGETS] = SX(1),
    [CMD_SET_VIEWPORTS] = SX(2), [CMD_SET_SCISSORS] = SX(2), [CMD_SET_DEPTH_RANGES] = SX(2), [CMD_SET_BLEND_COLOR] = SX(0),
    [CMD_SET_STENCIL] = SX(7), [CMD_SET_PRIMITIVE_RESTART] = SX(2), [CMD_SET_DEPTH_CLAMP] = SX(1),
    [CMD_SET_RASTERIZER_DISCARD] = SX(1), [CMD_SET_COPY_STRIDES] = SX(2),
    [CMD_DRAW_ARRAYS] = SX(7), [CMD_DRAW_ELEMENTS] = SX(7), [CMD_UPDATE_UNIFORM_BUFFER] = SX(4),
};
bool g_cmd_short_ok;
static inline uint32_t hdr_size(uint32_t op) {
    return g_cmd_short_ok && OPT_ON(SHORT_CMDS) && op < CMD_COUNT && short_x[op] ? 8u * short_x[op] : (uint32_t)sizeof(CmdRec);
}

// What the game sees and where the records go are kept apart. The game sizes command memory for the GPU commands
// real NVN writes, and the records here are larger: BOTW 1.8.2 measures each display list by recording it once
// ("calc resource"), then allocates exactly that much from the model's heap, which the resource size table sized for
// real NVN; with record sizes the heap runs out and the lists get no memory pool.
// - Guest side: command memory size, used and free, and the out-of-memory callback, count cmd_cost bytes per
//   command, an estimate of what NVN writes for it (kept at or under the real size: memory the game allocates from
//   an estimate that is too small is only accounting, the records do not live there).
// - Host side: records go to shadow storage keyed by the guest memory they are accounted to: the chunk while it is
//   being recorded into, then the part of it that was used. When the game writes commands over that memory again,
//   what was recorded there is dead (on hardware it is overwritten): the lists the first bytes go over at once, the
//   others as the recording reaches them. The memory the game adds is often far more than it records there (BOTW
//   gives each deferred lighting composite's material list a 0x200-byte window, records the 0x18 bytes it measured
//   and packs the next list right after); killing the whole window lost the lists packed there before, which the
//   frame still calls (the composites' material ID, and with it the lighting). Dead blocks are reused three frames later,
//   not at once: the command buffer that recorded there may still chain on from them. Memory added without a guest
//   chunk (a null pool) gets shadow storage of its own.
// - Lists in a memory pool die with it (nvnMemoryPoolFinalize: cmdbuf_pool_gone): on hardware their commands were in
//   that memory. Without this, every list of every model ever unloaded stayed (issue #74: +6-10k shadows a load).
// - A shadow's storage starts small and grows a block at a time: the memory the game adds is often far more than it
//   records there (BOTW adds hundreds of KB where it records a few hundred bytes).
// A command handle is the host address of a list's first record.
static uint32_t cmd_cost(uint32_t op, uint32_t extra) { (void)op; return 8 + ((extra + 3) & ~3u); }

typedef struct { uint8_t *mem; uint64_t size; uint64_t frame; } HBlock;
typedef struct Shadow {
    uint64_t lo, hi;  // the guest memory it stands for (written so far); lo == hi == 0: none
    uint64_t win;     // end of the memory the game added there (0: none)
    uint64_t free_to; // claims below this go over no other live shadow (shadow_claim takes no lock)
    struct Shadow *rb_p, *rb_l, *rb_r;
    struct Shadow *prev, *next;
    uint8_t rb_red;
    bool in_live;
    HBlock *blocks;
    int nblocks, cap;
    int users;        // command buffers recording into it
    bool dead;        // overlapped: out of the live list (freed when its last user leaves)
} Shadow;

static Shadow *g_live_root, *g_live_head;  // shadows of guest memory, sorted by lo, never overlapping
static int g_nlive;
static HBlock *g_free;   // blocks ready for reuse
static int g_nfree, g_capfree;
static uint64_t g_free_bytes;
#define FREE_BUDGET (64ull << 20)  // dead blocks past this go back to the C heap
static HBlock *g_grave;  // dead blocks, oldest first, until three frames have passed
static int g_ngrave, g_capgrave;
static KMutex g_shadow_lock = KMUTEX_INIT;
static NvnCmdBuf *g_command_buffers;
volatile int g_opt_cb_unlink;  // cpuopts bit 2048, mirrored by stage_cpu_publish (exec.c); see rt.h
uint64_t renderer_present_count(void);

static void push_block(HBlock **v, int *n, int *cap, HBlock b) {
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 256;
        *v = realloc(*v, *cap * sizeof **v);
    }
    (*v)[(*n)++] = b;
}

static void block_release(HBlock b) {  // (lock held)
    b.frame = renderer_present_count();
    push_block(&g_grave, &g_ngrave, &g_capgrave, b);
}

static HBlock block_get(uint64_t want) {  // (lock held) a free block that fits without wasting much, or a new one
    uint64_t now = renderer_present_count();
    static int stats = -1;
    static uint64_t stats_at;
    if (stats < 0) stats = getenv("SAVAGEWIND_CMD_STATS") != NULL;
    if (stats && now >= stats_at) {  // (test) what the command records hold, every 600 frames
        uint64_t live = 0;
        for (Shadow *s = g_live_head; s; s = s->next)
            for (int j = 0; j < s->nblocks; j++) live += s->blocks[j].size;
        LOG("[cmdbuf] frame %llu: %d lists' shadows, %llu MB of records; %d free blocks, %llu MB\n",
            (unsigned long long)now, g_nlive, (unsigned long long)(live >> 20), g_nfree,
            (unsigned long long)(g_free_bytes >> 20));
        stats_at = now + 600;
    }
    int k = 0;
    for (; k < g_ngrave && now - g_grave[k].frame >= 3; k++) {
        if (g_free_bytes + g_grave[k].size > FREE_BUDGET) { free(g_grave[k].mem); continue; }
        g_free_bytes += g_grave[k].size;
        push_block(&g_free, &g_nfree, &g_capfree, g_grave[k]);
    }
    if (k) memmove(g_grave, g_grave + k, (g_ngrave -= k) * sizeof *g_grave);
    for (int i = g_nfree - 1; i >= 0; i--)
        if (g_free[i].size >= want && g_free[i].size <= want * 4) {
            HBlock b = g_free[i];
            g_free[i] = g_free[--g_nfree];
            g_free_bytes -= b.size;
            return b;
        }
    want = (want + 0xFF) & ~0xFFull;
    HBlock b = {malloc(want), want, 0};
    if (!b.mem) FATAL("nvn: out of host memory for command records (%llu bytes)\n", (unsigned long long)want);
    return b;
}

static void shadow_kill(Shadow *sh) {  // (lock held; already out of the live list) its records are dead
    for (int i = 0; i < sh->nblocks; i++) block_release(sh->blocks[i]);
    sh->nblocks = 0;
    sh->dead = true;
    if (!sh->users) { free(sh->blocks); free(sh); }
}

static void shadow_unuse(Shadow *sh) {  // (lock held)
    if (!--sh->users && sh->dead) { free(sh->blocks); free(sh); }
}

static void rb_rotate_left(Shadow *x) {
    Shadow *y = x->rb_r;
    x->rb_r = y->rb_l;
    if (y->rb_l) y->rb_l->rb_p = x;
    y->rb_p = x->rb_p;
    if (!x->rb_p) g_live_root = y;
    else if (x == x->rb_p->rb_l) x->rb_p->rb_l = y;
    else x->rb_p->rb_r = y;
    y->rb_l = x;
    x->rb_p = y;
}

static void rb_rotate_right(Shadow *x) {
    Shadow *y = x->rb_l;
    x->rb_l = y->rb_r;
    if (y->rb_r) y->rb_r->rb_p = x;
    y->rb_p = x->rb_p;
    if (!x->rb_p) g_live_root = y;
    else if (x == x->rb_p->rb_r) x->rb_p->rb_r = y;
    else x->rb_p->rb_l = y;
    y->rb_r = x;
    x->rb_p = y;
}

static void rb_insert_fixup(Shadow *z) {
    while (z->rb_p && z->rb_p->rb_red) {
        Shadow *gp = z->rb_p->rb_p;
        if (z->rb_p == gp->rb_l) {
            Shadow *u = gp->rb_r;
            if (u && u->rb_red) {
                z->rb_p->rb_red = 0;
                u->rb_red = 0;
                gp->rb_red = 1;
                z = gp;
            } else {
                if (z == z->rb_p->rb_r) {
                    z = z->rb_p;
                    rb_rotate_left(z);
                }
                z->rb_p->rb_red = 0;
                gp->rb_red = 1;
                rb_rotate_right(gp);
            }
        } else {
            Shadow *u = gp->rb_l;
            if (u && u->rb_red) {
                z->rb_p->rb_red = 0;
                u->rb_red = 0;
                gp->rb_red = 1;
                z = gp;
            } else {
                if (z == z->rb_p->rb_l) {
                    z = z->rb_p;
                    rb_rotate_right(z);
                }
                z->rb_p->rb_red = 0;
                gp->rb_red = 1;
                rb_rotate_left(gp);
            }
        }
    }
    if (g_live_root) g_live_root->rb_red = 0;
}

static void rb_swap_nodes(Shadow *a, Shadow *b) {
    // Swap tree links and colors between a and b without moving payload (external pointers to Shadow stay valid).
    Shadow *ap = a->rb_p, *al = a->rb_l, *ar = a->rb_r;
    uint8_t ac = a->rb_red;
    Shadow *bp = b->rb_p, *bl = b->rb_l, *br = b->rb_r;
    uint8_t bc = b->rb_red;

    if (bp == a) {
        a->rb_p = b;
        b->rb_p = ap;
        if (!ap) g_live_root = b;
        else if (ap->rb_l == a) ap->rb_l = b;
        else ap->rb_r = b;
        if (ar == b) {
            b->rb_l = al; if (al) al->rb_p = b;
            b->rb_r = a;
        } else {
            b->rb_r = ar; if (ar) ar->rb_p = b;
            b->rb_l = a;
        }
        a->rb_l = bl; if (bl) bl->rb_p = a;
        a->rb_r = br; if (br) br->rb_p = a;
    } else if (ap == b) {
        rb_swap_nodes(b, a);
        return;
    } else {
        a->rb_p = bp; a->rb_l = bl; a->rb_r = br;
        b->rb_p = ap; b->rb_l = al; b->rb_r = ar;
        if (!ap) g_live_root = b;
        else if (ap->rb_l == a) ap->rb_l = b;
        else ap->rb_r = b;
        if (!bp) g_live_root = a;
        else if (bp->rb_l == b) bp->rb_l = a;
        else bp->rb_r = a;
        if (al) al->rb_p = b;
        if (ar) ar->rb_p = b;
        if (bl) bl->rb_p = a;
        if (br) br->rb_p = a;
    }
    a->rb_red = bc;
    b->rb_red = ac;
}

static void rb_delete_fixup(Shadow *x, Shadow *xp) {
    while (x != g_live_root && (!x || !x->rb_red)) {
        if (x == xp->rb_l) {
            Shadow *w = xp->rb_r;
            if (w && w->rb_red) {
                w->rb_red = 0;
                xp->rb_red = 1;
                rb_rotate_left(xp);
                w = xp->rb_r;
            }
            if ((!w || !w->rb_l || !w->rb_l->rb_red) && (!w || !w->rb_r || !w->rb_r->rb_red)) {
                if (w) w->rb_red = 1;
                x = xp;
                xp = x->rb_p;
            } else {
                if (!w->rb_r || !w->rb_r->rb_red) {
                    if (w->rb_l) w->rb_l->rb_red = 0;
                    w->rb_red = 1;
                    rb_rotate_right(w);
                    w = xp->rb_r;
                }
                w->rb_red = xp->rb_red;
                xp->rb_red = 0;
                if (w->rb_r) w->rb_r->rb_red = 0;
                rb_rotate_left(xp);
                x = g_live_root;
                break;
            }
        } else {
            Shadow *w = xp->rb_l;
            if (w && w->rb_red) {
                w->rb_red = 0;
                xp->rb_red = 1;
                rb_rotate_right(xp);
                w = xp->rb_l;
            }
            if ((!w || !w->rb_r || !w->rb_r->rb_red) && (!w || !w->rb_l || !w->rb_l->rb_red)) {
                if (w) w->rb_red = 1;
                x = xp;
                xp = x->rb_p;
            } else {
                if (!w->rb_l || !w->rb_l->rb_red) {
                    if (w->rb_r) w->rb_r->rb_red = 0;
                    w->rb_red = 1;
                    rb_rotate_left(w);
                    w = xp->rb_l;
                }
                w->rb_red = xp->rb_red;
                xp->rb_red = 0;
                if (w->rb_l) w->rb_l->rb_red = 0;
                rb_rotate_right(xp);
                x = g_live_root;
                break;
            }
        }
    }
    if (x) x->rb_red = 0;
}

static Shadow *live_lower_bound(uint64_t lo) {  // (lock held) first live shadow not wholly before lo
    Shadow *cur = g_live_root, *res = NULL;
    while (cur) {
        if (cur->hi <= lo && cur->lo < lo) cur = cur->rb_r;
        else { res = cur; cur = cur->rb_l; }
    }
    return res;
}

static void live_insert(Shadow *sh) {  // (lock held) ordered by lo; callers erase overlapping shadows first
    Shadow *p = NULL, *cur = g_live_root;
    bool left = false;
    while (cur) {
        p = cur;
        if (sh->lo < cur->lo) { cur = cur->rb_l; left = true; }
        else { cur = cur->rb_r; left = false; }
    }
    sh->rb_p = p;
    sh->rb_l = sh->rb_r = NULL;
    sh->rb_red = 1;
    if (!p) {
        g_live_root = sh;
        sh->prev = sh->next = NULL;
        g_live_head = sh;
    } else if (left) {
        p->rb_l = sh;
        sh->prev = p->prev;
        sh->next = p;
        if (p->prev) p->prev->next = sh;
        else g_live_head = sh;
        p->prev = sh;
    } else {
        p->rb_r = sh;
        sh->prev = p;
        sh->next = p->next;
        if (p->next) p->next->prev = sh;
        p->next = sh;
    }
    rb_insert_fixup(sh);
    sh->in_live = true;
    g_nlive++;
}

static void live_erase(Shadow *sh) {  // (lock held)
    if (!sh->in_live) return;
    if (sh->prev) sh->prev->next = sh->next;
    else g_live_head = sh->next;
    if (sh->next) sh->next->prev = sh->prev;
    sh->prev = sh->next = NULL;

    if (sh->rb_l && sh->rb_r) {
        Shadow *succ = sh->rb_r;
        while (succ->rb_l) succ = succ->rb_l;
        rb_swap_nodes(sh, succ);
    }
    Shadow *child = sh->rb_l ? sh->rb_l : sh->rb_r;
    Shadow *parent = sh->rb_p;
    uint8_t was_red = sh->rb_red;
    if (child) child->rb_p = parent;
    if (!parent) g_live_root = child;
    else if (sh == parent->rb_l) parent->rb_l = child;
    else parent->rb_r = child;
    if (!was_red && g_live_root) rb_delete_fixup(child, parent);

    sh->rb_p = sh->rb_l = sh->rb_r = NULL;
    sh->rb_red = 0;
    sh->in_live = false;
    g_nlive--;
}

// A command buffer moves from shadow `old` (NULL: none yet), having used `used` guest bytes there, to the shadow
// for guest memory [lo, hi): the same one when the game adds exactly that range again, unless that is the one
// being recorded into (`recording`: its blocks still hold the start of the list); otherwise a new one, and the
// shadows its first bytes go over die (shadow_claim: the others once written over). What `old` stands for shrinks
// to the part used first.
static Shadow *shadow_switch(Shadow *old, uint64_t used, bool recording, uint64_t lo, uint64_t hi) {
    kmutex_lock(&g_shadow_lock);
    if (old && !old->dead && old->lo < old->hi && old->lo + used < old->hi) old->hi = old->lo + used;
    Shadow *sh = NULL;
    if (lo < hi) {
        Shadow *a = live_lower_bound(lo);
        Shadow *same = a && a->lo == lo && a->win == hi ? a : NULL;
        if (same && (same->users == (same == old)) && !(recording && same == old)) sh = same;
        else {
            for (Shadow *cur = a, *nxt; cur && cur->lo <= lo; cur = nxt) {
                nxt = cur->next;
                live_erase(cur);
                shadow_kill(cur);
            }
            sh = calloc(1, sizeof *sh);
            sh->lo = sh->hi = lo;
            sh->win = hi;
            live_insert(sh);
            sh->free_to = sh->next && sh->next->lo < hi ? sh->next->lo : hi;
            if (sh->prev && sh->prev->free_to > lo) sh->prev->free_to = lo;
        }
    } else {
        sh = calloc(1, sizeof *sh);
    }
    sh->users++;
    if (old) shadow_unuse(old);
    kmutex_unlock(&g_shadow_lock);
    return sh;
}

// The command buffer recording into `sh` has written its guest memory up to `end`: lists recorded there before die.
static void shadow_claim(Shadow *sh, uint64_t end) {
    if (end > sh->win) end = sh->win;  // (recording goes on past the window when the game adds no more: accounting only)
    if (end <= sh->hi || sh->dead) return;
    if (end <= sh->free_to) { sh->hi = end; return; }
    kmutex_lock(&g_shadow_lock);
    if (!sh->dead && sh->in_live) {
        for (Shadow *cur = sh->next, *nxt; cur && cur->lo < end; cur = nxt) {
            nxt = cur->next;
            live_erase(cur);
            shadow_kill(cur);
        }
        sh->hi = end;
        sh->free_to = sh->next && sh->next->lo < sh->win ? sh->next->lo : sh->win;
    }
    kmutex_unlock(&g_shadow_lock);
}

static void shadow_leave(Shadow *sh, uint64_t used) {  // (a command buffer is finalized)
    kmutex_lock(&g_shadow_lock);
    if (!sh->dead && sh->lo < sh->hi && sh->lo + used < sh->hi) sh->hi = sh->lo + used;
    shadow_unuse(sh);
    kmutex_unlock(&g_shadow_lock);
}

// A memory pool is finalized: the lists recorded in its memory [lo, hi) are dead.
void cmdbuf_pool_gone(uint64_t lo, uint64_t hi) {
    kmutex_lock(&g_shadow_lock);
    for (Shadow *cur = live_lower_bound(lo), *nxt; cur && cur->lo < hi; cur = nxt) {
        nxt = cur->next;
        live_erase(cur);
        shadow_kill(cur);
    }
    kmutex_unlock(&g_shadow_lock);
}

// Block i of a shadow, at least `want` bytes (blocks past the one in use hold dead records).
static HBlock shadow_block(Shadow *sh, int i, uint64_t want) {
    kmutex_lock(&g_shadow_lock);
    if (i < sh->nblocks && sh->blocks[i].size < want) {
        block_release(sh->blocks[i]);
        sh->blocks[i] = block_get(want);
    }
    while (sh->nblocks <= i) {
        if (sh->nblocks == sh->cap) {
            sh->cap = sh->cap ? sh->cap * 2 : 4;
            sh->blocks = realloc(sh->blocks, sh->cap * sizeof *sh->blocks);
        }
        HBlock nb = block_get(want);  // (before the count goes up: the stats line reads the blocks)
        sh->blocks[sh->nblocks++] = nb;
    }
    HBlock b = sh->blocks[i];
    kmutex_unlock(&g_shadow_lock);
    return b;
}

RT_ON_RESET(cmdbuf_shadow_reset) {  // (reboot: every list is dead; command buffers were guest objects)
    kmutex_lock(&g_shadow_lock);
    while (g_command_buffers) {
        NvnCmdBuf *cb = g_command_buffers;
        g_command_buffers = cb->registry_next;
        free(cb);
    }
    for (Shadow *s = g_live_head, *nxt; s; s = nxt) {
        nxt = s->next;
        for (int k = 0; k < s->nblocks; k++) free(s->blocks[k].mem);
        free(s->blocks);
        free(s);
    }
    g_live_root = g_live_head = NULL;
    g_nlive = 0;
    for (int i = 0; i < g_ngrave; i++) free(g_grave[i].mem);
    g_ngrave = 0;
    kmutex_unlock(&g_shadow_lock);
}

static NvnCmdBuf *cb_of(uint64_t guest) { return HOST(NvnCmdBuf, guest); }

NVN(nvnCommandBufferInitialize) {
    NvnCmdBuf *cb = calloc(1, sizeof *cb);
    cb->guest = A(0);
    kmutex_lock(&g_shadow_lock);
    cb_registry_add(&g_command_buffers, cb);
    kmutex_unlock(&g_shadow_lock);
    SET_HOST(A(0), cb);
    RET(1);
}
NVN(nvnCommandBufferFinalize) {
    NvnCmdBuf *cb = cb_of(A(0));
    kmutex_lock(&g_shadow_lock);
    cb_registry_remove(&g_command_buffers, cb, g_opt_cb_unlink);
    kmutex_unlock(&g_shadow_lock);
    if (cb && cb->shadow) shadow_leave(cb->shadow, cb->gused);
    free(cb);
    SET_HOST(A(0), 0);
}
NVN(nvnCommandBufferSetDebugLabel) { (void)c; }

typedef struct { uint64_t x[8]; float f[4]; } Snap;

// A recorded call supplies all the arguments its header holds. Write them once, keeping zeroed arguments
// for jumps, list boundaries and host UI markers that have no call snapshot.
static CmdRec *raw_rec(uint64_t at, uint32_t op, uint32_t hdr, uint32_t size, const Snap *s) {
    CmdRec *r = (CmdRec *)(uintptr_t)at;
    if (!s) {
        memset(r, 0, hdr);
    } else if (hdr == sizeof(CmdRec)) {
        memcpy(r->x, s->x + 1, sizeof r->x);
        memcpy(r->f, s->f, sizeof r->f);
    } else {
        memcpy(r->x, s->x + 1, hdr - 8u);  // (a short record: the arguments its reader uses)
    }
    r->op = (uint16_t)op;
    r->hdr = (uint16_t)hdr;
    r->size = size;
    return r;
}

// Record into block i of the command buffer's shadow, chaining the list being recorded on to it.
static void use_block(NvnCmdBuf *cb, int i, uint64_t want) {
    HBlock b = shadow_block(cb->shadow, i, want);
    uint64_t h = (uint64_t)(uintptr_t)b.mem;
    if (cb->recording && cb->mem) {  // (rec_cost always leaves JUMP_RESERVE free for this)
        CmdRec *j = raw_rec(cb->mem + cb->used, CMD_JUMP, sizeof(CmdRec), sizeof(CmdRec), NULL);
        j->x[0] = h;
    }
    cb->block = i;
    cb->mem = h;
    cb->size = b.size;
    cb->used = 0;
}

static void use_guest_chunk(NvnCmdBuf *cb, uint64_t gmem, uint64_t gsize) {
    cb->shadow = shadow_switch(cb->shadow, cb->gused, cb->recording, gmem, gmem ? gmem + gsize : 0);
    cb->gmem = gmem;
    cb->gsize = gsize;
    cb->gused = 0;
    // The first block is 0x200 bytes (five commands and the jump) whatever the window's size; more blocks chain on
    // when needed, each twice the last. Sized by the window (8 times it, 0x400-0x4000 bytes) the lists of the Great
    // Plateau held 310 MB and those of four more places 804 MB: 80,000 lists, most a few records in a block of 4 or
    // 16 KB. A record is 80 bytes a command, and BOTW's windows are many times what it records in them.
    (void)gsize;
    use_block(cb, 0, 0x200);
}

NVN(nvnCommandBufferAddCommandMemory) {  // (cmd, pool, offset, size)
    NvnCmdBuf *cb = cb_of(A(0));
    NvnPool *pool = A(1) ? HOST(NvnPool, A(1)) : NULL;
    if (!pool) {
        static int logged;
        if (logged++ < 4) LOG("[nvn] AddCommandMemory(%llx) without a memory pool (offset %llx, size %llx)\n",
                              (unsigned long long)A(0), (unsigned long long)A(2), (unsigned long long)A(3));
    }
    use_guest_chunk(cb, pool ? pool->storage + A(2) : 0, A(3));
}
NVN(nvnCommandBufferAddControlMemory) { (void)c; }
NVN(nvnCommandBufferGetCommandMemorySize) { RET(cb_of(A(0))->gsize); }
NVN(nvnCommandBufferGetCommandMemoryUsed) { RET(cb_of(A(0))->gused); }
NVN(nvnCommandBufferGetCommandMemoryFree) {
    NvnCmdBuf *cb = cb_of(A(0));
    RET(cb->gsize > cb->gused ? cb->gsize - cb->gused : 0);
}
NVN(nvnCommandBufferGetControlMemorySize) { RET(0x10000); }
NVN(nvnCommandBufferGetControlMemoryUsed) { RET(0); }
NVN(nvnCommandBufferGetControlMemoryFree) { RET(0x10000); }
NVN(nvnCommandBufferSetMemoryCallback) { cb_of(A(0))->callback = A(1); }
NVN(nvnCommandBufferGetMemoryCallback) { RET(cb_of(A(0))->callback); }
NVN(nvnCommandBufferSetMemoryCallbackData) { cb_of(A(0))->callback_data = A(1); }
NVN(nvnCommandBufferGetMemoryCallbackData) { RET(cb_of(A(0))->callback_data); }
NVN(nvnCommandBufferSetCommandMemoryCallbackEnabled) { (void)c; }

// Append a host record without touching guest command-memory accounting.
static CmdRec *host_rec(NvnCmdBuf *cb, uint32_t op, uint32_t extra, const Snap *s) {
    uint32_t hdr = hdr_size(op), size = (hdr + extra + 7) & ~7u;
    if (cb->used + size + JUMP_RESERVE > cb->size) {
        uint64_t want = size + JUMP_RESERVE;
        use_block(cb, cb->block + 1, want > cb->size * 2 ? want : cb->size * 2);
    }
    CmdRec *r = raw_rec(cb->mem + cb->used, op, hdr, size, s);
    cb->used += size;
    return r;
}
// Reserve a record costing `cost` guest bytes. May call back into the guest for more memory, so callers snapshot
// their arguments first. When the game adds no more (BOTW gives some command buffers a callback that is a bare
// ret), recording goes on past the guest chunk: only the accounting is over, the records have room.
static CmdRec *rec_cost(Cpu *c, NvnCmdBuf *cb, uint32_t op, uint32_t extra, uint32_t cost, const Snap *s) {
    for (int tries = 0; !cb->shadow || cb->gused + cost > cb->gsize; tries++) {
        if (!cb->callback || tries == 2) {
            if (!cb->shadow) use_guest_chunk(cb, 0, 0);  // never given memory: the records still need a home
            break;
        }
        uint64_t saved[8];
        memcpy(saved, c->x, sizeof saved);
        c->x[0] = cb->guest;
        c->x[1] = 0;  // NVN_COMMAND_BUFFER_MEMORY_EVENT_OUT_OF_COMMAND_MEMORY
        c->x[2] = cost;
        c->x[3] = cb->callback_data;
        guest_call(c, cb->callback);
        memcpy(c->x, saved, sizeof saved);
    }
    cb->gused += cost;
    shadow_claim(cb->shadow, cb->gmem + cb->gused);
    return host_rec(cb, op, extra, s);
}
bool nvn_ui_scope(uint64_t commands, unsigned kind) { return nvn_ui_scope_at(commands, kind, 0); }
bool nvn_ui_scope_at(uint64_t commands, unsigned kind, uint64_t arg) {
    // The native screen can be called before its context is ready. Never dereference a candidate host pointer.
    kmutex_lock(&g_shadow_lock);
    NvnCmdBuf *cb = g_command_buffers;
    while (cb && cb->guest != commands) cb = cb->registry_next;
    kmutex_unlock(&g_shadow_lock);
    if (!cb || !cb->recording || !cb->shadow || !cb->mem) return false;
    // A host marker never allocates guest memory or invokes a guest out-of-memory callback.
    CmdRec *r = host_rec(cb, CMD_UI_SCOPE, 0, NULL);
    r->x[0] = kind;
    r->x[1] = arg;
    return true;
}
bool nvn_ui_pane_x(uint64_t commands, float x, float y, bool screen) {
    kmutex_lock(&g_shadow_lock);
    NvnCmdBuf *cb = g_command_buffers;
    while (cb && cb->guest != commands) cb = cb->registry_next;
    kmutex_unlock(&g_shadow_lock);
    if (!cb || !cb->recording || !cb->shadow || !cb->mem) return false;
    CmdRec *r = host_rec(cb, CMD_UI_SCOPE, 0, NULL);
    r->x[0] = NVN_UI_PANE_X | (screen ? 1u : 0u);
    r->f[0] = x, r->f[1] = y;
    return true;
}

bool nvn_timeline(void);
#define TL(fmt, ...) do { if (nvn_timeline()) LOG("[tl] %.3f %x " fmt "\n", plat_now_ns() / 1e6, kernel_current_thread_handle(), ##__VA_ARGS__); } while (0)
NVN(nvnCommandBufferBeginRecording) {
    NvnCmdBuf *cb = cb_of(A(0));
    TL("record %llx (lr %llx)", (unsigned long long)A(0), (unsigned long long)c->x[30]);
    cb->recording = true;
    CmdRec *first = rec_cost(c, cb, CMD_BARRIER, 0, 0, NULL);  // makes sure memory exists; the list starts here
    cb->start = (uint64_t)(uintptr_t)first;
}
NVN(nvnCommandBufferEndRecording) {
    NvnCmdBuf *cb = cb_of(A(0));
    rec_cost(c, cb, CMD_END, 0, 0, NULL);
    cb->recording = false;
    TL("recorded %llx", (unsigned long long)A(0));
    RET(cb->start);
}
NVN(nvnCommandBufferIsRecording) { RET(cb_of(A(0))->recording); }

// ---- generic recorders
static Snap snap(Cpu *c) {
    Snap s;
    memcpy(s.x, c->x, sizeof s.x);
    for (int i = 0; i < 4; i++) s.f[i] = *(float *)&c->v[i];
    return s;
}
static CmdRec *record(Cpu *c, uint32_t op, uint32_t extra, const Snap *s) {
    return rec_cost(c, cb_of(s->x[0]), op, extra, cmd_cost(op, extra), s);
}
// record with a copy of `len` bytes from the guest pointer in argument `arg`
static CmdRec *record_copy(Cpu *c, uint32_t op, int arg, uint32_t len) {
    Snap s = snap(c);
    CmdRec *r = record(c, op, len, &s);
    if (s.x[arg] && len) memcpy(REC_DATA(r), (void *)(uintptr_t)s.x[arg], len);
    return r;
}
#define PLAIN(name, op) NVN(name) { Snap s = snap(c); record(c, op, 0, &s); }

// ---- state binding
NVN(nvnCommandBufferBindProgram) {
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_BIND_PROGRAM, 0, &s);
    r->x[0] = (uint64_t)(uintptr_t)HOST(NvnProgram, s.x[1]);  // host program
}
NVN(nvnCommandBufferBindBlendState) { record_copy(c, CMD_BIND_BLEND, 1, 8); }
NVN(nvnCommandBufferBindChannelMaskState) { record_copy(c, CMD_BIND_CHANNEL_MASK, 1, 4); }
NVN(nvnCommandBufferBindColorState) { record_copy(c, CMD_BIND_COLOR, 1, 4); }
NVN(nvnCommandBufferBindDepthStencilState) { record_copy(c, CMD_BIND_DEPTH_STENCIL, 1, 8); }
NVN(nvnCommandBufferBindMultisampleState) { record_copy(c, CMD_BIND_MULTISAMPLE, 1, 0x18); }
NVN(nvnCommandBufferBindPolygonState) { record_copy(c, CMD_BIND_POLYGON, 1, 4); }
NVN(nvnCommandBufferBindVertexAttribState) { record_copy(c, CMD_BIND_VERTEX_ATTRIB, 2, (uint32_t)A(1) * 4); }
NVN(nvnCommandBufferBindVertexStreamState) { record_copy(c, CMD_BIND_VERTEX_STREAM, 2, (uint32_t)A(1) * 8); }

// Buffer ranges as they are bound, when the commands run. One with its address outside the game's memory (a list of the
// game's with 0x5000000000 or 0x5000000001 in it, rare and where from still unknown: #640, #1709) becomes an unbound one,
// which every reader of the bindings checks for: its copy, or the motion vectors' of it, ended the game.
void nvn_bind_ranges(void *to, const void *from, uint64_t n, const char *what, uint64_t stage, uint64_t first) {
    uint64_t (*t)[2] = to;
    memcpy(t, from, n * 16);
    for (uint64_t i = 0; i < n; i++) {
        if (!t[i][0]) continue;
        if (t[i][0] >= GUEST_LO && t[i][0] < GUEST_HI) {
            if (t[i][1] > GUEST_HI - t[i][0]) t[i][1] = GUEST_HI - t[i][0];
            continue;
        }
        static int logged;
        if (logged++ < 16)
            LOG("[nvn] %s buffer %llu of stage %llu at %llx (%llu bytes) is outside the game's memory: unbound\n", what,
                (unsigned long long)(first + i), (unsigned long long)stage, (unsigned long long)t[i][0],
                (unsigned long long)t[i][1]);
        t[i][0] = t[i][1] = 0;
    }
}

// (cmd, first, count, const NVNbufferRange*) and the single-binding forms
NVN(nvnCommandBufferBindVertexBuffers) { record_copy(c, CMD_BIND_VERTEX_BUFFERS, 3, (uint32_t)A(2) * 16); }
NVN(nvnCommandBufferBindVertexBuffer) {
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_BIND_VERTEX_BUFFERS, 16, &s);
    r->x[0] = s.x[1]; r->x[1] = 1;
    memcpy(REC_DATA(r), &s.x[2], 16);
}
// (cmd, stage, first, count, const NVNbufferRange*)
NVN(nvnCommandBufferBindUniformBuffers) { record_copy(c, CMD_BIND_UNIFORM_BUFFERS, 4, (uint32_t)A(3) * 16); }
NVN(nvnCommandBufferBindUniformBuffer) {
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_BIND_UNIFORM_BUFFERS, 16, &s);
    r->x[0] = s.x[1]; r->x[1] = s.x[2]; r->x[2] = 1;
    memcpy(REC_DATA(r), &s.x[3], 16);
}
NVN(nvnCommandBufferBindStorageBuffers) { record_copy(c, CMD_BIND_STORAGE_BUFFERS, 4, (uint32_t)A(3) * 16); }
NVN(nvnCommandBufferBindStorageBuffer) {
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_BIND_STORAGE_BUFFERS, 16, &s);
    r->x[0] = s.x[1]; r->x[1] = s.x[2]; r->x[2] = 1;
    memcpy(REC_DATA(r), &s.x[3], 16);
}
// (cmd, stage, first, count, const handle*)
NVN(nvnCommandBufferBindTextures) { record_copy(c, CMD_BIND_TEXTURES, 4, (uint32_t)A(3) * 8); }
// The same arguments, but the handles are read when the commands run (BOTW binds material textures this way)
NVN(nvnCommandBufferBindTexturesDeferred) { Snap s = snap(c); record(c, CMD_BIND_TEXTURES_DEFERRED, 0, &s); }
NVN(nvnCommandBufferBindTexture) {
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_BIND_TEXTURES, 8, &s);
    r->x[0] = s.x[1]; r->x[1] = s.x[2]; r->x[2] = 1;
    memcpy(REC_DATA(r), &s.x[3], 8);
}
NVN(nvnCommandBufferBindImages) { record_copy(c, CMD_BIND_IMAGES, 4, (uint32_t)A(3) * 8); }
NVN(nvnCommandBufferBindImage) {
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_BIND_IMAGES, 8, &s);
    r->x[0] = s.x[1]; r->x[1] = s.x[2]; r->x[2] = 1;
    memcpy(REC_DATA(r), &s.x[3], 8);
}
// Entry points the renderer does not implement: logged on first use, so a game that needs one shows up in the log.
#define UNIMPLEMENTED_ONCE(what) \
    do { \
        static int told_; \
        if (!told_++) LOG("[nvn] CommandBuffer%s called: not implemented\n", what); \
    } while (0)
NVN(nvnCommandBufferBindSeparateTextures) { record_copy(c, CMD_BIND_TEXTURES, 4, (uint32_t)A(3) * 8); }
NVN(nvnCommandBufferBindSeparateTexture) {
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_BIND_TEXTURES, 8, &s);
    r->x[0] = s.x[1]; r->x[1] = s.x[2]; r->x[2] = 1;
    memcpy(REC_DATA(r), &s.x[3], 8);
}
NVN(nvnCommandBufferBindSeparateSamplers) { (void)c; UNIMPLEMENTED_ONCE("BindSeparateSamplers"); }
NVN(nvnCommandBufferBindSeparateSampler) { (void)c; UNIMPLEMENTED_ONCE("BindSeparateSampler"); }
NVN(nvnCommandBufferBindTransformFeedbackBuffers) { (void)c; UNIMPLEMENTED_ONCE("BindTransformFeedbackBuffers"); }
NVN(nvnCommandBufferBindTransformFeedbackBuffer) { (void)c; UNIMPLEMENTED_ONCE("BindTransformFeedbackBuffer"); }
NVN(nvnCommandBufferBindCoverageModulationTable) { (void)c; }

NVN(nvnCommandBufferSetTexturePool) {
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_SET_TEXTURE_POOL, 0, &s);
    r->x[0] = (uint64_t)(uintptr_t)HOST(NvnDescPool, s.x[1]);
}
NVN(nvnCommandBufferSetSamplerPool) {
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_SET_SAMPLER_POOL, 0, &s);
    r->x[0] = (uint64_t)(uintptr_t)HOST(NvnDescPool, s.x[1]);
}

// SetRenderTargets(cmd, n, colors[], colorViews[], depth, depthView)
// extra: { u64 tex[8]; NvnTextureView views[8]; u8 has_view[8]; u64 depth; NvnTextureView dview; u8 has_dview }
typedef struct {
    uint64_t tex[8];
    NvnTextureView views[8];
    uint8_t has_view[8];
    uint64_t depth;
    NvnTextureView dview;
    uint8_t has_dview;
} RtRec;
// Textures in records are host textures, taken when recorded (nvn_texture_host): on hardware a list holds the
// texture's address and shape as they were then. One the game finalizes later (BOTW does, between frames, for render
// targets its display lists keep using) still names its memory: the renderer keeps one image per memory and shape.
NVN(nvnCommandBufferSetRenderTargets) {
    Snap s = snap(c);
    int n = (int)s.x[1];
    if (n > 8) n = 8;
    RtRec rt = {0};
    const uint64_t *colors = (const uint64_t *)(uintptr_t)s.x[2], *views = (const uint64_t *)(uintptr_t)s.x[3];
    for (int i = 0; i < n; i++) {
        rt.tex[i] = colors ? (uint64_t)(uintptr_t)nvn_texture_host(colors[i]) : 0;
        if (views && views[i]) { rt.has_view[i] = 1; memcpy(&rt.views[i], (void *)(uintptr_t)views[i], sizeof(NvnTextureView)); }
    }
    rt.depth = (uint64_t)(uintptr_t)nvn_texture_host(s.x[4]);
    if (s.x[5]) { rt.has_dview = 1; memcpy(&rt.dview, (void *)(uintptr_t)s.x[5], sizeof(NvnTextureView)); }
    CmdRec *r = record(c, CMD_SET_RENDER_TARGETS, sizeof rt, &s);
    r->x[0] = (uint64_t)n;
    memcpy(REC_DATA(r), &rt, sizeof rt);
}

// viewports/scissors/depth ranges
NVN(nvnCommandBufferSetViewports) { record_copy(c, CMD_SET_VIEWPORTS, 3, (uint32_t)A(2) * 16); }
NVN(nvnCommandBufferSetViewport) {
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_SET_VIEWPORTS, 16, &s);
    float v[4] = {(float)(int32_t)s.x[1], (float)(int32_t)s.x[2], (float)(int32_t)s.x[3], (float)(int32_t)s.x[4]};
    r->x[0] = 0; r->x[1] = 1;
    memcpy(REC_DATA(r), v, 16);
}
NVN(nvnCommandBufferSetScissors) { record_copy(c, CMD_SET_SCISSORS, 3, (uint32_t)A(2) * 16); }
NVN(nvnCommandBufferSetScissor) {
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_SET_SCISSORS, 16, &s);
    int32_t v[4] = {(int32_t)s.x[1], (int32_t)s.x[2], (int32_t)s.x[3], (int32_t)s.x[4]};
    r->x[0] = 0; r->x[1] = 1;
    memcpy(REC_DATA(r), v, 16);
}
NVN(nvnCommandBufferSetDepthRanges) { record_copy(c, CMD_SET_DEPTH_RANGES, 3, (uint32_t)A(2) * 8); }
NVN(nvnCommandBufferSetDepthRange) {
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_SET_DEPTH_RANGES, 8, &s);
    r->x[0] = 0; r->x[1] = 1;
    memcpy(REC_DATA(r), s.f, 8);
}
NVN(nvnCommandBufferSetBlendColor) { record_copy(c, CMD_SET_BLEND_COLOR, 1, 16); }
NVN(nvnCommandBufferSetStencilRef) { Snap s = snap(c); CmdRec *r = record(c, CMD_SET_STENCIL, 0, &s); r->x[6] = 0; }
NVN(nvnCommandBufferSetStencilMask) { Snap s = snap(c); CmdRec *r = record(c, CMD_SET_STENCIL, 0, &s); r->x[6] = 1; }
NVN(nvnCommandBufferSetStencilValueMask) { Snap s = snap(c); CmdRec *r = record(c, CMD_SET_STENCIL, 0, &s); r->x[6] = 2; }
PLAIN(nvnCommandBufferSetPrimitiveRestart, CMD_SET_PRIMITIVE_RESTART)
PLAIN(nvnCommandBufferSetAlphaRef, CMD_SET_ALPHA_REF)
PLAIN(nvnCommandBufferSetDepthBounds, CMD_SET_DEPTH_BOUNDS)
PLAIN(nvnCommandBufferSetPolygonOffsetClamp, CMD_SET_POLYGON_OFFSET)
PLAIN(nvnCommandBufferSetLineWidth, CMD_SET_LINE_WIDTH)
PLAIN(nvnCommandBufferSetPointSize, CMD_SET_POINT_SIZE)
PLAIN(nvnCommandBufferSetSampleMask, CMD_SET_SAMPLE_MASK)
PLAIN(nvnCommandBufferSetRenderEnable, CMD_SET_RENDER_ENABLE)
NVN(nvnCommandBufferSetRenderEnableConditional) { (void)c; UNIMPLEMENTED_ONCE("SetRenderEnableConditional"); }
PLAIN(nvnCommandBufferSetDepthClamp, CMD_SET_DEPTH_CLAMP)
PLAIN(nvnCommandBufferSetRasterizerDiscard, CMD_SET_RASTERIZER_DISCARD)
NVN(nvnCommandBufferSetConservativeRasterEnable) { (void)c; }
NVN(nvnCommandBufferSetConservativeRasterDilate) { (void)c; }
NVN(nvnCommandBufferSetSubpixelPrecisionBias) { (void)c; }
NVN(nvnCommandBufferSetViewportSwizzles) { (void)c; }
NVN(nvnCommandBufferSetStencilCullCriteria) { (void)c; }
NVN(nvnCommandBufferSetColorReductionEnable) { (void)c; }
NVN(nvnCommandBufferSetColorReductionThresholds) { (void)c; }
NVN(nvnCommandBufferSetTiledCacheAction) { (void)c; }
NVN(nvnCommandBufferSetTiledCacheTileSize) { (void)c; }
NVN(nvnCommandBufferSetShaderScratchMemory) { (void)c; }
NVN(nvnCommandBufferSetPatchSize) { (void)c; }
NVN(nvnCommandBufferSetInnerTessellationLevels) { (void)c; }
NVN(nvnCommandBufferSetOuterTessellationLevels) { (void)c; }
NVN(nvnCommandBufferSetProgramSubroutines) { (void)c; }
NVN(nvnCommandBufferSaveZCullData) { (void)c; }
NVN(nvnCommandBufferRestoreZCullData) { (void)c; }

static uint64_t copy_row_stride, copy_image_stride;
RT_ON_RESET(cmdbuf_reset) { copy_row_stride = copy_image_stride = 0; }
NVN(nvnCommandBufferSetCopyRowStride) {
    Snap s = snap(c);
    copy_row_stride = s.x[1];
    CmdRec *r = record(c, CMD_SET_COPY_STRIDES, 0, &s);
    r->x[0] = copy_row_stride; r->x[1] = copy_image_stride;
}
NVN(nvnCommandBufferSetCopyImageStride) {
    Snap s = snap(c);
    copy_image_stride = s.x[1];
    CmdRec *r = record(c, CMD_SET_COPY_STRIDES, 0, &s);
    r->x[0] = copy_row_stride; r->x[1] = copy_image_stride;
}
NVN(nvnCommandBufferGetCopyRowStride) { RET(copy_row_stride); }
NVN(nvnCommandBufferGetCopyImageStride) { RET(copy_image_stride); }

// ---- clears
NVN(nvnCommandBufferClearColor) { CmdRec *r = record_copy(c, CMD_CLEAR_COLOR, 2, 16); r->x[5] = 0; }  // (x[5] held the guest's x6)
NVN(nvnCommandBufferClearColori) { CmdRec *r = record_copy(c, CMD_CLEAR_COLOR, 2, 16); r->x[5] = 1; }
NVN(nvnCommandBufferClearColorui) { CmdRec *r = record_copy(c, CMD_CLEAR_COLOR, 2, 16); r->x[5] = 2; }
PLAIN(nvnCommandBufferClearDepthStencil, CMD_CLEAR_DEPTH_STENCIL)
// ClearTexture(cmd, texture, view, region, color, mask)
typedef struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; float color[4]; } ClearTexRec;
static void clear_texture(Cpu *c, int kind) {
    Snap s = snap(c);
    ClearTexRec ct = {0};
    ct.tex = (uint64_t)(uintptr_t)nvn_texture_host(s.x[1]);
    if (s.x[2]) { ct.has_view = 1; memcpy(&ct.view, (void *)(uintptr_t)s.x[2], sizeof ct.view); }
    if (s.x[3]) memcpy(ct.region, (void *)(uintptr_t)s.x[3], sizeof ct.region);
    if (s.x[4]) memcpy(ct.color, (void *)(uintptr_t)s.x[4], 16);
    CmdRec *r = record(c, CMD_CLEAR_TEXTURE, sizeof ct, &s);
    r->x[6] = (uint64_t)kind;
    memcpy(REC_DATA(r), &ct, sizeof ct);
}
NVN(nvnCommandBufferClearTexture) { clear_texture(c, 0); }
NVN(nvnCommandBufferClearTexturei) { clear_texture(c, 1); }
NVN(nvnCommandBufferClearTextureui) { clear_texture(c, 2); }
PLAIN(nvnCommandBufferClearBuffer, CMD_CLEAR_BUFFER)
// DiscardColor(cmdbuf, index): the target's contents become undefined. On the Switch a discarded (compressed)
// target reads back cleared; areas the game then leaves undrawn (e.g. a pit after a floor tile falls away) stay
// black there. Treated as a clear to (0,0,0,0) (SAVAGEWIND_KEEP_DISCARD=1: old no-op behaviour).
NVN(nvnCommandBufferDiscardColor) {
    static int keep = -1, logged;
    if (keep < 0) keep = getenv("SAVAGEWIND_KEEP_DISCARD") != NULL;
    if (logged < 5) { logged++; LOG("[nvn] DiscardColor index %llu%s\n", (unsigned long long)c->x[1], keep ? " (kept)" : " -> clear"); }
    if (keep) return;
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_CLEAR_COLOR, 16, &s);
    memset(REC_DATA(r), 0, 16);
    r->x[2] = 0xF;  // all channels
    r->x[5] = 0;    // float clear
}
NVN(nvnCommandBufferDiscardDepthStencil) { (void)c; }

// ---- draws (all integer arguments fit in x1..x7)
NVN(nvnCommandBufferDrawArrays) { Snap s = snap(c); CmdRec *r = record(c, CMD_DRAW_ARRAYS, 0, &s); r->x[3] = 0; r->x[4] = 1; }
NVN(nvnCommandBufferDrawArraysInstanced) { Snap s = snap(c); record(c, CMD_DRAW_ARRAYS, 0, &s); }
// Debug: SAVAGEWIND_TRACE_COUNT=<n> logs the guest call chain of indexed draws with n indices.
static void trace_draw(Cpu *c, uint64_t count) {
    static long want = -2;
    if (want == -2) want = getenv("SAVAGEWIND_TRACE_COUNT") ? atol(getenv("SAVAGEWIND_TRACE_COUNT")) : -1;
    if (want < 0 || (long)count != want) return;
    static int n;
    if (n++ > 40) return;
    LOG("[trace] draw count %llu lr %llx chain:", (unsigned long long)count, (unsigned long long)c->x[30]);
    uint64_t fp = c->x[29];
    for (int i = 0; i < 14 && fp >= 0x7000000000ull && fp < 0x8000000000ull && (fp & 7) == 0; i++) {
        uint64_t next = *(uint64_t *)(uintptr_t)fp, lr = *(uint64_t *)(uintptr_t)(fp + 8);
        LOG(" %llx", (unsigned long long)lr);
        if (next <= fp) break;
        fp = next;
    }
    LOG("\n");
}

NVN(nvnCommandBufferDrawElements) {
    trace_draw(c, c->x[3]);
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_DRAW_ELEMENTS, 0, &s);
    r->x[4] = 0; r->x[5] = 0; r->x[6] = 1;  // base vertex, base instance, instances
}
NVN(nvnCommandBufferDrawElementsBaseVertex) {
    trace_draw(c, c->x[3]);
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_DRAW_ELEMENTS, 0, &s);
    r->x[5] = 0; r->x[6] = 1;
}
NVN(nvnCommandBufferDrawElementsInstanced) { trace_draw(c, c->x[3]); Snap s = snap(c); record(c, CMD_DRAW_ELEMENTS, 0, &s); }
PLAIN(nvnCommandBufferDrawArraysIndirect, CMD_DRAW_ARRAYS_INDIRECT)
PLAIN(nvnCommandBufferDrawElementsIndirect, CMD_DRAW_ELEMENTS_INDIRECT)
NVN(nvnCommandBufferMultiDrawArraysIndirectCount) { (void)c; UNIMPLEMENTED_ONCE("MultiDrawArraysIndirectCount"); }
NVN(nvnCommandBufferMultiDrawElementsIndirectCount) { (void)c; UNIMPLEMENTED_ONCE("MultiDrawElementsIndirectCount"); }
NVN(nvnCommandBufferDrawTransformFeedback) { (void)c; UNIMPLEMENTED_ONCE("DrawTransformFeedback"); }
NVN(nvnCommandBufferDrawTexture) { (void)c; UNIMPLEMENTED_ONCE("DrawTexture"); }
PLAIN(nvnCommandBufferDispatchCompute, CMD_DISPATCH)
PLAIN(nvnCommandBufferDispatchComputeIndirect, CMD_DISPATCH_INDIRECT)
NVN(nvnCommandBufferBeginTransformFeedback) { (void)c; UNIMPLEMENTED_ONCE("BeginTransformFeedback"); }
NVN(nvnCommandBufferEndTransformFeedback) { (void)c; UNIMPLEMENTED_ONCE("EndTransformFeedback"); }
NVN(nvnCommandBufferPauseTransformFeedback) { (void)c; UNIMPLEMENTED_ONCE("PauseTransformFeedback"); }
NVN(nvnCommandBufferResumeTransformFeedback) { (void)c; UNIMPLEMENTED_ONCE("ResumeTransformFeedback"); }

// ---- copies
typedef struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; } TexRef;
static void tex_ref(TexRef *t, uint64_t tex, uint64_t view, uint64_t region) {
    t->tex = (uint64_t)(uintptr_t)nvn_texture_host(tex);
    if (view) { t->has_view = 1; memcpy(&t->view, (void *)(uintptr_t)view, sizeof t->view); }
    if (region) memcpy(t->region, (void *)(uintptr_t)region, sizeof t->region);
}
NVN(nvnCommandBufferCopyBufferToTexture) {  // (cmd, src, dst, dstView, dstRegion, flags)
    Snap s = snap(c);
    TexRef t = {0};
    tex_ref(&t, s.x[2], s.x[3], s.x[4]);
    CmdRec *r = record(c, CMD_COPY_BUFFER_TO_TEXTURE, sizeof t, &s);
    memcpy(REC_DATA(r), &t, sizeof t);
}
NVN(nvnCommandBufferCopyTextureToBuffer) {  // (cmd, src, srcView, srcRegion, dst, flags)
    Snap s = snap(c);
    TexRef t = {0};
    tex_ref(&t, s.x[1], s.x[2], s.x[3]);
    CmdRec *r = record(c, CMD_COPY_TEXTURE_TO_BUFFER, sizeof t, &s);
    memcpy(REC_DATA(r), &t, sizeof t);
}
NVN(nvnCommandBufferCopyTextureToTexture) {  // (cmd, src, srcView, srcRegion, dst, dstView, dstRegion, flags)
    Snap s = snap(c);
    TexRef t[2] = {{0}};
    tex_ref(&t[0], s.x[1], s.x[2], s.x[3]);
    tex_ref(&t[1], s.x[4], s.x[5], s.x[6]);
    CmdRec *r = record(c, CMD_COPY_TEXTURE_TO_TEXTURE, sizeof t, &s);
    memcpy(REC_DATA(r), t, sizeof t);
}
PLAIN(nvnCommandBufferCopyBufferToBuffer, CMD_COPY_BUFFER_TO_BUFFER)
NVN(nvnCommandBufferDownsample) {
    Snap s = snap(c);
    TexRef t[2] = {{0}};
    tex_ref(&t[0], s.x[1], 0, 0);
    tex_ref(&t[1], s.x[2], 0, 0);
    CmdRec *r = record(c, CMD_DOWNSAMPLE, sizeof t, &s);
    memcpy(REC_DATA(r), t, sizeof t);
}
NVN(nvnCommandBufferDownsampleTextureView) {
    Snap s = snap(c);
    TexRef t[2] = {{0}};
    tex_ref(&t[0], s.x[1], s.x[2], 0);
    tex_ref(&t[1], s.x[3], s.x[4], 0);
    CmdRec *r = record(c, CMD_DOWNSAMPLE, sizeof t, &s);
    memcpy(REC_DATA(r), t, sizeof t);
}
NVN(nvnCommandBufferTiledDownsample) { (void)c; }
NVN(nvnCommandBufferTiledDownsampleTextureView) { (void)c; }
NVN(nvnCommandBufferResolveDepthBuffer) { (void)c; }
// UpdateUniformBuffer(cmd, buffer, size, offset, dataSize, data)
NVN(nvnCommandBufferUpdateUniformBuffer) { record_copy(c, CMD_UPDATE_UNIFORM_BUFFER, 5, (uint32_t)A(4)); }

// ---- synchronization and misc
NVN(nvnCommandBufferFenceSync) {
    // work executes at submit time, so the sync is satisfied once this list has run
    Snap s = snap(c);
    record(c, CMD_FENCE_SYNC, 0, &s);
    extern void nvn_sync_in_list(uint64_t guest);
    nvn_sync_in_list(A(1));
}
PLAIN(nvnCommandBufferWaitSync, CMD_WAIT_SYNC)
PLAIN(nvnCommandBufferBarrier, CMD_BARRIER)
PLAIN(nvnCommandBufferSignalEvent, CMD_SIGNAL_EVENT)
PLAIN(nvnCommandBufferWaitEvent, CMD_WAIT_EVENT)
// (x[2] and x[3], unused by the call: the return addresses of the two frames above it, read off the guest stack's
// frame records, which tell the game's sun occlusion query from its others: vulkan/exec.c report_is_sun)
NVN(nvnCommandBufferReportCounter) {
    Snap s = snap(c);
    CmdRec *r = record(c, CMD_REPORT_COUNTER, 0, &s);
    r->x[2] = r->x[3] = 0;
    uint64_t fp = c->x[29];
    for (int k = 2; k < 4; k++) {
        if (fp < 0x7200000000ull || fp >= 0x7240000000ull || (fp & 7)) break;  // (kernel.h: the guest stacks)
        r->x[k] = *(const uint64_t *)(uintptr_t)(fp + 8);
        fp = *(const uint64_t *)(uintptr_t)fp;
    }
}
NVN(nvnCommandBufferReportValue) { (void)c; UNIMPLEMENTED_ONCE("ReportValue"); }
PLAIN(nvnCommandBufferResetCounter, CMD_RESET_COUNTER)  // (BOTW: before its sun occlusion query)
NVN(nvnCommandBufferCallCommands) { record_copy(c, CMD_CALL, 2, (uint32_t)A(1) * 8); }
NVN(nvnCommandBufferCopyCommands) { record_copy(c, CMD_CALL, 2, (uint32_t)A(1) * 8); }
NVN(nvnCommandBufferInsertDebugMarker) { (void)c; }
NVN(nvnCommandBufferInsertDebugMarkerDynamic) { (void)c; }
NVN(nvnCommandBufferInsertDebugMarkerStatic) { (void)c; }
NVN(nvnCommandBufferPushDebugGroup) { (void)c; }
NVN(nvnCommandBufferPushDebugGroupDynamic) { (void)c; }
NVN(nvnCommandBufferPushDebugGroupStatic) { (void)c; }
NVN(nvnCommandBufferPopDebugGroup) { (void)c; }
NVN(nvnCommandBufferPopDebugGroupId) { (void)c; }
