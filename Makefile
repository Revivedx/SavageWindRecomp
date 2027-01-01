# Savage Wind build
# macOS: Homebrew clang/SDL3/FFmpeg + Vulkan renderer on MoltenVK (see docs/macos.md).
# Windows: MSYS2 UCRT64 shell (see docs/BUILD-windows.md), clang + Vulkan renderer.
# Linux: clang + Vulkan renderer, x86-64 or aarch64 (see docs/linux.md).
UNAME := $(shell uname -s)
comma := ,
ifneq ($(filter MINGW% MSYS% CYGWIN% Windows_NT,$(UNAME) $(OS)),)
PLATFORM := windows
else ifeq ($(UNAME),Linux)
PLATFORM := linux
else
PLATFORM := macos
endif

# Linux: ARCH (x86_64 / aarch64, default this machine's) picks the target, separately from PLATFORM. The generated code
# differs per arch (AArch64 hosts run the guest's FP/SIMD as inline asm, others use the portable C of simd.h), so a
# cross build has its own generated-<arch>/ and build/<arch>/; SYSROOT is the target's root filesystem (headers, libs).
GEN      ?= generated
ifeq ($(PLATFORM),linux)
HOSTARCH := $(patsubst arm64,aarch64,$(shell uname -m))
ARCH     ?= $(HOSTARCH)
ifneq ($(ARCH),$(HOSTARCH))
CROSS    := --target=$(ARCH)-linux-gnu $(if $(SYSROOT),--sysroot=$(SYSROOT))
GEN      := generated-$(ARCH)
B        ?= build/$(ARCH)
endif
GENSIMD  := --simd $(if $(filter aarch64,$(ARCH)),asm,c)
endif

# B: build dir. MACOS_MIN: oldest macOS to run on (default: this one). DEPS: prefix with SDL3 / FFmpeg instead of
# Homebrew's (make deps). `make app` sets all three (build/mac15, 15.0, build/deps); plain `make` uses none.
B         ?= build
ifeq ($(PLATFORM),macos)
RENDERER  ?= vulkan
ifneq ($(filter-out metal vulkan,$(RENDERER)),)
$(error RENDERER must be vulkan or metal)
endif
ifeq ($(RENDERER),metal)
B         := $(if $(filter build,$(B)),build/metal,$(B))
endif
endif
MACOS_MIN ?=
DEPS      ?=
MINFLAG  := $(if $(MACOS_MIN),-mmacosx-version-min=$(MACOS_MIN))
CC       := clang $(MINFLAG) $(CROSS)
CXX      := clang++ $(MINFLAG) $(CROSS)
IMGUI    := third_party/imgui
# The game code's optimization: -O2 since Beta 1 (on a 5600X the game's thread did 6-8% less work a frame than with
# -O1, the whole CPU ~5% less; the setup's build took 31% longer, 395 -> 519 s on 12 threads; tools/test_simd.py
# --locals passes at -O2). GENOPT=-O1 builds it as before. Part of GAMELIB_ID, as every flag here, so a library built at
# another level is rebuilt, never loaded (the start screen's build of it: GENFLAGS_ZIG below takes the same level).
GENOPT   ?= -O2
GENFLAGS := $(GENOPT) -fno-strict-aliasing -Wno-return-type -Wno-unused-label -fvisibility=hidden -Iruntime
# The Cpu as each generated function's own (runtime/cpu.h CPU_OWN): clang's capture tracking must look at every use of
# c in a function, or it gives up after 100 and treats c as escaped (gen.py keeps functions with more than 9,000 uses
# out of it). GENFNPROF=0: no SAVAGEWIND_FNPROF check at the entry of every function (runtime/cpu.h SW_FNPROF).
GENFNPROF ?= 1
# GENFPNATIVE=1 (the default; only x86-64 heeds it): the FP operations of the game code are the host's, without the checks that give
# ARM's own bits for a NaN (runtime/simd.h RT_FPNATIVE). 0: every result exactly ARM's.
GENFPNATIVE ?= 1
# And CodeGenPrepare must look at every use of c + offset to fold it into the loads and stores, or a big function keeps
# the addresses on the stack (its limit is 100 too; from TotK Recomp).
GENFLAGS += -mllvm -capture-tracking-max-uses-to-explore=100000 -mllvm -cgp-max-address-users-to-scan=100000 $(if $(filter 0,$(GENFNPROF)),-DSW_FNPROF=0) \
            $(if $(filter 1,$(GENFPNATIVE)),-DRT_FPNATIVE=1)
# RECOMP_LOCALS=1 (the default since Alpha 5): the generator keeps each function's most used registers and its flags in
# C locals (gen.py --locals, docs/RECOMP-LOCALS.md); RECOMP_LOCALS=0 builds the plain game code. It is part of
# GAMELIB_ID, so a library built one way is never loaded for the other.
RECOMP_LOCALS ?= 1
GENLOCALS := $(if $(filter 1,$(RECOMP_LOCALS)),--locals)
# GENVLOCALS: and up to this many FP/SIMD registers of each function (gen.py --v-locals; 8 was measured). 0, none, is the
# default: they gain nothing measurable (docs/RECOMP-LOCALS.md). Not for AArch64, whose FP/SIMD code is
# inline assembly on the Cpu.
GENVLOCALS ?= 0
GENLOCALS += $(if $(filter 1,$(RECOMP_LOCALS)),$(if $(filter-out 0,$(GENVLOCALS)),--v-locals $(GENVLOCALS)))
# GENPLT=1 (the default): a call from one module into another (a PLT stub) goes straight to the game function its import
# is bound to, not through rt_dispatch's address lookup (gen.py --plt-direct).
GENPLT   ?= 1
GENLOCALS += $(if $(filter 1,$(GENPLT)),--plt-direct)
# GENREGABI=1: game functions pass X0-X2, SP and X19 in host registers and return X0 (gen.py --regabi, runtime/cpu.h
# SW_REGABI), and a PLT stub whose import is bound to a game function calls it directly (--plt-direct; --plt-hle names
# the runtime's HLE_FUNC replacements, build/hle_names.txt). The runtime calls game code that way either way
# (SW_RUNTIME), so it runs both kinds of library. docs/RECOMP-LOCALS.md.
GENREGABI ?= 0
ifeq ($(GENREGABI),1)
ifeq ($(PLATFORM),windows)
$(error GENREGABI=1 needs the Cpu and five slots in registers, which Windows x64 does not pass (runtime/cpu.h GFN_PARAMS))
endif
GENLOCALS += --regabi $(if $(filter 1,$(GENPLT)),,--plt-direct) --plt-hle ../build/hle_names.txt
GENFLAGS += -DSW_REGABI=1
endif
# The start screen's zig cc reads -O1 as its own "fast" mode (clang -O2 with the loop and SLP vectorizers) and adds
# debug info and frame pointers: these give it what clang -O1 builds here, in a third less time (runtime/gamebuild.c)
GENFLAGS_ZIG := -Xclang $(filter -O%,$(GENFLAGS)) -fno-vectorize -fno-slp-vectorize -g0 -fomit-frame-pointer
# A generated file that starts with tools/gen.py's NO_PROMOTION line (a huge function LLVM's LICM promotion takes many
# minutes on, #1771) is compiled with these too, here and by the start screen (runtime/gamebuild.c)
GENFLAGS_NOPROMO := -mllvm -disable-licm-promotion

