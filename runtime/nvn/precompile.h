// Shader precompilation (Vulkan: runtime/nvn/vulkan/precompile.c): every shader of the game's own RomFS translated and
// compiled ahead of time into the shader caches (cache/xlate, cache/spirv), and pipelines for them built into the
// pipeline cache, so that nothing compiles the first time it is drawn, also in places never visited. Optional: a
// choice at game setup and an action in Savage Wind Configuration (runtime/ui/launcher.mm), with a progress bar.
#pragma once
#include <stdatomic.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { SP_IDLE, SP_READING, SP_COMPILING, SP_PIPELINES, SP_DONE, SP_FAILED, SP_CANCELLED };

typedef struct {
    _Atomic int state;        // SP_*
    _Atomic int done, total;  // the current step's progress
    _Atomic bool cancel;      // set to stop (the caches keep what is done)
    // the result
    int shaders, keys, made, cached, failed, pipelines;
    double seconds;
    char why[256];            // SP_FAILED: what went wrong
} ShaderPrecompile;

// Runs it on the calling thread (with worker threads of its own); romfs: extracted/romfs. Pipelines only
// when the Vulkan device is up (the start screen's window).
bool shader_precompile_run(ShaderPrecompile *p, const char *romfs);
float shader_precompile_progress(const ShaderPrecompile *p);  // 0..1 over the whole run
// A process that makes the shaders apart from the program, so that a driver that crashes in one doesn't end it (setup's own
// on AMD's compiler, precompile.c; --prepare's, launcher.mm): started() before each start of it; again(): whether to
// start it once more after it ended with this code (it crashed, and there is something new to leave out).
typedef struct { int crashes, unnamed; long left; } ShaderApart;
void shader_apart_started(ShaderApart *a);
bool shader_apart_again(ShaderApart *a, int code);
bool shader_apart_process(void);  // whether this is such a process, on a driver whose compiler crashes (AMD's)
// The last run's record (cache/precompiled.txt): 0 never run, 1 done for these shaders, 2 done for an older
// translator (run again after an update). shaders, date (may be NULL): how many, when (YYYY-MM-DD).
int shader_precompile_status(int *shaders, char *date, int n);
bool shader_precompile_available(void);  // (false on macOS: Metal compiles its shaders itself)
// --export-pipeline-seed <file>: this install's pipeline list as a seed any install's precompilation can read
// (precompile.c, vk_pipelines.seed). The Vulkan device must be up. false: why says what went wrong.
bool shader_precompile_export_seed(const char *romfs, const char *out, char *why, size_t nwhy);

#ifdef __cplusplus
}
#endif
