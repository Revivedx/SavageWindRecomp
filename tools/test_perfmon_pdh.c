// Windows host check; no GPU or game files needed.
// clang -O1 -Wall -Wextra -fuse-ld=lld -ffunction-sections -fdata-sections tools/test_perfmon_pdh.c \
//   -Wl,--gc-sections -lpthread -o build/test_perfmon_pdh.exe
#include <assert.h>
#include "../runtime/perfmon.c"

uint64_t rt_log_bytes;
void rt_log_capped(void) { assert(0); }
// The Windows linker still needs the other perfmon entry points' dependencies; this check must never call them.
GameSites g_site;
volatile int g_rt_unwind, g_movie_playing;
bool framepace_title_ui(void) { assert(0); return false; }
bool framepace_loading_ui(void) { assert(0); return false; }
bool framepace_in_event(void) { assert(0); return false; }
uint64_t kernel_heap_size(void) { assert(0); return 0; }
uint64_t plat_now_ns(void) { assert(0); return 0; }
void plat_sleep_until_ns(uint64_t t) { (void)t; assert(0); }

static PDH_FMT_COUNTERVALUE_ITEM_A engines[] = {
    {.szName = "pid_1_luid_0x00000000_0x0000D1A2_phys_0_eng_0_engtype_3D", .FmtValue.doubleValue = 20},
    {.szName = "pid_2_luid_0x00000000_0x0000d1a2_phys_0_eng_0_engtype_3D", .FmtValue.doubleValue = 5},
    {.szName = "pid_3_luid_0x00000001_0x0000D1A2_phys_0_eng_0_engtype_3D", .FmtValue.doubleValue = 40},
    {.szName = "pid_1_luid_0x00000000_0x0000D1A2_phys_0_eng_1_engtype_Copy", .FmtValue.doubleValue = 99},
};
static PDH_FMT_COUNTERVALUE_ITEM_A dedicated[] = {
    {.szName = "luid_0x00000000_0x0000D1A2_phys_0", .FmtValue.largeValue = 2ll << 20},
    {.szName = "luid_0x00000001_0x0000D1A2_phys_0", .FmtValue.largeValue = 7ll << 20},
};
static PDH_FMT_COUNTERVALUE_ITEM_A shared[] = {
    {.szName = "luid_0x00000000_0x0000D1A2_phys_0", .FmtValue.largeValue = 128ll << 20},
    {.szName = "luid_0x00000001_0x0000D1A2_phys_0", .FmtValue.largeValue = 512ll << 20},
};
static bool dedicated_missing, shared_missing;

static PDH_STATUS WINAPI fake_collect(PDH_HQUERY query) { (void)query; return ERROR_SUCCESS; }

static PDH_STATUS WINAPI fake_array(PDH_HCOUNTER counter, DWORD format, DWORD *size, DWORD *count,
                                    PDH_FMT_COUNTERVALUE_ITEM_A *items) {
    bool eng = counter == wp.eng;
    assert(format == (eng ? PDH_FMT_DOUBLE : PDH_FMT_LARGE));
    if ((counter == wp.mem && dedicated_missing) || (counter == wp.shared && shared_missing))
        return PDH_NO_DATA;
    PDH_FMT_COUNTERVALUE_ITEM_A *src = eng ? engines : counter == wp.mem ? dedicated : shared;
    DWORD bytes = eng ? sizeof engines : sizeof dedicated;
    *count = eng ? 4 : 2;
    if (!items) { *size = bytes; return PDH_MORE_DATA; }
    assert(*size >= bytes);
    memcpy(items, src, bytes);
    return ERROR_SUCCESS;
}

// (cpu_clock_mhz) the rated frequency, and the performance over it: Task Manager's "Speed" is their product
static double freq_mhz = 3700, perf_pct = 121.6;
static bool perf_missing;
static PDH_STATUS WINAPI fake_value(PDH_HCOUNTER counter, DWORD format, DWORD *type, PDH_FMT_COUNTERVALUE *value) {
    (void)type;
    assert(counter == cc.freq || counter == cc.perf);
    // (the performance goes past 100% while the cores boost: uncapped)
    assert(format == (counter == cc.perf ? (PDH_FMT_DOUBLE | PDH_FMT_NOCAP100) : PDH_FMT_DOUBLE));
    if (counter == cc.perf && perf_missing) return PDH_INVALID_DATA;
    value->CStatus = PDH_CSTATUS_VALID_DATA;
    value->doubleValue = counter == cc.freq ? freq_mhz : perf_pct;
    return ERROR_SUCCESS;
}

static PerfStats sample(void) {
    PerfStats s = {.gpu_pct = -1, .vram_used_mb = -1};
    pdh_sample(&s);
    return s;
}

