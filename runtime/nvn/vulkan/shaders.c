// Translated NVN programs (with their cache), shader modules, descriptor layouts from the SPIR-V itself, built-in
// shaders. GLSL -> SPIR-V is in spirv.c.
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#include "../../hash.h"
#include "../../light_colour.h"
#include "../../platform.h"
#include "../shader_archive.h"
#include "shaders.h"

// What the translated shaders depend on besides their binaries: the translator's sources (maxwell_translator_id)
// and the GLSL -> SPIR-V step's (vk_spirv_id). Caches built from translated shaders (cache/xlate, the pipeline cache,
// the pipeline list) are valid for one value of this only; both ids are hashes of those sources (Makefile), so
// builds that do not change them keep the caches. The device-dependent switches a translation also depends on
// (maxwell_translation_variant) are not in it: cache/xlate records them per file, and the pipeline caches and list
// hold their entries by content, so a change of the switches costs the translations of the shaders it reaches, not
// the caches. vk_shader_version_full adds them: what the precompilation was made under (precompiled.txt), so that the
// start screen offers it again after such a change.
const char *vk_shader_version(void) {
    static char v[64];
    if (!v[0]) snprintf(v, sizeof v, "%s/%s", maxwell_translator_id(), vk_spirv_id());
    return v;
}

const char *vk_shader_version_full(void) {
    static __thread char v[128];
    snprintf(v, sizeof v, "%s+%s", vk_shader_version(), maxwell_translation_variant());
    return v;
}

// The shader and pipeline caches live in cache/ under the data root (the working directory), or in the folder
// SAVAGEWIND_CACHE_DIR names (tests that must not touch the player's caches).
const char *vk_cache_dir(void) {
    static const char *dir;
    if (!dir) {
        const char *e = getenv("SAVAGEWIND_CACHE_DIR");
        dir = e && *e ? e : "cache";
        mkdir(dir, 0755);
    }
    return dir;
}

void vk_cache_path(char *out, size_t n, const char *name) {
    snprintf(out, n, "%s/%s", vk_cache_dir(), name);
}

// ---- translated shaders (Maxwell -> GLSL): 1-4 ms each in the open world, on the GPU thread while compiles are
// synchronous, and programs share their vertex and fragment shaders. Kept in memory by stage, binary and key, and on
// disk in cache/xlate (a pack: cache_pack.h), so a shader seen in an earlier session costs a read. The hash covers the bytes
// the translator reads, the key and the translator's build (a new build of translate.c starts over).
// The hash is also the translation's id (vk_translate_id): the pipeline list (exec.c) names shaders by it.
// The variant (maxwell_translation_variant: the device's global memory switches) is not in the hash: a file records
// it, and only a translation that reads global memory made under another variant is a miss (translated again, the
// file replaced). So a switch that changes keeps every other translation, and the pipeline list stays valid.
typedef struct { char magic[4]; uint32_t info_size, msl_len, bin_size; ShaderKey key; int32_t stage; } XlateHeader;
#define XLATE_MAGIC "SWX3"  // (SWX2: without the variant record; its folder is removed, vk_cache_cleanup)
#define XLATE_VARIANT 64    // bytes of the variant string in a file
#define XLATE_TAB 16384
static struct { uint64_t h; ShaderInfo *si; } xlate_tab[XLATE_TAB];
static struct { const ShaderInfo *si; uint64_t h; } xlate_ids[XLATE_TAB];  // the other way round
static pthread_mutex_t xlate_lock = PTHREAD_MUTEX_INITIALIZER;

// want: the header the file must have (all but msl_len), or NULL to take the one in the file (by id: the hash
// covers it) when it is sane and of that stage.
// An entry: the header, the ShaderInfo, the variant it was made under (XLATE_VARIANT bytes), the GLSL's deflated size
// and the GLSL deflated (zlib: a sixth of the size). In cache/xlate/<id>/ (the translator's id and the file format,
// xlate_dir_id): another build's folder is removed (vk_cache_cleanup).
static char xlate_dir[20];
static pthread_once_t xlate_dir_once = PTHREAD_ONCE_INIT;
static void xlate_dir_init(void) {
    char v[96];
    snprintf(v, sizeof v, "%s/%s", maxwell_translator_id(), XLATE_MAGIC);
    snprintf(xlate_dir, sizeof xlate_dir, "%s", vk_cache_dir_id(v));
}
static const char *xlate_dir_id(void) {  // (once: the cleanup thread, the pre-warm's and the precompile's workers ask at the same time)
    pthread_once(&xlate_dir_once, xlate_dir_init);
    return xlate_dir;
}

static void xlate_path(char *path, size_t n, uint64_t h) {
    char name[96];
    snprintf(name, sizeof name, "xlate/%s/%016llx.xlz", xlate_dir_id(), (unsigned long long)h);
    vk_cache_path(path, n, name);
}

// The pack of cache/xlate/<id>/ (cache_pack.h). The files by themselves are read too: earlier builds', and those of a
// process that found the pack taken.
static CachePack *xlate_pack;
static pthread_once_t xlate_pack_once = PTHREAD_ONCE_INIT;
static void xlate_pack_init(void) { xlate_pack = vk_cache_pack("xlate", xlate_dir_id()); }

CachePack *vk_cache_pack(const char *sub, const char *id) {
    char name[96], path[512];
    vk_cache_path(path, sizeof path, sub);
    mkdir(path, 0755);
    snprintf(name, sizeof name, "%s/%s", sub, id);
    vk_cache_path(path, sizeof path, name);
    mkdir(path, 0755);
    CachePack *p = cache_pack_open(path);
    if (!p) LOG("[shader] %s/pack.bin can't be used: a file for each shader\n", path);
    return p;
}

CachePack *vk_translation_pack(void) {
    pthread_once(&xlate_pack_once, xlate_pack_init);
    return xlate_pack;
}

// SAVAGEWIND_CACHE_READ_AHEAD=1 / =0: taken as on a hard drive or not, whatever it is; =2: as 1, the packs whole (testing)
bool vk_shader_cache_slow(void) {
    static _Atomic int slow = -1;  // (asked for each shader by the precompile)
    int s = atomic_load(&slow);
    if (s < 0) {
        const char *e = getenv("SAVAGEWIND_CACHE_READ_AHEAD");
        atomic_store(&slow, s = e ? atoi(e) != 0 : cache_pack_on_hard_drive(vk_cache_dir()));
    }
    return s;
}

// The packs of the translations and of their SPIR-V read whole and in file order: ~0.6 GB, of which the pipeline list
// needs a fifth. For when the memory for that fifth isn't there (exec.c pso_read_shaders).
void vk_shader_cache_read_ahead(bool translations, bool spirv) {
    char name[96], dir[512];
    uint64_t t0 = plat_now_ns(), n = 0;
    if (translations) {
        snprintf(name, sizeof name, "xlate/%s", xlate_dir_id());
        vk_cache_path(dir, sizeof dir, name);
        n += cache_pack_read_ahead(dir);
    }
    if (spirv) {
        snprintf(name, sizeof name, "spirv/%s", vk_cache_dir_id(vk_spirv_id()));
        vk_cache_path(dir, sizeof dir, name);
        n += cache_pack_read_ahead(dir);
    }
    LOG("[shader] shader caches read ahead: %llu MB in %.0f ms\n", (unsigned long long)(n >> 20), (plat_now_ns() - t0) / 1e6);
}

// At most half of the free memory for each pack; what doesn't fit is read whole into the system's cache, as the pre-warm does
void vk_shader_cache_hold(const uint64_t *translations, size_t nt, const uint64_t *spirv, size_t ns) {
    const char *e = getenv("SAVAGEWIND_CACHE_READ_AHEAD");
    if (e && atoi(e) == 2) { vk_shader_cache_read_ahead(nt > 0, ns > 0); return; }
    uint64_t t0 = plat_now_ns(), need = 0, got[2] = {0};
    if (nt) got[0] = cache_pack_hold(vk_translation_pack(), translations, nt, plat_memory_free() / 2, &need);
    if (nt && need && !got[0]) vk_shader_cache_read_ahead(true, false);
    need = 0;
    if (ns) got[1] = cache_pack_hold(vk_spirv_pack(), spirv, ns, plat_memory_free() / 2, &need);
    if (ns && need && !got[1]) vk_shader_cache_read_ahead(false, true);
    LOG("[shader] read in file order: %.1f MB of translations, %.1f MB of SPIR-V in %.0f ms\n", got[0] / 1048576.0, got[1] / 1048576.0,
        (plat_now_ns() - t0) / 1e6);
}
void vk_shader_cache_let_go(void) {
    cache_pack_let_go(vk_translation_pack());
    cache_pack_let_go(vk_spirv_pack());
}

uint8_t *vk_cache_file_read(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = len > 0 && len < (64l << 20) ? malloc((size_t)len) : NULL;
    if (d && fread(d, 1, (size_t)len, f) != (size_t)len) free(d), d = NULL;
    fclose(f);
    *n = d ? (size_t)len : 0;
    return d;
}

static ShaderInfo *xlate_parse(uint64_t h, const uint8_t *d, size_t n, const XlateHeader *want, int stage) {
    XlateHeader hd;
    uint32_t zn;
    const size_t fixed = sizeof hd + sizeof(ShaderInfo) + XLATE_VARIANT + 4;
    if (n < fixed) return NULL;
    memcpy(&hd, d, sizeof hd);
    memcpy(&zn, d + fixed - 4, 4);
    bool ok = hd.msl_len < (64u << 20) && zn <= n - fixed;
    if (ok && want)
        ok = !memcmp(&hd, want, offsetof(XlateHeader, msl_len)) && hd.bin_size == want->bin_size &&
             !memcmp(&hd.key, &want->key, sizeof hd.key) && hd.stage == want->stage;
    else if (ok)
        ok = !memcmp(hd.magic, XLATE_MAGIC, 4) && hd.info_size == sizeof(ShaderInfo) && hd.stage == stage && hd.msl_len;
    if (!ok) return NULL;
    ShaderInfo *si = malloc(sizeof *si);
    char *msl = malloc(hd.msl_len + 1);
    char variant[XLATE_VARIANT];
    if (si) memcpy(si, d + sizeof hd, sizeof *si);
    memcpy(variant, d + sizeof hd + sizeof *si, sizeof variant);
    variant[XLATE_VARIANT - 1] = 0;
    bool got = si && msl && si->stage == hd.stage;
    // (made under other global memory switches: only a shader that reads global memory translates differently)
    if (got && si->uses_gmem && strcmp(variant, maxwell_translation_variant())) {
        static int nlog;
        if (nlog++ < 3) LOG("[xlate] translation %016llx made under other global memory switches (%s, now %s): translated again\n",
                            (unsigned long long)h, variant, maxwell_translation_variant());
        got = false;
    }
    uLongf len = hd.msl_len;
    if (got && uncompress((Bytef *)msl, &len, d + fixed, zn) == Z_OK && len == hd.msl_len) {
        msl[hd.msl_len] = 0;
        si->msl = msl;
        return si;
    }
    free(si);
    free(msl);
    return NULL;
}

static ShaderInfo *xlate_load(uint64_t h, const XlateHeader *want, int stage) {
    pthread_once(&xlate_pack_once, xlate_pack_init);
    size_t n;
    uint8_t *d = cache_pack_get(xlate_pack, h, &n);
    ShaderInfo *si = d ? xlate_parse(h, d, n, want, stage) : NULL;
    free(d);
    if (si) return si;
    char path[512];
    xlate_path(path, sizeof path, h);
    d = vk_cache_file_read(path, &n);
    si = d ? xlate_parse(h, d, n, want, stage) : NULL;
    free(d);
    return si;
}

// Into the tables (xlate_lock held): the first translation stored under h wins, so that every caller gets the
// same ShaderInfo for the same id. Returns that one (si freed when another was there first).
static ShaderInfo *xlate_keep(uint64_t h, ShaderInfo *si) {
    uint32_t slot = (uint32_t)h & (XLATE_TAB - 1), probes = 0;
    while (xlate_tab[slot].h && xlate_tab[slot].h != h && probes++ < XLATE_TAB) slot = (slot + 1) & (XLATE_TAB - 1);
    if (xlate_tab[slot].h == h) {
        if (xlate_tab[slot].si != si) maxwell_free(si);
        return xlate_tab[slot].si;
    }
    if (xlate_tab[slot].h) return si;  // (full: not kept)
    xlate_tab[slot].h = h;
    xlate_tab[slot].si = si;
    uint32_t r = (uint32_t)(((uintptr_t)si >> 4) * 0x9E3779B1u) & (XLATE_TAB - 1);
    for (probes = 0; xlate_ids[r].si && probes < XLATE_TAB; probes++) r = (r + 1) & (XLATE_TAB - 1);
    if (!xlate_ids[r].si) { xlate_ids[r].si = si; xlate_ids[r].h = h; }
    return si;
}

uint64_t vk_translate_id(const ShaderInfo *si) {
    uint64_t h = 0;
    pthread_mutex_lock(&xlate_lock);
    uint32_t r = (uint32_t)(((uintptr_t)si >> 4) * 0x9E3779B1u) & (XLATE_TAB - 1);
    for (uint32_t probes = 0; xlate_ids[r].si && probes < XLATE_TAB; probes++, r = (r + 1) & (XLATE_TAB - 1))
        if (xlate_ids[r].si == si) { h = xlate_ids[r].h; break; }
    pthread_mutex_unlock(&xlate_lock);
    return h;
}

ShaderInfo *vk_translate_load_id(uint64_t id, int stage) {
    if (!id) return NULL;
    pthread_mutex_lock(&xlate_lock);
    uint32_t slot = (uint32_t)id & (XLATE_TAB - 1), probes = 0;
    while (xlate_tab[slot].h && xlate_tab[slot].h != id && probes++ < XLATE_TAB) slot = (slot + 1) & (XLATE_TAB - 1);
    ShaderInfo *si = xlate_tab[slot].h == id ? xlate_tab[slot].si : NULL;
    pthread_mutex_unlock(&xlate_lock);
    if (si) return si->stage == stage ? si : NULL;
    si = xlate_load(id, NULL, stage);
    if (!si) return NULL;
    pthread_mutex_lock(&xlate_lock);
    si = xlate_keep(id, si);
    pthread_mutex_unlock(&xlate_lock);
    return si;
}

static void xlate_store(uint64_t h, const XlateHeader *hd, const ShaderInfo *si) {
    pthread_once(&xlate_pack_once, xlate_pack_init);
    const size_t fixed = sizeof *hd + sizeof *si + XLATE_VARIANT + 4;
    uLongf zn = compressBound(hd->msl_len);
    uint8_t *d = calloc(1, fixed + zn);
    if (!d) return;
    bool ok = compress2(d + fixed, &zn, (const Bytef *)si->msl, hd->msl_len, 1) == Z_OK;
    ShaderInfo copy = *si;
    copy.msl = NULL;
    uint32_t zn32 = (uint32_t)zn;
    memcpy(d, hd, sizeof *hd);
    memcpy(d + sizeof *hd, &copy, sizeof copy);
    snprintf((char *)d + sizeof *hd + sizeof copy, XLATE_VARIANT, "%s", maxwell_translation_variant());
    memcpy(d + fixed - 4, &zn32, 4);
    if (ok && !cache_pack_put(xlate_pack, h, d, fixed + zn)) {
        char path[512], tmp[540];
        xlate_path(path, sizeof path, h);
        snprintf(tmp, sizeof tmp, "%s.%llx", path, (unsigned long long)(uintptr_t)si);
        FILE *f = fopen(tmp, "wb");
        ok = f && fwrite(d, 1, fixed + zn, f) == fixed + zn;
        if (f && fclose(f)) ok = false;
        // (another thread may have stored it first; a file of another variant is replaced. Not vk_replace_file: that
        //  one waits for the disk each time, which held up the whole program while setup stored 22000 of these, the
        //  window too, #1502. One lost to a power cut is made again)
        if (f && (!ok || !vk_replace_file_nowait(tmp, path))) remove(tmp);
    }
    free(d);
}

// A cache folder's name for an id (TRANSLATOR_ID / SPIRV_ID are 16 hex digits; built without the Makefile, a date)
const char *vk_cache_dir_id(const char *id) {
    static __thread char out[2][20];
    static __thread int k;
    char *o = out[k++ & 1];
    bool hex = strlen(id) == 16;
    for (const char *p = id; *p && hex; p++) hex = (*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f');
    if (hex) snprintf(o, 20, "%s", id);
    else snprintf(o, 20, "%016llx", (unsigned long long)hash64(0xcbf29ce484222325ull, id, strlen(id)));
    return o;
}

// The translations and SPIR-V of other builds (other ids) and of the versions before the folders by id: removed, so
// that updates do not pile them up (the whole game's precompiled shaders are ~0.4 GB). Runs on a thread of its own.
// And the temporary files (<file>.<pid>.tmp) a run left when it ended in the middle of a save, 13 MB and more each: not
// this one's, nor one written in the last 10 minutes (another copy of the game may be at it).
static int tmp_files_remove(void) {
    int removed = 0;
    DIR *d = opendir(vk_cache_dir());
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        size_t n = strlen(e->d_name), i = n > 4 && !strcmp(e->d_name + n - 4, ".tmp") ? n - 4 : 0, end = i;
        while (i && e->d_name[i - 1] >= '0' && e->d_name[i - 1] <= '9') i--;
        if (!i || i == end || e->d_name[i - 1] != '.' || atoi(e->d_name + i) == (int)getpid()) continue;
        char path[800];
        vk_cache_path(path, sizeof path, e->d_name);
        struct stat st;
        if (!stat(path, &st) && S_ISREG(st.st_mode) && difftime(time(NULL), st.st_mtime) > 600 && !remove(path)) removed++;
    }
    closedir(d);
    return removed;
}

static void *cleanup_thread(void *arg) {
    (void)arg;
    int tmp = tmp_files_remove();
    if (tmp) LOG("[shader] removed %d unfinished cache files of earlier runs\n", tmp);
    const char *keep[2] = {xlate_dir_id(), vk_cache_dir_id(vk_spirv_id())};
    static const char *const sub[2] = {"xlate", "spirv"};
    int removed = 0;
    for (int i = 0; i < 2; i++) {
        char dir[512];
        vk_cache_path(dir, sizeof dir, sub[i]);
        DIR *d = opendir(dir);
        if (!d) continue;
        struct dirent *e;
        while ((e = readdir(d))) {
            if (e->d_name[0] == '.' || !strcmp(e->d_name, keep[i])) continue;
            char path[800];
            snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
            struct stat st;
            if (stat(path, &st)) continue;
            if (S_ISDIR(st.st_mode) ? plat_remove_tree(path) : !remove(path)) removed++;
        }
        closedir(d);
    }
    if (removed) LOG("[shader] removed %d shader cache entries of other builds\n", removed);
    return NULL;
}

void vk_cache_cleanup(void) {
    if (getenv("SAVAGEWIND_CACHE_KEEP")) return;  // (a cache folder shared by builds of different translators)
    pthread_t t;
    if (!pthread_create(&t, NULL, cleanup_thread, NULL)) pthread_detach(t);
}

