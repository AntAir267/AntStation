# AntStation Toolkit, PSP layer: build rules a game's Makefile includes. The game's Makefile sets
#   BIN   = binary name (build/$(BIN))
#   ELF   = the decrypted program, ~/.local/share/<game>/elf/EBOOT.elf (tools/install.py makes it)
#   SHARE = ~/.local/share/<game>, for `make install` (optional: NAME = the app menu's name)
# and keeps its own C in game/*.c (g_game, hooks; runtime/game.h) and its translator settings in config/
# (patches.py: PATCH_ENTRY / PATCH_AFTER / PATCH_JUMP / HOOKS; extra_entries.txt). gen/ and build/ are generated.
# Optional: GAME_CFLAGS for its own C (MCLR: -include game/mclr.h), game/shaders/ (below).
ANTSTATION ?= $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/..)
PSP      ?= $(ANTSTATION)/psp
# SDL3 (shared) and FFmpeg (static libavcodec/libavutil) builds, not in git: the game's own third_party/ by default
PSP_THIRD ?= $(CURDIR)/third_party
# Vulkan bring-up, the pipeline cache (vk/) and the PNG writer (util/) from AntTools, the toolkit's own submodule: a game's
# third_party/antstation needs it checked out too (git submodule update --init --recursive)
ANTTOOLS ?= $(ANTSTATION)/third_party/anttools
ifeq ($(wildcard $(ANTTOOLS)/util/ant_util.h),)
$(error AntTools isn't checked out at $(ANTTOOLS): run `git submodule update --init --recursive` in the game (or the toolkit))
endif
ifeq ($(origin CC),default)
CC = clang-20
endif
PY     ?= python3 -I
O      ?= build
MARCH  ?= -march=x86-64-v2
JOBS   ?= 4
INC      = -I$(PSP)/runtime -Igen -Igame
GENFLAGS = -O2 -fno-strict-aliasing -fwrapv -fno-math-errno -ffp-contract=off -fno-stack-protector -fomit-frame-pointer -fno-exceptions -fvisibility=hidden $(MARCH) -w -g1 $(INC)
RTFLAGS  = -O2 -g -fno-strict-aliasing -fwrapv -fno-math-errno -ffp-contract=off $(MARCH) -Wall -Wno-unused-function $(INC) -I$(O)/inc -I$(ANTTOOLS)/vk -I$(ANTTOOLS)/util $(if $(RTEXTRA),$(RTEXTRA),-I$(PSP_THIRD)/sdl3/include -I$(PSP_THIRD)/ffmpeg-rel/include)
GEN_SRC  = $(wildcard gen/*.c)
GEN_OBJ  = $(GEN_SRC:gen/%.c=$(O)/gen/%.o)
RT_SRC  := $(wildcard $(PSP)/runtime/*.c)
RT_OBJ  := $(RT_SRC:$(PSP)/runtime/%.c=$(O)/rt/%.o) $(O)/rt/hang.o $(O)/anttools/ant_vk.o $(O)/anttools/ant_vk_cache.o $(O)/anttools/ant_png.o $(O)/anttools/ant_path.o
GAME_SRC := $(wildcard game/*.c)
GAME_OBJ := $(GAME_SRC:game/%.c=$(O)/game/%.o)
LIBS    ?= -lm -lpthread -lvulkan -L$(PSP_THIRD)/ffmpeg-rel/lib -lavcodec -lavutil -L$(PSP_THIRD)/sdl3/lib -lSDL3 -Wl,-rpath,$(PSP_THIRD)/sdl3/lib $(LIBEXTRA)

# regenerate first when the translator or its inputs changed, then build (a second make sees the new file list)
all:
	@$(MAKE) --no-print-directory gen/stamp
	@$(MAKE) --no-print-directory -j$(JOBS) $(O)/$(BIN)

gen/stamp: $(ELF) $(PSP)/tools/mipsc.py $(PSP)/tools/pspelf.py $(PSP)/tools/nid_names.txt $(wildcard config/*)
	mkdir -p gen $(O)
	rm -f gen/f_*.c
	$(PY) $(PSP)/tools/mipsc.py $(ELF) gen config > $(O)/mipsc.log
	touch $@

$(O)/gen/%.o: gen/%.c gen/funcs.h $(PSP)/runtime/cpu.h
	@mkdir -p $(O)/gen
	$(CC) $(GENFLAGS) -c $< -o $@
$(O)/rt/hang.o: $(PSP)/../runtime/hang.c $(PSP)/../runtime/hang.h
	@mkdir -p $(O)/rt
	$(CC) $(RTFLAGS) -c -o $@ $<
$(O)/rt/%.o: $(PSP)/runtime/%.c $(wildcard $(PSP)/runtime/*.h) $(PSP)/../runtime/vk13.h gen/hle.h gen/image.h
	@mkdir -p $(O)/rt
	$(CC) $(RTFLAGS) -c $< -o $@
$(O)/anttools/%.o: $(ANTTOOLS)/vk/%.c $(ANTTOOLS)/vk/ant_vk.h
	@mkdir -p $(O)/anttools
	$(CC) $(RTFLAGS) -c $< -o $@
$(O)/anttools/%.o: $(ANTTOOLS)/util/%.c $(ANTTOOLS)/util/ant_util.h
	@mkdir -p $(O)/anttools
	$(CC) $(RTFLAGS) -c $< -o $@
$(O)/game/%.o: game/%.c $(wildcard $(PSP)/runtime/*.h) $(PSP)/../runtime/vk13.h $(wildcard game/*.h) gen/hle.h gen/image.h
	@mkdir -p $(O)/game
	$(CC) $(RTFLAGS) $(GAME_CFLAGS) -c $< -o $@
$(O)/$(BIN): $(GEN_OBJ) $(RT_OBJ) $(GAME_OBJ)
	$(CC) -g -rdynamic -o $@ $^ $(LIBS)

# The game's image is relocated module data, kept with the game files. App menu entry with the game's icon.
install: $(O)/$(BIN)
	cp gen/image.bin $(SHARE)/elf/image.bin
	cp $(SHARE)/game/PSP_GAME/ICON0.PNG $(SHARE)/icon.png
	printf '[Desktop Entry]\nType=Application\nName=$(NAME)\nExec=$(CURDIR)/$(O)/$(BIN)\nIcon=$(SHARE)/icon.png\nCategories=Game;\nTerminal=false\n' > $(HOME)/.local/share/applications/$(notdir $(SHARE)).desktop
clean:
	rm -rf $(O) gen
.PHONY: all clean install

# shaders, compiled at build time (never committed). A game may keep its own in game/shaders/: its own passes' (any name; its C
# includes $(O)/inc/<name>_vert.h / _frag.h) and, under the names ge.vert / ge.frag, replacements for the GE's (MCLR: fade pattern,
# road detail on binding 2, fog floor). A game shader wins over the toolkit's of the same name.
GAME_SHADERS := $(wildcard game/shaders/*.vert game/shaders/*.frag)
GAME_SHADER_H := $(patsubst game/shaders/%.vert,$(O)/inc/%_vert.h,$(filter %.vert,$(GAME_SHADERS))) $(patsubst game/shaders/%.frag,$(O)/inc/%_frag.h,$(filter %.frag,$(GAME_SHADERS)))
$(O)/inc/%_vert.h: game/shaders/%.vert
	@mkdir -p $(O)/inc
	glslangValidator -V --quiet --vn $*_vert -o $@ $<
$(O)/inc/%_frag.h: game/shaders/%.frag
	@mkdir -p $(O)/inc
	glslangValidator -V --quiet --vn $*_frag -o $@ $<
$(O)/inc/%_vert.h: $(PSP)/runtime/shaders/%.vert
	@mkdir -p $(O)/inc
	glslangValidator -V --quiet --vn $*_vert -o $@ $<
$(O)/inc/%_frag.h: $(PSP)/runtime/shaders/%.frag
	@mkdir -p $(O)/inc
	glslangValidator -V --quiet --vn $*_frag -o $@ $<
$(O)/rt/vk.o: $(O)/inc/ge_vert.h $(O)/inc/ge_frag.h
$(GAME_OBJ): $(GAME_SHADER_H)