int main(void) {
    LUID luid;
    const char *name = "luid_0x89aBcDeF_0x01234567_phys_0_eng_0_engtype_3D";
    assert(pdh_instance_luid(name, &luid));
    assert((uint32_t)luid.HighPart == 0x89abcdef && luid.LowPart == 0x01234567);
    assert(pdh_instance_luid(engines[0].szName, &luid));
    assert(luid.HighPart == 0 && luid.LowPart == 0xd1a2);
    assert(pdh_instance_luid("luid_0xffffffff_0xffffffff_phys_12", &luid));
    assert((uint32_t)luid.HighPart == UINT32_MAX && luid.LowPart == UINT32_MAX);
    assert(!pdh_instance_luid(NULL, &luid));
    assert(!pdh_instance_luid("notluid_0x00000000_0x0000D1A2_phys_0", &luid));
    assert(!pdh_instance_luid("luid_0x0000000g_0x0000D1A2_phys_0", &luid));
    assert(!pdh_instance_luid("luid_0x00000000_0x0000D1A20_phys_0", &luid));
    assert(!pdh_instance_luid("luid_0x00000000_0x0000D1A2_eng_0", &luid));
    assert(!pdh_instance_luid("luid_0x-0000001_0x0000D1A2_phys_0", &luid));
    for (size_t i = 0; i < 33; i++) {
        char short_name[34];
        memcpy(short_name, name, i);
        short_name[i] = 0;
        assert(!pdh_instance_luid(short_name, &luid));
    }
    puts("ok: LUID parser, high/low order, mixed hex, PID prefixes, malformed and truncated names");

    // Windows' own library has them all; one that lacks them all (kernel32 here) gives no numbers, and nothing is called
    assert(pdh_lib() && pdh.array && pdh.value);
    wchar_t from[MAX_PATH] = L"", system[MAX_PATH] = L"";
    HMODULE lib = NULL;
    assert(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)(void *)pdh.value, &lib) &&
           GetModuleFileNameW(lib, from, MAX_PATH) && GetSystemDirectoryW(system, MAX_PATH));
    assert(!_wcsnicmp(from, system, wcslen(system)));
    pdh_bind((void *)GetModuleHandleA("kernel32.dll"));
    assert(!pdh.ok && !pdh.open && !pdh.value);
    assert(sample().gpu_pct == -1 && cpu_clock_mhz() == -1 && thermal_zone_c() == -1);
    // (a library with all but PdhGetFormattedCounterValue, as in #1846: only the processor's clock is missing)
    pdh.tried = wp.tried = cc.tried = tz.tried = false;
    assert(pdh_lib());
    pdh.value = NULL;
    assert(cpu_clock_mhz() == -1);
    (void)sample();
    assert(wp.tried && !cc.ok);
    puts("ok: pdh.dll from System32, and one that lacks functions");
    pdh.collect = fake_collect, pdh.array = fake_array, pdh.value = fake_value;

    wp.tried = wp.ok = wp.mem_ok = wp.shared_ok = true;
    wp.eng = (PDH_HCOUNTER)1;
    wp.mem = (PDH_HCOUNTER)2;
    wp.shared = (PDH_HCOUNTER)3;
    assert(sample().gpu_pct == 65 && sample().vram_used_mb == 9);
    const uint8_t raw[8] = {0xa2, 0xd1, 0, 0, 0, 0, 0, 0};
    perfmon_set_gpu_luid(raw, false);
    assert(sample().gpu_pct == 25 && sample().vram_used_mb == 2);
    engines[0].FmtValue.doubleValue = engines[1].FmtValue.doubleValue = 0;
    assert(sample().gpu_pct == 0);  // zero is a match, not a reason to use the other adapter
    engines[0].FmtValue.doubleValue = 90;
    engines[1].FmtValue.doubleValue = 30;
    assert(sample().gpu_pct == 100);
    engines[0].FmtValue.doubleValue = 20;
    engines[1].FmtValue.doubleValue = 5;
    engines[1].FmtValue.CStatus = PDH_CSTATUS_NEW_DATA;
    engines[2].FmtValue.CStatus = PDH_CSTATUS_INVALID_DATA;
    assert(sample().gpu_pct == 25);
    engines[2].FmtValue.CStatus = PDH_CSTATUS_VALID_DATA;
    uint8_t other[8] = {0};
    perfmon_set_gpu_luid(other, false);
    assert(sample().gpu_pct == 65 && sample().vram_used_mb == 9);
    perfmon_set_gpu_hint("synthetic GPU");
    assert(!g_pdh_gpu.valid && !g_pdh_gpu.shared);
    assert(sample().gpu_pct == 65);
    perfmon_set_gpu_luid(raw, true);
    assert(sample().gpu_pct == 25 && sample().vram_used_mb == 130);
    puts("ok: selected adapter, idle match, 100% clamp, unknown/unmatched fallback and late identity");

    shared_missing = true;
    assert(sample().vram_used_mb == 2);
    shared_missing = false;
    dedicated_missing = true;
    assert(sample().vram_used_mb == 128);
    shared_missing = true;
    assert(sample().vram_used_mb == -1);
    dedicated_missing = shared_missing = false;
    dedicated[0].FmtValue.largeValue = 8192ll << 20;
    assert(sample().vram_used_mb == 8320);
    dedicated[0].FmtValue.CStatus = dedicated[1].FmtValue.CStatus = PDH_CSTATUS_INVALID_DATA;
    assert(sample().vram_used_mb == 128);
    perfmon_set_gpu_luid(NULL, false);
    assert(sample().vram_used_mb == -1);
    assert(pdh_sum(NULL, 0, true, &g_pdh_gpu) == -1);
    puts("ok: integrated shared usage, missing counters, invalid samples and memory above 4 GiB");

    nv.ok = true;
    PerfStats s = {.gpu_pct = 77, .vram_used_mb = 123};
    pdh_sample(&s);
    assert(s.gpu_pct == 77 && s.vram_used_mb == 123);
    puts("ok: PDH leaves NVML readings unchanged");

    cc.tried = cc.ok = true;
    cc.freq = (PDH_HCOUNTER)4;
    cc.perf = (PDH_HCOUNTER)5;
    assert(fabsf(cpu_clock_mhz() - 4499.2f) < 0.5f);
    perf_pct = 54;  // (held back: a power or heat limit)
    assert(fabsf(cpu_clock_mhz() - 1998) < 0.5f);
    perf_missing = true;
    assert(cpu_clock_mhz() == -1);
    perf_missing = false;
    freq_mhz = 0;
    assert(cpu_clock_mhz() == -1);
    cc.ok = false;
    assert(cpu_clock_mhz() == -1);
    puts("ok: CPU clock past and under the rated one, missing counters");
}
