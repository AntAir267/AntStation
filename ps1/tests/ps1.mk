# PS1 layer checks, run from the toolkit folder:
#   make -f ps1/tests/ps1.mk check       the instruction check on synthetic code (every MIPS I / COP0 / GTE-move
#                                        form, load-delay sequences, control flow); no game files
#   make -f ps1/tests/ps1.mk check-ac3   the same plus every distinct instruction word Ace Combat 3's ACE3.BIN
#                                        (Load Word Team English, SHA-256 15cf074d...) uses, and a compile of its
#                                        whole translation; reads the player's disc image (AC3_DISC), on a PC
#                                        that has it. Nothing it writes leaves work/ps1.
CC      ?= clang-20
ifeq ($(origin CC),default)
CC = clang-20
endif
PY      ?= .venv/bin/python
OUT     ?= work/ps1/check
# the player's AC3 discs: by default the AC3 port's copy beside this toolkit
AC3_DISC ?= $(abspath $(CURDIR)/../ac3-electrosphere/disc/english/ac3-lwt-disc1.bin)
AC3_SHA = 15cf074d0a5c4f52c7bb5502d68a30836d2222f674f5ca342778fe21b3154e16
JOBS    ?= $(or $(T7_JOBS),4)
WARN    = -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-unused-label
ANTTOOLS ?= third_party/anttools
ORACLE_CFLAGS = -I$(ANTTOOLS)/util -O2 -g -fno-strict-aliasing -fwrapv $(WARN) -Iruntime -Itests -DSPU2_NO_SDL
GEN_CFLAGS = -I$(ANTTOOLS)/vk -I$(ANTTOOLS)/util -O1 -g -fno-strict-aliasing -fwrapv $(WARN) -Wno-unused-variable -Wno-tautological-compare -Ips1/runtime -Ips1/tests
CORE    = runtime/iopcore.c runtime/iop_kernel.c runtime/iop_kernel_hw.c runtime/iop_kernel_libs.c runtime/iop_kernel_sif.c \
          runtime/iop_kernel_cdvd.c runtime/spu2.c runtime/cd.c runtime/iofs.c $(ANTTOOLS)/util/ant_wav.c $(ANTTOOLS)/util/ant_path.c
TOOLS   = ps1/tools/psxc.py ps1/tools/insncheck.py
HDRS    = ps1/runtime/cpu.h ps1/tests/insn_check.h

all: $(OUT)/syn/insn_check

# one test binary per case set: $(1) = folder, $(2) = extra insncheck.py arguments
define CHECK
$(OUT)/$(1)/cases.h: $(TOOLS) $(3)
	@mkdir -p $(OUT)
	$(PY) -I ps1/tools/insncheck.py build $(OUT)/$(1) $(2) > $(OUT)/$(1).build.log 2>&1 || (cat $(OUT)/$(1).build.log; false)
	@cat $(OUT)/$(1).build.log