# The game code (made by `make gen` from your own game files) is its own library next to the app (runtime/gamelib.h);
# the app itself holds none of it. $(GEN)/layout.c, then a folder per module (main, subsdk*, sdk)
GEN_SRC  := $(wildcard $(GEN)/*.c) $(wildcard $(GEN)/*/*.c)
GEN_OBJ  := $(patsubst %.c,$(B)/obj/%.o,$(patsubst $(GEN)/%,%,$(GEN_SRC))) $(B)/obj/tools/gamelib_entry.o
RT_SRC   := $(filter-out runtime/control.c runtime/control_game.c,$(wildcard runtime/*.c)) \
            runtime/control.c runtime/control_game.c $(wildcard runtime/hle/*.c) $(wildcard runtime/services/*.c) \
            $(wildcard runtime/nvn/*.c) $(wildcard runtime/nvn/maxwell/*.c) runtime/platform/$(PLATFORM).c
RT_HDRS  := $(wildcard runtime/*.h) $(wildcard runtime/platform/*.h) $(wildcard runtime/nvn/*.h) \
            $(wildcard runtime/nvn/maxwell/*.h) $(wildcard runtime/nvn/vulkan/*.h) \
            $(wildcard runtime/nvn/vulkan/exec/*.h) $(wildcard runtime/ui/*.h) \
            $(wildcard runtime/services/*.h)
UI_SRC   := $(wildcard runtime/ui/*.mm)
UI_OBJ   := $(patsubst runtime/%.mm,$(B)/rt/%.o,$(UI_SRC))
IMGUI_OBJ := $(B)/imgui/imgui.o $(B)/imgui/imgui_draw.o $(B)/imgui/imgui_tables.o $(B)/imgui/imgui_widgets.o \
             $(B)/imgui/imgui_impl_sdl3.o

ifeq ($(PLATFORM),macos)
# RENDERER: vulkan (the default: runtime/nvn/vulkan, the Windows / Linux renderer, on MoltenVK - brew install molten-vk
# vulkan-loader vulkan-headers shaderc) or metal (runtime/nvn/*.m from LAS Recomp, unmaintained; its own B, build/metal).
SDL      := $(or $(DEPS),/opt/homebrew/opt/sdl3)
FFMPEG   := $(or $(DEPS),/opt/homebrew/opt/ffmpeg)
VULKAN   := $(or $(DEPS),/opt/homebrew)
EXE      := $(B)/savagewind
DEPINC   := -I$(SDL)/include -I$(FFMPEG)/include
LDFLAGS  := -L$(SDL)/lib -lSDL3 -Wl,-rpath,$(SDL)/lib -L$(FFMPEG)/lib -lavformat -lavcodec -lavutil -lswscale -Wl,-rpath,$(FFMPEG)/lib -lz \
            -framework CoreFoundation -framework Foundation -framework QuartzCore -framework AppKit -framework ImageIO -framework CoreGraphics -framework UniformTypeIdentifiers -framework IOKit
ifeq ($(RENDERER),metal)
DEPINC   += -DSW_METAL=1
LDFLAGS  += -framework Metal -framework MetalFX
BACKEND_SRC := $(wildcard runtime/nvn/*.m)
BACKEND_OBJ := $(patsubst runtime/%.m,$(B)/rt/%.o,$(BACKEND_SRC))
IMGUI_OBJ += $(B)/imgui/imgui_impl_metal.o
else
DEPINC   += -I$(VULKAN)/include
LDFLAGS  += -L$(VULKAN)/lib -lvulkan -lshaderc_shared -Wl,-rpath,$(VULKAN)/lib
BACKEND_SRC := $(wildcard runtime/nvn/vulkan/*.c) $(wildcard runtime/nvn/vulkan/*.cpp)
BACKEND_OBJ := $(patsubst runtime/%.cpp,$(B)/rt/%.o,$(patsubst runtime/%.c,$(B)/rt/%.o,$(BACKEND_SRC)))
IMGUI_OBJ += $(B)/imgui/imgui_impl_vulkan.o
endif
UIFLAGS  := -fobjc-arc
GAMELIB  := $(B)/swgame.dylib
GAMELIB_LDFLAGS := -dynamiclib -undefined dynamic_lookup  # (the runtime functions it calls: the app's own)
GAMELIB_SHARED := -shared -Wl,-undefined,dynamic_lookup  # (the same, for the start screen's build: zig cc)
else ifeq ($(PLATFORM),linux)
EXE      := $(B)/savagewind
DEPINC   := $(if $(DEPS),-I$(DEPS)/include,$(shell pkg-config --cflags libavformat 2>/dev/null))  # (openSUSE has them in /usr/include/ffmpeg)
ifeq ($(ARCH),x86_64)
GENARCH  ?= -march=x86-64-v3  # as on Windows: AVX2 + FMA for the lifted FP/SIMD code (checked at startup)
GENARCH_COMPAT ?= -march=x86-64-v2  # CPUs without them (GAMELIB_ID_COMPAT below)
endif
GENFLAGS += $(GENARCH) -fPIC
OSFLAGS  := -Wno-format  # (%llx for uint64_t, which is unsigned long here: the same size)
# shaderc is libshaderc.so on Debian / Ubuntu and libshaderc_shared.so on Fedora, Arch and a shaderc built from source:
# tools/linux/build_deps.sh builds only the shaderc_shared target, so a DEPS prefix has no libshaderc.so at all - -lshaderc
# there would silently fall through to the system path, where Arch's shaderc package has a static libshaderc.a that is
# only the C wrapper (undefined shaderc_util symbols at the real link). A DEPS prefix therefore links -lshaderc_shared.
# Elsewhere pkg-config knows the name. Without a .pc, the probe links an executable that calls shaderc and tries
# -lshaderc_shared before -lshaderc, so an incomplete static libshaderc.a is rejected at probe time too. A shared-only
# probe cannot do that: a shared link keeps undefined symbols and only the executable link or run fails.
SHADERC_TEST := extern void *shaderc_compiler_initialize(void); int main(void){return shaderc_compiler_initialize()==0;}
SHADERC  ?= $(if $(DEPS),-lshaderc_shared,$(or $(shell pkg-config --libs shaderc 2>/dev/null),\
             $(shell echo '$(SHADERC_TEST)' | $(CC) -x c - -lshaderc_shared -o /dev/null 2>/dev/null && echo -lshaderc_shared),\
             $(shell echo '$(SHADERC_TEST)' | $(CC) -x c - -lshaderc -o /dev/null 2>/dev/null && echo -lshaderc),-lshaderc))
# -rdynamic: crash backtraces name host functions (runtime/platform/linux.c)
LDFLAGS  := -fuse-ld=lld -rdynamic $(if $(DEPS),-L$(DEPS)/lib) -lSDL3 -lavformat -lavcodec -lavutil -lswscale \
            -lvulkan $(SHADERC) -lz -lpthread -ldl -lm
BACKEND_SRC := $(wildcard runtime/nvn/vulkan/*.c) $(wildcard runtime/nvn/vulkan/*.cpp)
BACKEND_OBJ := $(patsubst runtime/%.cpp,$(B)/rt/%.o,$(patsubst runtime/%.c,$(B)/rt/%.o,$(BACKEND_SRC)))
IMGUI_OBJ += $(B)/imgui/imgui_impl_vulkan.o
UIFLAGS  := -x c++  # the .mm UI sources are plain C++ apart from __APPLE__ blocks
GAMELIB  := $(B)/swgame.so
GAMELIB_LDFLAGS := -shared -fuse-ld=lld  # (the runtime functions it calls: the app's own, -rdynamic)
GAMELIB_SHARED := -shared
else
EXE      := $(B)/savagewind.exe
DEPINC   := $(if $(DEPS),-I$(DEPS)/include)
OSFLAGS  := -D_FILE_OFFSET_BITS=64 -D_POSIX_THREAD_SAFE_FUNCTIONS -D_CRT_RAND_S -DWIN32_LEAN_AND_MEAN -DNOMINMAX
GENARCH  ?= -march=x86-64-v3  # AVX2 + FMA for the lifted FP/SIMD code (simd.h)
GENARCH_COMPAT ?= -march=x86-64-v2  # CPUs without them (GAMELIB_ID_COMPAT below)
GENFLAGS += -D_FILE_OFFSET_BITS=64 $(GENARCH)
# --stack: every thread's default stack, reserved (committed as it grows): 256 MB, the guest threads' recursion runs on
# it (runtime/kernel.c thread_start)
LDFLAGS  := -fuse-ld=lld -Wl,--stack,268435456 $(if $(DEPS),-L$(DEPS)/lib) -lSDL3 -lavformat -lavcodec -lavutil -lswscale \
            -lvulkan-1 -lwinmm -lole32 -lcfgmgr32 -lshell32 -lcomdlg32 -luuid -lgdi32 -ladvapi32 -lshaderc_shared -lws2_32 -lwinhttp -l:libz.a -lpthread \
            $(if $(RELEASE),-Wl$(comma)--subsystem$(comma)windows)  # release: no console window (log -> savagewind.log)
BACKEND_SRC := $(wildcard runtime/nvn/vulkan/*.c) $(wildcard runtime/nvn/vulkan/*.cpp)
BACKEND_OBJ := $(patsubst runtime/%.cpp,$(B)/rt/%.o,$(patsubst runtime/%.c,$(B)/rt/%.o,$(BACKEND_SRC)))
BACKEND_OBJ += $(B)/rt/platform/windows_rc.o  # the .exe's icon (Explorer, taskbar)
BACKEND_OBJ += $(B)/rt/platform/windows_pread.o
TEST_OS  := runtime/platform/windows_pread.c  # (what the tests that read files need besides their own sources)
WINDRES  ?= windres
IMGUI_OBJ += $(B)/imgui/imgui_impl_vulkan.o
UIFLAGS  := -x c++ $(OSFLAGS)  # the .mm UI sources are plain C++ apart from __APPLE__ blocks
GAMELIB  := $(B)/swgame.dll
# the runtime functions it calls: exported by the .exe, linked through its import library
LDFLAGS  += -Wl,--export-all-symbols -Wl,--out-implib,$(B)/savagewind.dll.a
GAMELIB_LDFLAGS := -shared -fuse-ld=lld $(B)/savagewind.dll.a
GAMELIB_SHARED := -shared  # (+ the import library: runtime/gamebuild.c)
# "Savage Wind Configuration.exe" in the release: starts savagewind.exe --config (runtime/platform/windows_config.c)
CONFIG_EXE := $(B)/savagewind-config.exe
endif

# GAMELIB_ID: what the game code library is built from (the generator, the headers it is compiled against, the
# flags). A library with another id is rebuilt by the start screen, never loaded.
GAMELIB_SRCS := tools/gen.py tools/lifter.py tools/analyze.py tools/jumptables.py tools/nso.py tools/passes.py tools/patches.py \
                tools/simd_c.py tools/regs.py tools/flags.py tools/gamelib_entry.c runtime/hle/hle_symbols.txt \
                runtime/cpu.h runtime/simd.h runtime/simd_fp.h runtime/simd_softfma.h runtime/gamelib.h
GAMELIB_SRCS += tools/layout.py tools/game_sites.py
GAMELIB_ID := $(shell (cat $(GAMELIB_SRCS); echo '$(strip $(GENFLAGS))'; echo '$(GENFLAGS_ZIG)'; echo '$(GENFLAGS_NOPROMO)'; echo 'gen $(GENLOCALS)') | (shasum -a 256 2>/dev/null || sha256sum) | cut -c1-16)
# GEN_ID: what the generated C in $(GEN) comes from (the generator and its options, not the compiler's flags).
# `make gen` writes it to $(GEN)/gen-id.txt and the library's link compares it: code generated by an older generator
# is not linked under this one's GAMELIB_ID. Not part of GAMELIB_ID.
GEN_ID := $(shell (cat $(filter %.py %.txt,$(GAMELIB_SRCS)); echo 'gen $(GENLOCALS)') | (shasum -a 256 2>/dev/null || sha256sum) | cut -c1-16)
# The compatible target (#9): x86-64 CPUs without AVX2 / FMA / BMI2 get the game code built with GENARCH_COMPAT in
# place of GENARCH (no -mfma: simd.h's fma is runtime/simd_softfma.h, slower). The start screen builds the one the CPU
# runs (runtime/gamelib.h gamelib_compat); its id differs, so neither library is ever loaded in place of the other.
# `make` builds the GENARCH one.
ifneq ($(strip $(GENARCH)),)
ifneq ($(strip $(GENARCH_COMPAT)),)
GENFLAGS_COMPAT := $(subst $(strip $(GENARCH)),$(strip $(GENARCH_COMPAT)),$(GENFLAGS))
GAMELIB_ID_COMPAT := $(shell (cat $(GAMELIB_SRCS); echo '$(strip $(GENFLAGS_COMPAT))'; echo '$(GENFLAGS_ZIG)'; echo '$(GENFLAGS_NOPROMO)'; echo 'gen $(GENLOCALS)') | (shasum -a 256 2>/dev/null || sha256sum) | cut -c1-16)
GAMELIB_TARGETS := -DGAMELIB_ARCH='"$(strip $(GENARCH))"' -DGAMELIB_ARCH_COMPAT='"$(strip $(GENARCH_COMPAT))"' \
                   -DGAMELIB_ID_COMPAT='"$(GAMELIB_ID_COMPAT)"'
endif
endif

# TRANSLATOR_ID / SPIRV_ID: what translated shaders and their SPIR-V are made from: the Maxwell translator (its
# source and the header with the key and the output structures it fills), and the GLSL -> SPIR-V step. The shader
# caches (cache/xlate, cache/spirv, the pipeline list, the precompiled libraries) are kept while these stay the same,
# so builds and updates that do not touch those sources keep them; the device-dependent switches the translator reads
# at run time are not in here (runtime/nvn/maxwell/translate.c maxwell_translation_variant: a translation records
# them itself). Baked into the generated header $(B)/inc/shader_ids.h, rewritten only when a hash changes, which
# translate.o and spirv.o include ahead of their source (-include) and depend on.
TRANSLATOR_SRCS := runtime/nvn/maxwell/translate.c runtime/nvn/maxwell/shader.h runtime/nvn/maxwell/loop_shadow.h
SPIRV_SRCS := runtime/nvn/vulkan/spirv.c
TRANSLATOR_ID := $(shell cat $(TRANSLATOR_SRCS) | (shasum -a 256 2>/dev/null || sha256sum) | cut -c1-16)
SPIRV_ID := $(shell cat $(SPIRV_SRCS) | (shasum -a 256 2>/dev/null || sha256sum) | cut -c1-16)
# spirv.c changed in how its cache is stored and read, not in what it makes: the id of before, so that the caches and the list of
# the pipelines a player has seen stay good (the next change of that file has an id of its own)
ifeq ($(SPIRV_ID),098173bc57d5eeda)
SPIRV_ID := 689d452ed68adf16
endif
# The same for translate.c and shader.h: where the two bindings of the game's memory meet is a variable now (#1748). Where
# it has another value the translations record a variant of their own (maxwell_translation_variant); every other device's
# are the same text as before, so the shaders players have built stay good.
ifeq ($(TRANSLATOR_ID),7cd1ae0566e64c19)
TRANSLATOR_ID := 16eae4533ae9ef34
endif
# The same again: AMD's driver has the light shafts' depth-compare samples in loops with their derivatives given
# (translate.c maxwell_dref_grad, #1766), a translation of their own there (shaders.c xlate_id); every other
# translation is the same text as before (all 13973 of the game's shaders compared).
ifeq ($(TRANSLATOR_ID),8391d9bf65479a36)
TRANSLATOR_ID := 16eae4533ae9ef34
endif
# The same again: the held torch in Light colours changes the local light pass's text only, which has a key of its own
# (shaders.c xlate_id_as, lc6): every other translation is the same text as in 0.7.3.
ifeq ($(TRANSLATOR_ID),b564631043e54b9f)
TRANSLATOR_ID := 648f2ceb8e041a65
endif
# The same again: the soft lamp shadows' turned sample (#1951) changes one pass's text only when the test variable
# SAVAGEWIND_RT_LL_SIZE isn't 0, and has a key of its own there (shaders.c xlate_id_as, rtll4). The second id: together
# with the held torch in Light colours (#1950).
ifneq ($(filter 9d81ef8b2043c863 34566ade15c57e81,$(TRANSLATOR_ID)),)
TRANSLATOR_ID := 648f2ceb8e041a65
endif
SHADER_IDS := $(B)/inc/shader_ids.h
# (compared with cat and test, not cmp: MSYS2 has no diffutils unless installed, and a rewrite at every make would
# recompile the translator each time)
$(shell mkdir -p $(B)/inc && printf '#define TRANSLATOR_ID "%s"\n#define SPIRV_ID "%s"\n' '$(TRANSLATOR_ID)' '$(SPIRV_ID)' > $(SHADER_IDS).new && \
        if [ "$$(cat $(SHADER_IDS) 2>/dev/null)" = "$$(cat $(SHADER_IDS).new)" ]; then rm -f $(SHADER_IDS).new; else mv -f $(SHADER_IDS).new $(SHADER_IDS); fi)

# SW_SOURCE: the source this build is made from, in the log's first line (runtime/main.c): its commit and tree, and
# "modified" when the runtime, the tools or this Makefile differ from them ("unknown" outside a git checkout). A
# commit published to test has the tree of the local commit it was made from. $(B)/source_id follows it, so main.o is
# rebuilt when it changes.
comma    := ,
SW_SOURCE := $(or $(shell git log -1 --format='commit %h, tree %t' 2>/dev/null),unknown)$(if $(shell git status --porcelain --untracked-files=no -- runtime tools Makefile 2>/dev/null),$(comma) modified)
$(shell mkdir -p $(B) && [ "$$(cat $(B)/source_id 2>/dev/null)" = '$(SW_SOURCE)' ] || echo '$(SW_SOURCE)' > $(B)/source_id)

# NIGHTLY: a nightly build (.github/workflows/nightly.yml sets it to the build's UTC time, YYYYMMDDHHMM). The version
# becomes <version>-nightly.<NIGHTLY> (title screen, the log's first line, the release files' names) and SW Update
# follows the rolling "nightly" release, checked with the nightly key (runtime/platform/sw_update_key.h). Empty: a
# normal build. $(B)/nightly_id follows it, so the objects that read it are rebuilt when it changes.
NIGHTLY  ?=
ifneq ($(NIGHTLY),)
ifeq ($(shell echo '$(NIGHTLY)' | grep -xE '[0-9]{12}'),)
$(error NIGHTLY is the build's UTC time as YYYYMMDDHHMM, not "$(NIGHTLY)")
endif
endif
NIGHTLY_FLAGS := $(if $(NIGHTLY),-DSW_NIGHTLY='"$(NIGHTLY)"')
$(shell mkdir -p $(B) && [ -f $(B)/nightly_id ] && [ "$$(cat $(B)/nightly_id)" = '$(NIGHTLY)' ] || echo '$(NIGHTLY)' > $(B)/nightly_id)

RT_OBJ   := $(patsubst runtime/%.c,$(B)/rt/%.o,$(RT_SRC)) $(B)/rt/arabic.o
$(B)/rt/arabic.o: runtime/arabic_tables.inc
$(B)/rt/arabic.o: CXXFLAGS += -DSW_RUNTIME -fno-strict-aliasing
RTFLAGS  := -O2 -g -fno-strict-aliasing -Wall -Wno-unused-function -DSW_RUNTIME -Iruntime -Iruntime/nvn -isystem third_party -isystem third_party/stb $(DEPINC) $(OSFLAGS)
CXXFLAGS := -O2 -g -std=c++17 -I$(IMGUI) -I$(IMGUI)/backends -Iruntime -Iruntime/nvn -isystem third_party -Ithird_party/stb $(DEPINC)

# Optional runtime-only optimization. The generated game library keeps GENFLAGS and its build ID.
# Use a separate B for each mode; the stamp also rebuilds runtime objects when flags or profiles change.
# Profile-guided build of the runtime (not the game library). tools/pgo/runtime.profdata is a ready profile, so
#   make PGO=use B=build-pgo            optimized build, no training needed
# is all most people need. To make a new profile (a profile only fits the clang that wrote it, and goes stale as
# the runtime changes; see tools/pgo/README.md), each step with its own B:
#   make PGO=gen B=build-gen            instrumented savagewind.exe
#   run it (a scripted walk ending with SAVAGEWIND_EXIT_AT=<frame>, or by hand) with LLVM_PROFILE_FILE=<dir>/rt-%p.profraw
#   llvm-profdata merge -o tools/pgo/runtime.profdata <dir>/*.profraw
PGO ?=
LTO ?=
PGO_PROFILE ?= tools/pgo/runtime.profdata
ifneq ($(filter-out gen use,$(PGO)),)
$(error PGO must be empty, gen, or use)
endif
ifneq ($(filter-out thin,$(LTO)),)
$(error LTO must be empty or thin)
endif
RUNTIME_OPTFLAGS := $(if $(LTO),-flto=thin)
RUNTIME_LINKFLAGS := $(if $(LTO),-flto=thin)
ifeq ($(PGO),gen)
RUNTIME_OPTFLAGS += -fprofile-instr-generate -fprofile-update=atomic -mllvm -enable-value-profiling=false -DSW_PGO_GENERATE=1
RUNTIME_LINKFLAGS += -fprofile-instr-generate
endif
ifeq ($(PGO),use)
ifeq ($(wildcard $(PGO_PROFILE)),)
$(error PGO=use needs PGO_PROFILE pointing to a merged runtime profile)
endif
RUNTIME_OPTFLAGS += -fprofile-instr-use=$(PGO_PROFILE)
endif
# GAMELIB_AB=1 (bench builds): a second game-code library is loaded beside the first (SAVAGEWIND_GAME_LIB_B) and the
# `gamelib a|b` control command picks whose functions run (runtime/dispatch.c). One read more per indirect call.
ifeq ($(GAMELIB_AB),1)
RUNTIME_OPTFLAGS += -DSW_GAMELIB_AB=1
endif
LDFLAGS += $(RUNTIME_LINKFLAGS)
RUNTIME_CONFIG := $(strip $(RUNTIME_OPTFLAGS) $(if $(filter macos,$(PLATFORM)),renderer=$(RENDERER)))  # (macOS: SW_METAL or not)
$(shell mkdir -p $(B) && [ -f $(B)/runtime_config ] && [ "$$(cat $(B)/runtime_config 2>/dev/null)" = '$(RUNTIME_CONFIG)' ] || echo '$(RUNTIME_CONFIG)' > $(B)/runtime_config)
$(RT_OBJ) $(filter $(B)/rt/%,$(BACKEND_OBJ)) $(UI_OBJ): $(B)/runtime_config $(if $(filter use,$(PGO)),$(PGO_PROFILE))

.DEFAULT_GOAL := all

# AMD FidelityFX SDK 1.1.4 (third_party/FidelityFX, MIT): FSR 3 frame interpolation and optical flow
# (runtime/nvn/vulkan/framegen.cpp) and the FSR 3 upscaler (runtime/nvn/vulkan/fsr3.cpp) on its Vulkan backend. Its
# sources unchanged, with ffx_compat.h for what MSVC's headers bring; the shaders are tools/ffx_shaders.py's
# (third_party/FidelityFX/spirv).
FFX      := third_party/FidelityFX
FFX_SRC  := $(FFX)/sdk/src/components/frameinterpolation/ffx_frameinterpolation.cpp \
            $(FFX)/sdk/src/components/opticalflow/ffx_opticalflow.cpp \
            $(FFX)/sdk/src/components/fsr3upscaler/ffx_fsr3upscaler.cpp $(FFX)/sdk/src/backends/vk/ffx_vk.cpp \
            $(wildcard $(FFX)/sdk/src/shared/*.cpp)
FFX_OBJ  := $(patsubst $(FFX)/sdk/src/%.cpp,$(B)/ffx/%.o,$(FFX_SRC))
FFX_INC  := -I$(FFX)/sdk/include -I$(FFX)/sdk/src/components -I$(FFX)/sdk/src/shared -I$(FFX)/sdk/src/backends/shared
ifneq ($(PLATFORM)$(RENDERER),macosmetal)
BACKEND_OBJ += $(FFX_OBJ)
$(B)/rt/nvn/vulkan/fsr3.o: CXXFLAGS := -DSW_FSR3=1 -include $(FFX)/ffx_compat.h $(FFX_INC) $(CXXFLAGS)
endif
$(B)/ffx/%.o: $(FFX)/sdk/src/%.cpp $(FFX)/ffx_compat.h
	@mkdir -p $(dir $@)
	$(CXX) -O2 -g -std=c++17 -w -include $(FFX)/ffx_compat.h $(FFX_INC) -I$(FFX)/sdk/include/FidelityFX/gpu $(DEPINC) -c $< -o $@
# (the SDK's headers ahead of $(DEPINC)'s: another copy of them there, from a build of the SDK, has other context
# sizes, and a context smaller than the SDK's own code writes overran the next one in memory)
$(B)/rt/nvn/vulkan/framegen.o: CXXFLAGS := -include $(FFX)/ffx_compat.h $(FFX_INC) -I$(FFX)/spirv $(CXXFLAGS)
$(B)/rt/nvn/vulkan/framegen.o: $(FFX)/spirv/ffx_shaders_vk.h $(FFX)/spirv/ffx_fsr3upscaler_vk.h $(FFX)/ffx_compat.h
# Intel XeSS (runtime/nvn/vulkan/xess.cpp): its MIT-licensed headers (third_party/xess), loaded at run time
XESS_INC := -Ithird_party/xess
$(B)/rt/nvn/vulkan/xess.o: CXXFLAGS := $(XESS_INC) $(CXXFLAGS)
$(B)/rt/nvn/vulkan/xess.o: third_party/xess/xess.h third_party/xess/xess_vk.h

all: $(EXE) $(CONFIG_EXE) $(if $(strip $(GEN_SRC)),$(GAMELIB))  # (GEN_SRC is a space when there is no generated/)

$(B)/obj/%.o: $(GEN)/%.c runtime/cpu.h runtime/simd.h runtime/simd_fp.h runtime/simd_softfma.h  # (cpu.h includes them)
	@mkdir -p $(dir $@)
	@$(CC) $(GENFLAGS) $$(head -n 1 $< | grep -q '^// swgen: no-licm-promotion' && echo '$(GENFLAGS_NOPROMO)') -c $< -o $@
$(B)/obj/layout.o: runtime/gamelib.h

$(B)/obj/tools/gamelib_entry.o: tools/gamelib_entry.c $(GAMELIB_SRCS) Makefile  # (the id: the flags are in here too)
	@mkdir -p $(dir $@)
	$(CC) $(GENFLAGS) -DGAMELIB_ID='"$(GAMELIB_ID)"' -c $< -o $@
$(B)/rt/nvn/maxwell/translate.o $(B)/rt/nvn/vulkan/spirv.o: $(SHADER_IDS)
$(B)/rt/nvn/maxwell/translate.o $(B)/rt/nvn/vulkan/spirv.o: RTFLAGS += -include $(SHADER_IDS)
$(B)/rt/main.o: $(B)/source_id
$(B)/rt/main.o: RTFLAGS += -DSW_SOURCE='"$(SW_SOURCE)"'
$(B)/rt/ui/launcher.o $(B)/rt/update_appimage.o $(B)/rt/cli.o: $(B)/nightly_id
$(B)/rt/ui/launcher.o: CXXFLAGS += $(NIGHTLY_FLAGS)
$(B)/rt/cli.o: RTFLAGS += $(NIGHTLY_FLAGS)
$(B)/rt/update_appimage.o: RTFLAGS += $(NIGHTLY_FLAGS)
$(B)/rt/gamelib.o: $(GAMELIB_SRCS) Makefile
$(B)/rt/gamelib.o: RTFLAGS += -DGAMELIB_ID='"$(GAMELIB_ID)"' $(GAMELIB_TARGETS)
# the start screen's build of it (runtime/gamebuild.c) uses the same flags
$(B)/rt/gamebuild.o: $(GAMELIB_SRCS) Makefile
$(B)/rt/gamebuild.o: RTFLAGS += -DGAMELIB_CFLAGS='"$(strip $(filter-out -Iruntime,$(GENFLAGS)))"' \
                                $(if $(GENFLAGS_COMPAT),-DGAMELIB_CFLAGS_COMPAT='"$(strip $(filter-out -Iruntime,$(GENFLAGS_COMPAT)))"') \
                                -DGAMELIB_ZIGFLAGS='"$(GENFLAGS_ZIG)"' -DGAMELIB_NOPROMO='"$(GENFLAGS_NOPROMO)"' -DGAMELIB_SHARED='"$(GAMELIB_SHARED)"' -DGAMELIB_GENARGS='"$(GENLOCALS)"'

# The profiler's Windows sampler guards its stack walks with SEH (__try).
$(B)/rt/prof_sampler.o: RTFLAGS += -fms-extensions
# Windows guarded memory scans use SEH.
$(B)/rt/memscan_os.o: RTFLAGS += -fms-extensions

$(B)/rt/control_places.o: runtime/control_places_data.inc  # (the generated table of shrines, Koroks ...)
$(B)/rt/pinyin.o: runtime/pinyin_data.inc  # (the hanzi readings, tools/gen_pinyin_table.py)

$(B)/rt/%.o: runtime/%.c $(RT_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(RTFLAGS) $(RUNTIME_OPTFLAGS) -c $< -o $@

# SMAA (third_party/smaa, MIT): the reference shader as a C string for runtime/nvn/smaa_data.c (both backends build
# their passes from it); the non-ASCII bytes in its comments become '?', and its CRLF line ends plain LF (a CR left in
# the string literals ends them early on macOS clang)
$(B)/inc/smaa_hlsl.inc: third_party/smaa/SMAA.hlsl
	@mkdir -p $(dir $@)
	LC_ALL=C tr -d '\r' < $< | LC_ALL=C tr '\200-\377' '?' | sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/"/' -e 's/$$/\\n"/' > $@
$(B)/rt/nvn/smaa_data.o: $(B)/inc/smaa_hlsl.inc

# The game files' sizes and CRC-32s, and the names in their packs (tools/game_file_hashes.py: hashes only), as C bytes
# for runtime/game_file_check.c
# (macOS's od pads the last line with spaces and ends with an empty one)
$(B)/inc/game_files_%.inc: runtime/data/game_files_%.bin
	@mkdir -p $(dir $@)
	od -An -v -tx1 $< | sed -e 's/^ *//' -e 's/ *$$//' -e '/^$$/d' -e 's/  */,0x/g' -e 's/^/0x/' -e 's/$$/,/' > $@
$(B)/inc/game_names_%.inc: runtime/data/game_names_%.bin
	@mkdir -p $(dir $@)
	od -An -v -tx1 $< | sed -e 's/^ *//' -e 's/ *$$//' -e '/^$$/d' -e 's/  */,0x/g' -e 's/^/0x/' -e 's/$$/,/' > $@
$(B)/rt/game_file_check.o: $(B)/inc/game_files_1.9.0.inc $(B)/inc/game_names_1.9.0.inc
$(B)/rt/game_file_check.o: RTFLAGS += -I$(B)/inc
$(B)/rt/nvn/smaa_data.o: RTFLAGS += -I$(B)/inc -Ithird_party/smaa/Textures

$(B)/rt/%.o: runtime/%.cpp $(RT_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(RUNTIME_OPTFLAGS) $(OSFLAGS) -c $< -o $@

$(B)/rt/%.o: runtime/%.m $(RT_HDRS)
	@mkdir -p $(dir $@)
	$(CC) $(RTFLAGS) $(RUNTIME_OPTFLAGS) -fobjc-arc -c $< -o $@

# before a link, no function of runtime/ declares another in its body (tools/pgo/README.md; the pull request tests ask the
# same, but a commit is made long before them). Under a second; left out for a release, and where there is no Python.
DECLS_OK := $(B)/local_decls.ok
$(DECLS_OK): $(RT_OBJ) $(BACKEND_OBJ) tools/check_local_decls.py tools/pgo/local_decls_known.txt
	@for p in $(PY) python3 python; do "$$p" -c "" >/dev/null 2>&1 || continue; \
	    "$$p" tools/check_local_decls.py && touch $@; exit; done; echo "tools/check_local_decls.py not run: no Python"

# the functions that run for every draw still fit the profile of PGO=use, by name (before a change to one is merged). Not
# part of a build: such a change can be right, and only a training gives its profile back.
check-hot-profile:
	@for p in $(PY) python3 python; do "$$p" -c "" >/dev/null 2>&1 || continue; \
	    "$$p" tools/check_hot_profile.py --profile $(PGO_PROFILE) -- $(CC) $(RTFLAGS); exit; done; echo "no Python"; exit 1
.PHONY: check-hot-profile

# linked to a temp file, then renamed over: a copy of the game still running keeps its (old) file - relinking in
# place gets running copies killed by macOS (code signature of the changed pages). The temp file keeps the real name
# (in a folder of its own): on Windows the import library records the name the game code library loads it by.
$(EXE): $(RT_OBJ) $(BACKEND_OBJ) $(UI_OBJ) $(IMGUI_OBJ) $(if $(RELEASE),,| $(DECLS_OK))
	@mkdir -p $(dir $@)link
	$(CXX) -o $(dir $@)link/$(notdir $@) $^ $(LDFLAGS)
	mv -f $(dir $@)link/$(notdir $@) $@

# its id file (<library>.id) says what it was built from without loading it (runtime/gamelib.c)
# (Windows: the objects in a file, their 1,200 names are too long for its command line; macOS's make 3.81 has no $(file))
$(GAMELIB): $(GEN_OBJ) | $(EXE)
	@if [ -f $(GEN)/gen-id.txt ]; then \
	    [ "$$(cat $(GEN)/gen-id.txt)" = "$(GEN_ID)" ] || { echo "the generated code in $(GEN) is from an older generator: run make gen"; exit 1; }; \
	else echo "warning: $(GEN)/gen-id.txt is missing (generated before this check): the generated code may be from an older generator"; fi
	$(if $(filter windows,$(PLATFORM)),$(file >$@.rsp,$^))$(CC) $(GAMELIB_LDFLAGS) -o $@.tmp $(if $(filter windows,$(PLATFORM)),@$@.rsp,$^)
	rm -f $@.rsp
	mv -f $@.tmp $@
	echo $(GAMELIB_ID) > $@.id

$(B)/rt/ui/i18n.o: $(wildcard runtime/ui/i18n/*.inc) runtime/ui/i18n.h
$(B)/rt/ui/%.o: runtime/ui/%.mm $(RT_HDRS)
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(RUNTIME_OPTFLAGS) $(UIFLAGS) -c $< -o $@

$(B)/imgui/%.o: $(IMGUI)/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/imgui/imgui_impl_%.o: $(IMGUI)/backends/imgui_impl_%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(B)/imgui/imgui_impl_metal.o: $(IMGUI)/backends/imgui_impl_metal.mm
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -fobjc-arc -c $< -o $@

# Python: tools/venv (macOS, Linux: bin/python, Windows: Scripts/python.exe)
PY := $(firstword $(wildcard tools/venv/bin/python) $(wildcard tools/venv/Scripts/python.exe))

# GENARGS=--any-version: a game version not supported yet (tools/game_sites.py; docs/SAVAGE-WIND.md)
gen:  # every module of the exefs, at the addresses tools/layout.py gives them
	mkdir -p build && grep -rhoE 'HLE_FUNC\("[^"]+"' runtime | sed 's/^HLE_FUNC("//; s/"$$//' | sort -u > build/hle_names.txt
	cd tools && ../$(PY) gen.py all ../extracted/exefs ../$(GEN) --hle ../runtime/hle/hle_symbols.txt $(GENSIMD) $(GENLOCALS) $(GENARGS)
	echo $(GEN_ID) > $(GEN)/gen-id.txt

gen-objs: $(GEN_OBJ)

.PHONY: $(B)/gamelib-id.txt
$(B)/gamelib-id.txt:
	@mkdir -p $(dir $@)
	echo $(GAMELIB_ID) > $@


# Runtime objects only (no generated code, no link): quick compile check
runtime-objs: $(RT_OBJ) $(BACKEND_OBJ) $(UI_OBJ)

$(B)/rt/platform/windows_rc.o: runtime/platform/windows.rc runtime/platform/windows.manifest docs/icon/icon.ico
	@mkdir -p $(dir $@)
	$(WINDRES) -I docs/icon -I runtime/platform -O coff $< -o $@

$(B)/rt/platform/windows_config.o: runtime/platform/windows_config.c
	@mkdir -p $(dir $@)
	$(CC) -O2 -Wall $(OSFLAGS) -c $< -o $@
$(B)/savagewind-config.exe: $(B)/rt/platform/windows_config.o $(B)/rt/platform/windows_rc.o
	$(CC) -o $@ $^ -fuse-ld=lld -Wl,--subsystem,windows

# "SW Update.exe" in the release (runtime/platform/windows_update.c): static, it replaces every DLL next to it
SW_UPDATE_LIBS := -static -fuse-ld=lld -municode -Wl,--subsystem,windows -lwinhttp -lbcrypt -lcomctl32 -lshell32 -luser32 -lgdi32
$(B)/rt/platform/sw_update_rc.o: runtime/platform/sw_update.rc runtime/platform/sw_update.manifest docs/icon/icon.ico
	@mkdir -p $(dir $@)
	$(WINDRES) -I docs/icon -I runtime/platform -O coff $< -o $@
$(B)/rt/platform/windows_update.o: runtime/platform/windows_update.c runtime/update_core.h runtime/platform/sw_update_key.h $(B)/nightly_id
	@mkdir -p $(dir $@)
	$(CC) -O2 -Wall -Ithird_party/stb $(NIGHTLY_FLAGS) -c $< -o $@
$(B)/rt/platform/sw_update_core.o: runtime/update_core.c runtime/update_core.h
	@mkdir -p $(dir $@)
	$(CC) -O2 -Wall -c $< -o $@
$(B)/sw-update.exe: $(B)/rt/platform/windows_update.o $(B)/rt/platform/sw_update_core.o $(B)/rt/platform/sw_update_rc.o
	$(CC) -o $@ $^ $(SW_UPDATE_LIBS)

VERSION  := $(shell sed -n 's/^\#define SAVAGEWIND_VERSION "\(.*\)"/\1/p' runtime/ui/launcher.mm)$(if $(NIGHTLY),-nightly.$(NIGHTLY))

# macOS: build/Savage Wind.app, runs on macOS $(APP_MIN)+: the game rebuilt for that in build/mac15 against build/deps
# (`make deps`: SDL3, LGPL FFmpeg, Python, from pinned sources), the generator helper when built
# (`make gen-helper` after `make deps`), packaged by tools/bundle_macos.sh. No game files or fonts.
APP_MIN  := 15.0
# (Vulkan: the loader + shaderc in build/deps too, and the bundle adds MoltenVK; RENDERER=metal: build/mac15-metal)
APP_B    := build/mac15$(if $(filter metal,$(RENDERER)),-metal)
deps:
	RENDERER=$(RENDERER) MACOS_MIN=$(APP_MIN) tools/build_deps_macos.sh
app:
	@[ -f build/deps/lib/libSDL3.0.dylib ] || { echo "make deps first"; exit 1; }
	@[ "$(RENDERER)" != vulkan ] || [ -f build/deps/lib/libvulkan.1.dylib ] || { echo "make deps first (it builds the Vulkan loader too)"; exit 1; }
	$(MAKE) RENDERER=$(RENDERER) B=$(APP_B) MACOS_MIN=$(APP_MIN) DEPS=build/deps $(APP_B)/savagewind  # (relative: a checkout under a path with spaces, common on a Mac)
	MACOS_MIN=$(APP_MIN) tools/bundle_macos.sh $(APP_B)/savagewind

# macOS release disk image (the .app + an Applications shortcut to drag it onto): build/dist/Savage Wind-<v>-macOS.dmg
dmg: app
	tools/make_dmg.sh

# Windows: build/dist/SavageWind-<version>-windows.zip, top folder "Savage Wind/": the exe, what the start screen
# builds the game code with on the player's machine (make gen-helper, tools/fetch_zig.sh slimmed by
# tools/zig_slim.sh: its runtime built ahead of time, gamelib-src/, the exe's import library)
# and the DLLs they load (runs without MSYS2). No game code. The exe is a release build in $(WIN_B):
# linked against the LGPL FFmpeg from `make deps-windows` (MSYS2's is a GPLv3 build) and without a console window
# (RELEASE=1: the log goes to savagewind.log next to the exe, fatal errors show a message box). Its DLLs are looked up
# with build/deps-win/bin first (the FFmpeg DLL names are the same as MSYS2's GPL ones). vulkan-1.dll is left
# out: every Vulkan driver installs the loader in System32. Saves and game files go next to the exe at run time.
# Needs: Windows 10+ x64, a Vulkan 1.3 driver, an SSE4.2 CPU (GENARCH_COMPAT x86-64-v2; checked at startup).
DIST     := build/dist/Savage Wind
WIN_B    := build/win-release
# The release runtime is profile-guided with ThinLTO (tools/pgo/runtime.profdata: +19..33% fps at 1080p/1440p TAA on a
# 5700X3D + 3080 Ti, see tools/pgo/README.md). DIST_PGO= and DIST_LTO= (empty) build it plain, e.g. with a clang other
# than the one that wrote the profile.
DIST_PGO ?= use
DIST_LTO ?= thin
deps-windows:
	tools/build_deps_windows.sh
dist:
	@[ -f build/deps-win/lib/libavcodec.dll.a ] || { echo "make deps-windows first (LGPL FFmpeg)"; exit 1; }
	@[ -d build/helper/swgen ] || { echo "make gen-helper first (the game code generator)"; exit 1; }
	@! find tools -maxdepth 1 -name '*.py' -newer build/helper/swgen/swgen.exe | grep -q . || \
	    { echo "make gen-helper first: tools/*.py changed since build/helper/swgen was frozen"; exit 1; }
	@[ -x build/zig/zig.exe ] || { echo "tools/fetch_zig.sh first (the compiler)"; exit 1; }
	$(MAKE) B=$(WIN_B) DEPS=$(CURDIR)/build/deps-win RELEASE=1 PGO=$(DIST_PGO) LTO=$(DIST_LTO) $(WIN_B)/savagewind.exe $(WIN_B)/savagewind-config.exe $(WIN_B)/sw-update.exe $(WIN_B)/gamelib-id.txt
	! nm $(WIN_B)/savagewind.exe | grep ' f_70' >/dev/null  # (no game code inside)
	rm -rf build/dist && mkdir -p "$(DIST)/gamelib-src"
	cp $(WIN_B)/savagewind.exe $(WIN_B)/savagewind.dll.a "$(DIST)/"
	cp $(WIN_B)/savagewind-config.exe "$(DIST)/Savage Wind Configuration.exe"
	cp $(WIN_B)/sw-update.exe "$(DIST)/SW Update.exe"
	tools/zig_slim.sh $(strip $(filter-out -Iruntime,$(GENFLAGS))) \
	    $(if $(GENFLAGS_COMPAT),-- $(strip $(filter-out -Iruntime,$(GENFLAGS_COMPAT))))  # (zig, its runtime built ahead of time)
	cp -R build/helper/swgen "$(DIST)/"
	cp -R build/zig-slim "$(DIST)/zig"
	cp runtime/cpu.h runtime/simd.h runtime/simd_fp.h runtime/simd_softfma.h runtime/gamelib.h tools/gamelib_entry.c \
	    runtime/hle/hle_symbols.txt "$(DIST)/gamelib-src/"
	cp $(WIN_B)/gamelib-id.txt "$(DIST)/gamelib-src/id.txt"  # (the program checks it before a setup: gamelib_tools_match)
	cp docs/icon/icon_1024.png "$(DIST)/icon.png"
	cp runtime/nvn/vulkan/vk_pipelines.seed "$(DIST)/"  # (the pipeline seed the precompilation reads: hashes and render state, nothing of the game)
	cp third_party/fonts/FiraSans/FiraSans-SemiBold.ttf third_party/fonts/FiraSans/FiraSans-Medium.ttf "$(DIST)/"  # (menus, OFL)
	cp third_party/fonts/FiraSans/OFL.txt "$(DIST)/FiraSans-OFL.txt"
	cp third_party/fonts/NotoSansThai/NotoSansThai-Medium.ttf "$(DIST)/"  # (Thai menus, OFL)
	cp third_party/fonts/NotoSansThai/OFL.txt "$(DIST)/NotoSansThai-OFL.txt"
	cp third_party/fonts/NotoSansHebrew/NotoSansHebrew-Medium.ttf "$(DIST)/"  # (Hebrew menus, OFL)
	cp third_party/fonts/NotoSansHebrew/OFL.txt "$(DIST)/NotoSansHebrew-OFL.txt"
	cp third_party/fonts/FontAwesome/fa-solid-900.ttf "$(DIST)/"  # (the menus' icons, as SWMM+'s: OFL)
	cp third_party/fonts/FontAwesome/LICENSE.txt "$(DIST)/FontAwesome-LICENSE.txt"
	cp third_party/zstd/LICENSE.txt "$(DIST)/Zstandard-LICENSE.txt"  # (NUP files, BSD)
	cp docs/media/wordmark.png docs/media/wordmark_config.png docs/media/wordmark_boot.png docs/media/default_splash.jpg "$(DIST)/"  # (the name in the menus' header: runtime/ui/ui_theme.h)
	cp third_party/sweetfx/LICENSE "$(DIST)/SweetFX-LICENSE.txt"  # (Video > Colour's looks, MIT)
	cp third_party/FidelityFX/LICENSE.txt "$(DIST)/FidelityFX-LICENSE.txt"  # (AMD FidelityFX SDK, MIT: README "License")
	if [ -f build/fsr-dlls/amd_fidelityfx_loader_vk.dll ]; then cp build/fsr-dlls/amd_fidelityfx_*_vk.dll \
	    build/fsr-dlls/AMD-FidelityFX-DLL-LICENSE.txt "$(DIST)/"; fi  # (AMD FSR 4: tools/fetch_fsr_dlls.py; AMD's licence allows binary redistribution with this notice)
	mkdir "$(DIST)/colour-luts" && cp third_party/luts/*.cube third_party/luts/README.md "$(DIST)/colour-luts/"  # (CC0: Video > Colour)
	cp README.md LICENSE "$(DIST)/"  # (licenses and source links of the bundled components: README "License")
	cp recomplauncher.json "$(DIST)/"  # (RecompLauncher reads it from the release to set the game up: next to the exe)
	PATH="$(CURDIR)/build/deps-win/bin:$$PATH" ldd $(WIN_B)/savagewind.exe | awk '(/ucrt64/ || /deps-win/) && !/vulkan-1/ {print $$3}' | sort -u | \
	    xargs -I{} cp -u {} "$(DIST)/"
	! ls "$(DIST)" | grep -iE 'x264|x265|xvid|postproc'  # (no GPL codec libraries in the release)
	tools/check_ffmpeg.sh tools/build_deps_windows.sh "$$(ls "$(DIST)"/avcodec-*.dll)"  # (not one from before a format was added)
	! ls "$(DIST)" | grep -i splash | grep -vx default_splash.jpg  # (no start screen picture of the player's: only Savage Wind's own default)
	python3 tools/make_update_manifest.py "$(DIST)" "$(VERSION)"  # (what SW Update checks and replaces: this list, nothing else)
	cd build/dist && if command -v zip >/dev/null; then zip -qr "SavageWind-$(VERSION)-windows.zip" "Savage Wind"; \
	    else /c/Windows/System32/tar.exe -a -cf "SavageWind-$(VERSION)-windows.zip" "Savage Wind"; fi
	@echo "build/dist/SavageWind-$(VERSION)-windows.zip"

# The game code generator as a standalone helper, so players need no Python: build/helper/swgen/ (swgen[.exe] +
# _internal/), frozen by PyInstaller from tools/swgen.spec in its own venv (build/gen-venv). Shipped as swgen/ next to
# the exe (Windows, Linux) or in "Savage Wind.app"/Contents/Resources. The start screen's setup runs it on the player's own
# game files (runtime/gamebuild.c). PyInstaller only builds for the OS it runs on.
# macOS arm64: the relocatable Python 3.12 from `make deps` (macOS 11+ / 15+: the helper runs where the app does);
#   without it Homebrew's python@3.12 (then only on the macOS it was built for).
# Windows x86-64: from the MSYS2 shell with a python.org CPython 3.12, e.g.
#   make gen-helper GEN_PY="/c/Users/<you>/AppData/Local/Programs/Python/Python312/python.exe"
ifeq ($(PLATFORM),macos)
GEN_PY    ?= $(firstword $(wildcard build/deps/python/bin/python3.12) python3.12)
GEN_VPY   := build/gen-venv/bin/python
else
GEN_PY    ?= py -3.12
GEN_VPY   := build/gen-venv/Scripts/python.exe
endif

gen-helper: build/gen-venv/.ok
	$(if $(filter windows,$(PLATFORM)),USERPROFILE="$$(cygpath -w ~ 2>/dev/null || echo $$HOME)") \
	$(GEN_VPY) -m PyInstaller --noconfirm --clean --log-level WARN --distpath build/helper --workpath build/pyinstaller \
	    tools/swgen.spec
	$(if $(filter windows,$(PLATFORM)),$(GEN_VPY) tools/pe_no_cfg.py build/helper/swgen/swgen.exe)
	@du -sh build/helper/swgen

build/gen-venv/.ok:
	$(GEN_PY) -m venv build/gen-venv
	$(GEN_VPY) -m pip install -q lz4==4.4.5 pyinstaller==6.22.3
	touch $@

# Linux: build/dist/Savage_Wind-<version>-<arch>.AppImage, built in Ubuntu 22.04 containers (podman) with SDL3, LGPL
# FFmpeg, shaderc and the game code generator helper inside; the Vulkan loader and GPU drivers are the system's.
# `make appimage` (ARCH: this machine's, or aarch64 cross-compiled), `make appimages` both. See docs/linux.md.
appimage:
	tools/linux/appimage.sh $(ARCH)
appimages:
	tools/linux/appimage.sh x86_64
	tools/linux/appimage.sh aarch64

.PHONY: dmg all gen gen-helper gen-objs runtime-objs deps deps-windows app dist appimage appimages

build/test_shaders: tools/test_shaders.m runtime/nvn/maxwell/translate.c runtime/nvn/maxwell/shader.h
	clang -O1 -fobjc-arc -framework Metal -framework Foundation -o $@ tools/test_shaders.m runtime/nvn/maxwell/translate.c

TEST_ROMFS_SRCS := tools/test_romfs.c runtime/romfs_build.c runtime/romfs_image.c runtime/game_file_check.c runtime/gamefs.c $(TEST_OS)
$(B)/test_romfs: $(TEST_ROMFS_SRCS) runtime/romfs_build.h runtime/romfs_image.h runtime/game_file_check.h runtime/gamefs.h $(B)/inc/game_files_1.9.0.inc $(B)/inc/game_names_1.9.0.inc
	$(CC) -O1 $(OSFLAGS) -Iruntime -I$(B)/inc -o $@ $(TEST_ROMFS_SRCS) -lpthread -lz

test-romfs: $(B)/test_romfs
	$(B)/test_romfs

.PHONY: test-romfs

$(B)/test_bind_capture: tools/test_bind_capture.c runtime/hle/bindings.c runtime/input_bind.h
	@mkdir -p $(B)
	$(CC) -O1 -DSDL_STATIC_LIB $(OSFLAGS) $(DEPINC) -Iruntime -o $@ tools/test_bind_capture.c runtime/hle/bindings.c -lSDL3

test-bind-capture: $(B)/test_bind_capture
	$(B)/test_bind_capture

# Letters on this controller, with made-up controllers of SDL's own
$(B)/test_pad_letters: tests/test_pad_letters.c runtime/confirm_button.c runtime/confirm_button.h runtime/hle/bindings.c runtime/input_bind.h
	@mkdir -p $(B)
	$(CC) -O1 -DSDL_STATIC_LIB $(OSFLAGS) $(DEPINC) -Iruntime -o $@ tests/test_pad_letters.c runtime/confirm_button.c runtime/hle/bindings.c -lSDL3

test-pad-letters: $(B)/test_pad_letters
	$(B)/test_pad_letters

.PHONY: test-pad-letters

# Controls > Confirm button: what it shows for the settings of an older version, and what choosing does
$(B)/test_confirm_button: tests/test_confirm_button.c runtime/confirm_button.c runtime/confirm_button.h runtime/hle/bindings.c runtime/input_bind.h runtime/settings.h
	@mkdir -p $(B)
	$(CC) -O1 -DSDL_STATIC_LIB $(OSFLAGS) $(DEPINC) -Iruntime -o $@ tests/test_confirm_button.c runtime/confirm_button.c runtime/hle/bindings.c -lSDL3

test-confirm-button: $(B)/test_confirm_button
	$(B)/test_confirm_button

.PHONY: test-confirm-button

.PHONY: test-bind-capture

$(B)/test_blood_moon: tools/test_blood_moon.c runtime/blood_moon.c runtime/blood_moon.h
	@mkdir -p $(B)
	$(CC) -O1 -g -Wall -Wno-unused-function $(OSFLAGS) -Iruntime -o $@ tools/test_blood_moon.c

test-blood-moon: $(B)/test_blood_moon
	$(B)/test_blood_moon

.PHONY: test-blood-moon

# Window glass for ray-traced shadows: the keys read from a model file, and the list kept between starts
$(B)/test_rt_glass: tests/test_rt_glass.c runtime/nvn/vulkan/rt_glass_keys.c runtime/nvn/vulkan/rt_glass.h
	@mkdir -p $(B)
	$(CC) -O1 -g -Wall $(OSFLAGS) -Iruntime -o $@ tests/test_rt_glass.c runtime/nvn/vulkan/rt_glass_keys.c

test-rt-glass: $(B)/test_rt_glass
	$(B)/test_rt_glass

.PHONY: test-rt-glass

# The teleport's search for Link's position: never a write to a place that stopped holding it
$(B)/test_teleport_search: tests/test_teleport_search.c runtime/control_tp.c runtime/control_mem.h runtime/control_cells.h
	@mkdir -p $(B)
	$(CC) -O1 -g -Wall -Wno-unused-function $(OSFLAGS) -Iruntime -I$(B)/inc -o $@ tests/test_teleport_search.c -lm

test-teleport-search: $(B)/test_teleport_search
	$(B)/test_teleport_search

.PHONY: test-teleport-search

# A model texture that found no room in the texture pool, loaded on the second try (#1762)
$(B)/test_texture_retry: tools/test_texture_retry.c runtime/texture_retry.c
	@mkdir -p $(B)
	$(CC) -O1 -g -Wall $(OSFLAGS) -Iruntime -o $@ tools/test_texture_retry.c

test-texture-retry: $(B)/test_texture_retry
	$(B)/test_texture_retry

.PHONY: test-texture-retry

# Per-action bindings (docs/ACTIONS.md): the answers to the game's hold / pressed queries, menus, shared keys, capture and
# savagewind.ini, then the patch the hook is written with (no game files)
$(B)/test_actions: tools/test_actions.c runtime/hle/bindings.c runtime/input_bind.h runtime/settings.h
	@mkdir -p $(B)
	$(CC) -O1 -DSDL_STATIC_LIB $(OSFLAGS) $(DEPINC) -Iruntime -o $@ tools/test_actions.c runtime/hle/bindings.c -lSDL3

test-actions: $(B)/test_actions
	$(B)/test_actions
	python3 tools/test_act_site.py

.PHONY: test-actions

# Continue after Game Over (runtime/game_over.c): when it presses and when it leaves the menu to the player
$(B)/test_game_over: tools/test_game_over.c runtime/game_over.c runtime/game_over.h
	@mkdir -p $(B)
	$(CC) -O1 $(OSFLAGS) $(DEPINC) -Iruntime -o $@ tools/test_game_over.c runtime/game_over.c

test-game-over: $(B)/test_game_over
	$(B)/test_game_over

.PHONY: test-game-over

# Minimum loading screen time (runtime/loading_hold.h): which loads wait, and for how long
$(B)/test_loading_hold: tools/test_loading_hold.c runtime/loading_hold.h
	@mkdir -p $(B)
	$(CC) -O1 $(OSFLAGS) $(DEPINC) -Iruntime -o $@ tools/test_loading_hold.c

test-loading-hold: $(B)/test_loading_hold
	$(B)/test_loading_hold

.PHONY: test-loading-hold

# Up to 160 armors (runtime/more_armor.c): counting the armor in a save
$(B)/test_more_armor: tests/test_more_armor.c runtime/more_armor.c runtime/more_armor.h
	@mkdir -p $(B)
	$(CC) -O1 $(OSFLAGS) $(DEPINC) -Iruntime -o $@ tests/test_more_armor.c runtime/more_armor.c -lz

test-more-armor: $(B)/test_more_armor
	$(B)/test_more_armor

# More than 100 pieces of armor (runtime/pouch_room.h): what is kept back in the pouch
$(B)/test_pouch_room: tools/test_pouch_room.c runtime/pouch_room.h
	@mkdir -p $(B)
	$(CC) -O1 $(OSFLAGS) $(DEPINC) -Iruntime -o $@ tools/test_pouch_room.c

test-pouch-room: $(B)/test_pouch_room
	$(B)/test_pouch_room

.PHONY: test-more-armor test-pouch-room

# the Accessibility assists' arithmetic (runtime/assists.c): wear, damage, stamina drain
$(B)/test_assists: tools/test_assists.c runtime/assists.c runtime/settings.h
	@mkdir -p $(B)
	$(CC) -O1 $(OSFLAGS) $(DEPINC) -Iruntime -o $@ tools/test_assists.c runtime/assists.c -lm

test-assists: $(B)/test_assists
	$(B)/test_assists

.PHONY: test-assists

$(B)/test_game_opts: tools/test_game_opts.c runtime/game_flags.c $(RT_HDRS)
	@mkdir -p $(B)
	$(CC) -O1 $(OSFLAGS) $(DEPINC) -Iruntime -o $@ $<

test-game-opts: $(B)/test_game_opts
	@mkdir -p $(B)/test-game-opts/save_0
	$(B)/test_game_opts

.PHONY: test-game-opts

$(B)/test_pc_controls: tests/test_pc_controls.c runtime/hle/input.c runtime/hle/bindings.c runtime/map_strip.c runtime/map_strip.h runtime/settings.h
	@mkdir -p $(dir $@)
	$(CC) -O2 -ffunction-sections -fdata-sections -DSDL_STATIC_LIB $(OSFLAGS) $(DEPINC) -Iruntime -isystem third_party -o $@ $< -fuse-ld=lld -Wl,--gc-sections $(if $(filter windows,$(PLATFORM)),-Wl$(comma)--exclude-all-symbols) -lSDL3 -lm

$(B)/test_pc_settings: tests/test_pc_settings.c runtime/settings.c runtime/settings.h runtime/hle/bindings.c runtime/light_colour.c
	@mkdir -p $(dir $@)
	$(CC) -O1 -DSDL_STATIC_LIB $(OSFLAGS) $(DEPINC) -Iruntime -o $@ $< -lSDL3 -lm

# Discord Rich Presence's place names, read from the player's own game files (make test-game-place ROMFS=...)
$(B)/test_game_place: tests/test_game_place.c runtime/game_place.c runtime/game_place.h runtime/services/formats.c                       runtime/services/archive.c $(RT_HDRS)
	@mkdir -p $(dir $@)
	$(CC) -O1 -Iruntime -o $@ $(filter %.c,$^)

test-game-place: $(B)/test_game_place
	@test -n "$(ROMFS)" || { echo 'Set ROMFS to your own extracted game RomFS directory.'; exit 2; }
	$(B)/test_game_place "$(ROMFS)"

.PHONY: test-game-place

# Runtime actor parameter patches, on files made up by the test
$(B)/test_actor_patch: tests/test_actor_patch.c runtime/services/actor_patch.c runtime/services/archive.c $(RT_HDRS)
	@mkdir -p $(dir $@)
	$(CC) -O1 -Iruntime -o $@ $(filter %.c,$^) -lz

test-actor-patch: $(B)/test_actor_patch
	$(B)/test_actor_patch

.PHONY: test-actor-patch

# What the item get is told for one of an item (armour in its own colours), on a list of actors made up by the test
$(B)/test_item_value: tests/test_item_value.c runtime/services/formats.c runtime/item_value.h $(RT_HDRS)
	@mkdir -p $(dir $@)
	$(CC) -O1 -Iruntime -o $@ $(filter %.c,$^)

test-item-value: $(B)/test_item_value
	$(B)/test_item_value

.PHONY: test-item-value

# Cheats > Collectible hints on the map: the table built from the player's own game files, the same as
# tools/gen_collectibles.py builds it. The player supplies RomFS locally; nothing of it is distributed.
$(B)/test_collectibles_table: tests/test_collectibles_table.c runtime/collectibles_table.c runtime/collectibles_table.h \
                              runtime/services/formats.c runtime/services/archive.c $(RT_HDRS)
	@mkdir -p $(dir $@)
	$(CC) -O1 -Iruntime -o $@ $(filter %.c,$^)

test-collectibles: $(B)/test_collectibles_table
	@test -n "$(ROMFS)" || { echo 'Set ROMFS to your own extracted game RomFS directory.'; exit 2; }
	$(B)/test_collectibles_table "$(ROMFS)" > $(B)/collectibles_c.txt
	$(firstword $(PY) python3) tools/gen_collectibles.py "$(ROMFS)" $(B)/collectibles_c.txt

.PHONY: test-collectibles

$(B)/test_discord_rpc: tests/test_discord_rpc.c runtime/discord_rpc.c runtime/discord_rpc.h
	@mkdir -p $(dir $@)
	$(CC) -O1 -Iruntime -o $@ $< -pthread

$(B)/test_wrapper_cmd: tests/test_wrapper_cmd.c runtime/wrapper_cmd.c runtime/wrapper_cmd.h
	@mkdir -p $(dir $@)
	$(CC) -O1 -Iruntime -o $@ tests/test_wrapper_cmd.c runtime/wrapper_cmd.c

$(B)/test_options_pointer: tests/test_options_pointer.c runtime/pc_cursor.c runtime/services/formats.c runtime/map_strip.c runtime/map_strip.h runtime/pc_cursor.h runtime/pc_cursor_math.h runtime/nvn/hud_scale.h
	@mkdir -p $(dir $@)
	$(CC) -O2 -ffunction-sections -fdata-sections -DSDL_STATIC_LIB $(OSFLAGS) $(DEPINC) -Iruntime -isystem third_party -o $@ $< -fuse-ld=lld -Wl,--gc-sections $(if $(filter windows,$(PLATFORM)),-Wl$(comma)--exclude-all-symbols) -lSDL3 -lm

test-pc-controls: $(B)/test_pc_controls $(B)/test_pc_settings $(B)/test_options_pointer
	$(B)/test_pc_controls
	$(B)/test_options_pointer
	@set -e; tmp=$$(mktemp); trap 'rm -f "$$tmp"' EXIT; \
	 printf 'settings_version = 3\npc_cursor = 1\nframe_rate = 40\n' > "$$tmp"; \
	 $(B)/test_pc_settings "$$tmp" 1 1 0 0; \
	 $(B)/test_pc_settings "$$tmp" 0 0 1 1; \
	 SAVAGEWIND_PC_CURSOR=0 $(B)/test_pc_settings "$$tmp" 0 1 2 2; \
	 printf 'settings_version = 9\ndisable_keyboard = 0\n' > "$$tmp"; \
	 $(B)/test_pc_settings "$$tmp" legacy 0 0 0; \
	 printf 'settings_version = 9\ndisable_keyboard = 1\n' > "$$tmp"; \
	 $(B)/test_pc_settings "$$tmp" legacy 3 0 0; \
	 $(B)/test_pc_settings "$$tmp" legacy 3 0 0

.PHONY: test-pc-controls

# Which model files, and which models of a file, get an item's or an enemy's outline
$(B)/test_actor_draws: tests/test_actor_draws.c runtime/nvn/vulkan/actor_draws.c runtime/nvn/vulkan/actor_draws.h
	@mkdir -p $(dir $@)
	$(CC) -O1 $(OSFLAGS) -Iruntime -I$(B)/inc -o $@ $<

test-actor-draws: $(B)/test_actor_draws
	$(B)/test_actor_draws

.PHONY: test-actor-draws

# The places and the letters of the HUD's four buttons, by the controller, the bindings and HUD button layout
$(B)/test_hud_button_layout: tests/test_hud_button_layout.c runtime/nvn/glyphs.c runtime/nvn/glyphs.h runtime/services/fs.c \
                             runtime/services/archive.c runtime/hle/bindings.c runtime/settings.c runtime/mods.c runtime/settings.h
	@mkdir -p $(dir $@)
	$(CC) -O1 -ffunction-sections -fdata-sections -DSDL_STATIC_LIB $(OSFLAGS) $(DEPINC) -Iruntime -I$(B)/inc -isystem third_party -o $@ $< -fuse-ld=lld -Wl,--gc-sections $(if $(filter windows,$(PLATFORM)),-Wl$(comma)--exclude-all-symbols) -lSDL3 -lm

test-hud-button-layout: $(B)/test_hud_button_layout
	$(B)/test_hud_button_layout

.PHONY: test-hud-button-layout

$(B)/test_output_scale: tests/test_output_scale.c runtime/nvn/output_scale.c $(RT_HDRS)
	@mkdir -p $(B)
	$(CC) -O1 -ffunction-sections -fdata-sections $(OSFLAGS) $(DEPINC) -Iruntime -o $@ $< -fuse-ld=lld -Wl,--gc-sections -lpthread -lm

test-output-scale: $(B)/test_output_scale
	$(B)/test_output_scale

.PHONY: test-output-scale

# The Dynamic mode's decisions from made-up frame times: a real gain, a slow stretch, a processor limit, noise
$(B)/test_dynamic_res: tests/test_dynamic_res.c runtime/nvn/dynamic_res.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -Iruntime -o $@ $< -lm

test-dynamic-res: $(B)/test_dynamic_res
	$(B)/test_dynamic_res

.PHONY: test-dynamic-res

$(B)/test_benchmark: tests/test_benchmark.c runtime/benchmark.c runtime/benchmark.h
	@mkdir -p $(B)
	$(CC) -O1 $(OSFLAGS) -Iruntime -o $@ $< -lm

test-benchmark: $(B)/test_benchmark
	$(B)/test_benchmark

.PHONY: test-benchmark

$(B)/test_window_size: tests/test_window_size.c runtime/window_size.c $(RT_HDRS)
	@mkdir -p $(B)
	$(CC) -O1 -DSDL_STATIC_LIB $(OSFLAGS) $(DEPINC) -Iruntime -o $@ tests/test_window_size.c runtime/window_size.c -lSDL3 -lpthread -lm

test-window-size: $(B)/test_window_size
	$(B)/test_window_size

.PHONY: test-window-size

# (Back + Start opens the menu once per hold, runtime/ui/menu_chord.h)
$(B)/test_menu_chord: tests/test_menu_chord.c runtime/ui/menu_chord.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall $(OSFLAGS) -o $@ tests/test_menu_chord.c

test-menu-chord: $(B)/test_menu_chord
	$(B)/test_menu_chord

.PHONY: test-menu-chord

# (A controller that connects but can't be opened, runtime/hle/pad_retry.h)
$(B)/test_pad_retry: tests/test_pad_retry.c runtime/hle/pad_retry.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall $(OSFLAGS) -o $@ tests/test_pad_retry.c

test-pad-retry: $(B)/test_pad_retry
	$(B)/test_pad_retry

.PHONY: test-pad-retry

# (The signs the game's Options font lacks, runtime/ui/caption_font.h)
$(B)/test_caption_font: tests/test_caption_font.cpp runtime/ui/caption_font.h
	@mkdir -p $(B)
	$(CXX) -std=c++17 -O1 -Wall $(OSFLAGS) -o $@ tests/test_caption_font.cpp

test-caption-font: $(B)/test_caption_font
	$(B)/test_caption_font

.PHONY: test-caption-font

# (Show Equipment Durability and its button, runtime/durability_view.h)
$(B)/test_durability_view: tests/test_durability_view.c runtime/durability_view.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall $(OSFLAGS) -o $@ tests/test_durability_view.c

test-durability-view: $(B)/test_durability_view
	$(B)/test_durability_view

.PHONY: test-durability-view

$(B)/test_sheikah_cursor: tests/test_sheikah_cursor.c runtime/sheikah_cursor.c runtime/sheikah_cursor.h $(RT_HDRS)
	@mkdir -p $(B)
	$(CC) -O1 -DSDL_STATIC_LIB $(OSFLAGS) $(DEPINC) -Iruntime -o $@ tests/test_sheikah_cursor.c runtime/sheikah_cursor.c -lSDL3 -lpthread -lm

test-sheikah-cursor: $(B)/test_sheikah_cursor
	$(B)/test_sheikah_cursor

.PHONY: test-sheikah-cursor

$(B)/test_vibration: tools/test_vibration.c runtime/hle/vibration.c runtime/vibration.h runtime/settings.h runtime/services/hid_set.c
	@mkdir -p $(B)
	$(CC) -O1 -DSDL_STATIC_LIB $(OSFLAGS) $(DEPINC) -Iruntime -o $@ tools/test_vibration.c -lpthread -lm

test-vibration: $(B)/test_vibration
	$(B)/test_vibration

.PHONY: test-vibration

$(B)/test_dualsense_speaker: tools/test_dualsense_speaker.c runtime/hle/dualsense_speaker.c runtime/dualsense_speaker.h runtime/vibration.h runtime/settings.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -DSDL_STATIC_LIB $(OSFLAGS) $(DEPINC) -Iruntime -o $@ tools/test_dualsense_speaker.c -lpthread -lm

test-dualsense-speaker: $(B)/test_dualsense_speaker
	$(B)/test_dualsense_speaker

.PHONY: test-dualsense-speaker

$(B)/test_dualsense_device: tests/test_dualsense_device.c runtime/hle/dualsense_device.c runtime/hle/dualsense_haptics.c runtime/dualsense_cinema.h runtime/dualsense_device.h runtime/dualsense_speaker.h runtime/vibration.h runtime/settings.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -DSDL_STATIC_LIB $(OSFLAGS) $(DEPINC) -Iruntime -o $@ tests/test_dualsense_device.c -lpthread -lm

test-dualsense-device: $(B)/test_dualsense_device
	$(B)/test_dualsense_device

.PHONY: test-dualsense-device

$(B)/test_dualsense_haptics: tools/test_dualsense_haptics.c runtime/hle/dualsense_haptics.c runtime/dualsense_cinema.h runtime/dualsense_device.h runtime/dualsense_speaker.h runtime/vibration.h runtime/settings.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -Wno-unused-function -DSDL_STATIC_LIB $(OSFLAGS) $(DEPINC) -Iruntime -o $@ tools/test_dualsense_haptics.c -lpthread -lm

test-dualsense-haptics: $(B)/test_dualsense_haptics
	$(B)/test_dualsense_haptics

.PHONY: test-dualsense-haptics

$(B)/test_dualsense_cinema: tools/test_dualsense_cinema.c runtime/hle/dualsense_cinema.c runtime/dualsense_cinema.h runtime/framepace.h runtime/settings.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -Wno-unused-function -Iruntime -o $@ tools/test_dualsense_cinema.c -lpthread -lm

test-dualsense-cinema: $(B)/test_dualsense_cinema
	$(B)/test_dualsense_cinema

.PHONY: test-dualsense-cinema

$(B)/test_prof: tools/test_prof.c runtime/prof.c runtime/prof_sampler.c runtime/prof.h runtime/rt.h
	@mkdir -p $(B)
	$(CC) -O2 -std=gnu11 -Wall -Wextra -Werror $(OSFLAGS) $(if $(filter windows,$(PLATFORM)),-fms-extensions) -Iruntime -o $@ tools/test_prof.c runtime/prof.c runtime/prof_sampler.c -lpthread

# (POSIX only: mkdtemp, nanosleep)
$(B)/test_prof_lifecycle: tools/test_prof_lifecycle.c runtime/prof.c runtime/prof_sampler.c runtime/prof.h runtime/rt.h
	@mkdir -p $(B)
	$(CC) -O2 -std=gnu11 -Wall -Wextra -Werror $(OSFLAGS) -Iruntime -o $@ tools/test_prof_lifecycle.c runtime/prof.c runtime/prof_sampler.c -lpthread

ifeq ($(PLATFORM),windows)
test-prof: $(B)/test_prof
	$(B)/test_prof
	python3 -m unittest tools.test_swprof
else
test-prof: $(B)/test_prof $(B)/test_prof_lifecycle
	$(B)/test_prof
	python3 -m unittest tools.test_swprof
	SWPROF_TEST_BIN=$(B)/test_prof_lifecycle python3 -m unittest tools.test_prof_lifecycle
endif

.PHONY: test-prof

test-fault-detector:
	python3 -m unittest tools.test_fault_detector

.PHONY: test-fault-detector

# The mouse camera's motion handed out evenly over the frames (runtime/mouse_pace.h)
$(B)/test_mouse_pace: tools/test_mouse_pace.c runtime/mouse_pace.h
	@mkdir -p $(B)
	$(CC) -O1 -g -Wall $(OSFLAGS) -Iruntime -o $@ tools/test_mouse_pace.c -lm

test-mouse-pace: $(B)/test_mouse_pace
	$(B)/test_mouse_pace

.PHONY: test-mouse-pace

# The input test includes input.c; discard its unused HLE functions and their runtime dependencies.
$(B)/test_input_focus: tools/test_input_focus.c tools/test_pointer_disabled.h runtime/hle/input.c $(RT_HDRS)
	@mkdir -p $(B)
	$(CC) -O1 -ffunction-sections -fdata-sections $(OSFLAGS) $(DEPINC) -Iruntime -o $@ tools/test_input_focus.c \
	    $(if $(filter macos,$(PLATFORM)),-Wl$(comma)-dead_strip,-Wl$(comma)--gc-sections) \
	    $(if $(filter macos,$(PLATFORM)),-L$(SDL)/lib,$(if $(DEPS),-L$(DEPS)/lib)) -lSDL3 -lm

test-input-focus: $(B)/test_input_focus
	$(B)/test_input_focus

.PHONY: test-input-focus

# The virtual gyro at a shrine apparatus (docs/VIRTUAL_GYRO.md): the gyro keys through input.c and the bindings, the
# two Controls switches saved and loaded, the turns (motion.c), the apparatus heartbeat, the drag (no game files)
TEST_LD := $(if $(filter macos,$(PLATFORM)),-Wl$(comma)-dead_strip,-Wl$(comma)--gc-sections) \
           $(if $(filter macos,$(PLATFORM)),-L$(SDL)/lib,$(if $(DEPS),-L$(DEPS)/lib))
$(B)/test_gyro_bindings: tools/test_gyro_bindings.c tools/test_pointer_disabled.h runtime/hle/input.c runtime/hle/bindings.c $(RT_HDRS)
	@mkdir -p $(B)
	$(CC) -O1 -ffunction-sections -fdata-sections $(OSFLAGS) $(DEPINC) -Iruntime -o $@ tools/test_gyro_bindings.c \
	    runtime/hle/bindings.c $(TEST_LD) -lSDL3 -lm

$(B)/test_gyro_settings: tools/test_gyro_settings.c runtime/settings.c runtime/hle/bindings.c runtime/light_colour.c $(RT_HDRS)
	@mkdir -p $(B)
	$(CC) -O1 -ffunction-sections -fdata-sections $(OSFLAGS) $(DEPINC) -Iruntime -o $@ tools/test_gyro_settings.c \
	    $(TEST_LD) -lSDL3 -lm

$(B)/test_motion_keyboard: tools/test_motion_keyboard.c runtime/hle/motion.c runtime/dsu.c $(RT_HDRS)
	@mkdir -p $(B)
	$(CC) -O1 -ffunction-sections -fdata-sections $(OSFLAGS) $(DEPINC) -Iruntime -o $@ tools/test_motion_keyboard.c \
	    runtime/dsu.c $(TEST_LD) -lSDL3 -lm $(if $(filter windows,$(PLATFORM)),-lws2_32)

$(B)/test_motion_sensors: tools/test_motion_sensors.c runtime/hle/motion.c runtime/dsu.c runtime/deck_imu.c $(RT_HDRS)
	@mkdir -p $(B)
	$(CC) -O1 -ffunction-sections -fdata-sections $(OSFLAGS) $(DEPINC) -Iruntime -o $@ tools/test_motion_sensors.c \
	    runtime/dsu.c runtime/deck_imu.c $(TEST_LD) -lSDL3 -lm $(if $(filter windows,$(PLATFORM)),-lws2_32)

$(B)/test_gyro_activation: tools/test_gyro_activation.c runtime/pc_gyro_scene.c $(RT_HDRS)
	@mkdir -p $(B)
	$(CC) -O1 -ffunction-sections -fdata-sections $(OSFLAGS) $(DEPINC) -Iruntime -o $@ tools/test_gyro_activation.c \
	    $(TEST_LD) -lm

$(B)/test_gyro_drag: tools/test_gyro_drag.cpp runtime/ui/gyro_drag.h $(B)/imgui/imgui.o $(B)/imgui/imgui_draw.o \
                     $(B)/imgui/imgui_tables.o $(B)/imgui/imgui_widgets.o
	@mkdir -p $(B)
	$(CXX) -O1 -std=c++17 $(OSFLAGS) -I$(IMGUI) -Iruntime -o $@ tools/test_gyro_drag.cpp $(filter %.o,$^)

test-gyro: $(B)/test_gyro_bindings $(B)/test_gyro_settings $(B)/test_motion_keyboard $(B)/test_motion_sensors \
           $(B)/test_gyro_activation $(B)/test_gyro_drag test-bind-capture
	$(B)/test_gyro_bindings
	@set -e; tmp=$$(mktemp); trap 'rm -f "$$tmp"' EXIT; \
	 printf 'settings_version = 3\npc_gyro = 0\ngyro_scene = 1\n' > "$$tmp"; \
	 $(B)/test_gyro_settings "$$tmp" 0 1; \
	 $(B)/test_gyro_settings "$$tmp" 1 0 saved; \
	 SAVAGEWIND_PC_GYRO=1 SAVAGEWIND_GYRO_SCENE=0 $(B)/test_gyro_settings "$$tmp" 1 0
	$(B)/test_motion_keyboard
	$(B)/test_motion_sensors
	$(B)/test_gyro_activation
	$(B)/test_gyro_drag
	python3 tools/test_gyro_site.py

.PHONY: test-gyro

$(B)/test_swkbd: tools/test_swkbd.c runtime/hle/swkbd.c $(RT_HDRS)
	@mkdir -p $(B)
	$(CC) -O1 -std=gnu11 -Wall -Wextra -Werror $(OSFLAGS) -Iruntime -o $@ tools/test_swkbd.c

test-swkbd: $(B)/test_swkbd
	$(B)/test_swkbd

.PHONY: test-swkbd

# The Wii U / Cemu save importer against tools/botw_save_convert.py: both convert synthetic saves and every output file
# is compared (no game files needed). With your own: python3 tools/test_save_convert.py --src <profile> --bootup <pack>
$(B)/test_save_convert: tools/test_save_convert.c runtime/services/save_convert.c runtime/services/save_convert.h runtime/services/archive.c runtime/services/archive.h runtime/update_crypto.c runtime/update_crypto.h runtime/services/formats.c runtime/services/msbt.h runtime/gamefs.c runtime/gamefs.h
	@mkdir -p $(B)
	$(CC) -O1 -std=gnu11 -D_FILE_OFFSET_BITS=64 -Iruntime -o $@ tools/test_save_convert.c runtime/services/archive.c runtime/update_crypto.c runtime/services/formats.c runtime/gamefs.c $(TEST_OS) -lpthread

test-save-convert: $(B)/test_save_convert
	python3 tools/test_save_convert.py --exe $(B)/test_save_convert

.PHONY: test-save-convert

# Save profiles (runtime/services/save_profiles.c): names, create / copy / rename / delete, the active profile and the
# legacy `save` folder, on tiny fake folders in a temporary directory (no game files, no real saves)
$(B)/test_save_profiles: tools/test_save_profiles.c runtime/services/save_profiles.c runtime/services/save_profiles.h runtime/services/save_convert.c runtime/services/save_convert.h runtime/services/archive.c runtime/services/archive.h runtime/update_crypto.c runtime/update_crypto.h runtime/services/formats.c runtime/services/msbt.h runtime/gamefs.c runtime/gamefs.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -std=gnu11 -D_FILE_OFFSET_BITS=64 -Iruntime -o $@ tools/test_save_profiles.c runtime/services/save_profiles.c runtime/services/save_convert.c runtime/services/archive.c runtime/update_crypto.c runtime/services/formats.c runtime/gamefs.c $(TEST_OS) -lpthread

test-save-profiles: $(B)/test_save_profiles
	$(B)/test_save_profiles

.PHONY: test-save-profiles

$(B)/test_mods: tools/test_mods.c runtime/mods.c runtime/mods.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -std=gnu11 -D_FILE_OFFSET_BITS=64 -Iruntime -o $@ tools/test_mods.c runtime/mods.c

test-mods: $(B)/test_mods
	$(B)/test_mods

.PHONY: test-mods

$(B)/test_arabic: tests/test_arabic.cpp runtime/arabic.cpp runtime/arabic.h runtime/arabic_tables.inc $(RT_HDRS)
	@mkdir -p $(B)
	$(CXX) -O2 -std=c++17 -DSW_RUNTIME -fno-strict-aliasing -Iruntime -o $@ $<

$(B)/test_arabic_language: tests/test_arabic_language.c runtime/language.c $(RT_HDRS)
	@mkdir -p $(B)
	$(CC) -O1 $(OSFLAGS) $(DEPINC) -Iruntime -o $@ $<

test-arabic: $(B)/test_arabic $(B)/test_arabic_language
	$(B)/test_arabic
	$(B)/test_arabic_language

.PHONY: test-arabic

# Pinyin for the search fields (runtime/pinyin.c): the readings of a few ordinary Chinese names, and what a search
# typed on a controller's ASCII on-screen keyboard finds with them
$(B)/test_pinyin: tools/test_pinyin.c runtime/pinyin.c runtime/pinyin.h runtime/pinyin_data.inc
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -std=gnu11 -Iruntime -o $@ tools/test_pinyin.c runtime/pinyin.c

test-pinyin: $(B)/test_pinyin
	$(B)/test_pinyin
	$(firstword $(PY) python3) tools/test_pinyin_table.py

.PHONY: test-pinyin

$(B)/test_game_file_size: tools/test_game_file_size.c runtime/game_file_size.c runtime/game_file_size.h runtime/game_files.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall $(OSFLAGS) -Iruntime -o $@ tools/test_game_file_size.c runtime/game_file_size.c

$(B)/test_game_cpu: tools/test_game_cpu.c runtime/game_cpu.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -std=gnu11 -Iruntime -o $@ tools/test_game_cpu.c

test-game-cpu: $(B)/test_game_cpu
	$(B)/test_game_cpu

.PHONY: test-game-cpu

test-game-file-size: $(B)/test_game_file_size
	$(B)/test_game_file_size

$(B)/test_file_size_cache: tools/test_file_size_cache.cpp runtime/ui/file_size_cache.mm runtime/ui/file_size_cache.h runtime/game_file_size.h
	@mkdir -p $(B)
	$(CXX) -O1 -Wall -std=c++17 $(OSFLAGS) -Iruntime -o $@ tools/test_file_size_cache.cpp -lpthread

test-file-size-cache: $(B)/test_file_size_cache
	$(B)/test_file_size_cache

$(B)/test_dlc_check: tools/test_dlc_check.c runtime/dlc_check.c runtime/dlc_check.h runtime/romfs_build.c runtime/romfs_build.h runtime/gamefs.c runtime/gamefs.h
	@mkdir -p $(B)
	$(CC) -O1 -std=gnu11 -Wall -Wextra -Werror $(OSFLAGS) -Iruntime -o $@ tools/test_dlc_check.c runtime/dlc_check.c runtime/romfs_build.c runtime/gamefs.c $(TEST_OS) -lpthread

test-dlc-check: $(B)/test_dlc_check
	$(B)/test_dlc_check

# runtime/game_file_check.c: the built-in table of the game files' sizes and CRC-32s, and the check's verdicts
.PHONY: test-game-file-check
$(B)/test_game_file_check: tools/test_game_file_check.c runtime/game_file_check.c runtime/game_file_check.h runtime/gamefs.c runtime/gamefs.h $(B)/inc/game_files_1.9.0.inc $(B)/inc/game_names_1.9.0.inc
	@mkdir -p $(dir $@)
	$(CC) -O1 -std=gnu11 -Wall -Wextra -Werror $(OSFLAGS) -Iruntime -I$(B)/inc -o $@ tools/test_game_file_check.c runtime/game_file_check.c runtime/gamefs.c $(TEST_OS) -lz -lpthread
test-game-file-check: $(B)/test_game_file_check
	cd $(B) && ./test_game_file_check

# runtime/copy_update.c: the game files set up before, brought up to date in place (small made-up folders)
.PHONY: test-copy-update
$(B)/test_copy_update: tools/test_copy_update.c runtime/copy_update.c runtime/copy_update.h runtime/romfs_build.c runtime/romfs_build.h runtime/gamefs.c runtime/gamefs.h
	@mkdir -p $(dir $@)
	$(CC) -O1 -std=gnu11 -Wall -Wextra -Werror $(OSFLAGS) -Iruntime -o $@ tools/test_copy_update.c runtime/copy_update.c runtime/romfs_build.c runtime/gamefs.c $(TEST_OS) -lpthread
test-copy-update: $(B)/test_copy_update
	$(B)/test_copy_update

# runtime/gamefs.c: the game's files on the disk, or in a pack mounted over them (made by the test: no game files)
.PHONY: test-gamefs
$(B)/test_gamefs: tools/test_gamefs.c runtime/gamefs.c runtime/gamefs.h runtime/romfs_build.c runtime/romfs_build.h
	@mkdir -p $(dir $@)
	$(CC) -O1 -std=gnu11 -Wall -Wextra -Werror $(OSFLAGS) -Iruntime -o $@ tools/test_gamefs.c runtime/gamefs.c $(TEST_OS) runtime/romfs_build.c -lpthread
test-gamefs: $(B)/test_gamefs
	cd $(B) && ./test_gamefs

# runtime/services/voice_cache.c: the voice banks kept for the next start, damaged files too (no game files)
.PHONY: test-voice-cache
$(B)/test_voice_cache: tools/test_voice_cache.c runtime/services/voice_cache.c runtime/services/voice_cache.h runtime/gamefs.c runtime/gamefs.h
	@mkdir -p $(dir $@)
	$(CC) -O1 -std=gnu11 -Wall -Wextra -Werror $(OSFLAGS) -Iruntime -o $@ tools/test_voice_cache.c runtime/services/voice_cache.c runtime/gamefs.c $(TEST_OS) -lpthread -lz
test-voice-cache: $(B)/test_voice_cache
	cd $(B) && ./test_voice_cache

# runtime/nup.c: the NUP reader on containers made by the test, broken ones too (no game files)
.PHONY: test-nup
$(B)/test_nup: tools/test_nup.c runtime/nup.c runtime/nup.h runtime/zstd_lib.c runtime/game_file_check.c runtime/gamefs.c runtime/update_crypto.c $(B)/inc/game_files_1.9.0.inc $(B)/inc/game_names_1.9.0.inc
	@mkdir -p $(dir $@)
	$(CC) -O2 -std=gnu11 -Wall $(OSFLAGS) $(NUP_TEST_FLAGS) -Iruntime -I$(B)/inc -isystem third_party -o $@ tools/test_nup.c runtime/zstd_lib.c runtime/game_file_check.c runtime/gamefs.c $(TEST_OS) runtime/update_crypto.c -lz -lpthread
test-nup: $(B)/test_nup
	cd $(B) && ./test_nup

# runtime/nup_write.c, nup_convert.c: a folder to a NUP file and back, stopped, cut off and broken on the way, on a small game
# made by the test (no game files)
.PHONY: test-nup-convert
$(B)/test_nup_convert: tools/test_nup_convert.c runtime/nup_convert.c runtime/nup_convert.h runtime/nup_write.c runtime/nup_write.h runtime/nup_mount.c runtime/nup.c runtime/nup.h runtime/game_files.h runtime/zstd_lib.c runtime/gamefs.c runtime/update_crypto.c
	@mkdir -p $(dir $@)
	$(CC) -O2 -std=gnu11 -Wall $(OSFLAGS) $(NUP_TEST_FLAGS) -Iruntime -isystem third_party -o $@ tools/test_nup_convert.c runtime/nup.c runtime/nup_mount.c runtime/zstd_lib.c runtime/gamefs.c $(TEST_OS) runtime/update_crypto.c -lz -lpthread
test-nup-convert: $(B)/test_nup_convert
	cd $(B) && ./test_nup_convert

# runtime/paths.c: the game files' folder in a place the player chose (made, marked, deleted from)
.PHONY: test-game-dir
$(B)/test_game_dir: tools/test_game_dir.c runtime/paths.c runtime/paths.h runtime/game_files.h runtime/gamelib.h
	@mkdir -p $(dir $@)
	$(CC) -O1 -std=gnu11 -Wall -ffunction-sections -fdata-sections -DSDL_STATIC_LIB $(OSFLAGS) $(DEPINC) -Iruntime -o $@ tools/test_game_dir.c -fuse-ld=lld -Wl,--gc-sections $(if $(filter windows,$(PLATFORM)),-Wl$(comma)--exclude-all-symbols) -lSDL3
test-game-dir: $(B)/test_game_dir
	cd $(B) && ./test_game_dir

.PHONY: test-game-file-size test-file-size-cache test-dlc-check

# the command layer of the control endpoint (who may run what, the queue, the text)
$(B)/test_control: tools/test_control.c runtime/control.c runtime/control.h
	@mkdir -p $(B)
	$(CC) -O1 -g -Wall $(OSFLAGS) -Iruntime -o $@ tools/test_control.c runtime/control.c -lpthread -lm \
	    $(if $(filter windows,$(PLATFORM)),-lws2_32)

test-control: $(B)/test_control
	env -u SAVAGEWIND_CONTROL -u SAVAGEWIND_DEV $(B)/test_control
	env -u SAVAGEWIND_CONTROL SAVAGEWIND_DEV=1 $(B)/test_control dev
	env -u SAVAGEWIND_CONTROL -u SAVAGEWIND_DEV SAVAGEWIND_COMPANION=47977 $(B)/test_control companion
	$(firstword $(PY) python3) tools/test_setting_names.py $(CC)

.PHONY: test-control

# the named places behind goto (shrine 5, korok H23, stable wetland ...)
$(B)/test_places: tools/test_places.c runtime/control_places.c runtime/control_places.h runtime/control_places_data.inc
	@mkdir -p $(B)
	$(CC) -O1 -g -Wall $(OSFLAGS) -Iruntime -o $@ tools/test_places.c runtime/control_places.c

test-places: $(B)/test_places
	$(B)/test_places

.PHONY: test-places

# the in-game console's lines, history and completion
$(B)/test_console_core: tools/test_console_core.c runtime/console_core.c runtime/console_core.h
	@mkdir -p $(B)
	$(CC) -O1 -g -Wall $(OSFLAGS) -Iruntime -o $@ tools/test_console_core.c runtime/console_core.c

test-console: $(B)/test_console_core
	$(B)/test_console_core

.PHONY: test-console

$(B)/test_hour: tools/test_hour.c runtime/services/test_warp.c runtime/game_sites.h
	@mkdir -p $(B)
	$(CC) -O1 -g -Wall -Wno-unused-function $(OSFLAGS) -Iruntime -o $@ tools/test_hour.c -lm

test-hour: $(B)/test_hour
	env -u SAVAGEWIND_TEST_TIME $(B)/test_hour
	env SAVAGEWIND_TEST_TIME=18 $(B)/test_hour env

.PHONY: test-hour

# Tests that keep a few functions of a large runtime file and let --gc-sections drop the rest. ELF lld reports an
# undefined symbol only when live code uses it; COFF lld (Windows) reports them before discarding sections, so there
# the link allows them.
GC_TEST_UNDEF := $(if $(filter windows,$(PLATFORM)),-Wl$(comma)-Xlink=-force:unresolved)

ifneq ($(PLATFORM),macos)
$(B)/test_service_events: tests/test_service_events.c runtime/kernel.c runtime/services/am.c $(RT_HDRS)
	@mkdir -p $(dir $@)
	$(CC) -O2 -ffunction-sections -fdata-sections $(OSFLAGS) $(DEPINC) -Iruntime -o $@ $< -fuse-ld=lld -Wl,--gc-sections \
	    $(if $(filter windows,$(PLATFORM)),-Wl$(comma)--exclude-all-symbols) $(GC_TEST_UNDEF) -lpthread

test-service-events: $(B)/test_service_events
	$(B)/test_service_events

.PHONY: test-service-events

# Before the first frame the main loop's polls let the thread that loads the game have their core (#1991).
$(B)/test_poll_core: tests/test_poll_core.c runtime/kernel.c runtime/ksync.c $(RT_HDRS)
	@mkdir -p $(dir $@)
	$(CC) -O2 -ffunction-sections -fdata-sections $(OSFLAGS) $(DEPINC) -Iruntime -o $@ $< runtime/ksync.c -fuse-ld=lld -Wl,--gc-sections \
	    $(if $(filter windows,$(PLATFORM)),-Wl$(comma)--exclude-all-symbols) $(GC_TEST_UNDEF) -lpthread

test-poll-core: $(B)/test_poll_core
	$(B)/test_poll_core

.PHONY: test-poll-core
endif

# The BC5 view format (NVN 0x4C, SAVAGEWIND_BC5_UNORM): vk_format is the only function the section GC keeps from
# textures.c, so no Vulkan device is needed. Run twice so both initial environment states cache the right format.
ifneq ($(PLATFORM),macos)
$(B)/test_textures_format: tests/test_textures_format.c runtime/nvn/vulkan/textures.c $(RT_HDRS)
	@mkdir -p $(dir $@)
	$(CC) -O2 -ffunction-sections -fdata-sections $(OSFLAGS) $(DEPINC) -Iruntime -Iruntime/nvn -isystem third_party -isystem third_party/stb \
	    -o $@ tests/test_textures_format.c runtime/nvn/vulkan/textures.c -fuse-ld=lld -Wl,--gc-sections \
	    $(if $(filter windows,$(PLATFORM)),-Wl$(comma)--exclude-all-symbols) $(GC_TEST_UNDEF) -lpthread -lm

test-textures: $(B)/test_textures_format
	env -u SAVAGEWIND_BC5_UNORM $(B)/test_textures_format
	env SAVAGEWIND_BC5_UNORM=1 $(B)/test_textures_format

bench-textures: $(B)/test_textures_format
	$(B)/test_textures_format --bench

.PHONY: test-textures bench-textures
endif

# Video > Colour's looks: the shader's passes on the CPU, against what Cemu's Clarity pack gives.
$(B)/test_looks: tests/test_looks.cpp tests/glsl.h tests/look_scene.h tests/look_numbers.inc runtime/looks.c runtime/looks.h runtime/nvn/vulkan/film_pass.h runtime/nvn/vulkan/look_passes.h runtime/nvn/vulkan/look_fog.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -Iruntime -c runtime/looks.c -o $(B)/test_looks_c.o
	$(CXX) -std=c++17 -O1 -Wall -Wextra -o $@ $< $(B)/test_looks_c.o -lm

test-looks: $(B)/test_looks
	$(B)/test_looks

.PHONY: test-looks

# Real Options routing + binding capture, using synthetic guest rows rather than game assets.
$(B)/two_button_bindings.o: runtime/hle/bindings.c runtime/input_bind.h
	@mkdir -p $(B)
	$(CC) -O1 -ffunction-sections -fdata-sections -DSDL_STATIC_LIB $(OSFLAGS) $(DEPINC) -Iruntime -c $< -o $@

$(B)/test_two_button_rows: tools/test_two_button_rows.cpp runtime/ui/game_options.mm runtime/ui/binding_row_layout.h $(B)/two_button_bindings.o
	$(CXX) -std=c++17 -O1 -ffunction-sections -fdata-sections -DSDL_STATIC_LIB $(OSFLAGS) $(DEPINC) -Iruntime -Ithird_party -o $@ $< $(B)/two_button_bindings.o -fuse-ld=lld -Wl,--gc-sections $(if $(filter windows,$(PLATFORM)),-Wl$(comma)--exclude-all-symbols) $(GC_TEST_UNDEF) -lSDL3 -lm

test-two-button-rows: $(B)/test_two_button_rows
	$(B)/test_two_button_rows
	python3 tools/test_two_button_sites.py

.PHONY: test-two-button-rows
# Guard shader-specific bloom scaling against unrelated scene, depth and UI targets.
$(B)/test_bloom_scale: tests/test_bloom_scale.c runtime/nvn/vulkan/bloom_scale.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -o $@ $<

test-bloom-scale: $(B)/test_bloom_scale
	$(B)/test_bloom_scale

.PHONY: test-bloom-scale

# The surroundings cube's fade (water's reflections) takes the console's time at any frame rate (#1765).
$(B)/test_cube_pace: tests/test_cube_pace.c runtime/nvn/vulkan/cube_pace.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -o $@ $<

test-cube-pace: $(B)/test_cube_pace
	$(B)/test_cube_pace

.PHONY: test-cube-pace

# The pipeline cache's gate (Intel, #1502): its copy never overlaps a pipeline being made
$(B)/test_cache_gate: tests/test_cache_gate.c runtime/nvn/vulkan/cache_gate.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -Iruntime -o $@ $< -lpthread

test-cache-gate: $(B)/test_cache_gate
	$(B)/test_cache_gate

.PHONY: test-cache-gate

# "Use less RAM" picked by Automatic: left out for a few starts after a lost device, never for good
$(B)/test_heap_marker: tests/test_heap_marker.c runtime/nvn/vulkan/heap_marker.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -Iruntime -o $@ $<

test-heap-marker: $(B)/test_heap_marker
	$(B)/test_heap_marker

.PHONY: test-heap-marker

# Automatic quality: the level a PC starts with, and the one correction after it has been measured
$(B)/test_auto_quality: tests/test_auto_quality.c runtime/auto_quality.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -Iruntime -o $@ $<

test-auto-quality: $(B)/test_auto_quality
	$(B)/test_auto_quality

.PHONY: test-auto-quality

# ... which settings a level changes, which stay the player's, and undo
$(B)/test_auto_quality_plan: tests/test_auto_quality_plan.c runtime/auto_quality_plan.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -Iruntime -o $@ $<

test-auto-quality-plan: $(B)/test_auto_quality_plan
	$(B)/test_auto_quality_plan

.PHONY: test-auto-quality-plan

# The film pass of the Clarity looks against the numbers of the effect it stands for
$(B)/test_film_pass: tests/test_film_pass.cpp runtime/nvn/vulkan/film_pass.h
	@mkdir -p $(B)
	$(CXX) -O1 -Wall -Wextra -Werror -Iruntime -o $@ $<

test-film-pass: $(B)/test_film_pass tests/data/film_pass.csv
	$(B)/test_film_pass tests/data/film_pass.csv

.PHONY: test-film-pass

# Which Intel graphics draw with feedback loops and which with copies (#1986)
$(B)/test_feedback_intel: tests/test_feedback_intel.c runtime/nvn/vulkan/feedback_intel.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -Iruntime -o $@ $<

test-feedback-intel: $(B)/test_feedback_intel
	$(B)/test_feedback_intel

.PHONY: test-feedback-intel

# Intel's legacy driver: passes without a depth target get a dummy one, and their pipelines its format (#1554)
$(B)/test_dummy_depth: tests/test_dummy_depth.c runtime/nvn/vulkan/dummy_depth.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -Iruntime -o $@ $<

test-dummy-depth: $(B)/test_dummy_depth
	$(B)/test_dummy_depth

.PHONY: test-dummy-depth

# A precompiled shaders' file NVIDIA's driver can't read is made again, once (#1803)
$(B)/test_pre_unread: tests/test_pre_unread.c runtime/nvn/vulkan/pre_unread.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -Iruntime -o $@ $<

test-pre-unread: $(B)/test_pre_unread
	$(B)/test_pre_unread

.PHONY: test-pre-unread

# Windows' graphics adapters matched to Vulkan's devices: a card no Vulkan driver offered is named in the log (#1806)
$(B)/test_gpu_adapters: tests/test_gpu_adapters.c runtime/gpu_select.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -Iruntime -o $@ $<

test-gpu-adapters: $(B)/test_gpu_adapters
	$(B)/test_gpu_adapters

.PHONY: test-gpu-adapters

# AMD's driver: the shaders setup leaves to the game, a depth-compare sample in a loop (#1766)
$(B)/test_loop_shadow: tests/test_loop_shadow.c runtime/nvn/maxwell/loop_shadow.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -Iruntime -o $@ $<

test-loop-shadow: $(B)/test_loop_shadow
	$(B)/test_loop_shadow

.PHONY: test-loop-shadow

# The pipelines a driver crashed in, left out of the pre-warm (#1766)
$(B)/test_pipe_left: tests/test_pipe_left.c runtime/nvn/vulkan/pipe_left.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -Iruntime -o $@ $<

test-pipe-left: $(B)/test_pipe_left
	$(B)/test_pipe_left

.PHONY: test-pipe-left

$(B)/test_thread_where: tests/test_thread_where.c runtime/sampler.c
	@mkdir -p $(B)
	$(CC) -O1 -g -Wall -Wno-unused-function $(OSFLAGS) -Iruntime -o $@ tests/test_thread_where.c -lpthread $(if $(filter Windows_NT,$(OS)),-lpsapi)
test-thread-where: $(B)/test_thread_where
	$(B)/test_thread_where
.PHONY: test-thread-where

# When the frame rate limit goes back from NVIDIA Reflex's sleep to our own wait (runtime/nvn/vulkan/reflex_hold.h, #1961)
$(B)/test_reflex_hold: tests/test_reflex_hold.c runtime/nvn/vulkan/reflex_hold.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -o $@ tests/test_reflex_hold.c
test-reflex-hold: $(B)/test_reflex_hold
	$(B)/test_reflex_hold
.PHONY: test-reflex-hold

# The translations and the SPIR-V in one file each (runtime/nvn/vulkan/cache_pack.c): reopened, damaged, cut short (#1502)
$(B)/test_cache_pack: tests/test_cache_pack.c runtime/nvn/vulkan/cache_pack.c runtime/nvn/vulkan/cache_pack.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -o $@ tests/test_cache_pack.c runtime/nvn/vulkan/cache_pack.c -lz -lpthread

test-cache-pack: $(B)/test_cache_pack
	$(B)/test_cache_pack $(B)/test_cache_pack.d

.PHONY: test-cache-pack

# Shader setup under thread pressure: real workers, synthetic archive, no GPU or game files.
ifneq ($(PLATFORM),macos)
$(B)/test_precompile_threads: tests/test_precompile_threads.c runtime/nvn/vulkan/precompile.c $(RT_HDRS)
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -Wno-unused-parameter $(OSFLAGS) $(DEPINC) -Iruntime -Iruntime/nvn -isystem third_party -o $@ $< $(if $(DEPS),-L$(DEPS)/lib) -lSDL3 -lz -lpthread -lm

test-precompile-threads: $(B)/test_precompile_threads
	$(B)/test_precompile_threads

.PHONY: test-precompile-threads
endif

# The readbacks of render targets the GPU overlap waits for: the water materials, not exposure in play (#1595).
$(B)/test_readback_wait: tests/test_readback_wait.c runtime/nvn/vulkan/readback_wait.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -o $@ $<

test-readback-wait: $(B)/test_readback_wait
	$(B)/test_readback_wait

.PHONY: test-readback-wait

# Texture rows by helper threads: the wait for them from two threads at once.
$(B)/test_tex_async: tests/test_tex_async.c runtime/nvn/vulkan/tex_async.c runtime/nvn/vulkan/tex_async.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror $(OSFLAGS) $(DEPINC) -Iruntime -o $@ $< -lpthread

test-tex-async: $(B)/test_tex_async
	$(B)/test_tex_async

.PHONY: test-tex-async

# Per-object motion vectors: a previous frame's draw whose fingerprint jumped is another object's (#1785).
$(B)/test_mvec_match: tests/test_mvec_match.c runtime/nvn/vulkan/mvec_match.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -o $@ $< -lm

test-mvec-match: $(B)/test_mvec_match
	$(B)/test_mvec_match

.PHONY: test-mvec-match

# Wind strength (runtime/wind.c): 100 % leaves the game's own bits, the rest scales the cloth's and the plants' wind.
$(B)/test_wind: tests/test_wind.c runtime/wind.c runtime/settings.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror $(OSFLAGS) $(DEPINC) -Iruntime -o $@ $< -lm

test-wind: $(B)/test_wind
	$(B)/test_wind

.PHONY: test-wind

# Draw distance (runtime/draw_distance.c): Original keeps the game's numbers, the levels above reach further (#1556).
$(B)/test_draw_distance: tests/test_draw_distance.c runtime/draw_distance.c runtime/game_sites.h runtime/settings.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror $(OSFLAGS) $(DEPINC) -Iruntime -o $@ $< -lm

test-draw-distance: $(B)/test_draw_distance
	$(B)/test_draw_distance

.PHONY: test-draw-distance

# The game's memory: its sizes with Off, On and Maximum, and which PC gets Maximum (runtime/game_memory.h, #1861).
$(B)/test_game_memory: tests/test_game_memory.c runtime/game_memory.h runtime/rt.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror $(OSFLAGS) $(DEPINC) -Iruntime -o $@ $< -lm

test-game-memory: $(B)/test_game_memory
	$(B)/test_game_memory

.PHONY: test-game-memory

# The registers put back after a call of the game's functions from the runtime (runtime/rt.h cpu_put_back, #1947).
$(B)/test_cpu_put_back: tests/test_cpu_put_back.c runtime/rt.h runtime/cpu.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror $(OSFLAGS) $(DEPINC) -Iruntime -o $@ $< -lm

test-cpu-put-back: $(B)/test_cpu_put_back
	$(B)/test_cpu_put_back

.PHONY: test-cpu-put-back

# Linux / Gamescope HDR10 session policy, WSI env classification, and swapchain format preference.
$(B)/test_hdr_session: tests/test_hdr_session.c runtime/nvn/vulkan/hdr_session.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror $(DEPINC) -o $@ $<

test-hdr-session: $(B)/test_hdr_session
	$(B)/test_hdr_session

.PHONY: test-hdr-session

# Both patched glide sites call one helper (runtime/hle/framepace.c): compile its exact source with the synthetic
# fixtures of tests/test_glide_both.c. Run once per option state: the helper caches the option on first call.
$(B)/glide_both_helper.c: runtime/hle/framepace.c
	@mkdir -p $(dir $@)
	@{ printf '#include <stdlib.h>\nint env_int(const char *, int);\nfloat g_frame_ratio;\n'; \
	   sed -n '/^float rt_glide_overspeed_dec(/,/^}/p' $<; } > $@

$(B)/test_glide_both: tests/test_glide_both.c $(B)/glide_both_helper.c
	@mkdir -p $(dir $@)
	$(CC) -O2 -ffp-contract=off -Wall -Wextra -Werror -o $@ $^ -lm

test-glide-both: $(B)/test_glide_both
	env -u SAVAGEWIND_GLIDE_DECAY $(B)/test_glide_both
	env SAVAGEWIND_GLIDE_DECAY=0 $(B)/test_glide_both
	env SAVAGEWIND_GLIDE_DECAY=1 $(B)/test_glide_both

.PHONY: test-glide-both

# Both fadd mirror glide sites call one helper (runtime/hle/framepace.c): compile its exact source with the synthetic
# fixtures of tests/test_glide_add.c. Run once per option state: the helper caches the option on first call.
$(B)/glide_add_helper.c: runtime/hle/framepace.c
	@mkdir -p $(dir $@)
	@{ printf '#include <stdlib.h>\nint env_int(const char *, int);\nfloat g_frame_ratio;\n'; \
	   sed -n '/^float rt_glide_overspeed_add(/,/^}/p' $<; } > $@

$(B)/test_glide_add: tests/test_glide_add.c $(B)/glide_add_helper.c
	@mkdir -p $(dir $@)
	$(CC) -O2 -ffp-contract=off -Wall -Wextra -Werror -o $@ $^ -lm

test-glide-add: $(B)/test_glide_add
	env -u SAVAGEWIND_GLIDE_DECAY $(B)/test_glide_add
	env SAVAGEWIND_GLIDE_DECAY=0 $(B)/test_glide_add
	env SAVAGEWIND_GLIDE_DECAY=1 $(B)/test_glide_add

.PHONY: test-glide-add

$(B)/test_audio_mix: tests/test_audio_mix.c runtime/audio_mix.h runtime/settings.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wextra -Werror -o $@ $< -lm

test-audio-mix: $(B)/test_audio_mix
	$(B)/test_audio_mix

.PHONY: test-audio-mix

# (the game's sound when its device refuses at first, runtime/audio_out.c: against stand-ins for SDL's audio)
$(B)/test_audio_out: tests/test_audio_out.c runtime/audio_out.c runtime/audio_out.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall $(OSFLAGS) $(DEPINC) -Iruntime -o $@ $< -lSDL3 -lpthread $(if $(filter windows,$(PLATFORM)),-lole32)

test-audio-out: $(B)/test_audio_out
	$(B)/test_audio_out

.PHONY: test-audio-out

# (the achievement sound when the device refuses at first: against stand-ins for SDL's audio and the game files)
$(B)/test_ach_sound: tests/test_ach_sound.c runtime/achievements_sound.c runtime/achievements_synth.c runtime/achievements_bars.c
	@mkdir -p $(B)
	$(CC) -O1 -Wall $(OSFLAGS) $(DEPINC) -Iruntime -o $@ $(filter-out runtime/achievements_sound.c,$^) -lSDL3 -lm

test-ach-sound: $(B)/test_ach_sound
	$(B)/test_ach_sound

.PHONY: test-ach-sound

$(B)/test_movie_stop: tests/test_movie_stop.c runtime/hle/movie.c runtime/mods.c runtime/mods.h runtime/hle.h runtime/kernel.h runtime/settings.h
	@mkdir -p $(B)
	$(CC) -O1 -Wall -Wno-unused-function $(OSFLAGS) $(DEPINC) -Iruntime -o $@ $< runtime/gamefs.c $(TEST_OS) $(if $(DEPS),-L$(DEPS)/lib) -lavformat -lavcodec -lavutil -lswscale -lpthread -lm

test-movie-stop: $(B)/test_movie_stop
	$(B)/test_movie_stop

.PHONY: test-movie-stop
# Launch options (docs/launch-options.md): the checks, the file, the environment and the suggestions (no game files), and
# the generated table of the flags the code reads (tools/gen_launch_flags.py --check fails when it is stale)
$(B)/test_launch_flags: tools/test_launch_flags.c runtime/launch_flags.c runtime/launch_flags_table.c runtime/launch_flags.h
	@mkdir -p $(B)
	$(CC) -O1 -g -Wall -Wextra $(OSFLAGS) -Iruntime -o $@ tools/test_launch_flags.c runtime/launch_flags.c runtime/launch_flags_table.c

test-update-core: $(B)/test_update_core
	$(B)/test_update_core
$(B)/test_update_core: tools/test_update_core.c runtime/update_core.c runtime/update_core.h runtime/update_crypto.c runtime/update_crypto.h
	@mkdir -p $(dir $@)
	$(CC) -O1 -Wall -c tools/test_update_core.c -o $@-t.o
	$(CC) -O1 -Wall -c runtime/update_core.c -o $@-c.o
	$(CC) -O1 -Wall -c runtime/update_crypto.c -o $@-x.o
	$(CC) -o $@ $@-t.o $@-c.o $@-x.o
# (Windows) every way an update can go wrong, against a local server: tools/test_sw_update.py
test-sw-update:
	python3 tools/test_sw_update.py
# (Linux) the same for an AppImage replacing itself: tools/test_update_appimage.py
test-update-appimage:
	python3 tools/test_update_appimage.py
# Steam's shortcuts.vdf read and written (runtime/steam_shortcuts.c); real files (copies) can be given: STEAM_VDF="a b"
test-steam-shortcuts: $(B)/test_steam_shortcuts
	$(B)/test_steam_shortcuts $(STEAM_VDF)
$(B)/test_steam_shortcuts: tools/test_steam_shortcuts.c runtime/steam_shortcuts.c runtime/steam_shortcuts.h
	@mkdir -p $(dir $@)
	$(CC) -O1 -Wall -c tools/test_steam_shortcuts.c -o $@-t.o
	$(CC) -O1 -Wall -DSTEAM_VDF_ONLY -c runtime/steam_shortcuts.c -o $@-s.o
	$(CC) -o $@ $@-t.o $@-s.o

# savagewind <command> (runtime/cli.c): every command against a scratch data root, no game files
.PHONY: test-cli
test-cli: all
	python3 tools/test_cli.py $(EXE)

test-launch-flags: $(B)/test_launch_flags
	$(B)/test_launch_flags
	python3 tools/gen_launch_flags.py --check

.PHONY: test-launch-flags

# The quick menu's tests: synthetic game memory, no game files. Not on macOS (memory at the game's own addresses).
# Windows: mmap from tools/win; its linker wants every symbol, also of functions --gc-sections drops, so two of them
# leave the unused ones open (calling one would crash the test).
QUICK_FLAGS := $(if $(filter windows,$(PLATFORM)),-Itools/win) $(OSFLAGS) $(DEPINC) -Iruntime
QUICK_OPEN  := $(if $(filter windows,$(PLATFORM)),-fuse-ld=lld -Wl$(comma)--exclude-all-symbols -Wl$(comma)-Xlink=-force:unresolved)
ifneq ($(PLATFORM),macos)
$(B)/test_quick_inventory_sort: tools/test_quick_inventory_sort.c runtime/quick_inventory_sort.c $(RT_HDRS)
	@mkdir -p $(B)
	$(CC) -std=gnu11 -O1 -g $(QUICK_FLAGS) -o $@ $<

$(B)/test_gamelib_sites: tools/test_gamelib_sites.c runtime/gamelib.c $(RT_HDRS)
	@mkdir -p $(B)
	$(CC) -std=gnu11 -O1 -g -ffunction-sections -fdata-sections $(QUICK_FLAGS) -o $@ $< $(QUICK_OPEN) -Wl,--gc-sections $(if $(filter linux,$(PLATFORM)),-ldl)

test-quick-inventory-sort: $(B)/test_quick_inventory_sort $(B)/test_gamelib_sites
	$(B)/test_quick_inventory_sort
	$(B)/test_gamelib_sites

.PHONY: test-quick-inventory-sort

$(B)/test_equip_set: tools/test_equip_set.c runtime/equip_set.c $(RT_HDRS)
	@mkdir -p $(B)
	$(CC) -std=gnu11 -O1 -g $(QUICK_FLAGS) -o $@ $<

test-equip-set: $(B)/test_equip_set
	$(B)/test_equip_set

.PHONY: test-equip-set

$(B)/test_quick_hint_font: tools/test_quick_hint_font.cpp runtime/ui/quick_hint_font.mm runtime/ui/quick_hint_font.h runtime/mods.h \
                         $(B)/imgui/imgui.o $(B)/imgui/imgui_draw.o $(B)/imgui/imgui_tables.o $(B)/imgui/imgui_widgets.o \
                         $(B)/rt/mods.o $(B)/rt/services/archive.o $(B)/rt/nvn/tegra.o $(B)/rt/nvn/glyphs.o $(B)/rt/hle/bindings.o \
                         $(B)/rt/nvn/text_upscale.o $(B)/rt/nvn/text_redraw.o
	@mkdir -p $(B)
	$(CXX) $(CXXFLAGS) -o $@ $< $(filter %.o,$^) $(TEST_LD) -lSDL3 -lm

# The player supplies RomFS locally; no fonts or game fixtures are distributed.
test-quick-inventory-font: $(B)/test_quick_hint_font
	@test -n "$(ROMFS)" || { echo 'Set ROMFS to your own extracted game RomFS directory.'; exit 2; }
	$(B)/test_quick_hint_font "$(ROMFS)"

.PHONY: test-quick-inventory-font
endif

ifneq ($(PLATFORM),macos)
$(B)/test_quick_drop_action: tools/test_quick_drop_action.c runtime/quick_drop_action.c $(RT_HDRS)
	@mkdir -p $(B)
	$(CC) -std=gnu11 -O1 -g $(QUICK_FLAGS) -o $@ $<

$(B)/test_quick_drop_input: tools/test_quick_drop_input.c runtime/quick_drop_action.c runtime/hle/input.c tools/test_freecam_disabled.h $(RT_HDRS)
	@mkdir -p $(B)
	$(CC) -std=gnu11 -O1 -g -ffunction-sections -fdata-sections $(QUICK_FLAGS) -o $@ $< $(QUICK_OPEN) $(TEST_LD) $(if $(filter windows,$(PLATFORM)),-lSDL3) -lm

$(B)/test_quick_drop_menu: tools/test_quick_drop_menu.c runtime/quick_drop.c $(RT_HDRS)
	@mkdir -p $(B)
	$(CC) -std=gnu11 -O1 -g $(QUICK_FLAGS) -o $@ $<

test-quick-drop-native: $(B)/test_quick_drop_action $(B)/test_quick_drop_menu
	$(B)/test_quick_drop_action
	$(B)/test_quick_drop_menu

test-quick-drop: test-quick-drop-native $(B)/test_quick_drop_input
	$(B)/test_quick_drop_input

.PHONY: test-quick-drop test-quick-drop-native
endif

$(B)/test_ui_layout: tests/test_ui_layout.c runtime/ui_layout.c runtime/ui_layout.h runtime/nvn/cmdbuf.c runtime/nvn/nvn.h runtime/nvn/hud_scale.h
	@mkdir -p $(dir $@)
	$(CC) -O1 -ffunction-sections -fdata-sections $(DEPINC) -Iruntime -o $@ $< -fuse-ld=lld -Wl,--gc-sections -lpthread -lm

test-ui-layout: $(B)/test_ui_layout
	$(B)/test_ui_layout
.PHONY: test-ui-layout

$(B)/test_travel_reset: tests/test_travel_reset.c runtime/event_flow.c runtime/event_flow.h $(RT_HDRS)
	@mkdir -p $(dir $@)
	$(CC) -std=gnu11 -O1 -g $(OSFLAGS) $(DEPINC) -Iruntime -o $@ $<

test-travel-reset: $(B)/test_travel_reset
	$(B)/test_travel_reset
.PHONY: test-travel-reset

ifneq ($(PLATFORM),macos)
$(B)/test_quick_replace: tools/test_quick_replace.c runtime/quick_replace.c runtime/quick_replace.h runtime/event_flow.h $(RT_HDRS)
	@mkdir -p $(B)
	$(CC) -std=gnu11 -O1 -g $(QUICK_FLAGS) -o $@ $<

test-quick-replace: $(B)/test_quick_replace
	$(B)/test_quick_replace

.PHONY: test-quick-replace
endif