// ---- shader keys. A translation depends on its key only through what the shader uses: the vertex attributes a vertex
// shader reads (their kinds: float, int, uint), the inputs a fragment shader reads (which of them the vertex shader
// provides), the color targets it writes (float, int, uint). vk_key_normalize clears the rest, from the Shader
// Program Header, so that one translation serves draws that differ in state the shader ignores, and so that the key
// a shader gets can be told ahead of time (precompile.c).
uint32_t vk_sph_inputs(const uint8_t *code, int stage) {
    const uint8_t *sph = code + 0x30;
    uint32_t m = 0;
    for (int i = 0; i < 32; i++) {
        // ImapGenericVector at 0x18: 4 bits (x, y, z, w) per attribute in vertex shaders, 2 bits per component in
        // fragment shaders
        bool used = stage == STAGE_VERTEX ? (sph[0x18 + i / 2] >> ((i & 1) * 4)) & 0xF : sph[0x18 + i] != 0;
        if (used) m |= 1u << i;
    }
    return m;
}

void vk_key_normalize(const uint8_t *code, int stage, ShaderKey *k) {
    if (stage == STAGE_VERTEX) {
        uint32_t in = vk_sph_inputs(code, stage);
        for (int i = 0; i < 32; i++)
            if (!((in >> i) & 1)) k->attr_kind[i] = 0;
        memset(k->rt_kind, 0, sizeof k->rt_kind);
        k->vs_out_mask = 0;
        k->shared_size = 0;
        k->mvec_rt = 0;
    } else if (stage == STAGE_FRAGMENT) {
        uint32_t omap;
        memcpy(&omap, code + 0x30 + 0x48, 4);  // (4 bits per color target)
        for (int rt = 0; rt < 8; rt++)
            if (!((omap >> (rt * 4)) & 0xF)) k->rt_kind[rt] = 0;
        k->vs_out_mask &= vk_sph_inputs(code, stage);
        memset(k->attr_kind, 0, sizeof k->attr_kind);
        k->flip_y = k->depth_minus_one = false;
        k->shared_size = 0;
        k->mvec = 0;
        k->rt_cap = 0;
    } else {
        uint32_t shared = k->shared_size;
        bool glsl = k->glsl;
        memset(k, 0, sizeof *k);
        k->shared_size = shared;
        k->glsl = glsl;
    }
}

// ---- shader key log: cache/vk_shader_keys.list, every (shader binary, key) translated, the binary by
// shader_code_hash (runtime/nvn/shader_archive.c). It does not depend on the translator: the precompilation
// (precompile.c) reads it to know which keys this player's game uses, also after a translator update. One record per
// pair (dropped repeats and damaged records are rewritten away when it is read); new ones are appended by
// vk_keylog_flush (device.c's saver thread, exit).
typedef struct { char magic[8]; uint32_t version, rec_size, key_size, reserved; } KeyLogHeader;
typedef struct { uint64_t code; uint32_t stage, bin_size; ShaderKey key; uint32_t check, reserved; } KeyLogRec;
static pthread_mutex_t keylog_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t *keylog_known;
static size_t keylog_cap, keylog_n;
static KeyLogRec *keylog_all, *keylog_pend;
static int keylog_nall, keylog_capall, keylog_npend, keylog_cappend;
static bool keylog_loaded;

static void keylog_header(KeyLogHeader *h) {
    memset(h, 0, sizeof *h);
    memcpy(h->magic, "SWKEYS01", 8);
    h->version = 1;
    h->rec_size = sizeof(KeyLogRec);
    h->key_size = sizeof(ShaderKey);
}

static uint64_t keylog_hash(const KeyLogRec *r) {
    uint64_t h = hash64(0x9E3779B97F4A7C15ull, &r->code, 16);
    h = hash64(h, &r->key, sizeof r->key);
    return h ? h : 1;
}

static bool keylog_add_known(uint64_t h) {  // (keylog_lock held) false: there already
    if ((keylog_n + 1) * 2 > keylog_cap) {
        size_t cap = keylog_cap ? keylog_cap * 2 : 4096;
        uint64_t *t = calloc(cap, sizeof *t);
        for (size_t i = 0; i < keylog_cap; i++) {
            if (!keylog_known[i]) continue;
            size_t j = keylog_known[i] & (cap - 1);
            while (t[j]) j = (j + 1) & (cap - 1);
            t[j] = keylog_known[i];
        }
        free(keylog_known);
        keylog_known = t;
        keylog_cap = cap;
    }
    size_t j = h & (keylog_cap - 1);
    for (; keylog_known[j]; j = (j + 1) & (keylog_cap - 1))
        if (keylog_known[j] == h) return false;
    keylog_known[j] = h;
    keylog_n++;
    return true;
}

static void keylog_push(KeyLogRec **a, int *n, int *cap, const KeyLogRec *r) {
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 1024;
        *a = realloc(*a, sizeof **a * (size_t)*cap);
    }
    (*a)[(*n)++] = *r;
}

static void keylog_load(void) {  // (keylog_lock held)
    keylog_loaded = true;
    KeyLogHeader want, h;
    keylog_header(&want);
    char path[512];
    vk_cache_path(path, sizeof path, "vk_shader_keys.list");
    FILE *f = fopen(path, "rb");
    if (!f) return;
    int bad = 0, dup = 0;
    bool ok = fread(&h, sizeof h, 1, f) == 1 && !memcmp(&h, &want, sizeof h);
    KeyLogRec r;
    while (ok && fread(&r, sizeof r, 1, f) == 1) {
        uint64_t rh = keylog_hash(&r);
        if (r.check != (uint32_t)rh) bad++;
        else if (!keylog_add_known(rh)) dup++;
        else keylog_push(&keylog_all, &keylog_nall, &keylog_capall, &r);
    }
    fclose(f);
    if (ok && !bad && !dup) return;
    char tmp[540];  // (another format, damaged or repeated records: written again, the good records only)
    snprintf(tmp, sizeof tmp, "%s.%d.tmp", path, (int)getpid());
    FILE *o = fopen(tmp, "wb");
    bool w = o && fwrite(&want, sizeof want, 1, o) == 1 &&
             fwrite(keylog_all, sizeof *keylog_all, (size_t)keylog_nall, o) == (size_t)keylog_nall;
    if (o && fclose(o)) w = false;
    if (!w || !vk_replace_file(tmp, path)) remove(tmp);
    LOG("[shader] key log: %d records%s (%d damaged, %d repeated dropped)\n", keylog_nall, ok ? "" : ", older format: started over",
        bad, dup);
}

static void keylog_add(const uint8_t *code, size_t max_size, int stage, const ShaderKey *key) {
    KeyLogRec r;
    memset(&r, 0, sizeof r);
    r.code = shader_code_hash(code, max_size, stage, &r.bin_size);
    r.stage = (uint32_t)stage;
    r.key = *key;
    uint64_t h = keylog_hash(&r);
    r.check = (uint32_t)h;
    pthread_mutex_lock(&keylog_lock);
    if (!keylog_loaded) keylog_load();
    if (keylog_add_known(h)) {
        keylog_push(&keylog_all, &keylog_nall, &keylog_capall, &r);
        keylog_push(&keylog_pend, &keylog_npend, &keylog_cappend, &r);
    }
    pthread_mutex_unlock(&keylog_lock);
}

void vk_keylog_flush(void) {
    pthread_mutex_lock(&keylog_lock);
    if (keylog_npend) {
        char path[512];
        vk_cache_path(path, sizeof path, "vk_shader_keys.list");
        FILE *f = fopen(path, "ab");
        if (f) {
            fseek(f, 0, SEEK_END);
            bool ok = true;
            if (ftell(f) == 0) {
                KeyLogHeader h;
                keylog_header(&h);
                ok = fwrite(&h, sizeof h, 1, f) == 1;
            }
            ok = ok && fwrite(keylog_pend, sizeof *keylog_pend, (size_t)keylog_npend, f) == (size_t)keylog_npend;
            if (fclose(f)) ok = false;
            if (ok) keylog_npend = 0;
        }
    }
    pthread_mutex_unlock(&keylog_lock);
}

int vk_keylog_read(VkKeyLogEntry **out) {
    pthread_mutex_lock(&keylog_lock);
    if (!keylog_loaded) keylog_load();
    int n = keylog_nall;
    *out = malloc(sizeof **out * (size_t)(n ? n : 1));
    for (int i = 0; i < n; i++)
        (*out)[i] = (VkKeyLogEntry){keylog_all[i].code, keylog_all[i].stage, keylog_all[i].bin_size, keylog_all[i].key};
    pthread_mutex_unlock(&keylog_lock);
    return n;
}

// The translation's id (its cache/xlate name) and the header its file has
static uint64_t xlate_id_as(const char *id, const uint8_t *code, size_t max_size, int stage, const ShaderKey *key,
                            XlateHeader *hd) {
    memset(hd, 0, sizeof *hd);
    memcpy(hd->magic, XLATE_MAGIC, 4);
    hd->info_size = sizeof(ShaderInfo);
    hd->bin_size = (uint32_t)maxwell_binary_size(code, max_size, stage);
    hd->key = *key;
    hd->stage = stage;
    uint64_t h = hash64(0xcbf29ce484222325ull, id, strlen(id));
    h = hash64(h, hd, sizeof *hd);
    h = hash64(h, code, hd->bin_size);
    if (maxwell_rt_shadow_pass(code, max_size, stage)) h = hash64(h, maxwell_rt_shadow == 1 ? "rtsb1" : "rtsb2", 5);
    if (maxwell_rt_comp_pass(code, max_size, stage)) h = hash64(h, "rtlb1", 5);
    if (maxwell_rt_refl_pass(code, max_size, stage)) h = hash64(hash64(h, maxwell_rt_refl == 3 ? "rtrD5" : maxwell_rt_refl == 2 ? "rtrF5" : "rtrf6", 5), maxwell_rt_refl_max, sizeof maxwell_rt_refl_max);
    if (maxwell_rt_radd_pass(code, max_size, stage)) h = hash64(hash64(h, "rtra3", 5), &maxwell_rt_radd, sizeof maxwell_rt_radd);
    if (maxwell_rt_gi_pass(code, max_size, stage)) h = hash64(h, maxwell_rt_ao ? "rtgiA" : "rtgi1", 5);
    if (maxwell_rt_ll_pass(code, max_size, stage) == 1) {
        h = hash64(hash64(h, maxwell_rt_ll_dbg ? "rtllD" : atof(maxwell_rt_ll_size) > 0.0 ? "rtll4" : "rtll3", 5), maxwell_rt_ll_near, sizeof maxwell_rt_ll_near);
        h = hash64(hash64(h, &maxwell_rt_ll_rays, sizeof maxwell_rt_ll_rays), maxwell_rt_ll_size, sizeof maxwell_rt_ll_size);
        h = hash64(h, maxwell_rt_ll_own, sizeof maxwell_rt_ll_own);
    }
    if (maxwell_rt_ll_pass(code, max_size, stage) == 2) h = hash64(hash64(h, maxwell_rt_ll_dbg ? "rtllSD" : "rtllS1", 6), maxwell_rt_ll_spot_near, sizeof maxwell_rt_ll_spot_near);
    if (maxwell_lc_kind(code, max_size, stage)) {  // (Light colours; the light pass's text has the lamps' table in it)
#define X(green, blue, tg, tb) #green "," #blue "," #tg "," #tb ";"
        static const char lamps[] = "" LIGHT_LAMP_COLOURS(X);
#undef X
        char t[8];
        const int lc = maxwell_lc_kind(code, max_size, stage);
        snprintf(t, sizeof t, lc == 1 ? "lc6.%d" : "lc5.%d", lc);
        h = hash64(h, t, strlen(t));
        if (maxwell_lc_kind(code, max_size, stage) == 1) h = hash64(h, lamps, sizeof lamps - 1);
    }
    if (maxwell_rt_refl_full && (maxwell_rt_refl_pass(code, max_size, stage) || maxwell_rt_radd_pass(code, max_size, stage))) h = hash64(h, "rtfull", 6);
    if (maxwell_wet_lighting(code, max_size, stage)) h = hash64(h, "wet", 3);  // (Video > Wet grass fix: its own translation)
    if (maxwell_dref_grad_shader(code, max_size, stage)) h = hash64(h, "dgrad", 5);  // (AMD: the light shafts' samples)
    // (the forms left out with benchopt xlate_lean; RADV: saturate / fmin / fmax without NaN tests)
    int lean = maxwell_lean_forms();
    if (lean != MAXWELL_LEAN_ALL) { char t[16]; snprintf(t, sizeof t, "lean%d", lean); h = hash64(h, t, strlen(t)); }
    if (maxwell_plain_minmax && (lean & (MAXWELL_LEAN_MINMAX | MAXWELL_LEAN_F2I))) h = hash64(h, "plain", 5);
    if (maxwell_cbuf_flat && (lean & MAXWELL_LEAN_CBUF)) h = hash64(h, "flatcb", 6);
    if (maxwell_stars(code, max_size, stage)) {  // (Video > Stars: each level its own translation)
        float g[2] = {maxwell_star_gain, maxwell_star_size};
        h = hash64(hash64(h, g, sizeof g), "stars3", 6);  // (3: soft edges, #1457)
    }
    return h ? h : 1;
}

static uint64_t xlate_id(const uint8_t *code, size_t max_size, int stage, const ShaderKey *key, XlateHeader *hd) {
    return xlate_id_as(maxwell_translator_id(), code, max_size, stage, key, hd);
}

// The id a translation of this binary with this key has (precompile.c: the pipeline seed names shaders by binary
// hash and key, the list by this)
uint64_t vk_translate_id_for(const uint8_t *code, size_t max_size, int stage, const ShaderKey *key) {
    XlateHeader hd;
    // (the seed's export only) SAVAGEWIND_SEED_LIST_ID=<translator id>: the ids as a list of a build before the
    // variant change named them (its translator id with the switches in it, the SWX2 file format), so a playthrough's
    // list from such a build can be exported once
    // SAVAGEWIND_SEED_TRANSLATOR=<translator id>: the ids as another build of the same file format named them (a
    // player's list from a problem report: --seed-from-report)
    const char *other = getenv("SAVAGEWIND_SEED_TRANSLATOR");
    if (other && *other) return xlate_id_as(other, code, max_size, stage, key, &hd);
    const char *old = getenv("SAVAGEWIND_SEED_LIST_ID");
    if (!old || !*old) return xlate_id(code, max_size, stage, key, &hd);
    memset(&hd, 0, sizeof hd);
    memcpy(hd.magic, "SWX2", 4);
    hd.info_size = sizeof(ShaderInfo);
    hd.bin_size = (uint32_t)maxwell_binary_size(code, max_size, stage);
    hd.key = *key;
    hd.stage = stage;
    uint64_t h = hash64(0xcbf29ce484222325ull, old, strlen(old));
    h = hash64(h, &hd, sizeof hd);
    h = hash64(h, code, hd.bin_size);
    return h ? h : 1;
}

// A translation from cache/xlate only, not kept in memory (maxwell_free it): NULL when it isn't there.
ShaderInfo *vk_xlate_read(const uint8_t *code, size_t max_size, int stage, const ShaderKey *key) {
    XlateHeader hd;
    uint64_t h = xlate_id(code, max_size, stage, key, &hd);
    return xlate_load(h, &hd, stage);
}

// Shader precompilation (precompile.c): the translation and SPIR-V of a shader binary with a key, into the caches
// only (nothing kept in memory). 1 made (translated or compiled), 0 both were cached, -1 failed.
int vk_precompile_one(const uint8_t *code, size_t max_size, int stage, const ShaderKey *key, VkPrecompiled *got, char *why, size_t nwhy) {
    XlateHeader hd;
    uint64_t h = xlate_id(code, max_size, stage, key, &hd);
    keylog_add(code, max_size, stage, key);
    ShaderInfo *si = xlate_load(h, &hd, stage);
    bool made = false;
    if (!si) {
        si = maxwell_translate(code, max_size, stage, key);
        if (!si->msl) {
            snprintf(why, nwhy, "translation failed: %s", si->error);
            maxwell_free(si);
            return -1;
        }
        hd.msl_len = (uint32_t)strlen(si->msl);
        xlate_store(h, &hd, si);
        made = true;
    }
    int r = vk_spirv_ensure(si->msl, stage);
    if (got) *got = (VkPrecompiled){h, vk_shader_cache_slow() ? vk_pso_spirv_key(si, stage) : 0, si->uses_gmem};
    maxwell_free(si);
    if (r < 0) snprintf(why, nwhy, "GLSL to SPIR-V failed");
    return r < 0 ? -1 : made || r > 0;
}

static bool xlate_off(void) {
    static int off = -1;  // SAVAGEWIND_NO_XLATE_CACHE=1: translate every time
    if (off < 0) off = getenv("SAVAGEWIND_NO_XLATE_CACHE") != NULL;
    return off || maxwell_translation_uncacheable();
}

ShaderInfo *vk_translate_peek(const uint8_t *code, size_t max_size, int stage, const ShaderKey *key) {
    if (xlate_off()) return NULL;
    XlateHeader hd;
    uint64_t h = xlate_id(code, max_size, stage, key, &hd);
    pthread_mutex_lock(&xlate_lock);
    uint32_t slot = (uint32_t)h & (XLATE_TAB - 1), probes = 0;
    while (xlate_tab[slot].h && xlate_tab[slot].h != h && probes++ < XLATE_TAB) slot = (slot + 1) & (XLATE_TAB - 1);
    ShaderInfo *si = xlate_tab[slot].h == h ? xlate_tab[slot].si : NULL;
    pthread_mutex_unlock(&xlate_lock);
    return si;
}

ShaderInfo *vk_translate_cached(const uint8_t *code, size_t max_size, int stage, const ShaderKey *key) {
    if (xlate_off()) return maxwell_translate(code, max_size, stage, key);
    XlateHeader hd;
    uint64_t h = xlate_id(code, max_size, stage, key, &hd);
    pthread_mutex_lock(&xlate_lock);
    uint32_t slot = (uint32_t)h & (XLATE_TAB - 1), probes = 0;
    while (xlate_tab[slot].h && xlate_tab[slot].h != h && probes++ < XLATE_TAB) slot = (slot + 1) & (XLATE_TAB - 1);
    ShaderInfo *si = xlate_tab[slot].h == h ? xlate_tab[slot].si : NULL;
    pthread_mutex_unlock(&xlate_lock);
    if (si) return si;
    keylog_add(code, max_size, stage, key);
    si = xlate_load(h, &hd, stage);
    if (si && getenv("SAVAGEWIND_XLATE_VERIFY")) {  // (debugging) the cached translation is the one the translator gives
        ShaderInfo *f = maxwell_translate(code, max_size, stage, key);
        ShaderInfo a = *si, b = *f;
        a.msl = b.msl = NULL;
        bool same = f->msl && !strcmp(f->msl, si->msl) && !memcmp(&a, &b, sizeof a);
        static int nlog;
        if (!same && nlog++ < 20) {
            size_t i = 0;
            while (f->msl && si->msl[i] && si->msl[i] == f->msl[i]) i++;
            LOG("[xlate] cached translation differs (stage %d, %zu / %zu bytes, first at %zu, struct %s)\n", stage, strlen(si->msl),
                f->msl ? strlen(f->msl) : 0, i, memcmp(&a, &b, sizeof a) ? "differs" : "same");
        }
        maxwell_free(f);
    }
    if (!si) {
        si = maxwell_translate(code, max_size, stage, key);
        if (!si->msl) return si;
        hd.msl_len = (uint32_t)strlen(si->msl);
        xlate_store(h, &hd, si);
    }
    pthread_mutex_lock(&xlate_lock);
    si = xlate_keep(h, si);
    pthread_mutex_unlock(&xlate_lock);
    return si;
}

