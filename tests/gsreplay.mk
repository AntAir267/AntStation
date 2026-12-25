# The GS replayer (tests/gs_replay.c): make -f tests/gsreplay.mk builds work/gsreplay/gs_replay from this checkout's GS.
#   RT=DIR O=DIR     another checkout's runtime/, into another folder, to compare two (tests/gsreplay_ab.sh)
#   check            the recorder and the replayer against each other on a random recording, soft, then vk and check where
#                    there's a GPU
CC ?= clang-20
ifeq ($(origin CC),default)
CC = clang-20
endif
RT ?= runtime
O  ?= work/gsreplay
GLSLANG ?= glslangValidator
MARCH ?= -march=x86-64-v2
# the flags the games build the runtime with (ps2box.mk)
CFLAGS_GS = -O2 -g -fno-strict-aliasing -fwrapv -fno-math-errno -ffp-contract=off $(MARCH) -Wall -Wno-unused-function -I$(RT) -I$(O) $(EXTRA)
SHADERS := $(shell sed -n 's/^GSVK_SHADERS := //p' $(RT)/../ps2box.mk)
SRC := $(wildcard $(RT)/gs*.c) $(RT)/gif.c
OBJ := $(SRC:$(RT)/%.c=$(O)/%.o) $(O)/gs_replay.o
comma := ,
WRAP := vkQueueSubmit vkCmdDispatch vkCmdDispatchIndirect vkCmdPipelineBarrier vkWaitForFences vkWaitSemaphores gs_xfer_start gs_xfer_write
$(O)/gs_replay: $(OBJ)
	$(CC) -g -o $@ $^ $(WRAP:%=-Wl$(comma)--wrap=%) -lvulkan -lm -lpthread
$(O)/gsvk_spv.h: $(wildcard $(RT)/shaders/*)
	@mkdir -p $(O)
	for s in $(SHADERS); do $(GLSLANG) -V --target-env vulkan1.2 --vn spv_$$s -o $(O)/$$s.spv.h $(RT)/shaders/$$s.comp > $(O)/$$s.glslang.log || { cat $(O)/$$s.glslang.log; exit 1; }; done
	cat $(SHADERS:%=$(O)/%.spv.h) > $@
$(O)/%.o: $(RT)/%.c $(wildcard $(RT)/*.h) $(O)/gsvk_spv.h
	$(CC) $(CFLAGS_GS) -c $< -o $@
$(O)/gs_replay.o: tests/gs_replay.c $(wildcard $(RT)/*.h) $(O)/gsvk_spv.h
	$(CC) $(CFLAGS_GS) -c $< -o $@
check: $(O)/gs_replay
	PS2_GS=soft $(O)/gs_replay --synth $(O)/synth.gsr
	@grep -q . $(O)/synth.gsr.hashes
	PS2_GS=soft $(O)/gs_replay $(O)/synth.gsr --passes 1 --expect $(O)/synth.gsr.hashes
	PS2_GS=soft $(O)/gs_replay $(O)/synth.gsr --passes 1 --from 12 --to 18 --expect $(O)/synth.gsr.hashes
	@for m in vk check; do echo "PS2_GS=$$m"; PS2_GS=$$m $(O)/gs_replay $(O)/synth.gsr --passes 1 --expect $(O)/synth.gsr.hashes; rc=$$?; \
	  [ $$rc = 77 ] && { echo "gsreplay: no usable GPU, $$m left out"; break; }; [ $$rc = 0 ] || exit $$rc; done
	@echo "gsreplay: ok"
.PHONY: check