$(OUT)/$(1)/insn_check: $(OUT)/$(1)/cases.h ps1/tests/insn_check.c ps1/tests/insn_oracle.c ps1/runtime/gte_stub.c $(CORE) $(HDRS)
	$(CC) $(ORACLE_CFLAGS) -c -o $(OUT)/$(1)/oracle.o ps1/tests/insn_oracle.c
	$(CC) $(GEN_CFLAGS) -I$(OUT)/$(1)/gen -I$(OUT)/$(1) -o $$@ ps1/tests/insn_check.c ps1/runtime/gte_stub.c $(OUT)/$(1)/gen/*.c \
		$(OUT)/$(1)/oracle.o $(foreach f,$(CORE),$(OUT)/core/$(notdir $(f:.c=.o))) -lm
endef

$(OUT)/core/%.o: runtime/%.c
	@mkdir -p $(OUT)/core
	$(CC) $(ORACLE_CFLAGS) -c -o $@ $<
$(OUT)/core/%.o: $(ANTTOOLS)/util/%.c
	@mkdir -p $(OUT)/core
	$(CC) $(ORACLE_CFLAGS) -c -o $@ $<
CORE_OBJS = $(foreach f,$(CORE),$(OUT)/core/$(notdir $(f:.c=.o)))

$(eval $(call CHECK,syn,,))
$(OUT)/syn/insn_check: $(CORE_OBJS)

check: $(OUT)/syn/insn_check
	$(OUT)/syn/insn_check

# AC3: the program comes out of the disc image inside the job (never copied elsewhere)
$(OUT)/ac3/ACE3.BIN: ps1/tools/psxdisc.py
	@mkdir -p $(OUT)/ac3
	$(PY) -I ps1/tools/psxdisc.py extract $(AC3_DISC) ACE3.BIN $@
	echo "$(AC3_SHA)  $@" | sha256sum -c -

$(eval $(call CHECK,ac3,--exe $(OUT)/ac3/ACE3.BIN,$(OUT)/ac3/ACE3.BIN))
$(OUT)/ac3/insn_check: $(CORE_OBJS)

# the whole program translated, every file compiled (the generated code builds; nothing runs it yet)
$(OUT)/ac3/full/report.txt: $(OUT)/ac3/ACE3.BIN ps1/tools/psxc.py
	$(PY) -I ps1/tools/psxc.py $(OUT)/ac3/ACE3.BIN $(OUT)/ac3/full > $(OUT)/ac3/full.log
$(OUT)/ac3/full.ok: $(OUT)/ac3/full/report.txt ps1/runtime/cpu.h
	ls $(OUT)/ac3/full/*.c | xargs -P $(JOBS) -I{} $(CC) $(GEN_CFLAGS) -I$(OUT)/ac3/full -c -o {}.o {}
	touch $@

check-ac3: $(OUT)/ac3/insn_check $(OUT)/ac3/full.ok
	$(OUT)/ac3/insn_check
	head -20 $(OUT)/ac3/full/report.txt

.PHONY: all check check-ac3

# ---------------------------------------------------------------- Stage 2 checks
#   make -f ps1/tests/ps1.mk gte-check     ps1-tests' gte/test-all (hardware results) + edge cases, both GTE builds
#   make -f ps1/tests/ps1.mk ps1tests      ps1-tests programs built with tests/sdk, run on ps1run (needs work/ref/ps1-tests)
#   make -f ps1/tests/ps1.mk hw-check      timer/IRQ/DMA unit checks on the runtime's hardware model
#   make -f ps1/tests/ps1.mk ac3-boot      AC3 (LWT) booted from both discs, headless, AC3_FRAMES fields (on the PCs with the discs)
PS1TESTS ?= work/ref/ps1-tests
GTE_REN = $(foreach f,read_data write_data read_ctrl write_ctrl command,-Dgte_$(f)=$(1)_$(f)) -Dgte_commands=$(1)_commands
$(OUT)/gte/hw.o: ps1/runtime/gte.c ps1/runtime/cpu.h
	@mkdir -p $(OUT)/gte
	$(CC) $(GEN_CFLAGS) $(call GTE_REN,hw) -c -o $@ $<
$(OUT)/gte/ro.o: ps1/runtime/gte.c ps1/runtime/cpu.h
	@mkdir -p $(OUT)/gte
	$(CC) $(GEN_CFLAGS) -DGTE_RECOMPONE $(call GTE_REN,ro) -c -o $@ $<
$(OUT)/gte/gte_test: ps1/tests/gte_test.c $(OUT)/gte/hw.o $(OUT)/gte/ro.o $(PS1TESTS)/gte/test-all/tests.c
	$(CC) $(GEN_CFLAGS) -Wno-missing-field-initializers -Wno-sign-compare -I$(PS1TESTS)/gte/test-all -o $@ $< $(OUT)/gte/hw.o $(OUT)/gte/ro.o
gte-check: $(OUT)/gte/gte_test
	$(OUT)/gte/gte_test

# the plain runner (no translated program) and the hardware unit checks
RUNNER = $(OUT)/run/ps1run
$(RUNNER): $(wildcard ps1/runtime/*.c ps1/runtime/*.h) ps1/ps1.mk
	$(MAKE) -f ps1/ps1.mk PS1=ps1 BIN=ps1run BUILD=$(OUT)/run EXE= CC=$(CC) PY=$(PY)
SDL3 = third_party/sdl3
RT_LIBS = -lpthread -lm -lvulkan -L$(SDL3)/lib -lSDL3 -Wl,-rpath,$(abspath $(SDL3))/lib
HW_SRC = $(foreach f,mem hw dma gpu gpu_sw gpu_vk video sio card cdrom xa mdec spu bios interp gte weak prof ovl no_program,ps1/runtime/$(f).c) runtime/pads.c runtime/hang.c \
         $(foreach f,vk/ant_vk vk/ant_vk_cache util/ant_png util/ant_path util/ant_wav,$(ANTTOOLS)/$(f).c)
# the Vulkan renderer's shader headers for the unit-check builds
SH_INC = $(OUT)/inc
SH_H = $(foreach s,ps1_vert ps1_frag ps1_quad_vert ps1_write_frag ps1_disp_frag,$(SH_INC)/$(s).h)
$(SH_INC)/%_vert.h: ps1/runtime/shaders/%.vert ps1/runtime/shaders/ps1_common.glsl
	@mkdir -p $(SH_INC)
	glslangValidator -V --quiet --vn $*_vert -o $@ $<
$(SH_INC)/%_frag.h: ps1/runtime/shaders/%.frag ps1/runtime/shaders/ps1_common.glsl
	@mkdir -p $(SH_INC)
	glslangValidator -V --quiet --vn $*_frag -o $@ $<
$(OUT)/hw/hw_test: ps1/tests/hw_test.c $(wildcard ps1/runtime/*.c ps1/runtime/*.h) $(SH_H)
	@mkdir -p $(OUT)/hw
	$(CC) $(GEN_CFLAGS) -I$(SDL3)/include -I$(SH_INC) -Dmain=ps1_main -o $@.o -c ps1/runtime/main.c
	$(CC) $(GEN_CFLAGS) -I$(SDL3)/include -I$(SH_INC) -o $@ ps1/tests/hw_test.c $(HW_SRC) $@.o $(RT_LIBS)
hw-check: $(OUT)/hw/hw_test
	$(OUT)/hw/hw_test

# ps1-tests programs: clang for mips1 (no delay-slot filler, a nop after each load), ld.lld, our crt0 and BIOS stubs
MCC = $(CC) --target=mipsel-unknown-none-elf -march=mips1 -mabi=32 -mno-abicalls -fno-pic -G0 -msoft-float \
      -mno-check-zero-division -mllvm -disable-mips-delay-filler -ffreestanding -fno-builtin -nostdlibinc \
      -Ips1/tests/sdk/include -O2
MXX_FLAGS = -std=c++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics
LLD ?= ld.lld-20
SDK = ps1/tests/sdk
T_OUT = $(OUT)/ps1tests
# one program: $(1) = name, $(2) = C/C++ sources, $(3) = extra compile flags, $(4) = extra assembly
define MEXE
$(T_OUT)/$(1)/$(1).exe: $(2) $(SDK)/crt0.s $(SDK)/libc.c $(SDK)/mips1fix.py $(SDK)/elf2exe.py $(SDK)/ps1.ld $(4)
	@mkdir -p $(T_OUT)/$(1)
	PY=$(PY) MCC="$(MCC)" MXX="$(MXX_FLAGS)" XFLAGS="$(3)" LLD=$(LLD) SDK=$(SDK) bash ps1/tests/sdk/build.sh $(T_OUT)/$(1) $(1) "$(4)" $(2)
endef
$(eval $(call MEXE,gte-test-all,$(PS1TESTS)/gte/test-all/main.c $(PS1TESTS)/gte/test-all/tests.c,-I$(PS1TESTS)/gte/test-all,$(SDK)/gte_regs.s))
$(eval $(call MEXE,otc-test,$(PS1TESTS)/dma/otc-test/main.cpp $(PS1TESTS)/dma/otc-test/otc.cpp,-I$(PS1TESTS)/common -I$(PS1TESTS)/dma/otc-test,))

# otc-test translated by psxc.py too, built into its own runner
$(T_OUT)/otc-tr/otc: $(T_OUT)/otc-test/otc-test.exe $(wildcard ps1/runtime/*.c ps1/runtime/*.h) ps1/tools/psxc.py
	$(MAKE) -f ps1/ps1.mk PS1=ps1 BIN=otc BUILD=$(T_OUT)/otc-tr GEN=$(T_OUT)/otc-tr/gen EXE=$(T_OUT)/otc-test/otc-test.exe CONFIG=none CC=$(CC) PY=$(PY)

ps1tests: $(RUNNER) $(T_OUT)/gte-test-all/gte-test-all.exe $(T_OUT)/otc-test/otc-test.exe $(T_OUT)/otc-tr/otc
	bash ps1/tests/sdk/run_tests.sh $(RUNNER) $(T_OUT) $(PS1TESTS)

# AC3 booted headless: ACE3.BIN translated and built into a runner, both discs given; nothing leaves work/ps1
AC3_DISC2 ?= $(abspath $(CURDIR)/../ac3-electrosphere/disc/english/ac3-lwt-disc2.bin)
AC3_FRAMES ?= 1800
AC3_B = $(OUT)/ac3boot
$(AC3_B)/ac3: $(OUT)/ac3/ACE3.BIN $(wildcard ps1/runtime/*.c ps1/runtime/*.h) ps1/tools/psxc.py
	$(MAKE) -f ps1/ps1.mk PS1=ps1 BIN=ac3 BUILD=$(AC3_B) GEN=$(AC3_B)/gen EXE=$(OUT)/ac3/ACE3.BIN CONFIG=none CC=$(CC) PY=$(PY)
ac3-boot: $(AC3_B)/ac3
	bash ps1/tests/ac3_boot.sh $(AC3_B) $(AC3_FRAMES) $(AC3_DISC) $(AC3_DISC2)

.PHONY: gte-check hw-check ps1tests ac3-boot

# ---------------------------------------------------------------- Stage 3 checks
#   make -f ps1/tests/ps1.mk gpu-tests     ps1-tests' GPU programs (built with tests/sdk + sdk/libgpu.c + their
#                                          common/gpu.cpp), run on ps1run; VRAM vs their vram.png, or output vs psx.log
#   make -f ps1/tests/ps1.mk ac3-route     AC3 headless with the reference route (Start 6 fields every 120 from 300),
#                                          frames dumped every AC3_DUMP_EVERY fields (on the PCs with the discs)
GPU_COMMON = ps1/tests/sdk/libgpu.c $(PS1TESTS)/common/gpu.cpp $(PS1TESTS)/common/dma.cpp
GPU_C = quad triangle transparency rectangles texture-overflow texture-flip uv-interpolation lines clut-cache
GPU_CXX = clipping mask-bit gp0-e1
$(foreach t,$(GPU_C),$(eval $(call MEXE,gpu-$(t),$(PS1TESTS)/gpu/$(t)/main.c $(GPU_COMMON),-I$(PS1TESTS)/gpu/$(t),)))
$(foreach t,$(GPU_CXX),$(eval $(call MEXE,gpu-$(t),$(PS1TESTS)/gpu/$(t)/main.cpp $(GPU_COMMON),-I$(PS1TESTS)/gpu/$(t) -I$(PS1TESTS)/common,)))
GPU_EXES = $(foreach t,$(GPU_C) $(GPU_CXX),$(T_OUT)/gpu-$(t)/gpu-$(t).exe)
gpu-tests: $(RUNNER)
	-$(MAKE) -k -f ps1/tests/ps1.mk $(GPU_EXES)
	bash ps1/tests/gpu_tests.sh $(RUNNER) $(T_OUT) $(PS1TESTS) "$(GPU_C) $(GPU_CXX)"

AC3_ROUTE_FRAMES ?= 3600
AC3_DUMP_EVERY ?= 60
ac3-route: $(AC3_B)/ac3
	AC3_START_END=$(AC3_START_END) AC3_ROUTE_ARGS="$(AC3_ROUTE_ARGS)" bash ps1/tests/ac3_route.sh $(AC3_B) $(AC3_ROUTE_FRAMES) $(AC3_DUMP_EVERY) $(AC3_DISC) $(AC3_DISC2)

# the same programs through the Vulkan renderer (headless device; VRAM read back from the GPU), after the software run
gpu-tests-vk: gpu-tests
	GPU_ARGS="--renderer vk" GPU_TAG=-vk bash ps1/tests/gpu_tests.sh $(RUNNER) $(T_OUT) $(PS1TESTS) "$(GPU_C) $(GPU_CXX)"
	GPU_ARGS="--renderer both" GPU_TAG=-both bash ps1/tests/gpu_tests.sh $(RUNNER) $(T_OUT) $(PS1TESTS) "$(GPU_C) $(GPU_CXX)"

.PHONY: gpu-tests gpu-tests-vk ac3-route

# ---------------------------------------------------------------- Stage 4 checks
#   make -f ps1/tests/ps1.mk av-check     MDEC, XA-ADPCM and SPU unit checks (psx-spx formulas worked by hand)
#   make -f ps1/tests/ps1.mk ac3-route AC3_WAV=1   the route with the sound written to a WAV and its levels
$(OUT)/av/av_test: ps1/tests/av_test.c $(wildcard ps1/runtime/*.c ps1/runtime/*.h) runtime/spu2.c $(SH_H)
	@mkdir -p $(OUT)/av
	$(CC) $(GEN_CFLAGS) -I$(SDL3)/include -I$(SH_INC) -Dmain=ps1_main -o $@.o -c ps1/runtime/main.c
	$(CC) $(GEN_CFLAGS) -I$(SDL3)/include -I$(SH_INC) -o $@ ps1/tests/av_test.c $(HW_SRC) $@.o $(RT_LIBS)
av-check: $(OUT)/av/av_test
	$(OUT)/av/av_test

.PHONY: av-check

# ---------------------------------------------------------------- Stage 5 checks
#   make -f ps1/tests/ps1.mk ac3-prof     AC3 built with -DPS1_PROF (runtime/prof.c), the route to AC3_PROF_TO,
#                                         guest time per field and the top loop sites over AC3_PROF_FROM..TO
AC3_PROF_FROM ?= 8000
AC3_PROF_TO ?= 8300
AC3_P = $(OUT)/ac3prof
$(AC3_P)/ac3: $(OUT)/ac3/ACE3.BIN $(wildcard ps1/runtime/*.c ps1/runtime/*.h) ps1/tools/psxc.py ps1/tests/ac3prof/patches.py
	$(MAKE) -f ps1/ps1.mk PS1=ps1 BIN=ac3 BUILD=$(AC3_P) GEN=$(AC3_P)/gen EXE=$(OUT)/ac3/ACE3.BIN CONFIG=ps1/tests/ac3prof \
		PS1_DEFS=-DPS1_PROF CC=$(CC) PY=$(PY)
ac3-prof: $(AC3_P)/ac3
	AC3_START_END=$(AC3_START_END) bash ps1/tests/ac3_prof.sh $(AC3_P) $(AC3_PROF_FROM) $(AC3_PROF_TO) $(AC3_DISC) $(AC3_DISC2)

.PHONY: ac3-prof
