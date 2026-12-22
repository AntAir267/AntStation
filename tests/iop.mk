# IOP core tests, no EE game: `make -f tests/iop.mk` in the toolkit folder builds
#   work/iop/build/iop_test     R3000 interpreter, kernel and SPU2 unit tests (iop_test.c)
#   work/iop/build/iop_cdvd_test cdvdman on a fake disc it writes (iop_cdvd_test.c)
#   work/iop/build/iop_harness  a game's own IOP modules on the core (iop_harness.c; see its header)
# and `make -f tests/iop.mk check` runs iop_test and iop_cdvd_test. The core is built without SDL (SPU2_NO_SDL): output only to
# the WAV file.
CC      ?= clang-20
ifeq ($(origin CC),default)
CC = clang-20
endif
OUT     ?= work/iop/build
ANTTOOLS ?= third_party/anttools
CFLAGS  = -O2 -g -fno-strict-aliasing -fwrapv -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Iruntime -Itests -DSPU2_NO_SDL -I$(ANTTOOLS)/util
CORE    = runtime/iopcore.c runtime/iop_kernel.c runtime/iop_kernel_hw.c runtime/iop_kernel_libs.c runtime/iop_kernel_sif.c runtime/iop_kernel_cdvd.c runtime/spu2.c runtime/iofs.c $(ANTTOOLS)/util/ant_wav.c $(ANTTOOLS)/util/ant_path.c
HDRS    = runtime/iopcore.h runtime/spu2.h runtime/iop.h runtime/game.h tests/iop_stubs.h

all: $(OUT)/iop_test $(OUT)/iop_cdvd_test $(OUT)/iop_harness

$(OUT)/iop_test: tests/iop_test.c $(CORE) $(HDRS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tests/iop_test.c $(CORE) runtime/cd.c -lm

$(OUT)/iop_cdvd_test: tests/iop_cdvd_test.c $(CORE) $(HDRS) runtime/cd.c
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tests/iop_cdvd_test.c $(CORE) runtime/cd.c -lm

$(OUT)/iop_harness: tests/iop_harness.c $(CORE) $(HDRS) runtime/cd.c
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ tests/iop_harness.c $(CORE) runtime/cd.c -lm

check: $(OUT)/iop_test $(OUT)/iop_cdvd_test
	PS2_SPU2_WAV=$(OUT)/spu2_test.wav $(OUT)/iop_test
	$(OUT)/iop_cdvd_test $(OUT)/cdvd_test.iso

# The Fast and the Furious's LIBSD + IOPMAIN on the core: FF_ISO=<your own disc image> (or in tests/local.mk)
-include tests/local.mk
harness-ff: $(OUT)/iop_harness
	$(OUT)/iop_harness --ff --iso "$(FF_ISO)" --tail 2 --log $(OUT)/ff_harness.log

.PHONY: all check harness-ff