// (testing) SAVAGEWIND_VK_SPIRV_SALT=<n>: every module's SPIR-V generator word made n: the same shaders, binaries the
// driver has never seen - its own shader cache misses them all, as on a first start or in a place never visited.
VkShaderModule vk_module(const uint32_t *spv, size_t nwords) {
    static long salt = -1;
    if (salt < 0) salt = getenv("SAVAGEWIND_VK_SPIRV_SALT") ? atol(getenv("SAVAGEWIND_VK_SPIRV_SALT")) : 0;
    uint32_t *copy = NULL;
    if (salt && nwords > 5 && (copy = malloc(nwords * 4))) {
        memcpy(copy, spv, nwords * 4);
        copy[2] = (uint32_t)salt;
        spv = copy;
    }
    VkShaderModuleCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = nwords * 4, .pCode = spv};
    VkShaderModule m;
    bool ok = vkCreateShaderModule(g_vk.dev, &ci, NULL, &m) == VK_SUCCESS;
    free(copy);
    return ok ? m : VK_NULL_HANDLE;
}

VkShaderModule vk_compile_glsl(const char *src, int stage, const char *name) {
    size_t n;
    uint32_t *spv = vk_glsl_to_spirv(src, stage, name, &n);
    if (!spv) return VK_NULL_HANDLE;
    VkShaderModule m = vk_module(spv, n);
    free(spv);
    return m;
}

// ================================================================== reflection
// Just enough SPIR-V parsing to list the descriptor bindings a module declares (set, binding, type).
enum { OP_TYPE_IMAGE = 25, OP_TYPE_SAMPLER = 26, OP_TYPE_SAMPLED_IMAGE = 27, OP_TYPE_ARRAY = 28, OP_TYPE_RUNTIME_ARRAY = 29,
       OP_TYPE_STRUCT = 30, OP_TYPE_POINTER = 32, OP_VARIABLE = 59, OP_DECORATE = 71 };
enum { DEC_BLOCK = 2, DEC_BUFFER_BLOCK = 3, DEC_BINDING = 33, DEC_SET = 34 };
enum { SC_UNIFORM_CONSTANT = 0, SC_UNIFORM = 2, SC_STORAGE_BUFFER = 12 };

int vk_reflect(const uint32_t *spv, size_t n, VkBindingInfo *out, int max) {
    if (n < 5 || spv[0] != 0x07230203) return 0;
    uint32_t bound = spv[3];
    int32_t *binding = malloc(bound * sizeof *binding), *set = malloc(bound * sizeof *set);
    uint8_t *flags = calloc(bound, 1);    // 1 Block, 2 BufferBlock, 4 storage image
    uint32_t *op = calloc(bound, sizeof *op), *ref = calloc(bound, sizeof *ref), *sc = calloc(bound, sizeof *sc);
    for (uint32_t i = 0; i < bound; i++) binding[i] = set[i] = -1;
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, o = spv[i] & 0xFFFF;
        if (!wc || wc > n - i) break;
        const uint32_t *w = spv + i;
        if (o == OP_DECORATE && wc >= 3 && w[1] < bound) {
            if (w[2] == DEC_BINDING && wc >= 4) binding[w[1]] = (int32_t)w[3];
            else if (w[2] == DEC_SET && wc >= 4) set[w[1]] = (int32_t)w[3];
            else if (w[2] == DEC_BLOCK) flags[w[1]] |= 1;
            else if (w[2] == DEC_BUFFER_BLOCK) flags[w[1]] |= 2;
        } else if ((o == OP_TYPE_IMAGE || o == OP_TYPE_SAMPLER || o == OP_TYPE_SAMPLED_IMAGE || o == OP_TYPE_STRUCT) && wc >= 2 && w[1] < bound) {
            op[w[1]] = o;
            // OpTypeImage Sampled = 2 is a storage image, including through descriptor arrays.
            if (o == OP_TYPE_IMAGE && wc >= 9 && w[7] == 2) flags[w[1]] |= 4;
        } else if ((o == OP_TYPE_ARRAY || o == OP_TYPE_RUNTIME_ARRAY) && wc >= 3 && w[1] < bound) {
            op[w[1]] = o;
            ref[w[1]] = w[2];
        } else if (o == OP_TYPE_POINTER && wc >= 4 && w[1] < bound) {
            op[w[1]] = o;
            sc[w[1]] = w[2];
            ref[w[1]] = w[3];
        } else if (o == OP_VARIABLE && wc >= 4 && w[2] < bound && w[1] < bound) {
            op[w[2]] = o;
            ref[w[2]] = w[1];  // pointer type
            sc[w[2]] = w[3];
        }
        i += wc;
    }
    int cnt = 0;
    for (uint32_t id = 0; id < bound && cnt < max; id++) {
        if (op[id] != OP_VARIABLE || binding[id] < 0) continue;
        uint32_t t = ref[ref[id]];  // pointee
        while (t < bound && (op[t] == OP_TYPE_ARRAY || op[t] == OP_TYPE_RUNTIME_ARRAY)) t = ref[t];
        VkDescriptorType dt;
        if (t >= bound) continue;
        if (op[t] == OP_TYPE_SAMPLED_IMAGE) dt = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        else if (op[t] == OP_TYPE_IMAGE) dt = (flags[t] & 4) ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        else if (op[t] == OP_TYPE_SAMPLER) dt = VK_DESCRIPTOR_TYPE_SAMPLER;
        else if (op[t] == OP_TYPE_STRUCT && (sc[id] == SC_STORAGE_BUFFER || (flags[t] & 2))) dt = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        else if (op[t] == OP_TYPE_STRUCT && sc[id] == SC_UNIFORM) dt = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        else continue;
        out[cnt++] = (VkBindingInfo){(uint32_t)(set[id] < 0 ? 0 : set[id]), (uint32_t)binding[id], dt};
    }
    free(binding); free(set); free(flags); free(op); free(ref); free(sc);
    return cnt;
}

VkDescriptorSetLayout vk_set_layout(const VkBindingInfo *b, int n, uint32_t set, VkShaderStageFlags stages) {
    VkDescriptorSetLayoutBinding lb[96];
    uint32_t k = 0;
    for (int i = 0; i < n && k < 96; i++)
        if (b[i].set == set) lb[k++] = (VkDescriptorSetLayoutBinding){b[i].binding, b[i].type, 1, stages, NULL};
    VkDescriptorSetLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = k, .pBindings = lb};
    VkDescriptorSetLayout l;
    VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &ci, NULL, &l));
    return l;
}

// ================================================================== built-in shaders
// Temporal anti-aliasing (Video > Anti-aliasing TAA, exec.c mvec_taa): AMD FSR 3.1's upscaler's reconstruction at the
// scene's own size, as compute passes (8x8 groups; bindings 0-7 sampled, linear / clamp, 8-15 storage images). Push
// constants: size (w, h, 1 / w, 1 / h); jit (this frame's jitter J, then the previous frame's, in pixels, y down: pixel
// p's sample is at p + 0.5 - J); cam (A, B: view depth Z = B / (A + ndc), ndc = cam.z * depth + cam.w); st (x: 1 when
// last frame's images hold history, y: the jitter's phase count, zw: the pass's own size where it isn't the scene's).
// Motion vectors here are UV offsets to where the pixel was (prepare turns mvec_fill's NDC into them).
//   - taa_prepare: per pixel, the depth and vector of the nearest surface in its 3x3 (.xy; .z its view depth, negative
//     when it has no vector; .w the farthest's), its luma, and the nearest depth scattered (atomic min of the float's
//     bits) to the 2x2 it lands on in last frame's image: what was in front where.
//   - taa_shade_src / taa_shade_down / taa_shade: shading change. This frame's 5 lumas around the pixel against last
//     frame's around where it was, both sorted: the smallest relative difference between the two sets (0 when any two
//     match), so jitter and sub-pixel motion, which reorder the values, don't count; averaged to half, quarter and
//     eighth size, |mean difference x mean sign| (a change in one direction: lighting) at the strongest of the three.
//   - taa_reactivity: disocclusion (no tap of last frame's nearest depths is this surface or behind it, by more than a
//     distance-scaled separation), motion divergence (what is now where the pixel was moves differently), the reactive
//     mask (3x3 max of the vectors' .z: blended effects) with shading change, and the accumulation: last frame's at
//     where the pixel was, 0 on a shading change, -1/3 on a disocclusion (two frames of the new image alone), 1/3 more
//     a frame. Thin features: a luma ridge in the 3x3 that fills no 2x2 quadrant around the pixel (branches, wires).
//   - taa_instability: the last 4 lumas along the motion; a pixel nearer an older one than the last (it oscillates, as
//     sub-pixel leaves do with the jitter) keeps its history from the clamp.
//   - taa_resolve: the history (Lanczos 2, deringed to its 4 nearest texels) clipped to an ellipsoid in YCoCg around
//     the 3x3's Gaussian-weighted mean, its radii 1-3 standard deviations (tight with motion, near geometry, little
//     accumulation, reactive or changed shading; luma 1.7x) unless unstable or locked; the new sample a Lanczos 2 of the
//     3x3 at their jittered distances, deringed to the 3x3, whose weight (0.74 / 16 for a typical frame's) against the
//     accumulation sets the blend: about 1/23 on a converged still pixel. The thin-feature lock lives in the history's
//     .a: it needs two frames of detection to count, fades over the jitter sequence and dies with disocclusion.
//     st.z (SAVAGEWIND_TAA_VIEW): the output shows a mask in magenta over grey: 1 disocclusion, 2 accumulation, 3 shading
//     change, 4 luma instability, 5 lock, 6 motion divergence, 7 no motion vector.
static const char taa_common[] =
        "#version 450\n"
        "layout(local_size_x = 8, local_size_y = 8) in;\n"
        "layout(push_constant) uniform P { vec4 size; vec4 jit; vec4 cam; vec4 st; } pc;\n"
        "const vec3 LUMA = vec3(0.2126, 0.7152, 0.0722);\n"
        "const float FP16_MIN = 6.10e-05;\n"
        "vec3 ycocg(vec3 c) { return vec3(0.25 * c.r + 0.5 * c.g + 0.25 * c.b, 0.5 * c.r - 0.5 * c.b, -0.25 * c.r + 0.5 * c.g - 0.25 * c.b); }\n"
        "vec3 rgb(vec3 y) { return vec3(y.x + y.y - y.z, y.x + y.z, y.x - y.y - y.z); }\n"
        "float v4k(vec2 mv) { return length(mv * vec2(3840.0, 2160.0)); }\n"
        "bool inside(vec2 uv) { return all(greaterThanEqual(uv, vec2(0.0))) && all(lessThanEqual(uv, vec2(1.0))); }\n"
        "float min_over_max(float a, float b, float z) { float m = max(a, b); return m != 0.0 ? min(a, b) / m : z; }\n"
        "ivec2 pixel() { return ivec2(gl_GlobalInvocationID.xy); }\n"
        "ivec2 rsize() { return ivec2(pc.size.xy); }\n"
        "ivec2 clampp(ivec2 q) { return clamp(q, ivec2(0), rsize() - 1); }\n"
        "bool onscreen(ivec2 q) { return all(greaterThanEqual(q, ivec2(0))) && all(lessThan(q, rsize())); }\n"
        "float view_z(float d) { return pc.cam.y / (pc.cam.x + pc.cam.z * d + pc.cam.w); }\n";
static const char taa_prepare[] =
        "layout(set = 0, binding = 0) uniform sampler2D color_t;\n"
        "layout(set = 0, binding = 1) uniform sampler2D vec_t;\n"
        "layout(set = 0, binding = 2) uniform sampler2D depth_t;\n"
        "layout(set = 0, binding = 8, rgba32f) uniform writeonly image2D dil_i;\n"
        "layout(set = 0, binding = 9, r16f) uniform writeonly image2D luma_i;\n"
        "layout(set = 0, binding = 10, r32ui) uniform uimage2D recon_i;\n"
        "void main() {\n"
        "  ivec2 p = pixel();\n"
        "  if (!onscreen(p)) return;\n"
        "  float dn = texelFetch(depth_t, p, 0).r, df = dn;\n"
        "  ivec2 pn = p;\n"
        "  for (int y = -1; y <= 1; y++)\n"
        "    for (int x = -1; x <= 1; x++) {\n"
        "      ivec2 q = clampp(p + ivec2(x, y));\n"
        "      float d = texelFetch(depth_t, q, 0).r;\n"
        "      if (d < dn) { dn = d; pn = q; }\n"
        "      df = max(df, d);\n"
        "    }\n"
        "  vec4 v = texelFetch(vec_t, pn, 0);\n"
        "  bool has = v.a >= 0.25;\n"
        "  vec2 mv = has ? vec2(-0.5 * v.x, 0.5 * v.y) : vec2(0.0);\n"
        "  float zn = view_z(dn);\n"
        "  imageStore(dil_i, p, vec4(mv, has ? zn : -zn, view_z(df)));\n"
        "  imageStore(luma_i, p, vec4(dot(max(texelFetch(color_t, p, 0).rgb, vec3(0.0)), LUMA)));\n"
        "  if (!has) return;\n"
        "  vec2 m = v4k(mv) > mix(0.25, 0.75, clamp(zn / 100.0, 0.0, 1.0)) ? mv : vec2(0.0);\n"
        "  vec2 fp = ((vec2(p) + 0.5) * pc.size.zw + m) * pc.size.xy - 0.5;\n"
        "  ivec2 b = ivec2(floor(fp));\n"
        "  vec2 f = fp - vec2(b);\n"
        "  float w[4] = float[4]((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y);\n"
        "  uint zb = floatBitsToUint(zn);\n"
        "  for (int i = 0; i < 4; i++) {\n"
        "    ivec2 q = b + ivec2(i & 1, i >> 1);\n"
        "    if (w[i] > FP16_MIN * 10.0 && onscreen(q)) imageAtomicMin(recon_i, q, zb);\n"
        "  }\n"
        "}\n";
static const char taa_shade_src[] =
        "layout(set = 0, binding = 0) uniform sampler2D dil_t;\n"
        "layout(set = 0, binding = 1) uniform sampler2D luma_t;\n"
        "layout(set = 0, binding = 2) uniform sampler2D luma_prev_t;\n"
        "layout(set = 0, binding = 8, rg16f) uniform writeonly image2D out_i;\n"
        "const ivec2 PLUS[5] = ivec2[5](ivec2(0, 0), ivec2(-1, 0), ivec2(1, 0), ivec2(0, -1), ivec2(0, 1));\n"
        "void sort5(inout float s[5]) {\n"
        "  const ivec2 N[9] = ivec2[9](ivec2(0, 3), ivec2(1, 4), ivec2(0, 2), ivec2(1, 3), ivec2(0, 1), ivec2(2, 4), ivec2(1, 2),\n"
        "                              ivec2(3, 4), ivec2(2, 3));\n"
        "  for (int k = 0; k < 9; k++) {\n"
        "    float a = s[N[k].x], b = s[N[k].y];\n"
        "    s[N[k].x] = min(a, b);\n"
        "    s[N[k].y] = max(a, b);\n"
        "  }\n"
        "}\n"
        "float set_difference(float a[5], float b[5]) {\n"
        "  sort5(a);\n"
        "  sort5(b);\n"
        "  if (min(a[4], b[4]) <= 1.175494351e-38) return 0.0;\n"
        "  float best = 65504.0;\n"
        "  int i = 0, j = 0;\n"
        "  for (int k = 0; k < 9 && i < 5 && j < 5; k++) {\n"
        "    float d = a[i] - b[j];\n"
        "    if (abs(d) <= FP16_MIN) return 0.0;\n"
        "    d = sign(d) * (1.0 - min_over_max(a[i], b[j], 0.0));\n"
        "    if (abs(d) < abs(best)) best = d;\n"
        "    if (a[i] < b[j]) i++; else j++;\n"
        "  }\n"
        "  return best;\n"
        "}\n"
        "float difference(ivec2 q) {\n"
        "  vec4 d = texelFetch(dil_t, q, 0);\n"
        "  vec2 uv = (vec2(q) + 0.5) * pc.size.zw, ruv = uv + pc.jit.zw * pc.size.zw + d.xy;\n"
        "  if (pc.st.x < 0.5 || d.z < 0.0 || !inside(ruv)) return 0.0;\n"
        "  ivec2 bc = ivec2(floor((uv + pc.jit.xy * pc.size.zw) * pc.size.xy)), bp = ivec2(floor(ruv * pc.size.xy));\n"
        "  float a[5], b[5];\n"
        "  for (int i = 0; i < 5; i++) {\n"
        "    a[i] = max(texelFetch(luma_t, clampp(bc + PLUS[i]), 0).r, FP16_MIN);\n"
        "    b[i] = max(texelFetch(luma_prev_t, clampp(bp + PLUS[i]), 0).r, FP16_MIN);\n"
        "  }\n"
        "  return set_difference(a, b);\n"
        "}\n"
        "void main() {\n"
        "  ivec2 p = pixel(), o = ivec2(pc.st.zw);\n"
        "  if (any(greaterThanEqual(p, o))) return;\n"
        "  vec2 sum = vec2(0.0);\n"
        "  float n = 0.0;\n"
        "  for (int i = 0; i < 4; i++) {\n"
        "    ivec2 q = 2 * p + ivec2(i & 1, i >> 1);\n"
        "    if (!onscreen(q)) continue;\n"
        "    float d = difference(q);\n"
        "    sum += vec2(d, d != 0.0 ? sign(d) : 0.0);\n"
        "    n += 1.0;\n"
        "  }\n"
        "  imageStore(out_i, p, vec4(sum / max(n, 1.0), 0.0, 0.0));\n"
        "}\n";
static const char taa_shade_down[] =
        "layout(set = 0, binding = 0) uniform sampler2D in_t;\n"
        "layout(set = 0, binding = 8, rg16f) uniform writeonly image2D out_i;\n"
        "void main() {\n"
        "  ivec2 p = pixel(), o = ivec2(pc.st.zw), s = textureSize(in_t, 0);\n"
        "  if (any(greaterThanEqual(p, o))) return;\n"
        "  vec2 sum = vec2(0.0);\n"
        "  float n = 0.0;\n"
        "  for (int i = 0; i < 4; i++) {\n"
        "    ivec2 q = 2 * p + ivec2(i & 1, i >> 1);\n"
        "    if (any(greaterThanEqual(q, s))) continue;\n"
        "    sum += texelFetch(in_t, q, 0).rg;\n"
        "    n += 1.0;\n"
        "  }\n"
        "  imageStore(out_i, p, vec4(sum / max(n, 1.0), 0.0, 0.0));\n"
        "}\n";
static const char taa_shade[] =
        "layout(set = 0, binding = 0) uniform sampler2D mip0_t;\n"
        "layout(set = 0, binding = 1) uniform sampler2D mip1_t;\n"
        "layout(set = 0, binding = 2) uniform sampler2D mip2_t;\n"
        "layout(set = 0, binding = 8, r8) uniform writeonly image2D out_i;\n"
        "void main() {\n"
        "  ivec2 p = pixel(), o = ivec2(pc.st.zw);\n"
        "  if (any(greaterThanEqual(p, o))) return;\n"
        "  vec2 uv = (vec2(p) + 0.5) / vec2(o) + pc.jit.xy * pc.size.zw;\n"
        "  vec2 m0 = texture(mip0_t, uv).rg, m1 = texture(mip1_t, uv).rg, m2 = texture(mip2_t, uv).rg;\n"
        "  float s = max(abs(m0.x * m0.y), max(abs(m1.x * m1.y), abs(m2.x * m2.y)));\n"
        "  imageStore(out_i, p, vec4(clamp(s, 0.0, 1.0)));\n"
        "}\n";
