// GLSL -> SPIR-V: shaderc, the vertex-shader post-processing (no_contraction) and the SPIR-V disk cache. What this
// file makes is part of every shader cache's key (vk_spirv_id: a hash of this file, from the Makefile), so it holds
// only that step.
#include <pthread.h>
#include <shaderc/shaderc.h>
#include <stdlib.h>
#include <zlib.h>
#include <string.h>
#include <sys/stat.h>

#include "shaders.h"

#ifndef SPIRV_ID
#define SPIRV_ID __DATE__ " " __TIME__  // (built without the Makefile's hash: valid for this build only)
#endif
const char *vk_spirv_id(void) { return SPIRV_ID; }

// spirv-opt for this stage. Off by default (see vk_glsl_to_spirv). Fragment shaders get it on AMD's own shader compiler
// (Windows, the GPUs before RDNA 3; device.c): it draws the sky wrong from our unoptimized SPIR-V, on RX 6600 and
// 6700 XT and a Vega 7 (#359, #665), while the same driver's LLPC (RDNA 3 and later) and every other driver draw it
// right; SAVAGEWIND_VK_OPT=1 fixed it on an RX 6600. Vertex shaders stay unoptimized, for the depth pre-pass's match.
// SAVAGEWIND_VK_OPT=1: every stage. A stage's setting is part of its cache key (src_hash): a run with it on found the
// unoptimized SPIR-V of a run with it off, and the sky came back wrong.
static bool opt_fragments;
void vk_spirv_optimize_fragments(bool on) { opt_fragments = on; }
static bool optimized(int stage) {
    static int all = -1;
    if (all < 0) all = getenv("SAVAGEWIND_VK_OPT") != NULL;
    return all || (opt_fragments && stage == STAGE_FRAGMENT);
}

void vk_shaders_init(void) {  // (compilers are per thread: check shaderc works at all)
    shaderc_compiler_t c = shaderc_compiler_initialize();
    if (!c) FATAL("shaderc_compiler_initialize failed\n");
    shaderc_compiler_release(c);
}

static shaderc_shader_kind kind_of(int stage) {
    return stage == STAGE_VERTEX ? shaderc_vertex_shader : stage == STAGE_FRAGMENT ? shaderc_fragment_shader : shaderc_compute_shader;
}

// SPIR-V disk cache: cache/spirv/<id>/<hash of stage + source>.spz, so a known shader costs a file read instead of a
// GLSL compile (the driver's pipeline cache only covers the step after this one). <id>: this file's (vk_cache_dir_id):
// another build's folder is removed (vk_cache_cleanup). A file: "SPZ1", the SPIR-V's word count, the SPIR-V
// deflated (zlib; a third to a quarter of the size: the precompiled shaders of the whole game take ~0.4 GB instead
// of 1.4).
static uint64_t src_hash(const char *src, int stage) {
    // (a Vulkan 1.2 driver takes SPIR-V 1.5, not the 1.6 a 1.3 one is given: files of their own)
    uint64_t h = 0xcbf29ce484222325ull ^ (uint64_t)stage ^ (optimized(stage) ? 0x6f707400ull : 0) ^ (g_vk.api12 ? 0x31320000ull : 0);
    for (const char *p = vk_spirv_id(); *p; p++) { h ^= (uint8_t)*p; h *= 0x100000001B3ull; }
    for (const char *p = src; *p; p++) { h ^= (uint8_t)*p; h *= 0x100000001B3ull; }
    return h;
}

static void spirv_path(char *path, size_t n, uint64_t h) {
    char name[96];
    snprintf(name, sizeof name, "spirv/%s/%016llx.spz", vk_cache_dir_id(vk_spirv_id()), (unsigned long long)h);
    vk_cache_path(path, n, name);
}

// (in that folder's pack: cache_pack.h. The files by themselves are read too: earlier builds', and those of a process
//  that found the pack taken)
static CachePack *pack;
static pthread_once_t pack_once = PTHREAD_ONCE_INIT;
static void pack_init(void) { pack = vk_cache_pack("spirv", vk_cache_dir_id(vk_spirv_id())); }

// (the pre-warm, exec.c) the pack, and the entry a source's SPIR-V has in it
CachePack *vk_spirv_pack(void) {
    pthread_once(&pack_once, pack_init);
    return pack;
}
uint64_t vk_spirv_key(const char *src, int stage) { return src_hash(src, stage); }

