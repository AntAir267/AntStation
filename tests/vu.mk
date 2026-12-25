# make -f tests/vu.mk check: the vector units (vu_vif_test.c), DMA chains, the MFIFO, VU0 macro words and sceSifLoadElf (dma_vu0_test.c)
O ?= work/vu
CC := $(if $(filter default,$(origin CC)),clang-20,$(CC))
CFLAGS = -O1 -g -fno-strict-aliasing -fwrapv -march=x86-64-v2 -Wall -Wno-unused-function -Iruntime -Ithird_party/anttools/util
HDRS = $(wildcard runtime/*.h)
PY ?= python3
check: check-vu check-sched check-direct check-dma
SHELL = bash
.SHELLFLAGS = -o pipefail -c
check-vu: $(O)/vu_vif_test
	$(O)/vu_vif_test | grep -v ^PASS
# small programs through tools/vuc.py, translated against interpreted
check-sched: $(O)/sched/check
	VPC_SESSION=1 $(O)/sched/check $(O)/sched 200
$(O)/sched/check: tests/vu_sched_test.py tests/vu_prog_check.c tools/vuc.py runtime/vu1.c $(HDRS)
	@mkdir -p $(O)/sched
	$(PY) tests/vu_sched_test.py $(O)/sched | tee $(O)/sched/vuc.log
	! grep "not scheduled" $(O)/sched/vuc.log
	$(CC) $(CFLAGS) -O0 -ffp-contract=off -c -o $(O)/sched/progs.o $(O)/sched/vu_progs.c   # -O0: a full program takes minutes at -O1
	$(CC) $(CFLAGS) -ffp-contract=off -o $@ tests/vu_prog_check.c runtime/vu1.c $(O)/sched/progs.o -lm
check-direct: $(O)/vu_direct_test
	$(O)/vu_direct_test
# a game's swapped-in routines, each run on its own (vu_overlay_test.py); fails if one is never run to its end
check-overlays:
	@test -n "$(ELF)" -a -n "$(CONFIG)" || { echo "check-overlays needs ELF= and CONFIG="; exit 1; }
	@rm -rf $(O)/overlays; mkdir -p $(O)/overlays
	$(PY) tests/vu_overlay_test.py $(ELF) $(CONFIG) $(O)/overlays | tee $(O)/overlays/vuc.log
	! grep "not scheduled" $(O)/overlays/vuc.log
	$(CC) $(CFLAGS) -DVU_TRACE -ffp-contract=off -w -o $(O)/overlays/check tests/vu_prog_check.c runtime/vu1.c $(O)/overlays/vu_progs.c -lm
	$(O)/overlays/check $(O)/overlays $(or $(TRIALS),800) | tee $(O)/overlays/check.log
	! grep "; 0 that ended" $(O)/overlays/check.log
check-dma: $(O)/dma_vu0_test
	$(O)/dma_vu0_test
	$(O)/dma_vu0_test names | python3 -c "import sys; sys.path.insert(0, 'tools'); import eedis as e; src = open('tools/eec.py').read(); \
	bad = [l for l in map(str.split, sys.stdin) if e.name(int(l[0], 16)).split('.')[0] != l[1] or repr(l[1]) not in src.split('VU0_MACRO = {')[1].split('}')[0]]; \
	print('eedis names:', 'ok' if not bad else bad); sys.exit(bool(bad))"
$(O)/vu_direct_test: tests/vu_direct_test.c runtime/hw.c runtime/vu1.c $(HDRS)
	@mkdir -p $(O)
	$(CC) $(CFLAGS) -o $@ tests/vu_direct_test.c runtime/vu1.c -lm
$(O)/vu_vif_test: tests/vu_vif_test.c runtime/vu1.c runtime/vif.c $(HDRS)
	@mkdir -p $(O)
	$(CC) $(CFLAGS) -o $@ tests/vu_vif_test.c runtime/vu1.c runtime/vif.c -lm
# iop.c is linked for one function: the sections nothing here uses are dropped
$(O)/dma_vu0_test: tests/dma_vu0_test.c runtime/dmac.c runtime/vu0_macro.c runtime/iop.c $(HDRS)
	@mkdir -p $(O)
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ tests/dma_vu0_test.c runtime/dmac.c runtime/vu0_macro.c runtime/iop.c -lm
.PHONY: check check-vu check-sched check-direct check-overlays check-dma