static const char taa_reactivity[] =
        "layout(set = 0, binding = 0) uniform sampler2D dil_t;\n"
        "layout(set = 0, binding = 1) uniform sampler2D vec_t;\n"
        "layout(set = 0, binding = 2) uniform sampler2D acc_prev_t;\n"
        "layout(set = 0, binding = 3) uniform sampler2D shade_t;\n"
        "layout(set = 0, binding = 4) uniform sampler2D luma_t;\n"
        "layout(set = 0, binding = 8, r32ui) uniform readonly uimage2D recon_i;\n"
        "layout(set = 0, binding = 9, rgba8) uniform writeonly image2D react_i;\n"
        "layout(set = 0, binding = 10, r8) uniform writeonly image2D acc_i;\n"
        "layout(set = 0, binding = 11, r8) uniform writeonly image2D lock_i;\n"
        "float disocclusion(vec2 uv, vec2 mv, float zc) {\n"
        "  if (v4k(mv) <= mix(0.25, 0.75, clamp(zc / 100.0, 0.0, 1.0))) mv = vec2(0.0);\n"
        "  vec2 fp = (uv + mv) * pc.size.xy - 0.5;\n"
        "  ivec2 b = ivec2(floor(fp));\n"
        "  vec2 f = fp - vec2(b);\n"
        "  float w[4] = float[4]((1.0 - f.x) * (1.0 - f.y), f.x * (1.0 - f.y), (1.0 - f.x) * f.y, f.x * f.y);\n"
        "  float sum = 0.0, wsum = 0.0, sep = 1.37e-05 * length(pc.size.xy * 0.5);\n"
        "  for (int i = 0; i < 4; i++) {\n"
        "    ivec2 q = b + ivec2(i & 1, i >> 1);\n"
        "    if (!onscreen(q) || w[i] <= FP16_MIN * 10.0) continue;\n"
        "    float zp = uintBitsToFloat(imageLoad(recon_i, q).r), dz = zc - zp;\n"
        "    if (!(dz > 1.175494351e-38)) return 0.0;\n"
        "    sum += clamp(sep * max(zc, zp) / dz, 0.0, 1.0) * w[i];\n"
        "    wsum += w[i];\n"
        "  }\n"
        "  return wsum > 0.0 ? clamp(1.0 - sum / wsum, 0.0, 1.0) : 0.0;\n"
        "}\n"
        "float motion_divergence(vec2 uv, vec2 mv, float zc) {\n"
        "  vec4 r = texelFetch(dil_t, clampp(ivec2((uv + mv) * pc.size.xy)), 0);\n"
        "  float v = v4k(mv);\n"
        "  if (v <= 0.0) return 0.0;\n"
        "  return (1.0 - clamp(v4k(r.xy) / v, 0.0, 1.0)) * min_over_max(abs(r.z), zc, 0.0) * clamp(v / 10.0, 0.0, 1.0);\n"
        "}\n"
        "float thin_feature(ivec2 p) {\n"
        "  const ivec2 O[9] = ivec2[9](ivec2(0, 0), ivec2(-1, -1), ivec2(0, -1), ivec2(1, -1), ivec2(-1, 0), ivec2(1, 0), ivec2(-1, 1),\n"
        "                              ivec2(0, 1), ivec2(1, 1));\n"
        "  float s[9], lo = 3.402823466e+38, hi = 1.175494351e-38;\n"
        "  for (int i = 0; i < 9; i++) {\n"
        "    s[i] = texelFetch(luma_t, clampp(p + O[i]), 0).r;\n"
        "    lo = min(lo, s[i]);\n"
        "    hi = max(hi, s[i]);\n"
        "  }\n"
        "  uint similar = 1u;\n"
        "  float dlo = 3.402823466e+38, dhi = 0.0;\n"
        "  for (int i = 1; i < 9; i++) {\n"
        "    if (abs(s[i] - s[0]) / (hi - lo) < 0.9) similar |= 1u << i;\n"
        "    else { dlo = min(dlo, s[i]); dhi = max(dhi, s[i]); }\n"
        "  }\n"
        "  if (!(s[0] > dhi || s[0] < dlo)) return 0.0;\n"
        "  const uint Q[4] = uint[4](0x17u, 0x2Du, 0xD1u, 0x1A1u);  // (the 2x2 quadrants around the centre: a solid area)\n"
        "  for (int i = 0; i < 4; i++) if ((similar & Q[i]) == Q[i]) return 0.0;\n"
        "  return 1.0 - lo / hi;\n"
        "}\n"
        "void main() {\n"
        "  ivec2 p = pixel();\n"
        "  if (!onscreen(p)) return;\n"
        "  vec2 uv = (vec2(p) + 0.5) * pc.size.zw;\n"
        "  vec4 d = texelFetch(dil_t, p, 0);\n"
        "  bool has = d.z > 0.0;\n"
        "  float zc = abs(d.z);\n"
        "  float disocc = has ? disocclusion(uv, d.xy, zc) : 1.0;\n"
        "  float reactive = 0.0;\n"
        "  for (int y = -1; y <= 1; y++)\n"
        "    for (int x = -1; x <= 1; x++) reactive = max(reactive, texelFetch(vec_t, clampp(p + ivec2(x, y)), 0).z);\n"
        "  float shading = max(clamp(reactive, 0.0, 1.0), clamp(texture(shade_t, uv - pc.jit.xy * pc.size.zw).r, 0.0, 1.0));\n"
        "  float divergence = has ? motion_divergence(uv, d.xy, zc) : 0.0;\n"
        "  vec2 ruv = uv + d.xy;\n"
        "  float acc = pc.st.x > 0.5 && has && inside(ruv) ? clamp(texture(acc_prev_t, ruv).r, 0.0, 1.0) : 0.0;\n"
        "  acc = mix(acc, 0.0, shading);\n"
        "  acc = mix(acc, min(-1.0 / 3.0, acc), disocc);\n"
        "  acc *= float(round(acc * 100.0) > 1.0);\n"
        "  imageStore(acc_i, p, vec4(clamp(acc + 1.0 / 3.0, 0.0, 1.0)));\n"
        "  imageStore(react_i, p, vec4(divergence, disocc, shading, max(acc, 0.0)));\n"
        "  float lock = thin_feature(p);\n"
        "  imageStore(lock_i, p, vec4(lock > 0.01 ? lock : 0.0));\n"
        "}\n";
static const char taa_instability[] =
        "layout(set = 0, binding = 0) uniform sampler2D dil_t;\n"
        "layout(set = 0, binding = 1) uniform sampler2D react_t;\n"
        "layout(set = 0, binding = 2) uniform sampler2D luma_t;\n"
        "layout(set = 0, binding = 3) uniform sampler2D hist_t;\n"
        "layout(set = 0, binding = 8, rgba16f) uniform writeonly image2D hist_i;\n"
        "layout(set = 0, binding = 9, r8) uniform writeonly image2D instab_i;\n"
        "void main() {\n"
        "  ivec2 p = pixel();\n"
        "  if (!onscreen(p)) return;\n"
        "  vec4 d = texelFetch(dil_t, p, 0);\n"
        "  vec2 uv = (vec2(p) + 0.5) * pc.size.zw, cuv = uv + pc.jit.xy * pc.size.zw, ruv = uv + pc.jit.zw * pc.size.zw + d.xy;\n"
        "  vec4 h = vec4(0.0);\n"
        "  float instab = 0.0;\n"
        "  if (pc.st.x > 0.5 && d.z > 0.0 && inside(ruv)) {\n"
        "    vec4 m = texture(react_t, cuv);\n"
        "    if (m.a > 0.9) {\n"
        "      float l = texture(luma_t, cuv).r;\n"
        "      h = texture(hist_t, ruv);\n"
        "      float s0 = min_over_max(l, h.x, 1.0);\n"
        "      if (s0 < 1.0) {\n"
        "        float best = s0;\n"
        "        for (int i = 1; i < 4; i++)\n"
        "          if (sign(l - h.x) == sign(l - h[i])) best = max(best, min_over_max(l, h[i], 0.0));\n"
        "        instab = float(best > s0);\n"
        "      }\n"
        "      h = vec4(l, h.xyz);\n"
        "      instab *= float(h.w != 0.0);\n"
        "      instab *= (1.0 - clamp(v4k(d.xy) / 20.0, 0.0, 1.0)) * (1.0 - m.g) * (1.0 - m.r) * (1.0 - m.b);\n"
        "    }\n"
        "  }\n"
        "  imageStore(hist_i, p, h);\n"
        "  imageStore(instab_i, p, vec4(instab));\n"
        "}\n";
// The light TAA (exec.c mvec_taa, the default; SAVAGEWIND_TAA=full: the seven passes above): one pass. The vector of
// the nearest surface among the pixel and its 4 diagonal neighbours (edges move with what is in front); the history
// there (Catmull-Rom, 5 bilinear taps), clipped in YCoCg to the 3x3's mean +- 1.5 standard deviations (0.9 with
// motion) and its extremes; the new sample a Lanczos 2 of the 3x3 at their jittered distances, deringed to the 3x3.
// The history's .a counts the frames accumulated (up to 16, plus 17 x the still count below, itself up to 16): the
// blend is 1 / count down to 0.08 on a still pixel (0.3 in fast motion), more where the reactive mask (the vectors'
// .z: blended effects) is set (a plain blend: weighting the samples by 1 / (1 + luma) darkened the scene, whose
// values are not display-range). No disocclusion or shading-change detection: the clipping alone drops stale history.
// A line thinner than a pixel (the lights of a distant tower) is missing from the whole 3x3 in some of the 8 jitter
// phases, and clipping there would erase it from the history: it would blink with the camera still. So last8_i keeps
// the pixel's last luma of each phase (8 bits each; pc.st.z: this frame's phase), and where the picture repeats with
// the jitter (no motion for 8 frames, then 4 with the luma their phase had) the history is hardly clipped. By phase, not
// by frames back: at a frame left out the sequence slips, and 8 frames in a row matched nothing (#1890). A frame that
// doesn't match takes back 3. What moves without a vector (grass, water) seldom repeats, and is clipped. The seven
// passes cost the GPU ~2.5 ms at 1440p (RTX 3060), this one ~0.69.
static const char taa_lite[] =
        "layout(set = 0, binding = 0) uniform sampler2D color_t;\n"
        "layout(set = 0, binding = 1) uniform sampler2D vec_t;\n"
        "layout(set = 0, binding = 2) uniform sampler2D depth_t;\n"
        "layout(set = 0, binding = 3) uniform sampler2D hist_t;\n"
        "layout(set = 0, binding = 8, rgba16f) uniform writeonly image2D hist_i;\n"
        "layout(set = 0, binding = 9, rgba16f) uniform writeonly image2D out_i;\n"
        "layout(set = 0, binding = 10, rg32ui) uniform uimage2D last8_i;\n"
        "float lanczos2_sq(float x2) {\n"
        "  x2 = min(x2, 4.0);\n"
        "  float a = 0.4 * x2 - 1.0, b = 0.25 * x2 - 1.0;\n"
        "  return (25.0 / 16.0 * a * a - 9.0 / 16.0) * (b * b);\n"
        "}\n"
        "vec4 history(vec2 uv) {\n"
        "  vec2 sp = uv * pc.size.xy, tc = floor(sp - 0.5) + 0.5, f = sp - tc;\n"
        "  vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));\n"
        "  vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);\n"
        "  vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));\n"
        "  vec2 w3 = f * f * (-0.5 + 0.5 * f);\n"
        "  vec2 w12 = w1 + w2;\n"
        "  vec2 t0 = (tc - 1.0) * pc.size.zw, t3 = (tc + 2.0) * pc.size.zw, t12 = (tc + w2 / w12) * pc.size.zw;\n"
        "  float a = w12.x * w0.y, b = w0.x * w12.y, c = w12.x * w12.y, d = w3.x * w12.y, e = w12.x * w3.y;\n"
        "  vec4 s = textureLod(hist_t, vec2(t12.x, t0.y), 0.0) * a + textureLod(hist_t, vec2(t0.x, t12.y), 0.0) * b +\n"
        "           textureLod(hist_t, t12, 0.0) * c + textureLod(hist_t, vec2(t3.x, t12.y), 0.0) * d +\n"
        "           textureLod(hist_t, vec2(t12.x, t3.y), 0.0) * e;\n"
        "  return s / (a + b + c + d + e);\n"
        "}\n"
        "void main() {\n"
        "  ivec2 p = pixel();\n"
        "  if (!onscreen(p)) return;\n"
        "  vec2 uv = (vec2(p) + 0.5) * pc.size.zw, J = pc.jit.xy;\n"
        "  float dn = texelFetch(depth_t, p, 0).r;\n"
        "  ivec2 pn = p;\n"
        "  for (int i = 0; i < 4; i++) {\n"
        "    ivec2 q = clampp(p + ivec2((i & 1) * 2 - 1, (i >> 1) * 2 - 1));\n"
        "    float d = texelFetch(depth_t, q, 0).r;\n"
        "    if (d < dn) { dn = d; pn = q; }\n"
        "  }\n"
        "  vec4 v = texelFetch(vec_t, pn, 0);\n"
        "  bool has = v.a >= 0.25;\n"
        "  vec2 mv = has ? vec2(-0.5 * v.x, 0.5 * v.y) : vec2(0.0);\n"
        "  vec2 ruv = uv + mv;\n"
        "  bool fresh = pc.st.x < 0.5 || !has || !inside(ruv);\n"
        "  vec4 c4 = texelFetch(color_t, p, 0);\n"
        "  vec3 up = vec3(0.0), mu = vec3(0.0), m2 = vec3(0.0), lo = vec3(65504.0), hi = vec3(-65504.0);\n"
        "  float uw = 0.0, n = 0.0;\n"
        "  for (int y = -1; y <= 1; y++)\n"
        "    for (int x = -1; x <= 1; x++) {\n"
        "      ivec2 q = p + ivec2(x, y);\n"
        "      if (!onscreen(q)) continue;\n"
        "      vec3 s = ycocg(max(texelFetch(color_t, q, 0).rgb, vec3(0.0)));\n"
        "      vec2 o = vec2(x, y) - J;\n"
        "      float w = lanczos2_sq(dot(o, o));\n"
        "      up += s * w; uw += w;\n"
        "      mu += s; m2 += s * s; n += 1.0;\n"
        "      lo = min(lo, s); hi = max(hi, s);\n"
        "    }\n"
        "  mu /= n;\n"
        "  vec3 sigma = sqrt(max(m2 / n - mu * mu, vec3(0.0)));\n"
        "  up = uw > FP16_MIN ? clamp(up / uw, lo, hi) : ycocg(max(c4.rgb, vec3(0.0)));\n"
        "  uvec2 l8 = imageLoad(last8_i, p).xy;\n"
        "  int ph = int(pc.st.z), pw = ph >> 2, pb = (ph & 3) * 8;\n"
        "  uint was = bitfieldExtract(l8[pw], pb, 8);\n"
        "  float yn = max(ycocg(max(c4.rgb, vec3(0.0))).x, 0.0);\n"
        "  uint yq = uint(sqrt(yn / (1.0 + yn)) * 255.0 + 0.5);\n"
        "  vec4 l0 = unpackUnorm4x8(l8.x), l4 = unpackUnorm4x8(l8.y), a8 = min(l0, l4), b8 = max(l0, l4);\n"
        "  float range = max(max(b8.x, b8.y), max(b8.z, b8.w)) - min(min(a8.x, a8.y), min(a8.z, a8.w));\n"
        "  bool same = abs(float(yq) - float(was)) <= 1.1 + 25.5 * range;\n"
        "  l8[pw] = bitfieldInsert(l8[pw], yq, pb, 8);\n"
        "  imageStore(last8_i, p, uvec4(l8, 0u, 0u));\n"
        "  vec3 res = up;\n"
        "  float cnt = 1.0, still = 0.0;\n"
        "  if (!fresh) {\n"
        "    vec4 h = history(ruv);\n"
        "    vec3 hc = ycocg(max(h.rgb, vec3(0.0)));\n"
        "    float n0 = floor(texelFetch(hist_t, clampp(ivec2(ruv * pc.size.xy)), 0).a + 0.5);\n"
        "    float pstill = floor(n0 / 17.0), prevn = n0 - 17.0 * pstill, vel = v4k(mv), react = clamp(v.z, 0.0, 1.0);\n"
        "    still = vel >= 0.25 ? 0.0 : same || pstill < 8.0 ? min(pstill + 1.0, same ? 16.0 : 8.0) : max(pstill - 3.0, 8.0);\n"
        "    float g = mix(1.5, 0.9, clamp(vel / 8.0, 0.0, 1.0));\n"
        "    vec3 bmin = max(mu - g * sigma, lo), bmax = min(mu + g * sigma, hi);\n"
        "    vec3 ctr = 0.5 * (bmin + bmax), ext = 0.5 * (bmax - bmin) + 1e-5, dl = hc - ctr, u3 = abs(dl / ext);\n"
        "    float mx = max(u3.x, max(u3.y, u3.z));\n"
        "    if (mx > 1.0) hc = mix(ctr + dl / mx, hc, clamp(0.25 * still - 2.0, 0.0, 1.0) * 0.95 * (1.0 - react));\n"
        "    float alpha = max(1.0 / (prevn + 1.0), mix(0.08, 0.3, clamp(vel / 16.0, 0.0, 1.0)));\n"
        "    alpha = max(alpha, 0.5 * react);\n"
        "    res = mix(hc, up, alpha);\n"
        "    cnt = min(prevn + 1.0, 16.0);\n"
        "  }\n"
        "  vec3 o = max(rgb(res), vec3(0.0));\n"
        "  imageStore(hist_i, p, vec4(o, cnt + 17.0 * still));\n"
        "  imageStore(out_i, p, vec4(o, c4.a));\n"
        "}\n";
