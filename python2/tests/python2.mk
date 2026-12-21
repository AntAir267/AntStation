# The Python 2 layer's unit tests (python2/DESIGN.md "Stages"), no game files: `make -f python2/tests/python2.mk check`
# in the toolkit folder builds and runs
#   work/python2/build/hddfs_test   hddfs + iofs on a synthetic tree, FILEIO through sif.c, ioman through the IOP core
#   work/python2/build/p2io_test    the P2IO board model against hand-written bytes
#   work/python2/build/usbd_test    the usbd HLE on the IOP core with a hand-made driver IRX, the P2IO behind it
#   work/python2/build/erx/         stage 4: erx_check.py translates a toy two-image program with tools/eec.py --image
#                                   (plain, with a PATCH_EXCLUDE hook, and one that must fail), then erx_test runs both
#                                   translations with python2/runtime/erx.c placing the module (needs the toolkit's .venv)
# and the mutation run: p2io_test built against copies of p2io.c without the heartbeat toggle and of acio.c
# without the 0xAA escape must fail (a check that would pass them checks nothing).
# Each prints "<name> test: N checks, 0 failed". The IOP core is built without SDL (SPU2_NO_SDL).
CC      ?= clang-20
ifeq ($(origin CC),default)
CC = clang-20
endif
OUT     ?= work/python2/build
ANTTOOLS ?= third_party/anttools
CFLAGS  = -O2 -g -fno-strict-aliasing -fwrapv -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Iruntime -Ipython2/runtime -Itests -DSPU2_NO_SDL -I$(ANTTOOLS)/util
CORE    = runtime/iopcore.c runtime/iop_kernel.c runtime/iop_kernel_hw.c runtime/iop_kernel_libs.c runtime/iop_kernel_sif.c runtime/iop_kernel_cdvd.c runtime/spu2.c runtime/iofs.c $(ANTTOOLS)/util/ant_wav.c $(ANTTOOLS)/util/ant_path.c
HDRS    = $(wildcard runtime/*.h) $(wildcard python2/runtime/*.h)
PY      ?= .venv/bin/python -I
GENCFLAGS = -O1 -g -fno-strict-aliasing -fwrapv -w -Iruntime -Ipython2/runtime
ERX_RT  = python2/runtime/erx.c runtime/mem.c runtime/iofs.c runtime/cd.c
P2IO_SRC = python2/runtime/p2io.c python2/runtime/acio.c python2/runtime/dallas.c python2/runtime/sci_thrilldrive.c python2/runtime/p2cfg.c

all: $(OUT)/hddfs_test $(OUT)/p2io_test $(OUT)/usbd_test

$(OUT)/hddfs_test: python2/tests/hddfs_test.c python2/runtime/hddfs.c runtime/sif.c runtime/iop.c runtime/cd.c runtime/mem.c $(CORE) $(HDRS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ python2/tests/hddfs_test.c python2/runtime/hddfs.c runtime/sif.c runtime/iop.c runtime/cd.c runtime/mem.c $(CORE) -lm

$(OUT)/p2io_test: python2/tests/p2io_test.c $(P2IO_SRC) $(HDRS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ python2/tests/p2io_test.c $(P2IO_SRC)

$(OUT)/usbd_test: python2/tests/usbd_test.c python2/runtime/usbd.c $(P2IO_SRC) $(CORE) runtime/cd.c tests/iop_stubs.h $(HDRS)
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ python2/tests/usbd_test.c python2/runtime/usbd.c $(P2IO_SRC) $(CORE) runtime/cd.c -lm

# mutants: the same sources with one behaviour removed (sed), each must make p2io_test fail
$(OUT)/mut/toggle/p2io_test: python2/tests/p2io_test.c $(P2IO_SRC) $(HDRS)
	@mkdir -p $(dir $@)
	sed 's/jamma ^= 2;/jamma ^= 0;/' python2/runtime/p2io.c > $(dir $@)p2io.c
	grep -q 'jamma ^= 0;' $(dir $@)p2io.c
	$(CC) $(CFLAGS) -o $@ python2/tests/p2io_test.c $(dir $@)p2io.c $(filter-out python2/runtime/p2io.c,$(P2IO_SRC))
$(OUT)/mut/escape/p2io_test: python2/tests/p2io_test.c $(P2IO_SRC) $(HDRS)
	@mkdir -p $(dir $@)
	sed 's/in\[i\] == 0xAA || in\[i\] == 0xFF/in[i] == 0xFF/' python2/runtime/acio.c > $(dir $@)acio.c
	grep -q 'if (in\[i\] == 0xFF) {' $(dir $@)acio.c
	$(CC) $(CFLAGS) -o $@ python2/tests/p2io_test.c $(dir $@)acio.c $(filter-out python2/runtime/acio.c,$(P2IO_SRC))
mutation: $(OUT)/mut/toggle/p2io_test $(OUT)/mut/escape/p2io_test
	@for m in toggle escape; do \
	  if $(OUT)/mut/$$m/p2io_test $(OUT) > $(OUT)/mut/$$m/run.txt; then echo "mutation $$m: NOT caught"; exit 1; \
	  else echo "mutation $$m: caught ($$(grep -c FAIL $(OUT)/mut/$$m/run.txt) checks failed)"; fi; done

# stage 4: translate the toy program (erx_check.py), build erx_test against each translation, run both
erx: python2/tests/erx_check.py python2/tests/erx_make.py python2/tests/erx_test.c python2/tools/erxinfo.py tools/eec.py tools/liberx.py $(ERX_RT) $(HDRS)
	@mkdir -p $(OUT)/erx
	$(PY) python2/tests/erx_check.py $(OUT)/erx
	@for g in plain excl; do d=$(OUT)/erx/gen_$$g; o=$(OUT)/erx/obj_$$g; mkdir -p $$o; \
	  for c in $$d/*.c; do $(CC) $(GENCFLAGS) -I$$d -c $$c -o $$o/$$(basename $$c).o || exit 1; done; \
	  $(CC) $(CFLAGS) -I$$d -o $(OUT)/erx/erx_test_$$g python2/tests/erx_test.c $(ERX_RT) $$o/*.o || exit 1; done
	$(OUT)/erx/erx_test_plain $(OUT)/erx/toy $(OUT)/erx/gen_plain 0x10a
	$(OUT)/erx/erx_test_excl $(OUT)/erx/toy $(OUT)/erx/gen_excl 0x100a

check: all mutation erx
	$(OUT)/hddfs_test $(OUT)/hddfs_tree
	$(OUT)/p2io_test $(OUT)
	$(OUT)/usbd_test

.PHONY: all check mutation erx