static uint32_t *unpack(const uint8_t *z, size_t n, size_t *nwords) {
    uint32_t words;
    if (n <= 8 || memcmp(z, "SPZ1", 4)) return NULL;
    memcpy(&words, z + 4, 4);
    uLongf len = (uLongf)words * 4;
    uint32_t *d = words && words < (16u << 20) ? malloc(len) : NULL;
    if (d && (uncompress((Bytef *)d, &len, z + 8, (uLong)(n - 8)) != Z_OK || len != (uLongf)words * 4 || d[0] != 0x07230203)) {
        free(d);
        d = NULL;
    }
    if (d) *nwords = words;
    return d;
}

static uint32_t *cache_load(uint64_t h, size_t *nwords) {
    pthread_once(&pack_once, pack_init);
    size_t n;
    uint8_t *z = cache_pack_get(pack, h, &n);
    uint32_t *d = z ? unpack(z, n, nwords) : NULL;
    free(z);
    if (d) return d;
    char path[512];
    spirv_path(path, sizeof path, h);
    z = vk_cache_file_read(path, &n);
    d = z ? unpack(z, n, nwords) : NULL;
    free(z);
    return d;
}

static void cache_store(uint64_t h, const uint32_t *spv, size_t nwords) {
    pthread_once(&pack_once, pack_init);
    uLongf zn = compressBound((uLong)(nwords * 4));
    uint8_t *z = malloc(8 + zn);
    if (!z) return;
    memcpy(z, "SPZ1", 4);
    uint32_t w = (uint32_t)nwords;
    memcpy(z + 4, &w, 4);
    bool ok = compress2(z + 8, &zn, (const Bytef *)spv, (uLong)(nwords * 4), 1) == Z_OK;  // (fast: stores happen at draws too)
    if (ok && !cache_pack_put(pack, h, z, 8 + zn)) {
        char path[512], tmp[540];
        spirv_path(path, sizeof path, h);
        snprintf(tmp, sizeof tmp, "%s.%llx", path, (unsigned long long)(uintptr_t)spv);
        FILE *f = fopen(tmp, "wb");
        ok = f && fwrite(z, 1, 8 + zn, f) == 8 + zn;
        if (f && fclose(f)) ok = false;
        if (f && (!ok || rename(tmp, path) != 0)) remove(tmp);  // (another thread may have stored it first)
    }
    free(z);
}

// Vertex shaders: every float add/sub/mul/div/fma gets NoContraction, so no compiler fuses or splits them. Depth
// pre-pass and colour pass are different shaders computing the same position, and the colour pass tests EQUAL:
// any difference in fusing leaves holes (foliage flickered black). GLSL's `precise gl_Position` only covers what
// glslang traces back from the position, which the translated register code defeats.
static bool float_arith(const uint32_t *w, uint32_t wc, uint32_t op) {
    switch (op) {
    case 127: case 129: case 131: case 133: case 136:  // FNegate FAdd FSub FMul FDiv
    case 142: case 143: case 144: case 145: case 146: case 148:  // vector/matrix products, Dot
        return true;
    case 12: return wc >= 5 && w[4] == 50;  // ExtInst GLSL.std.450 Fma
    default: return false;
    }
}

static uint32_t *no_contraction(uint32_t *spv, size_t *nwords) {
    enum { OP_DECORATE = 71, DEC_NO_CONTRACTION = 42 };
    size_t n = *nwords, insert = 0, count = 0;
    uint32_t bound = spv[3];
    uint8_t *done = calloc(bound, 1);  // already decorated (glslang does it for what it traces from precise)
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (!wc) break;
        if (!insert && op >= 19 && op <= 39) insert = i;  // first type declaration: end of the annotations
        if (op == OP_DECORATE && wc >= 3 && spv[i + 2] == DEC_NO_CONTRACTION && spv[i + 1] < bound) done[spv[i + 1]] = 1;
        i += wc;
    }
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (!wc) break;
        if (float_arith(spv + i, wc, op) && spv[i + 2] < bound && !done[spv[i + 2]]) count++;
        i += wc;
    }
    if (!insert || !count) { free(done); return spv; }
    uint32_t *out = malloc((n + count * 3) * 4);
    memcpy(out, spv, insert * 4);
    size_t o = insert;
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (!wc) break;
        if (float_arith(spv + i, wc, op) && spv[i + 2] < bound && !done[spv[i + 2]]) {
            done[spv[i + 2]] = 1;
            out[o++] = 3u << 16 | OP_DECORATE;
            out[o++] = spv[i + 2];  // result id
            out[o++] = DEC_NO_CONTRACTION;
        }
        i += wc;
    }
    memcpy(out + o, spv + insert, (n - insert) * 4);
    *nwords = o + (n - insert);
    free(done);
    free(spv);
    return out;
}