static const char taa_resolve[] =
        "layout(set = 0, binding = 0) uniform sampler2D color_t;\n"
        "layout(set = 0, binding = 1) uniform sampler2D dil_t;\n"
        "layout(set = 0, binding = 2) uniform sampler2D react_t;\n"
        "layout(set = 0, binding = 3) uniform sampler2D instab_t;\n"
        "layout(set = 0, binding = 4) uniform sampler2D hist_t;\n"
        "layout(set = 0, binding = 5) uniform sampler2D lock_t;\n"
        "layout(set = 0, binding = 8, rgba16f) uniform writeonly image2D hist_i;\n"
        "layout(set = 0, binding = 9, rgba16f) uniform writeonly image2D out_i;\n"
        "float lanczos2(float x) {\n"
        "  const float PI = 3.14159265;\n"
        "  x = abs(x);\n"
        "  if (x < 1e-5) return 1.0;\n"
        "  if (x >= 2.0) return 0.0;\n"
        "  return 2.0 * sin(PI * x) * sin(0.5 * PI * x) / (PI * PI * x * x);\n"
        "}\n"
        "float lanczos2_sq(float x2) {\n"
        "  x2 = min(x2, 4.0);\n"
        "  float a = 0.4 * x2 - 1.0, b = 0.25 * x2 - 1.0;\n"
        "  return (25.0 / 16.0 * a * a - 9.0 / 16.0) * (b * b);\n"
        "}\n"
        "vec4 history(vec2 uv) {\n"
        "  vec2 fp = uv * pc.size.xy - 0.5;\n"
        "  ivec2 b = ivec2(floor(fp));\n"
        "  vec2 f = fp - vec2(b);\n"
        "  vec4 wx, wy;\n"
        "  for (int i = 0; i < 4; i++) { wx[i] = lanczos2(float(i - 1) - f.x); wy[i] = lanczos2(float(i - 1) - f.y); }\n"
        "  wx /= dot(wx, vec4(1.0));\n"
        "  wy /= dot(wy, vec4(1.0));\n"
        "  vec4 sum = vec4(0.0), lo = vec4(65504.0), hi = vec4(-65504.0);\n"
        "  for (int j = 0; j < 4; j++)\n"
        "    for (int i = 0; i < 4; i++) {\n"
        "      vec4 s = texelFetch(hist_t, clampp(b + ivec2(i - 1, j - 1)), 0);\n"
        "      sum += s * (wx[i] * wy[j]);\n"
        "      if (i == 1 || i == 2) if (j == 1 || j == 2) { lo = min(lo, s); hi = max(hi, s); }\n"
        "    }\n"
        "  return clamp(sum, lo, hi);\n"
        "}\n"
        "void main() {\n"
        "  ivec2 p = pixel();\n"
        "  if (!onscreen(p)) return;\n"
        "  vec2 uv = (vec2(p) + 0.5) * pc.size.zw, J = pc.jit.xy, cuv = uv + J * pc.size.zw;\n"
        "  vec4 d = texelFetch(dil_t, p, 0);\n"
        "  vec2 mv = d.xy, ruv = uv + mv;\n"
        "  float vel = v4k(mv);\n"
        "  bool fresh = pc.st.x < 0.5 || d.z < 0.0 || !inside(ruv);\n"
        "  vec4 m = texture(react_t, cuv);\n"
        "  float reactive = clamp(m.r, 0.0, 1.0), disocc = clamp(m.g, 0.0, 1.0), shading = clamp(m.b, 0.0, 1.0);\n"
        "  float acc = clamp(m.a, 0.0, 1.0);\n"
        "  acc *= float(round(acc * 100.0) > 1.0);\n"
        "  float instab = texture(instab_t, uv).r;\n"
        "  vec4 c4 = texelFetch(color_t, p, 0);\n"
        "\n"
        "  vec3 hist = vec3(0.0);\n"
        "  float lock = 0.0;\n"
        "  if (!fresh) {\n"
        "    vec4 h = history(ruv);\n"
        "    hist = ycocg(h.rgb);\n"
        "    lock = h.a;\n"
        "  }\n"
        "  float fade = max(shading, max(reactive, disocc));\n"
        "  lock = max(0.0, lock - fade * 2.0);\n"
        "  float lock_now = clamp(clamp(lock - 1.0, 0.0, 1.0) * (2.0 - 1.0), 0.0, 1.0);\n"
        "  lock = clamp(lock + texelFetch(lock_t, p, 0).r * (1.0 - reactive), 0.0, 2.0);\n"
        "  lock = max(0.0, lock - 0.1 / pc.st.y * (1.0 - fade));\n"
        "  lock *= float(inside(uv - mv));\n"
        "\n"
        "  float hw = min(acc, mix(acc, 0.15, clamp(vel / 0.5, 0.0, 1.0)));\n"
        "\n"
        "  vec3 up = vec3(0.0), mu = vec3(0.0), m2 = vec3(0.0), lo = vec3(65504.0), hi = vec3(-65504.0);\n"
        "  float uw = 0.0, bw = 0.0;\n"
        "  for (int y = -1; y <= 1; y++)\n"
        "    for (int x = -1; x <= 1; x++) {\n"
        "      ivec2 q = p + ivec2(x, y);\n"
        "      if (!onscreen(q)) continue;\n"
        "      vec3 s = ycocg(max(texelFetch(color_t, q, 0).rgb, vec3(0.0)));\n"
        "      vec2 o = vec2(x, y) - J;\n"
        "      float o2 = dot(o, o), w = lanczos2_sq(o2), b = exp(-2.3 * o2);\n"
        "      up += s * w; uw += w;\n"
        "      mu += s * b; m2 += s * s * b; bw += b;\n"
        "      lo = min(lo, s); hi = max(hi, s);\n"
        "    }\n"
        "  mu /= bw;\n"
        "  vec3 sigma = sqrt(abs(m2 / bw - mu * mu));\n"
        "  uw *= float(uw > FP16_MIN);\n"
        "  if (uw > FP16_MIN) {\n"
        "    up = clamp(up / uw, lo, hi);\n"
        "    uw *= 0.74 / 16.0;\n"
        "  }\n"
        "  if (acc == 0.0) { up = mu; uw = 1.0; hw = 0.0; }\n"
        "\n"
        "  float t = max(max(clamp(vel / 20.0, 0.0, 1.0), clamp(0.75 - d.w / 20.0, 0.0, 1.0)),\n"
        "                max(max(1.0 - acc, sqrt(reactive)), shading));\n"
        "  vec3 box = sigma * vec3(1.7, 1.0, 1.0) * mix(3.0, 1.0, t);\n"
        "  vec3 th = (hist - mu) / max(box, vec3(1.193e-7));\n"
        "  if (length(th) > 1.0) {\n"
        "    vec3 clipped = normalize(th) * box + mu;\n"
        "    hist = mix(clipped, hist, clamp(max(instab, lock_now) * acc * (1.0 - disocc), 0.0, 1.0));\n"
        "  }\n"
        "\n"
        "  hw *= float(hw > FP16_MIN);\n"
        "  hw = max(FP16_MIN, hw + uw);\n"
        "  vec3 col = max(rgb(mix(hist, up, clamp(uw / hw, 0.0, 1.0))), vec3(0.0));\n"
        "  imageStore(hist_i, p, vec4(col, lock));\n"
        "  int view = int(pc.st.z);\n"
        "  if (view != 0) {\n"
        "    vec3 grey = vec3(dot(col, LUMA) * 0.5);\n"
        "    float v = view == 1 ? disocc : view == 2 ? acc : view == 3 ? shading : view == 4 ? instab : view == 5 ? lock_now\n"
        "            : view == 6 ? reactive : float(d.z < 0.0);\n"
        "    col = mix(grey, vec3(1.0, 0.1, 0.6), clamp(v, 0.0, 1.0));\n"
        "  }\n"
        "  imageStore(out_i, p, vec4(col, c4.a));\n"
        "}\n";

#include "nvn/vulkan/screen_filter.h"

