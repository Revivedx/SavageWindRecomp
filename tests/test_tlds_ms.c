// Synthetic TLDS.LZ.MZ programs: descriptor type, coordinates, sample register, half results and TXQ validity.
#include "nvn/maxwell/shader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <shaderc/shaderc.h>
#include <spirv-tools/libspirv.h>

static unsigned checks;
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "check failed: %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } checks++; } while (0)
static uint64_t mov(int reg, uint32_t value) { return 0x0100000000000000ull | (uint64_t)value << 20 | 7ull << 16 | reg; }

static size_t program(uint8_t *bytes, bool half, bool query, int a, int b, int second, int mask) {
    memset(bytes, 0, 512);
    uint32_t out = 15; memcpy(bytes + 0x78, &out, 4);
    uint64_t insns[12]; int n = 0;
    insns[n++] = mov(a, 1); insns[n++] = mov(a == 255 ? 255 : a + 1, 0); insns[n++] = mov(b, 2);
    if (query) insns[n++] = 0xdf48000000000000ull | 5ull << 36 | 15ull << 31 | 1ull << 22 | 7ull << 16 | 255ull << 8 | 8;
    insns[n++] = 0xd200000000000000ull | (!half ? 1ull << 59 : 0) | 6ull << 53 | (uint64_t)mask << 50 |
                 5ull << 36 | (uint64_t)second << 28 | (uint64_t)b << 20 | 7ull << 16 | (uint64_t)a << 8;
    insns[n++] = 0xe30000000007000full;
    uint64_t *code = (uint64_t *)(bytes + 0x80); int w = 0;
    for (int i = 0; i < n; i++) {
        if (w % 4 == 0) code[w++] = 0x001f8000fc0007e0ull;
        code[w++] = insns[i];
    }
    return 0x80 + (size_t)w * 8 + 32;
}

int main(void) {
    shaderc_compiler_t compiler = shaderc_compiler_initialize(); CHECK(compiler);
    shaderc_compile_options_t opt = shaderc_compile_options_initialize(); CHECK(opt);
    shaderc_compile_options_set_target_env(opt, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
    spv_context validator = spvContextCreate(SPV_ENV_VULKAN_1_3); CHECK(validator);
    for (int half = 0; half < 2; half++) for (int query = 0; query < 2; query++)
    for (int mask = 0; mask < 8; mask++) for (int single = 0; single < 2; single++) {
        _Alignas(uint64_t) uint8_t bytes[512];
        size_t size = program(bytes, half, query, 4, 6, single ? 255 : 2, mask);
        ShaderKey key = {.glsl = 1};
        ShaderInfo *info = maxwell_translate(bytes, size, STAGE_FRAGMENT, &key); CHECK(info);
        if (info->error[0]) fprintf(stderr, "translation: %s\n", info->error);
        CHECK(!info->error[0]);
        CHECK(info->ntex == 1 && info->tex[0].type == TEXTYPE_2D_MS);
        CHECK(strstr(info->msl, "uniform sampler2DMS t0;") != NULL);
        CHECK(strstr(info->msl, "texelFetch(t0,") != NULL);
        CHECK(strstr(info->msl, "int(r6)") != NULL);  // sample index comes from Rb
        CHECK(strstr(info->msl, "textureSize(t0), 1") != NULL);
        CHECK(strstr(info->msl, "int tlevels0() { return 1;") != NULL);
        shaderc_compilation_result_t result = shaderc_compile_into_spv(compiler, info->msl, strlen(info->msl),
            shaderc_fragment_shader, "synthetic-tlds-ms", "main", opt);
        if (shaderc_result_get_compilation_status(result) != shaderc_compilation_status_success)
            fprintf(stderr, "%s\n%s\n", shaderc_result_get_error_message(result), info->msl);
        CHECK(shaderc_result_get_compilation_status(result) == shaderc_compilation_status_success);
        spv_const_binary_t binary = {(const uint32_t *)shaderc_result_get_bytes(result), shaderc_result_get_length(result) / 4};
        spv_diagnostic diagnostic = NULL;
        spv_result_t valid = spvValidate(validator, &binary, &diagnostic);
        if (diagnostic) fprintf(stderr, "%s\n", diagnostic->error);
        CHECK(valid == SPV_SUCCESS);
        spvDiagnosticDestroy(diagnostic);
        shaderc_result_release(result);
        maxwell_free(info);
    }
    spvContextDestroy(validator);
    shaderc_compile_options_release(opt);
    shaderc_compiler_release(compiler);
    printf("TLDS multisample: %u checks passed (64 programs compile and validate)\n", checks);
    return 0;
}
