# ps2box build rules, included by each game's Makefile, which sets:
#   BIN  = binary name (build/$(BIN))
#   ELF  = path to the game's ELF (in ~/.local/share/<game>/disc); IMAGES, IMAGE_FILES when the program is several (below)
# The game's own C goes in game/*.c (g_game, its IOP modules, hooks); its translator settings in
# config/ (patches.py, extra_entries.txt). gen/ and build/ are generated.
PS2BOX ?= $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
PY     ?= $(PS2BOX)/.venv/bin/python -I
ifeq ($(origin CC),default)
CC = clang-20
endif
O      ?= build
MARCH  ?= -march=x86-64-v2
JOBS   ?= 8
INC      = -I$(PS2BOX)/runtime -Igen -Igame
GENFLAGS = -O2 -fno-strict-aliasing -fwrapv -fno-math-errno -ffp-contract=off -fno-stack-protector -fomit-frame-pointer -fno-exceptions -fvisibility=hidden $(MARCH) -w -g1 $(INC)
# window, Vulkan presenter and movies (runtime/video.c, movie.c): SDL3 is a local build in
# third_party/sdl3 (copied from the MCLR port), FFmpeg (libavcodec; YUV->RGBA is done in movie.c) is the system's
SDL3    ?= $(PS2BOX)/third_party/sdl3
# Vulkan bring-up, the pipeline cache (vk/) and the PNG writer (util/) from AntTools, the toolkit's own submodule: a game's
# third_party/antstation needs it checked out too (git submodule update --init --recursive)
ANTTOOLS ?= $(PS2BOX)/third_party/anttools
ifeq ($(wildcard $(ANTTOOLS)/util/ant_util.h),)
$(error AntTools isn't checked out at $(ANTTOOLS): run `git submodule update --init --recursive` in the game (or the toolkit))
endif
RTFLAGS  = -O2 -g -fno-strict-aliasing -fwrapv -fno-math-errno -ffp-contract=off $(MARCH) -Wall -Wno-unused-function $(INC) -I$(SDL3)/include -I$(ANTTOOLS)/vk -I$(ANTTOOLS)/util $(shell pkg-config --cflags libavcodec) $(RTEXTRA)
RT_SRC  := $(wildcard $(PS2BOX)/runtime/*.c)
RT_OBJ  := $(RT_SRC:$(PS2BOX)/runtime/%.c=$(O)/rt/%.o) $(O)/anttools/ant_vk.o $(O)/anttools/ant_vk_cache.o $(O)/anttools/ant_png.o $(O)/anttools/ant_path.o $(O)/anttools/ant_wav.o $(O)/anttools/ant_log.o
GAME_SRC := $(wildcard game/*.c)
GAME_OBJ := $(GAME_SRC:game/%.c=$(O)/game/%.o)
GEN_SRC  = $(wildcard gen/f_*.c gen/vu_progs.c) gen/dispatch.c
GEN_OBJ  = $(GEN_SRC:gen/%.c=$(O)/gen/%.o)
LIBS    ?= -lm -lpthread -lvulkan -L$(SDL3)/lib -lSDL3 -Wl,-rpath,$(SDL3)/lib $(shell pkg-config --libs libavcodec libavutil) $(LIBEXTRA)

all: gen/stamp
	$(MAKE) -j$(JOBS) $(O)/$(BIN)

# IMAGES: a program of several images, as eec.py's --image arguments ('--image elf:A.elf --image raw:B.bin@0x300000,entry=0x37acd0');
# ELF is still the main one, for the VU programs. IMAGE_FILES: the files a change of which translates again
EEC_INPUT = $(if $(IMAGES),$(IMAGES),$(ELF))
gen/stamp: $(PS2BOX)/tools/eec.py $(PS2BOX)/tools/vuc.py $(PS2BOX)/tools/liberx.py $(wildcard config/*) $(IMAGE_FILES)
	@mkdir -p $(O) gen
	$(PY) $(PS2BOX)/tools/eec.py $(EEC_INPUT) gen config > $(O)/eec.log
	$(PY) $(PS2BOX)/tools/vuc.py $(ELF) gen config > $(O)/vuc.log
	touch $@

$(O)/gen/%.o: gen/%.c gen/funcs.h $(PS2BOX)/runtime/ee.h
	@mkdir -p $(O)/gen
	$(CC) $(GENFLAGS) -c $< -o $@
$(O)/rt/%.o: $(PS2BOX)/runtime/%.c $(wildcard $(PS2BOX)/runtime/*.h) gen/image.h
	@mkdir -p $(O)/rt
	$(CC) $(RTFLAGS) -c $< -o $@
$(O)/game/%.o: game/%.c $(wildcard $(PS2BOX)/runtime/*.h) $(wildcard game/*.h) gen/image.h
	@mkdir -p $(O)/game
	$(CC) $(RTFLAGS) -c $< -o $@
$(O)/anttools/%.o: $(ANTTOOLS)/vk/%.c $(ANTTOOLS)/vk/ant_vk.h
	@mkdir -p $(O)/anttools
	$(CC) -O2 -g $(MARCH) -Wall -I$(SDL3)/include -c $< -o $@
$(O)/anttools/%.o: $(ANTTOOLS)/util/%.c $(ANTTOOLS)/util/ant_util.h
	@mkdir -p $(O)/anttools
	$(CC) -O2 -g $(MARCH) -Wall -I$(SDL3)/include -c $< -o $@
# the translated VU programs inline the VU runtime: rebuild them when it changes (a stale
# vu_progs.o kept the old flag timing on a build PC, 2026-11-24)
$(O)/gen/vu_progs.o: $(PS2BOX)/runtime/vu_ops.h $(PS2BOX)/runtime/vu.h $(PS2BOX)/runtime/kernel.h
# the Vulkan GS's compute shaders (runtime/shaders/*.comp) as SPIR-V arrays gs_vk.c includes
GLSLANG ?= glslangValidator
GSVK_SHADERS := gs_draw gs_wave gs_write gs_copy gs_clut gs_selftest
$(O)/rt/gsvk_spv.h: $(wildcard $(PS2BOX)/runtime/shaders/*)
	@mkdir -p $(O)/rt
	for s in $(GSVK_SHADERS); do $(GLSLANG) -V --target-env vulkan1.2 --vn spv_$$s -o $(O)/rt/$$s.spv.h $(PS2BOX)/runtime/shaders/$$s.comp > $(O)/rt/$$s.glslang.log || { cat $(O)/rt/$$s.glslang.log; exit 1; }; done
	cat $(GSVK_SHADERS:%=$(O)/rt/%.spv.h) > $@
$(O)/rt/gs_vk.o: $(O)/rt/gsvk_spv.h
$(O)/rt/gs_vk.o: RTFLAGS += -I$(O)/rt
# GSVK_SMALL=1: tiny command, primitive, setup and transfer arrays, so check mode fills every one of
# them many times a frame (a game's fill test); never for play
ifeq ($(GSVK_SMALL),1)
$(O)/rt/gs_vk.o: RTFLAGS += -DMAX_CMDS=64u -DMAX_PRIMS=48u -DMAX_SETUPS=6u -DMAX_DATA=4096u -DBATCH_PRIMS=40u -DMAX_BINS=600u -DFLUSH_CMDS=6u -DCLUT_VERS=4u
endif
$(O)/$(BIN): $(GEN_OBJ) $(RT_OBJ) $(GAME_OBJ)
	$(CC) -g -rdynamic -o $@ $^ $(LIBS)

clean:
	rm -rf $(O) gen
.PHONY: all clean