static const char *builtin_src(const char *name, int *stage) {
    if (!strcmp(name, "present.vert")) {
        *stage = STAGE_VERTEX;
        // pv[0].x: flip (lower-left origin), pv[1]: uv crop (origin, size). Fullscreen triangle; Vulkan NDC y points down.
        return "#version 450\n"
               "layout(push_constant) uniform P { vec4 a; vec4 crop; } pc;\n"
               "layout(location = 0) out vec2 uv;\n"
               "void main() {\n"
               "  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
               "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
               "  vec2 u = vec2(p.x, pc.a.x > 0.5 ? 1.0 - p.y : p.y);\n"
               "  uv = pc.crop.xy + u * pc.crop.zw;\n"
               "}\n";
    }
    if (!strcmp(name, "present.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(location = 0) in vec2 uv;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() { o = vec4(texture(t, uv).rgb, 1.0); }\n";
    }
    // Accessibility > Colour vision (runtime/colour_vision.h; exec.c vk_present_draw): present.frag with the
    // correction's 3x3 matrix applied in linear light, rows r0..r2 after the vertex shader's 32 bytes. r0.w = 1: the
    // picture is already linear (HDR's float picture), else it holds sRGB-encoded values (the game's 8-bit image, read
    // raw), decoded and encoded again around the matrix.
    if (!strcmp(name, "present_cvd.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { layout(offset = 32) vec4 r0; vec4 r1; vec4 r2; } pc;\n"
               "layout(location = 0) in vec2 uv;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 enc(vec3 c) { return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(0.0031308, c)); }\n"
               "vec3 dec(vec3 c) { return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(0.04045, c)); }\n"
               "void main() {\n"
               "  vec3 c = texture(t, uv).rgb;\n"
               "  bool lin = pc.r0.w > 0.5;\n"
               "  vec3 l = lin ? c : dec(clamp(c, 0.0, 1.0));\n"
               "  vec3 m = max(vec3(dot(pc.r0.xyz, l), dot(pc.r1.xyz, l), dot(pc.r2.xyz, l)), vec3(0.0));\n"
               "  o = vec4(lin ? m : enc(min(m, vec3(1.0))), 1.0);\n"
               "}\n";
    }
    // Video > Colour > Screen filter (exec.c screen_filter)
    if (!strcmp(name, "screen_filter.frag") || !strcmp(name, "screen_cells.frag")) {
        *stage = STAGE_FRAGMENT;
        return name[7] == 'c' ? k_screen_cells : k_screen_filter;
    }
    // ---- post passes before the present (Video tab "Anti-aliasing" / "Upscaler"): exec.c vk_present_draw.
    // Each draws a fullscreen triangle into an image the size of its output; push constants: two vec4.
    if (!strcmp(name, "post.vert")) {
        *stage = STAGE_VERTEX;
        return "#version 450\n"
               "void main() {\n"
               "  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
               "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
               "}\n";
    }
    // SMAA 1x (third_party/smaa, runtime/nvn/smaa_data.c): the reference SMAA.hlsl in its GLSL mode, High preset,
    // with an entry point per pass. a = SMAA_RT_METRICS (1 / size, size). The vertex-stage offset helpers run per
    // pixel here. Luma edges (t0 = colour) -> blending weights (t0 = edges, t1 = area, t2 = search) -> neighbourhood
    // blending (t0 = colour, t1 = weights). Vulkan's texture origin is top-left, as SMAA expects (no flips).
    if (!strncmp(name, "smaa_", 5)) {
        *stage = STAGE_FRAGMENT;
        static char *src[3];
        int k = !strcmp(name, "smaa_edge.frag") ? 0 : !strcmp(name, "smaa_weight.frag") ? 1 : !strcmp(name, "smaa_blend.frag") ? 2 : -1;
        if (k < 0) return NULL;
        if (!src[k]) {
            extern const char smaa_hlsl_src[];
            static const char *head =
                "#version 450\n"
                "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
                "#define SMAA_RT_METRICS pc.a\n"
                "#define SMAA_GLSL_4\n"
                "#define SMAA_PRESET_HIGH\n";
            static const char *mains[3] = {
                "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
                "layout(location = 0) out vec4 o;\n"
                "void main() {\n"
                "  vec2 uv = gl_FragCoord.xy * SMAA_RT_METRICS.xy;\n"
                "  vec4 off[3];\n"
                "  SMAAEdgeDetectionVS(uv, off);\n"
                "  o = vec4(SMAALumaEdgeDetectionPS(uv, off, t0), 0.0, 0.0);\n"
                "}\n",
                "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
                "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
                "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
                "layout(location = 0) out vec4 o;\n"
                "void main() {\n"
                "  vec2 uv = gl_FragCoord.xy * SMAA_RT_METRICS.xy, pix;\n"
                "  vec4 off[3];\n"
                "  SMAABlendingWeightCalculationVS(uv, pix, off);\n"
                "  o = SMAABlendingWeightCalculationPS(uv, pix, off, t0, t1, t2, vec4(0.0));\n"
                "}\n",
                "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
                "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
                "layout(location = 0) out vec4 o;\n"
                "void main() {\n"
                "  vec2 uv = gl_FragCoord.xy * SMAA_RT_METRICS.xy;\n"
                "  vec4 off;\n"
                "  SMAANeighborhoodBlendingVS(uv, off);\n"
                "  o = vec4(SMAANeighborhoodBlendingPS(uv, off, t0, t1).rgb, 1.0);\n"
                "}\n"};
            size_t n = strlen(head) + strlen(smaa_hlsl_src) + strlen(mains[k]) + 1;
            src[k] = malloc(n);
            snprintf(src[k], n, "%s%s%s", head, smaa_hlsl_src, mains[k]);
        }
        return src[k];
    }
    // AMD FidelityFX Super Resolution 1 (MIT), EASU: edge-adaptive upscale. a = (in / out scale xy, offset zw),
    // b.xy = input size (alpha: bilinear, for the 3D scene's composite, exec.c scene_upscale). 12 taps around the source pixel, direction / edge length from luma, Lanczos-2-like
    // weights stretched along the edge, clamped to the nearest 4 (no ringing). b.z = 1: the input is linear (BOTW's
    // 3D scene, exec.c scene_post): taken to gamma 2.0 first, as FSR 1 wants perceptual input, and left there for
    // RCAS. In linear light the small differences in shadows and leaves counted for little next to the lit parts', so
    // the edge directions and the clamp to the nearest 4 made flat blotches there once the composite's gamma brought
    // them out: rocks and trees looked posterized, the more the smaller the scene (#141).
    if (!strcmp(name, "easu.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 tap(ivec2 p) {\n"
               "  vec3 c = texelFetch(t, clamp(p, ivec2(0), ivec2(pc.b.xy) - 1), 0).rgb;\n"
               "  return pc.b.z > 0.5 ? sqrt(max(c, vec3(0.0))) : c;\n"
               "}\n"
               "float lum(vec3 c) { return c.g + 0.5 * (c.r + c.b); }\n"
               "void setf(inout vec2 dir, inout float len, float w, float lA, float lB, float lC, float lD, float lE) {\n"
               "  float dx = lD - lB, dy = lE - lA;\n"
               "  float lx = clamp(abs(dx) / max(max(abs(lD - lC), abs(lC - lB)), 1.0 / 65536.0), 0.0, 1.0);\n"
               "  float ly = clamp(abs(dy) / max(max(abs(lE - lC), abs(lC - lA)), 1.0 / 65536.0), 0.0, 1.0);\n"
               "  dir += vec2(dx, dy) * w;\n"
               "  len += (lx * lx + ly * ly) * w;\n"
               "}\n"
               "void tapf(inout vec3 ac, inout float aw, vec2 off, vec2 dir, vec2 len2, float lob, float clp, vec3 c) {\n"
               "  vec2 v = vec2(dot(off, dir), dot(off, vec2(-dir.y, dir.x))) * len2;\n"
               "  float d2 = min(dot(v, v), clp);\n"
               "  float wb = 0.4 * d2 - 1.0, wa = lob * d2 - 1.0;\n"
               "  wb *= wb; wa *= wa;\n"
               "  float w = (1.5625 * wb - 0.5625) * wa;\n"
               "  ac += c * w; aw += w;\n"
               "}\n"
               "void main() {\n"
               "  vec2 pp = floor(gl_FragCoord.xy) * pc.a.xy + pc.a.zw;\n"
               "  float alpha = texture(t, (pp + 0.5) / pc.b.xy).a;\n"
               "  vec2 fpf = floor(pp); pp -= fpf;\n"
               "  ivec2 fp = ivec2(fpf);\n"
               "  //    b c\n"
               "  //  e f g h\n"
               "  //  i j k l\n"
               "  //    n o\n"
               "  vec3 bC = tap(fp + ivec2(0, -1)), cC = tap(fp + ivec2(1, -1));\n"
               "  vec3 eC = tap(fp + ivec2(-1, 0)), fC = tap(fp), gC = tap(fp + ivec2(1, 0)), hC = tap(fp + ivec2(2, 0));\n"
               "  vec3 iC = tap(fp + ivec2(-1, 1)), jC = tap(fp + ivec2(0, 1)), kC = tap(fp + ivec2(1, 1)), lC = tap(fp + ivec2(2, 1));\n"
               "  vec3 nC = tap(fp + ivec2(0, 2)), oC = tap(fp + ivec2(1, 2));\n"
               "  float bL = lum(bC), cL = lum(cC), eL = lum(eC), fL = lum(fC), gL = lum(gC), hL = lum(hC);\n"
               "  float iL = lum(iC), jL = lum(jC), kL = lum(kC), lL = lum(lC), nL = lum(nC), oL = lum(oC);\n"
               "  vec2 dir = vec2(0.0);\n"
               "  float len = 0.0;\n"
               "  setf(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);\n"
               "  setf(dir, len, pp.x * (1.0 - pp.y), cL, fL, gL, hL, kL);\n"
               "  setf(dir, len, (1.0 - pp.x) * pp.y, fL, iL, jL, kL, nL);\n"
               "  setf(dir, len, pp.x * pp.y, gL, jL, kL, lL, oL);\n"
               "  float dr = dot(dir, dir);\n"
               "  bool zro = dr < 1.0 / 32768.0;\n"
               "  dir = zro ? vec2(1.0, 0.0) : dir * inversesqrt(dr);\n"
               "  len = len * 0.5; len *= len;\n"
               "  float stretch = dot(dir, dir) / max(abs(dir.x), abs(dir.y));\n"
               "  vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);\n"
               "  float lob = 0.5 - 0.29 * len, clp = 1.0 / lob;\n"
               "  vec3 mn = min(min(fC, gC), min(jC, kC)), mx = max(max(fC, gC), max(jC, kC));\n"
               "  vec3 ac = vec3(0.0);\n"
               "  float aw = 0.0;\n"
               "  tapf(ac, aw, vec2(0.0, -1.0) - pp, dir, len2, lob, clp, bC);\n"
               "  tapf(ac, aw, vec2(1.0, -1.0) - pp, dir, len2, lob, clp, cC);\n"
               "  tapf(ac, aw, vec2(-1.0, 1.0) - pp, dir, len2, lob, clp, iC);\n"
               "  tapf(ac, aw, vec2(0.0, 1.0) - pp, dir, len2, lob, clp, jC);\n"
               "  tapf(ac, aw, vec2(0.0, 0.0) - pp, dir, len2, lob, clp, fC);\n"
               "  tapf(ac, aw, vec2(-1.0, 0.0) - pp, dir, len2, lob, clp, eC);\n"
               "  tapf(ac, aw, vec2(1.0, 1.0) - pp, dir, len2, lob, clp, kC);\n"
               "  tapf(ac, aw, vec2(2.0, 1.0) - pp, dir, len2, lob, clp, lC);\n"
               "  tapf(ac, aw, vec2(2.0, 0.0) - pp, dir, len2, lob, clp, hC);\n"
               "  tapf(ac, aw, vec2(1.0, 0.0) - pp, dir, len2, lob, clp, gC);\n"
               "  tapf(ac, aw, vec2(1.0, 2.0) - pp, dir, len2, lob, clp, oC);\n"
               "  tapf(ac, aw, vec2(0.0, 2.0) - pp, dir, len2, lob, clp, nC);\n"
               "  vec3 bilerp = mix(mix(fC, gC, pp.x), mix(jC, kC, pp.x), pp.y);\n"
               "  vec3 c = aw > 1.0 / 32768.0 ? ac / aw : bilerp;\n"
               "  if (isnan(c.r) || isnan(c.g) || isnan(c.b) || isinf(c.r) || isinf(c.g) || isinf(c.b)) c = bilerp;\n"
               "  o = vec4(clamp(c, mn, mx), alpha);\n"
               "}\n";
    }
    // FSR 1 RCAS: contrast-adaptive sharpening of the EASU output (same size). a.x = sharpness (exp2(-stops)),
    // b.xy = image size. The lobe is limited so the result stays inside the neighbours' range; noise is damped.
    // b.z = 1: the input is EASU's gamma 2.0 of a linear image, the output linear again.
    if (!strcmp(name, "rcas.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 tap(ivec2 p) { return texelFetch(t, clamp(p, ivec2(0), ivec2(pc.b.xy) - 1), 0).rgb; }\n"
               "float lum(vec3 c) { return c.g + 0.5 * (c.r + c.b); }\n"
               "void main() {\n"
               "  ivec2 ip = ivec2(gl_FragCoord.xy);\n"
               "  //    b\n"
               "  //  d e f\n"
               "  //    h\n"
               "  vec3 b = tap(ip + ivec2(0, -1)), d = tap(ip + ivec2(-1, 0)), e = tap(ip), f = tap(ip + ivec2(1, 0)), h = tap(ip + ivec2(0, 1));\n"
               "  float bL = lum(b), dL = lum(d), eL = lum(e), fL = lum(f), hL = lum(h);\n"
               "  float nz = 0.25 * (bL + dL + fL + hL) - eL;\n"
               "  float rng = max(max(max(bL, dL), max(eL, fL)), hL) - min(min(min(bL, dL), min(eL, fL)), hL);\n"
               "  nz = 1.0 - 0.5 * clamp(abs(nz) / max(rng, 1.0 / 65536.0), 0.0, 1.0);\n"
               "  vec3 mn4 = min(min(b, d), min(f, h)), mx4 = max(max(b, d), max(f, h));\n"
               "  vec3 hitMin = min(mn4, e) / max(4.0 * mx4, vec3(1.0 / 65536.0));\n"
               "  vec3 hitMax = (1.0 - max(mx4, e)) / min(4.0 * mn4 - 4.0, vec3(-1.0 / 65536.0));\n"
               "  vec3 lobeRGB = max(-hitMin, hitMax);\n"
               "  float lobe = max(-(0.25 - 1.0 / 16.0), min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * pc.a.x * nz;\n"
               "  vec3 r = (lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0);\n"
               "  if (isnan(r.r) || isnan(r.g) || isnan(r.b) || isinf(r.r) || isinf(r.g) || isinf(r.b)) r = e;\n"
               "  r = clamp(r, vec3(0.0), vec3(1.0));\n"
               "  o = vec4(pc.b.z > 0.5 ? r * r : r, texelFetch(t, ip, 0).a);\n"
               "}\n";
    }
    // AMD FidelityFX CAS (MIT), contrast-adaptive sharpening without scaling (ffx_cas.h CasFilter, its green-weight
    // path): a 3x3 neighbourhood's soft minimum and maximum set how far each pixel may be pushed away from its cross
    // neighbours, so edges sharpen without halos and flat or noisy areas stay. a.x = sharpness 0..1 (peak -1/8 ..
    // -1/5), b.xy = image size. Alpha passes through (exec.c scene_post).
    // a.y = 1: RCAS's noise measure on top (how far the pixel sits from its cross neighbours' average, against their
    // range), taking the sharpening off a pixel that stands alone, as the far detail the camera can't resolve does
    // (a tower's glyphs and lattice at a distance: dots that flicker as it moves, #1720); a.y = 0: CAS as before.
    // Motion vectors over the scene (SAVAGEWIND_MVEC_VIEW, exec.c mvec_scene_view): t0 the scene, t1 the motion vectors
    // (exec.c mvec_fill: NDC distance from the previous frame in .xy; .a 1 for a draw's own vector, 0.5 for the camera's,
    // 0 for none). The scene's grey mixed with a hue for the direction, as strong as the length against a.x pixels;
    // camera vectors hatched; no vector: the scene darkened and blue; the reactive mask (.z, 4x: effects are faint)
    // magenta over them. a.x < 0:
    // raw (red = .a, green / blue = |x| / |y|
    // times -a.x). b.xy: the motion vectors' size, b.zw: the output's.
    if (!strcmp(name, "mvec_view.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
               "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() {\n"
               "  vec2 uv = gl_FragCoord.xy / pc.b.zw;\n"
               "  vec4 s = texture(t0, uv);\n"
               "  float l = dot(s.rgb, vec3(0.299, 0.587, 0.114));\n"
               "  vec4 m = texelFetch(t1, ivec2(uv * pc.b.xy), 0);\n"
               "  if (pc.a.x < 0.0) { o = vec4(m.a, clamp(abs(m.xy) * -pc.a.x, 0.0, 1.0), s.a); return; }\n"
               "  if (m.a < 0.25) { o = vec4(l * 0.3, l * 0.3, l * 0.3 + 0.2, s.a); return; }\n"
               "  vec2 px = m.xy * 0.5 * pc.b.xy;\n"
               "  float k = clamp(length(px) / max(pc.a.x, 0.001), 0.0, 1.0);\n"
               "  vec3 hue = 0.5 + 0.5 * cos(atan(px.y, px.x) + vec3(0.0, 2.094, 4.189));\n"
               "  vec3 c = mix(vec3(l * 0.6), hue, k);\n"
               "  if (m.a < 0.75 && ((int(gl_FragCoord.x + gl_FragCoord.y) >> 3) & 1) != 0) c = mix(c, vec3(l * 0.6), 0.65);\n"
               "  c = mix(c, vec3(1.0, 0.25, 1.0), clamp(m.z * 4.0, 0.0, 1.0) * 0.8);\n"
               "  o = vec4(c, s.a);\n"
               "}\n";
    }
    // Motion vectors for the pixels no draw gave one (exec.c mvec_fill): t0 the object vectors (begin_pass's motion
    // target, alpha 1 where written), t1 the scene depth. Those pixels get the camera's motion: this frame's NDC from
    // their position and depth, taken by m (the previous frame's view-projection * the inverse of this frame's) to the
    // previous frame's; alpha 0.5. Vectors are clip-space NDC differences, as the object vectors (mvec_rt): the
    // viewports have a negative height (exec.c set_viewport: y up), so a pixel's clip y is minus its framebuffer NDC y,
    // and the game's NDC y is that times a.x (-1 when the vertex shaders flip y, ShaderKey.flip_y). a.y: 1 when the
    // game's depth range is [-1, 1] (depth = (z + 1) / 2). a.z: 1 = camera vectors everywhere, 2 = camera minus object
    // vector where there is one (SAVAGEWIND_MVEC_CAMONLY). b.xy: this frame's jitter minus the previous frame's in the
    // game's NDC (mvec_reprojection), taken out of every vector: what remains is the motion alone.
    if (!strcmp(name, "mvec_fill.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
               "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
               "layout(push_constant) uniform P { layout(row_major) mat4 m; vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
               "  vec4 v = texelFetch(t0, p, 0);\n"
               "  vec2 jit = vec2(pc.b.x, pc.b.y * pc.a.x);\n"
               "  if (v.a > 0.5 && pc.a.z == 0.0) { o = vec4(v.xy - jit, v.zw); return; }\n"
               "  if (v.a < 0.5 && pc.a.z == 2.0) { o = vec4(0.0); return; }\n"
               "  vec2 fb = gl_FragCoord.xy / vec2(textureSize(t0, 0)) * 2.0 - 1.0;\n"
               "  vec2 clip = vec2(fb.x, -fb.y);\n"
               "  float d = texelFetch(t1, p, 0).r;\n"
               "  vec4 q = pc.m * vec4(clip.x, clip.y * pc.a.x, pc.a.y != 0.0 ? d * 2.0 - 1.0 : d, 1.0);\n"
               "  vec2 prev = vec2(q.x, q.y * pc.a.x) / q.w;\n"
               "  o = pc.a.z == 2.0 ? vec4(clip - prev - v.xy, 0.0, 1.0) : vec4(clip - prev - jit, v.z, 0.5);\n"
               "}\n";
    }
    // FSR 3's inputs (exec.c fsr3_scene), at the render size: the scene depth as R32F (t0, a depth view), and the
    // reactive mask from the motion vectors' .z (t0) as R8
    if (!strcmp(name, "fsr3_depth.frag") || !strcmp(name, "fsr3_reactive.frag")) {
        *stage = STAGE_FRAGMENT;
        return name[5] == 'd' ? "#version 450\n"
                                "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
                                "layout(location = 0) out vec4 o;\n"
                                "void main() { o = vec4(texelFetch(t0, ivec2(gl_FragCoord.xy), 0).r); }\n"
                              : "#version 450\n"
                                "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
                                "layout(location = 0) out vec4 o;\n"
                                "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
                                "void main() { o = vec4(clamp(texelFetch(t0, ivec2(gl_FragCoord.xy), 0).z * pc.a.x, 0.0, 1.0)); }\n";
    }
    if (!strncmp(name, "taa_", 4)) {
        static const char *const names[] = {"taa_prepare.comp", "taa_shade_src.comp", "taa_shade_down.comp", "taa_shade.comp",
                                            "taa_reactivity.comp", "taa_instability.comp", "taa_resolve.comp", "taa_lite.comp"};
        static const char *const bodies[] = {taa_prepare, taa_shade_src, taa_shade_down, taa_shade, taa_reactivity,
                                             taa_instability, taa_resolve, taa_lite};
        static char *src[8];
        for (int i = 0; i < 8; i++) {
            if (strcmp(name, names[i])) continue;
            if (!src[i]) {
                size_t a = strlen(taa_common), b = strlen(bodies[i]);
                src[i] = malloc(a + b + 1);
                memcpy(src[i], taa_common, a);
                memcpy(src[i] + a, bodies[i], b + 1);
            }
            *stage = STAGE_COMPUTE;
            return src[i];
        }
        return NULL;
    }
    if (!strcmp(name, "cas.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 tap(ivec2 p) { return texelFetch(t, clamp(p, ivec2(0), ivec2(pc.b.xy) - 1), 0).rgb; }\n"
               "float lum(vec3 c) { return c.g + 0.5 * (c.r + c.b); }\n"
               "void main() {\n"
               "  ivec2 ip = ivec2(gl_FragCoord.xy);\n"
               "  //  a b c\n"
               "  //  d e f\n"
               "  //  g h i\n"
               "  vec3 a = tap(ip + ivec2(-1, -1)), b = tap(ip + ivec2(0, -1)), c = tap(ip + ivec2(1, -1));\n"
               "  vec3 d = tap(ip + ivec2(-1, 0)), f = tap(ip + ivec2(1, 0));\n"
               "  vec3 g = tap(ip + ivec2(-1, 1)), h = tap(ip + ivec2(0, 1)), i = tap(ip + ivec2(1, 1));\n"
               "  vec4 e4 = texelFetch(t, ip, 0);\n"
               "  vec3 e = e4.rgb;\n"
               "  vec3 mn = min(min(min(d, e), min(f, b)), h);\n"
               "  vec3 mn2 = min(min(min(mn, a), min(c, g)), i);\n"
               "  mn += mn2;\n"
               "  vec3 mx = max(max(max(d, e), max(f, b)), h);\n"
               "  vec3 mx2 = max(max(max(mx, a), max(c, g)), i);\n"
               "  mx += mx2;\n"
               "  vec3 amp = clamp(min(mn, 2.0 - mx) / max(mx, vec3(1.0 / 65536.0)), 0.0, 1.0);\n"
               "  amp = sqrt(amp);\n"
               "  float peak = -1.0 / mix(8.0, 5.0, clamp(pc.a.x, 0.0, 1.0));\n"
               "  float w = amp.g * peak;\n"
               "  float bL = lum(b), dL = lum(d), eL = lum(e), fL = lum(f), hL = lum(h);\n"
               "  float rng = max(max(max(bL, dL), max(eL, fL)), hL) - min(min(min(bL, dL), min(eL, fL)), hL);\n"
               "  w *= 1.0 - pc.a.y * clamp(abs(0.25 * (bL + dL + fL + hL) - eL) / max(rng, 1.0 / 65536.0), 0.0, 1.0);\n"
               "  vec3 r = (b * w + d * w + f * w + h * w + e) / (1.0 + 4.0 * w);\n"
               "  o = vec4(max(r, 0.0), e4.a);\n"
               "}\n";
    }
    // The 3D scene rendered larger than its place in the final image (Render scale over 100%) brought down to it (exec.c
    // scene_post): each output pixel is the average of the scene over its own area, each scene pixel weighted by how
    // much of it lies inside (a box filter, exact at any ratio up to 3; at 2x a plain 2x2 average). a.xy = scene pixels
    // per output pixel, b.xy = the scene's size. In the scene's own linear light, alpha averaged too.
    if (!strcmp(name, "area_down.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() {\n"
               "  vec2 p0 = floor(gl_FragCoord.xy) * pc.a.xy, p1 = p0 + pc.a.xy;\n"
               "  ivec2 i0 = ivec2(floor(p0)), i1 = ivec2(ceil(p1)) - 1, lim = ivec2(pc.b.xy) - 1;\n"
               "  vec4 s = vec4(0.0);\n"
               "  float ws = 0.0;\n"
               "  for (int y = i0.y; y <= min(i1.y, i0.y + 3); y++) {\n"
               "    float wy = min(float(y + 1), p1.y) - max(float(y), p0.y);\n"
               "    for (int x = i0.x; x <= min(i1.x, i0.x + 3); x++) {\n"
               "      float w = wy * (min(float(x + 1), p1.x) - max(float(x), p0.x));\n"
               "      s += w * texelFetch(t, clamp(ivec2(x, y), ivec2(0), lim), 0);\n"
               "      ws += w;\n"
               "    }\n"
               "  }\n"
               "  o = s / max(ws, 1.0 / 65536.0);\n"
               "}\n";
    }
    // Mirrored world: Link's model in the pause menu flipped left to right, the background kept (exec.c
    // pause_link_mirror). t0: the picture with him, t1: without him, t2: his depth (1: none). Where he is, his colours;
    // around him (the glow of what he holds, his smoothed edges), what he adds to the background there.
    if (!strcmp(name, "pause_link.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
               "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
               "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy), q = ivec2(int(pc.b.x) - 1 - p.x, p.y);\n"
               "  o = texelFetch(t1, p, 0);\n"
               "  vec3 link = texelFetch(t0, q, 0).rgb, under = texelFetch(t1, q, 0).rgb;\n"
               "  ivec2 ds = textureSize(t2, 0);\n"
               "  float z = texelFetch(t2, clamp(ivec2((vec2(q) + 0.5) / pc.b.xy * vec2(ds)), ivec2(0), ds - 1), 0).r;\n"
               "  o.rgb = z < 1.0 ? link : max(o.rgb + link - under, 0.0);\n"
               "}\n";
    }
    // A face of the surroundings cube with its thin lights spread out (exec.c env_cube_thin, #1765). t0: a copy of the
    // face. CUBE_EXCESS(p, c): what texel p has over its surroundings, c the texel. Its surroundings: of the pairs of
    // texels beside it, one and two texels to the left and right, above and below, the pair whose brighter one is the
    // darkest. Over a.x times that (its brightest channel) + a.y the texel goes over to the pair's colour, all of it at
    // twice that: a light one or two texels across (the glow along a tower's sides, much thinner than a texel) goes,
    // the sky, wider lights and everything else stay. cube_haze_x.frag: that excess blurred left and right (a Gaussian
    // of a.z texels, the face's own texels: none from past its edges). cube_haze_y.frag: t0 that, blurred up and down
    // (a.x), mixed into t1, the face's blur so far, by a.y (1: replaced). cube_thin.frag: the texel without its excess
    // + a.z times t1, the blur.
    if (!strcmp(name, "cube_haze_x.frag") || !strcmp(name, "cube_thin.frag")) {
        *stage = STAGE_FRAGMENT;
#define CUBE_EXCESS                                                                                             \
    "#version 450\n"                                                                                            \
    "layout(set = 0, binding = 0) uniform sampler2D t0;\n"                                                      \
    "layout(set = 0, binding = 1) uniform sampler2D t1;\n"                                                      \
    "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"                                                 \
    "layout(location = 0) out vec4 o;\n"                                                                        \
    "float m3(vec3 c) { return max(c.r, max(c.g, c.b)); }\n"                                                    \
    "vec3 tx(ivec2 p) { return min(texelFetch(t0, clamp(p, ivec2(0), textureSize(t0, 0) - 1), 0).rgb, vec3(65000.0)); }\n" \
    "vec3 excess(ivec2 p, out vec3 c) {\n"                                                                      \
    "  c = tx(p);\n"                                                                                            \
    "  vec3 s[8] = vec3[8](tx(p - ivec2(1, 0)), tx(p + ivec2(1, 0)), tx(p - ivec2(0, 1)), tx(p + ivec2(0, 1)),\n" \
    "                      tx(p - ivec2(2, 0)), tx(p + ivec2(2, 0)), tx(p - ivec2(0, 2)), tx(p + ivec2(0, 2)));\n" \
    "  float ref = 3.0e38; vec3 bg = c;\n"                                                                      \
    "  for (int i = 0; i < 8; i += 2) {\n"                                                                      \
    "    float m = max(m3(s[i]), m3(s[i + 1]));\n"                                                              \
    "    if (m < ref) { ref = m; bg = 0.5 * (s[i] + s[i + 1]); }\n"                                             \
    "  }\n"                                                                                                     \
    "  float th = pc.a.x * ref + pc.a.y;\n"                                                                     \
    "  return clamp((m3(c) - th) / th, 0.0, 1.0) * (c - min(bg, c));\n"                                         \
    "}\n"
        if (!strcmp(name, "cube_thin.frag"))
            return CUBE_EXCESS "void main() {\n"
                               "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
                               "  vec3 c, e = excess(p, c);\n"
                               "  o = vec4(c - e + pc.a.z * texelFetch(t1, p, 0).rgb, 1.0);\n"
                               "}\n";
        return CUBE_EXCESS "void main() {\n"
                           "  ivec2 p = ivec2(gl_FragCoord.xy), n = textureSize(t0, 0);\n"
                           "  float k = -0.5 / (pc.a.z * pc.a.z), ws = 0.0;\n"
                           "  vec3 s = vec3(0.0), c;\n"
                           "  for (int d = -7; d <= 7; d++) {\n"
                           "    float w = exp(k * float(d * d));\n"
                           "    ws += w;\n"
                           "    if (p.x + d >= 0 && p.x + d < n.x) s += w * excess(p + ivec2(d, 0), c);\n"
                           "  }\n"
                           "  o = vec4(s / ws, 1.0);\n"
                           "}\n";
#undef CUBE_EXCESS
    }
    if (!strcmp(name, "cube_haze_y.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
               "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy), n = textureSize(t0, 0);\n"
               "  float k = -0.5 / (pc.a.x * pc.a.x), ws = 0.0;\n"
               "  vec3 s = vec3(0.0);\n"
               "  for (int d = -7; d <= 7; d++) {\n"
               "    float w = exp(k * float(d * d));\n"
               "    ws += w;\n"
               "    if (p.y + d >= 0 && p.y + d < n.y) s += w * texelFetch(t0, p + ivec2(0, d), 0).rgb;\n"
               "  }\n"
               "  s /= ws;\n"
               "  o = vec4(pc.a.y >= 1.0 ? s : mix(min(texelFetch(t1, p, 0).rgb, vec3(65000.0)), s, pc.a.y), 1.0);\n"
               "}\n";
    }
    // Colour grading of the 3D scene (Video > Colour; exec.c scene_post, runtime/color_grade.h). The scene holds
    // linear light (BOTW's 10-bit composite input; the game sRGB-encodes the final image when it presents it). In
    // linear light: g.rgb = exposure x white balance, a.x = saturation (Rec. 709 luma kept). Then, sRGB-encoded as the
    // picture is seen: contrast, an S curve through 0, 0.5 and 1 with slope g.w in its middle, and (grade_lut.frag) the
    // LUT, t1, sampled trilinearly at texel centres (a.z = its size) after DOMAIN_MIN / MAX (dmin, dscale), mixed in
    // by a.y. Back to linear for the composite. Alpha passes through.
    if (!strcmp(name, "grade.frag") || !strcmp(name, "grade_lut.frag")) {
        *stage = STAGE_FRAGMENT;
#define GRADE_BODY                                                                                              \
    "layout(set = 0, binding = 0) uniform sampler2D t;\n"                                                       \
    "layout(push_constant) uniform P { vec4 g; vec4 a; vec4 dmin; vec4 dscale; } pc;\n"                        \
    "layout(location = 0) out vec4 o;\n"                                                                        \
    "vec3 enc(vec3 c) { return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(0.0031308, c)); }\n" \
    "vec3 dec(vec3 c) { return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(0.04045, c)); }\n"     \
    "void main() {\n"                                                                                           \
    "  vec4 s = texelFetch(t, ivec2(gl_FragCoord.xy), 0);\n"                                                    \
    "  vec3 c = s.rgb * pc.g.rgb;\n"                                                                            \
    "  float y = dot(c, vec3(0.2126, 0.7152, 0.0722));\n"                                                       \
    "  c = max(mix(vec3(y), c, pc.a.x), 0.0);\n"                                                                \
    "  vec3 hdr = max(c - vec3(1.0), vec3(0.0));\n"                                                             \
    "  vec3 x = enc(min(c, 1.0));\n"                                                                            \
    "  vec3 lo = 0.5 * pow(2.0 * x, vec3(pc.g.w)), hi = 1.0 - 0.5 * pow(max(2.0 - 2.0 * x, 0.0), vec3(pc.g.w));\n" \
    "  x = mix(lo, hi, step(0.5, x));\n"                                                                        \
    "#ifdef LUT\n"                                                                                              \
    "  vec3 u = clamp((x - pc.dmin.xyz) * pc.dscale.xyz, 0.0, 1.0);\n"                                          \
    "  vec3 l = texture(t1, u * ((pc.a.z - 1.0) / pc.a.z) + 0.5 / pc.a.z).rgb;\n"                               \
    "  x = mix(x, clamp(l, 0.0, 1.0), pc.a.y);\n"                                                               \
    "#endif\n"                                                                                                  \
    "  o = vec4(dec(x) + hdr, s.a);\n"                                                                          \
    "}\n"
        if (name[5] == '_')
            return "#version 450\n#define LUT 1\nlayout(set = 0, binding = 1) uniform sampler3D t1;\n" GRADE_BODY;
        return "#version 450\n" GRADE_BODY;
#undef GRADE_BODY
    }
    // 3D-scene spatial debanding (Video > Advanced > Debanding; exec.c scene_post): smooths quantized sky/fog bands in
    // sRGB space where neighbor differences stay under pc.p.w, plus a subtle triangular-PDF dither, preserving HDR and alpha.
    // Accessibility > Outlines (exec.c outline_pass): s the scene depth's stencil, where two bits say what is there (1 an
    // enemy, 2 an item). A pixel with neither and one of them within the line's width takes its colour.
    if (!strcmp(name, "outline.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(set = 0, binding = 1) uniform usampler2D s;\n"
               "layout(push_constant) uniform P { vec4 size; vec4 q; vec4 col[2]; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "uint kind(vec2 px) {\n"
               "  vec2 uv = px / pc.size.xy;\n"
               "  if (pc.q.z > 0.5) uv.x = 1.0 - uv.x;\n"
               "  ivec2 n = ivec2(pc.size.zw), p = clamp(ivec2(floor(uv * pc.size.zw)), ivec2(0), n - 1);\n"
               "  return (texelFetch(s, p, 0).r >> uint(pc.q.y)) & 3u;\n"
               "}\n"
               "void main() {\n"
               "  o = texture(t, gl_FragCoord.xy / pc.size.xy);\n"
               "  if (kind(gl_FragCoord.xy) != 0u) return;\n"
               "  vec2 cov = vec2(0.0);\n"
               "  for (int i = 0; i < 16; i++) {\n"
               "    float a = 6.2831853 * float(i) / 16.0;\n"
               "    vec2 d = vec2(cos(a), sin(a));\n"
               "    for (int r = 0; r < 3; r++) {  // (the outermost ring, half a pixel further, softens the edge)\n"
               "      uint k = kind(gl_FragCoord.xy + d * (r == 0 ? 0.5 * pc.q.x : pc.q.x + (r == 1 ? -0.5 : 0.5)));\n"
               "      if (k == 1u || k == 2u) cov[k - 1u] = max(cov[k - 1u], r == 2 ? 0.5 : 1.0);\n"
               "    }\n"
               "  }\n"
               "  cov *= vec2(pc.col[0].a, pc.col[1].a);\n"
               "  int w = cov.x >= cov.y ? 0 : 1;\n"
               "  o.rgb = mix(o.rgb, pc.col[w].rgb, 0.95 * cov[w]);\n"
               "}\n";
    }
    // 3D-scene film grain (Video > Advanced > Film grain; exec.c scene_post): animated luminance-weighted grain without touching the HUD.
    if (!strcmp(name, "film_grain.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 p; vec4 q; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "float hash12(vec2 p) {\n"
               "  vec3 p3 = fract(vec3(p.xyx) * 0.1031);\n"
               "  p3 += dot(p3, p3.yzx + 33.33);\n"
               "  return fract((p3.x + p3.y) * p3.z);\n"
               "}\n"
               "vec3 enc(vec3 c) { return mix(c * 12.92, 1.055 * pow(max(c, 0.0), vec3(1.0 / 2.4)) - 0.055, step(0.0031308, c)); }\n"
               "vec3 dec(vec3 c) { return mix(c / 12.92, pow(max((c + 0.055) / 1.055, 0.0), vec3(2.4)), step(0.04045, c)); }\n"
               "void main() {\n"
               "  vec4 s = texelFetch(t, ivec2(gl_FragCoord.xy), 0);\n"
               "  float n1 = hash12(gl_FragCoord.xy + vec2(pc.p.x * 13.0, pc.p.x * 29.0));\n"
               "  float n2 = hash12(gl_FragCoord.xy + vec2(pc.p.x * 41.0, pc.p.x * 7.0));\n"
               "  float grain = (n1 - n2) * pc.p.y;\n"
               "  float y = dot(clamp(s.rgb, 0.0, 1.0), vec3(0.2126, 0.7152, 0.0722));\n"
               "  float w = 1.0 - smoothstep(0.35, 1.0, y) * 0.75;\n"
               "  o = vec4(dec(max(enc(s.rgb) + grain * w, 0.0)), s.a);\n"  // (the scene is linear light)
               "}\n";
    }
    // 3D-scene radial vignette (Video > Advanced > Vignette; exec.c scene_post): subtle corner darkening without touching the HUD.
    if (!strcmp(name, "vignette.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 p; vec4 q; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() {\n"
               "  vec4 s = texelFetch(t, ivec2(gl_FragCoord.xy), 0);\n"
               "  vec2 c = (gl_FragCoord.xy * pc.p.xy) * 2.0 - 1.0;\n"
               "  float r = length(c * vec2(1.0, 0.92));\n"
               "  float v = 1.0 - smoothstep(0.55, 1.35, r) * pc.p.z;\n"
               "  o = vec4(s.rgb * v, s.a);\n"
               "}\n";
    }
    if (!strcmp(name, "deband.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 p; vec4 q; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "float hash12(vec2 p) {\n"
               "  vec3 p3 = fract(vec3(p.xyx) * 0.1031);\n"
               "  p3 += dot(p3, p3.yzx + 33.33);\n"
               "  return fract((p3.x + p3.y) * p3.z);\n"
               "}\n"
               "vec3 enc(vec3 c) { return mix(c * 12.92, 1.055 * pow(max(c, 0.0), vec3(1.0 / 2.4)) - 0.055, step(0.0031308, c)); }\n"
               "vec3 dec(vec3 c) { return mix(c / 12.92, pow(max((c + 0.055) / 1.055, 0.0), vec3(2.4)), step(0.04045, c)); }\n"
               "void main() {\n"
               "  vec4 s = texelFetch(t, ivec2(gl_FragCoord.xy), 0);\n"
               "  vec2 px = pc.p.xy, uv = gl_FragCoord.xy * px, lo = 0.5 * px, hi = 1.0 - 0.5 * px;\n"
               "  float h = hash12(gl_FragCoord.xy + vec2(pc.p.z * 17.0, pc.p.z * 31.0));\n"
               "  float ang = h * 6.2831853, rad = 4.0 + 12.0 * fract(h * 13.7);\n"
               "  mat2 rot = mat2(cos(ang), -sin(ang), sin(ang), cos(ang));\n"
               "  vec2 d1 = rot * vec2(rad, 0.0) * px, d2 = rot * vec2(0.0, rad) * px;\n"
               "  vec3 a = enc(clamp(texture(t, clamp(uv + d1, lo, hi)).rgb, 0.0, 1.0));\n"
               "  vec3 b = enc(clamp(texture(t, clamp(uv - d1, lo, hi)).rgb, 0.0, 1.0));\n"
               "  vec3 c = enc(clamp(texture(t, clamp(uv + d2, lo, hi)).rgb, 0.0, 1.0));\n"
               "  vec3 d = enc(clamp(texture(t, clamp(uv - d2, lo, hi)).rgb, 0.0, 1.0));\n"
               "  vec3 avg = 0.25 * (a + b + c + d);\n"
               "  vec3 hdr = max(s.rgb - vec3(1.0), vec3(0.0));\n"
               "  vec3 cur = enc(clamp(s.rgb, 0.0, 1.0));\n"
               "  vec3 maxdiff = max(max(abs(cur - a), abs(cur - b)), max(abs(cur - c), abs(cur - d)));\n"
               "  float thr = pc.p.w;\n"
               "  vec3 w = step(maxdiff, vec3(thr)) * (1.0 - smoothstep(0.0, thr, abs(cur - avg)));\n"
               "  vec3 out_srgb = mix(cur, avg, w);\n"
               "  float n1 = hash12(gl_FragCoord.xy + vec2(pc.p.z * 7.0, 13.0));\n"
               "  float n2 = hash12(gl_FragCoord.xy + vec2(23.0, pc.p.z * 11.0));\n"
               "  out_srgb = clamp(out_srgb + vec3((n1 - n2) * (1.0 / 255.0)), 0.0, 1.0);\n"
               "  o = vec4(dec(out_srgb) + hdr, s.a);\n"
               "}\n";
    }
    // Frame generation's camera motion vectors (exec.c vk_fg_generate): the 3D scene's depth at each pixel back to
    // NDC, through m (the previous frame's view-projection x this one's inverse) to where that point was, as a uv
    // offset (previous - this). b = depth size, the rows' direction in NDC (+1: row 0 at the bottom), 1 when the depth
    // is OpenGL's -1..1 (NVN's default depth mode). Link's box (uv min, max) and depth range: his own motion there (lk.zw).
    // Each pixel's motion on screen (exec.c cam_motion). cx, cy, cw: this frame's NDC to the previous frame's clip space;
    // iw: to 1 / the point's w; box: to Link's box, -1..1 on each of its axes, times that w; link.xyz: what his step adds
    // to the previous clip x, y, w; link.w: the image rows' direction, times 1 (depth 0..1), 2 (OpenGL's) or 3 (debug).
    if (!strcmp(name, "fg_mv.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D d;\n"
               "layout(push_constant) uniform P { vec4 cx, cy, cw, iw, box[3], link; } pc;\n"
               "layout(location = 0) out vec2 o;\n"
               "void main() {\n"
               "  float ys = sign(pc.link.w), mode = abs(pc.link.w);\n"
               "  vec2 uv = gl_FragCoord.xy / vec2(textureSize(d, 0));\n"
               "  float z = texelFetch(d, ivec2(gl_FragCoord.xy), 0).r;\n"
               "  vec4 n = vec4(uv.x * 2.0 - 1.0, (uv.y * 2.0 - 1.0) * ys, mode > 1.5 ? z * 2.0 - 1.0 : z, 1.0);\n"
               "  float w = dot(pc.iw, n);\n"
               "  vec3 c = vec3(dot(pc.cx, n), dot(pc.cy, n), dot(pc.cw, n));\n"
               "  vec3 at = vec3(dot(pc.box[0], n), dot(pc.box[1], n), dot(pc.box[2], n));\n"
               "  bool him = all(lessThanEqual(abs(at), vec3(w)));\n"
               "  if (him) c += pc.link.xyz * w;\n"
               "  vec2 p = c.xy / max(abs(c.z), 1e-6) * sign(c.z);\n"
               "  o = vec2(p.x, p.y * ys) * 0.5 + 0.5 - uv;\n"
               "  if (mode > 2.5) o = vec2(him ? 1.0 : 0.0);  // (debug)\n"
               "}\n";
    }
    if (!strcmp(name, "fg_hudless.frag")) {  // (exec.c fg_copy_hudless: into an sRGB image, encoded as a draw's output)
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() { o = texelFetch(t, ivec2(gl_FragCoord.xy), 0); }\n";
    }
    // Frame generation's HUD (exec.c vk_fg_generate, DLSS's), as a layer of its own, once a real frame, from the final
    // image (f), the HUD-less one (h) and the image the game drew the HUD into (t), all in linear (pc.a.x: f and h hold
    // sRGB). a: the HUD's opacity, 1 - what t's alpha says is left of the scene (pc.a.y: it has it, exec.c
    // fg_before_draw); where t says nothing, the least that explains f over h (no brightening bound where the scene is
    // at or over the HUD's white). rgb: the HUD's light, f - (1 - a) * h (premultiplied, in float as it can dip under 0)
    if (!strcmp(name, "fg_ui_layer.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D f;\n"
               "layout(set = 0, binding = 1) uniform sampler2D h;\n"
               "layout(set = 0, binding = 2) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 dec(vec3 v) { return mix(v / 12.92, pow((v + 0.055) / 1.055, vec3(2.4)), step(0.04045, v)); }\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
               "  vec3 c = texelFetch(f, p, 0).rgb, u = texelFetch(h, p, 0).rgb;\n"
               "  float left = pc.a.y > 0.5 ? texelFetch(t, p, 0).a : 1.0;\n"
               "  if (c == u && left >= 1.0) { o = vec4(0.0); return; }\n"
               "  if (pc.a.x > 0.5) c = dec(c), u = dec(u);\n"
               "  vec3 up = mix((c - u) / max(1.0 - u, 1e-4), vec3(0.0), step(1.0, u));\n"
               "  vec3 a = max(max(up, (u - c) / max(u, 1e-4)), 0.0);\n"
               "  float k = clamp(max(a.r, max(a.g, a.b)), 0.0, 1.0);\n"
               "  if (left < 1.0) k = clamp(1.0 - left, 0.0, 1.0);\n"
               "  o = vec4(c - (1.0 - k) * u, k);\n"
               "}\n";
    }
    // Its opacity alone, for NGX (DLSSG.UIAlpha), from the layer (l): at least one step where there is HUD; pc.a.x:
    // left to right (Mirrored world: NGX gets the images flipped back)
    if (!strcmp(name, "fg_ui_alpha.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D l;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out float o;\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
               "  if (pc.a.x > 0.5) p.x = textureSize(l, 0).x - 1 - p.x;\n"
               "  float k = texelFetch(l, p, 0).a;\n"
               "  o = k > 0.0 ? max(k, 1.0 / 255.0) : 0.0;\n"
               "}\n";
    }
    // The HUD put back over a frame made without it (g), from its layer (l): g * (1 - k) + the HUD's light, in linear
    // (pc.a.x: g holds sRGB, and so does the result); g as it is where there is no HUD, the final image under opaque HUD
    // (no upper clamp: HDR's float frames go over 1)
    if (!strcmp(name, "fg_ui_over.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D g;\n"
               "layout(set = 0, binding = 1) uniform sampler2D l;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 dec(vec3 v) { return mix(v / 12.92, pow((v + 0.055) / 1.055, vec3(2.4)), step(0.04045, v)); }\n"
               "vec3 enc(vec3 v) { return mix(v * 12.92, 1.055 * pow(v, vec3(1.0 / 2.4)) - 0.055, step(0.0031308, v)); }\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
               "  o = texelFetch(g, p, 0);\n"
               "  vec4 ui = texelFetch(l, p, 0);\n"
               "  if (ui == vec4(0.0)) return;\n"
               "  bool s = pc.a.x > 0.5;\n"
               "  vec3 v = max((s ? dec(o.rgb) : o.rgb) * (1.0 - ui.a) + ui.rgb, 0.0);\n"
               "  o.rgb = s ? enc(v) : v;\n"
               "}\n";
    }
    if (!strcmp(name, "gtao.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D depth_tex;\n"
               "layout(push_constant) uniform P { mat4 inv_proj; vec4 dims; vec4 params; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 vpos(vec2 uv) {\n"
               "  ivec2 px = clamp(ivec2(uv * pc.dims.xy), ivec2(0), ivec2(pc.dims.xy) - 1);\n"
               "  float z = texelFetch(depth_tex, px, 0).r;\n"
               "  vec2 cuv = (vec2(px) + 0.5) / pc.dims.xy;\n"
               "  float nz = pc.dims.w > 0.5 ? z * 2.0 - 1.0 : z;\n"
               "  vec4 c = pc.inv_proj * vec4(cuv.x * 2.0 - 1.0, (cuv.y * 2.0 - 1.0) * pc.dims.z, nz, 1.0);\n"
               "  return c.xyz / (sign(c.w == 0.0 ? 1.0 : c.w) * max(abs(c.w), 1e-6));\n"
               "}\n"
               "void main() {\n"
               "  vec2 px = 1.0 / pc.dims.xy;\n"
               "  vec2 uv = gl_FragCoord.xy * px;\n"
               "  float dc = texelFetch(depth_tex, ivec2(gl_FragCoord.xy), 0).r;\n"
               "  if (dc >= 0.9999) { o = vec4(1.0); return; }\n"
               "  vec3 P = vpos(uv);\n"
               "  float dist = abs(P.z);\n"
               "  if (dist > pc.params.y * 0.9 || dist > 140.0) { o = vec4(1.0); return; }\n"
               "  vec3 Pr = vpos(uv + vec2(px.x, 0.0)), Pl = vpos(uv - vec2(px.x, 0.0));\n"
               "  vec3 Pd = vpos(uv + vec2(0.0, px.y)), Pu = vpos(uv - vec2(0.0, px.y));\n"
               "  vec3 dPdx = abs(Pr.z - P.z) < abs(P.z - Pl.z) ? (Pr - P) : (P - Pl);\n"
               "  vec3 dPdy = abs(Pd.z - P.z) < abs(P.z - Pu.z) ? (Pd - P) : (P - Pu);\n"
               "  vec3 N = normalize(cross(dPdx, dPdy));\n"
               "  if (dot(N, -P) < 0.0) N = -N;\n"
               "  float tan_half = max(abs(pc.inv_proj[1][1]), 0.1);\n"
               "  float R = pc.params.z;\n"
               "  float uv_r = clamp(0.5 * R / max(dist * tan_half, 0.05), 3.0 * px.y, 48.0 * px.y);\n"
               "  float ign = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));\n"
               "  float occ = 0.0;\n"
               "  for (int d = 0; d < 4; d++) {\n"
               "    float a = (float(d) + ign) * 0.78539816;\n"
               "    vec2 dir = vec2(cos(a), sin(a)) * vec2(pc.dims.y * px.x, 1.0);\n"
               "    float hpos = 0.0, hneg = 0.0;\n"
               "    for (int s = 1; s <= 3; s++) {\n"
               "      vec2 off = dir * (uv_r * (float(s) + ign * 0.35) / 3.35);\n"
               "      vec3 vp = vpos(uv + off) - P;\n"
               "      float lp = dot(vp, vp);\n"
               "      float wp = clamp(1.0 - sqrt(lp) / (R * 2.2), 0.0, 1.0);\n"
               "      hpos = max(hpos, clamp(dot(vp * inversesqrt(max(lp, 1e-6)), N) - 0.05, 0.0, 1.0) * wp);\n"
               "      vec3 vn = vpos(uv - off) - P;\n"
               "      float ln = dot(vn, vn);\n"
               "      float wn = clamp(1.0 - sqrt(ln) / (R * 2.2), 0.0, 1.0);\n"
               "      hneg = max(hneg, clamp(dot(vn * inversesqrt(max(ln, 1e-6)), N) - 0.05, 0.0, 1.0) * wn);\n"
               "    }\n"
               "    occ += 0.5 * (hpos + hneg);\n"
               "  }\n"
               "  float ao = clamp(1.0 - (occ * 0.25) * pc.params.w, 0.25, 1.0);\n"
               "  ao = mix(ao, 1.0, smoothstep(60.0, 140.0, dist));\n"
               "  o = vec4(ao, ao, ao, 1.0);\n"
               "}\n";
    }
    if (!strcmp(name, "gtao_apply.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D scene_tex;\n"
               "layout(set = 0, binding = 1) uniform sampler2D ao_tex;\n"
               "layout(set = 0, binding = 2) uniform sampler2D depth_tex;\n"
               "layout(push_constant) uniform P { vec4 dims; vec4 params; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
               "  vec4 col = texelFetch(scene_tex, p, 0);\n"
               "  float zc = texelFetch(depth_tex, p, 0).r;\n"
               "  if (zc >= 0.9999) { o = col; return; }\n"
               "  float sum = 0.0, wsum = 0.0;\n"
               "  ivec2 lim = ivec2(pc.dims.xy) - 1;\n"
               "  float inv_d = 1.0 / max(1.0 - zc, 1e-4);\n"
               "  for (int y = -2; y <= 2; y++) {\n"
               "    for (int x = -2; x <= 2; x++) {\n"
               "      ivec2 sp = clamp(p + ivec2(x, y), ivec2(0), lim);\n"
               "      float zs = texelFetch(depth_tex, sp, 0).r;\n"
               "      float dz = (zc - zs) * inv_d;\n"
               "      float w = exp(-dz * dz * pc.params.y) * exp(-0.12 * float(x * x + y * y));\n"
               "      sum += texelFetch(ao_tex, sp, 0).r * w;\n"
               "      wsum += w;\n"
               "    }\n"
               "  }\n"
               "  float ao = wsum > 0.0 ? sum / wsum : 1.0;\n"
               "  float luma = dot(max(col.rgb, 0.0), vec3(0.2126, 0.7152, 0.0722));\n"
               "  float k = clamp(pc.params.x / (1.0 + luma * 0.8), 0.0, 1.0);\n"
               "  o = vec4(col.rgb * mix(1.0, ao, k), col.a);\n"
               "}\n";
    }
    if (!strcmp(name, "gtao_half.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D depth_tex;\n"
               "layout(push_constant) uniform P { mat4 inv_proj; vec4 dims; vec4 params; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 vpos_px(ivec2 px, float z) {\n"
               "  vec2 cuv = (vec2(px) + 0.5) / pc.dims.xy;\n"
               "  float nz = pc.dims.w > 0.5 ? z * 2.0 - 1.0 : z;\n"
               "  vec4 c = pc.inv_proj * vec4(cuv.x * 2.0 - 1.0, (cuv.y * 2.0 - 1.0) * pc.dims.z, nz, 1.0);\n"
               "  float cw = c.w;\n"
               "  return c.xyz / (cw >= 0.0 ? max(cw, 1e-6) : min(cw, -1e-6));\n"
               "}\n"
               "vec3 vpos(vec2 uv) {\n"
               "  ivec2 px = clamp(ivec2(uv * pc.dims.xy), ivec2(0), ivec2(pc.dims.xy) - 1);\n"
               "  return vpos_px(px, texelFetch(depth_tex, px, 0).r);\n"
               "}\n"
               "void main() {\n"
               "  ivec2 full_lim = ivec2(pc.dims.xy) - 1;\n"
               "  ivec2 pxi = min(ivec2(gl_FragCoord.xy) * 2, full_lim);\n"
               "  vec2 px = 1.0 / pc.dims.xy;\n"
               "  vec2 uv = (vec2(pxi) + 0.5) * px;\n"
               "  float dc = texelFetch(depth_tex, pxi, 0).r;\n"
               "  if (dc >= 0.9999) { o = vec4(1.0); return; }\n"
               "  vec3 P = vpos_px(pxi, dc);\n"
               "  float dist = abs(P.z);\n"
               "  if (dist > pc.params.y * 0.9 || dist > 140.0) { o = vec4(1.0); return; }\n"
               "  vec3 Pr = vpos(uv + vec2(px.x, 0.0)), Pl = vpos(uv - vec2(px.x, 0.0));\n"
               "  vec3 Pd = vpos(uv + vec2(0.0, px.y)), Pu = vpos(uv - vec2(0.0, px.y));\n"
               "  vec3 dPdx = abs(Pr.z - P.z) < abs(P.z - Pl.z) ? (Pr - P) : (P - Pl);\n"
               "  vec3 dPdy = abs(Pd.z - P.z) < abs(P.z - Pu.z) ? (Pd - P) : (P - Pu);\n"
               "  vec3 N = normalize(cross(dPdx, dPdy));\n"
               "  if (dot(N, -P) < 0.0) N = -N;\n"
               "  float tan_half = max(abs(pc.inv_proj[1][1]), 0.1);\n"
               "  float R = pc.params.z;\n"
               "  float inv_max_r = 1.0 / (R * 2.2);\n"
               "  float uv_r = clamp(0.5 * R / max(dist * tan_half, 0.05), 3.0 * px.y, 48.0 * px.y);\n"
               "  float ign = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));\n"
               "  float ign_off = ign * 0.35;\n"
               "  float step_scale = uv_r * (1.0 / 3.35);\n"
               "  float aspect = pc.dims.y * px.x;\n"
               "  float occ = 0.0;\n"
               "  for (int d = 0; d < 4; d++) {\n"
               "    float a = (float(d) + ign) * 0.78539816;\n"
               "    vec2 dir = vec2(cos(a) * aspect, sin(a)) * step_scale;\n"
               "    float hpos = 0.0, hneg = 0.0;\n"
               "    for (int s = 1; s <= 3; s++) {\n"
               "      vec2 off = dir * (float(s) + ign_off);\n"
               "      vec3 vp = vpos(uv + off) - P;\n"
               "      float lp = dot(vp, vp);\n"
               "      float inv_lp = inversesqrt(max(lp, 1e-6));\n"
               "      float wp = clamp(1.0 - (lp * inv_lp) * inv_max_r, 0.0, 1.0);\n"
               "      hpos = max(hpos, clamp(dot(vp, N) * inv_lp - 0.05, 0.0, 1.0) * wp);\n"
               "      vec3 vn = vpos(uv - off) - P;\n"
               "      float ln = dot(vn, vn);\n"
               "      float inv_ln = inversesqrt(max(ln, 1e-6));\n"
               "      float wn = clamp(1.0 - (ln * inv_ln) * inv_max_r, 0.0, 1.0);\n"
               "      hneg = max(hneg, clamp(dot(vn, N) * inv_ln - 0.05, 0.0, 1.0) * wn);\n"
               "    }\n"
               "    occ += 0.5 * (hpos + hneg);\n"
               "  }\n"
               "  float ao = clamp(1.0 - (occ * 0.25) * pc.params.w, 0.25, 1.0);\n"
               "  ao = mix(ao, 1.0, smoothstep(60.0, 140.0, dist));\n"
               "  o = vec4(ao, ao, ao, 1.0);\n"
               "}\n";
    }
    if (!strcmp(name, "gtao_apply_half.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D scene_tex;\n"
               "layout(set = 0, binding = 1) uniform sampler2D ao_tex;\n"
               "layout(set = 0, binding = 2) uniform sampler2D depth_tex;\n"
               "layout(push_constant) uniform P { vec4 dims; vec4 params; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
               "  vec4 col = texelFetch(scene_tex, p, 0);\n"
               "  float zc = texelFetch(depth_tex, p, 0).r;\n"
               "  if (zc >= 0.9999) { o = col; return; }\n"
               "  ivec2 full_lim = ivec2(pc.dims.xy) - 1;\n"
               "  ivec2 ao_lim = ivec2(pc.dims.zw) - 1;\n"
               "  ivec2 hp = p >> 1;\n"
               "  vec2 f = vec2(p & 1) * 0.5;\n"  // (where the pixel lies from that sample: without it 2x2 blocks show)
               "  float sum = 0.0, wsum = 0.0;\n"
               "  float inv_d = 1.0 / max(1.0 - zc, 1e-4);\n"
               "  const float LOG2E = 1.44269504;\n"
               "  float k_d = -pc.params.y * LOG2E;\n"
               "  float k_s = -0.35 * LOG2E;\n"
               "  for (int y = -1; y <= 1; y++) {\n"
               "    for (int x = -1; x <= 1; x++) {\n"
               "      ivec2 sp = clamp(hp + ivec2(x, y), ivec2(0), ao_lim);\n"
               "      ivec2 sp_full = min(sp * 2, full_lim);\n"
               "      float zs = texelFetch(depth_tex, sp_full, 0).r;\n"
               "      float dz = (zc - zs) * inv_d;\n"
               "      float w = exp2(dz * dz * k_d + dot(vec2(x, y) - f, vec2(x, y) - f) * k_s);\n"
               "      sum += texelFetch(ao_tex, sp, 0).r * w;\n"
               "      wsum += w;\n"
               "    }\n"
               "  }\n"
               "  float ao = wsum > 1e-5 ? sum / wsum : 1.0;\n"
               "  float luma = dot(max(col.rgb, 0.0), vec3(0.2126, 0.7152, 0.0722));\n"
               "  float k = clamp(pc.params.x / (1.0 + luma * 0.8), 0.0, 1.0);\n"
               "  o = vec4(col.rgb * mix(1.0, ao, k), col.a);\n"
               "}\n";
    }
    // volfog.frag, and volfog.frag.<look> with one of Video > Colour's, whose fog goes through the look (hdr.c vk_look_fog_glsl)
    if (!strncmp(name, "volfog.vert.", 12)) {
        *stage = STAGE_VERTEX;
        static char *made;
        free(made);
        return made = vk_look_fog_glsl(look_at(atoi(name + 12)), true);
    }
    if (!strncmp(name, "volfog.frag", 11)) {
        *stage = STAGE_FRAGMENT;
        static const char head[] = "#version 450\n"
                                   "#define fog_tone(x) (tm_on ? 1.0 - exp(-(x)) : (x))\n"  // (Tone mapper off: as it is)
                                   "#define fog_scene(c) (c)\n"
                                   "#define fog_done(fogged, clear, c) (fogged)\n";
        static const char body[] =
               "layout(set = 0, binding = 0) uniform sampler2D scene_tex;\n"
               "layout(set = 0, binding = 1) uniform sampler2D depth_tex;\n"
               "layout(push_constant) uniform P { mat4 inv_vp; vec4 cam; vec4 dims; vec4 sun; vec4 air; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "float hden(float y, float base_y) { return exp(-max(y - base_y, 0.0) * 0.015); }\n"
               "float ign(vec2 p) { return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715)))); }\n"
               "void main() {\n"
               "  int flags = int(pc.dims.w + 0.5);\n"
               "  bool dm1 = (flags & 1) != 0;\n"
               "  bool tm_on = (flags & 2) != 0;\n"
               "  float ysign = (flags & 4) != 0 ? -1.0 : 1.0;\n"
               "  bool sun_ok = (flags & 8) != 0;\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
               "  vec4 col = texelFetch(scene_tex, p, 0);\n"
               "  float z = texelFetch(depth_tex, p, 0).r;\n"
               "  vec2 uv = (vec2(p) + 0.5) / vec2(textureSize(scene_tex, 0));\n"
               "  float z_pos = min(z, 0.9999);\n"
               "  float nz = dm1 ? z_pos * 2.0 - 1.0 : z_pos;\n"
               "  vec4 w4 = pc.inv_vp * vec4(uv.x * 2.0 - 1.0, (uv.y * 2.0 - 1.0) * ysign, nz, 1.0);\n"
               "  vec3 W = w4.xyz / (sign(w4.w == 0.0 ? 1.0 : w4.w) * max(abs(w4.w), 1e-6));\n"
               "  vec3 ray = W - pc.cam.xyz;\n"
               "  float dist = length(ray);\n"
               "  if (dist < 1.0) { o = col; return; }\n"
               // How far counts as the sky: by the depth a near plane at 1 m gives. The game's own near plane goes from 1 m to
               // 0.1 m and back, in one frame at times, as the camera nears Link or the ground: a far hill's raw depth jumps
               // with it, and the haze over the far cliffs blinked (#1942).
               "  float near_k = abs(pc.inv_vp[2][3]) * (dm1 ? 2.0 : 1.0);\n"  // (1 / near - 1 / far)
               "  float sky_w = smoothstep(0.99985, 0.99999, 1.0 - (1.0 - z) * near_k);\n"
               "  vec3 dir = ray / dist;\n"
               "  float start_d = 12.0;\n"
               "  float end_d = mix(min(dist, 900.0), 900.0, sky_w);\n"
               "  float eff = max(end_d - start_d, 0.0);\n"
               "  if (eff <= 0.0) { o = col; return; }\n"
               "  float base_y = pc.cam.y - 40.0;\n"
               "  float y0 = pc.cam.y + dir.y * start_d;\n"
               "  float ym = pc.cam.y + dir.y * (0.5 * (start_d + end_d));\n"
               "  float y1 = pc.cam.y + dir.y * end_d;\n"
               "  float avg_den = (hden(y0, base_y) + 4.0 * hden(ym, base_y) + hden(y1, base_y)) / 6.0;\n"
               "  float optical = eff * avg_den * 0.0011;\n"
               "  float fog_amt = clamp(1.0 - exp(-optical), 0.0, 0.42);\n"
               "  fog_amt *= 1.0 - sky_w * smoothstep(0.02, 0.22, dir.y);\n"
               // the light the air sends on: the sky's (air), and more of the sun's or the moon's near its place (a
               // Henyey-Greenstein lobe), both the game's own (exec.c fog_light); then the scene's tone curve
               "  float cos_t = clamp(dot(dir, pc.sun.xyz), -1.0, 1.0);\n"
               "  float g = 0.72;\n"
               "  float hg = (1.0 - g * g) / pow(max(1.0 + g * g - 2.0 * g * cos_t, 0.05), 1.5);\n"
               "  vec3 sun_col = vec3(pc.cam.w, pc.sun.w, pc.air.w);\n"
               "  vec3 light = pc.air.rgb + sun_col * hg;\n"
               "  vec3 fog_col = fog_tone(light);\n"
               "  fog_col *= pc.dims.x;\n"  // (HDR: the scene's white against the HUD's)
               "  vec3 clear = fog_scene(col.rgb);\n"
               "  vec3 out_rgb = mix(clear, fog_col, fog_amt);\n"
               // screen-space radial light shafts (12 jittered depth taps toward the projected sun when in front of the camera)
               "  if (sun_ok && cos_t > 0.05) {\n"
               "    vec2 sun_uv = pc.dims.yz;\n"
               "    vec2 delta = (sun_uv - uv) * (0.85 / 12.0);\n"
               "    float jit = ign(gl_FragCoord.xy);\n"
               "    float shaft = 0.0, weight = 1.0;\n"
               "    for (int i = 0; i < 12; i++) {\n"
               "      vec2 suv = uv + delta * (float(i) + jit);\n"
               "      if (any(lessThan(suv, vec2(0.0))) || any(greaterThan(suv, vec2(1.0)))) break;\n"
               "      float sd = textureLod(depth_tex, suv, 0.0).r;\n"
               "      shaft += smoothstep(0.99999, 1.0, 1.0 - (1.0 - sd) * near_k) * weight;\n"  // (the sky alone: hills a few hundred metres off block it too)
               "      weight *= 0.90;\n"
               "    }\n"
               "    shaft *= (1.0 / 6.0) * smoothstep(0.05, 0.65, cos_t);\n"
               "    float edge = 1.0 - smoothstep(0.65, 1.45, length(sun_uv - vec2(0.5)));\n"
               "    vec3 ray_rgb = fog_tone(sun_col * 1.15) * pc.dims.x;\n"
               "    out_rgb += ray_rgb * (shaft * edge * 0.55 * (1.0 - sky_w));\n"  // (not over the sky itself: it turned white)
               "  }\n"
               "  o = vec4(fog_done(out_rgb, clear, col.rgb), col.a);\n"
               "}\n";
        static char *made;
        free(made);
        char *look = name[11] ? vk_look_fog_glsl(look_at(atoi(name + 12)), false) : NULL;
        const char *top = look ? look : head;
        size_t n = strlen(top) + sizeof body;
        made = malloc(n);
        if (made) snprintf(made, n, "%s%s", top, body);
        free(look);
        return made;
    }
    if (!strcmp(name, "clear.vert")) {
        *stage = STAGE_VERTEX;
        return "#version 450\n"
               "layout(push_constant) uniform P { vec4 c; vec4 d; } pc;\n"
               "void main() {\n"
               "  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
               "  gl_Position = vec4(p * 2.0 - 1.0, pc.d.x, 1.0);\n"
               "}\n";
    }
    // clear.frag.<f|i|u><index>: writes the push-constant colour to colour target <index>
    if (!strncmp(name, "clear.frag.", 11)) {
        *stage = STAGE_FRAGMENT;
        static __thread char buf[512];
        char k = name[11];
        int idx = atoi(name + 12);
        const char *ty = k == 'i' ? "ivec4" : k == 'u' ? "uvec4" : "vec4";
        const char *cv = k == 'i' ? "floatBitsToInt(pc.c)" : k == 'u' ? "floatBitsToUint(pc.c)" : "pc.c";
        snprintf(buf, sizeof buf,
                 "#version 450\n"
                 "layout(push_constant) uniform P { vec4 c; vec4 d; } pc;\n"
                 "layout(location = %d) out %s o;\n"
                 "void main() { o = %s; }\n", idx, ty, cv);
        return buf;
    }
    if (!strcmp(name, "clear.frag.none")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\nvoid main() {}\n";
    }
    return NULL;
}

VkShaderModule vk_builtin_shader(const char *name) {
    static struct { char name[32]; VkShaderModule m; } cache[128];
    static int n;
    for (int i = 0; i < n; i++) if (!strcmp(cache[i].name, name)) return cache[i].m;
    int stage = 0;
    const char *src = builtin_src(name, &stage);
    if (!src) FATAL("no built-in shader %s\n", name);
    VkShaderModule m = vk_compile_glsl(src, stage, name);
    if (!m) FATAL("built-in shader %s failed to compile\n", name);
    if (n < 128) { snprintf(cache[n].name, sizeof cache[n].name, "%s", name); cache[n++].m = m; }
    return m;
}