// SPIR-V words of src, or NULL (error logged with the source). *nwords set on success. Thread-safe: one shaderc
// compiler per thread (a shared one behind a lock serialised all the pipeline workers).
// No spirv-opt by default: it rewrote the depth pre-pass and colour-pass vertex shaders differently enough that
// their depths stopped matching (EQUAL test: black holes in foliage), and it was most of the compile time; the
// driver optimises anyway. SAVAGEWIND_VK_OPT=1 turns it back on (experiments).
// The SPIR-V of src in the disk cache (compiled now if missing): 0 it was there, 1 compiled, -1 failed.
int vk_spirv_ensure(const char *src, int stage) {
    char path[512];
    uint64_t h = src_hash(src, stage);
    spirv_path(path, sizeof path, h);
    struct stat st;
    pthread_once(&pack_once, pack_init);
    if (!getenv("SAVAGEWIND_VK_NO_SPIRV_CACHE") && (cache_pack_has(pack, h) || (!stat(path, &st) && st.st_size > 20))) return 0;
    size_t n = 0;
    uint32_t *spv = vk_glsl_to_spirv(src, stage, "precompile", &n);
    free(spv);
    return spv ? 1 : -1;
}

// Debug names (OpSource, OpSourceExtension, OpName, OpMemberName, OpString, OpLine, OpNoLine, OpModuleProcessed):
// glslang writes one for every register variable, ~16 % of a translated shader's SPIR-V, read by no driver.
static void strip_names(uint32_t *spv, size_t *nwords) {
    size_t o = 5;
    for (size_t i = 5; i < *nwords;) {
        uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (!wc || i + wc > *nwords) return;  // (malformed: left as it is from here)
        bool name = op == 3 || op == 4 || op == 5 || op == 6 || op == 7 || op == 8 || op == 317 || op == 330;
        if (!name) { memmove(spv + o, spv + i, wc * 4); o += wc; }
        i += wc;
    }
    *nwords = o;
}

uint32_t *vk_glsl_to_spirv(const char *src, int stage, const char *name, size_t *nwords) {
    uint64_t h = src_hash(src, stage);
    static int nocache = -1;
    if (nocache < 0) nocache = getenv("SAVAGEWIND_VK_NO_SPIRV_CACHE") != NULL;
    uint32_t *out = nocache ? NULL : cache_load(h, nwords);
    if (out) return out;
    static __thread shaderc_compiler_t comp;
    if (!comp) comp = shaderc_compiler_initialize();
    shaderc_compile_options_t o = shaderc_compile_options_initialize();
    shaderc_compile_options_set_target_env(o, shaderc_target_env_vulkan,
                                           g_vk.api12 ? shaderc_env_version_vulkan_1_2 : shaderc_env_version_vulkan_1_3);
    shaderc_compile_options_set_optimization_level(o, optimized(stage) ? shaderc_optimization_level_performance
                                                                       : shaderc_optimization_level_zero);
    shaderc_compilation_result_t r = shaderc_compile_into_spv(comp, src, strlen(src), kind_of(stage), name, "main", o);
    shaderc_compile_options_release(o);
    if (shaderc_result_get_compilation_status(r) != shaderc_compilation_status_success) {
        static int nlog;
        if (nlog++ < 20) LOG("[shader] %s: GLSL compile failed:\n%s\n%s\n", name, shaderc_result_get_error_message(r), src);
    } else {
        size_t n = shaderc_result_get_length(r);
        out = malloc(n);
        memcpy(out, shaderc_result_get_bytes(r), n);
        *nwords = n / 4;
        strip_names(out, nwords);
        if (stage == STAGE_VERTEX) out = no_contraction(out, nwords);
        if (!nocache) cache_store(h, out, *nwords);
    }
    shaderc_result_release(r);
    return out;
}
