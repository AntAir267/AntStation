# make -f tests/vu.mk check: the vector units (vu_vif_test.c), DMA chains, the MFIFO, VU0 macro words and sceSifLoadElf (dma_vu0_test.c)
O ?= work/vu
CC := $(if $(filter default,$(origin CC)),clang-20,$(CC))
CFLAGS = -O1 -g -fno-strict-aliasing -fwrapv -march=x86-64-v2 -Wall -Wno-unused-function -Iruntime -Ithird_party/anttools/util
HDRS = $(wildcard runtime/*.h)
check: check-vu check-dma
SHELL = bash
.SHELLFLAGS = -o pipefail -c
check-vu: $(O)/vu_vif_test
	$(O)/vu_vif_test | grep -v ^PASS
check-dma: $(O)/dma_vu0_test
	$(O)/dma_vu0_test
	$(O)/dma_vu0_test names | python3 -c "import sys; sys.path.insert(0, 'tools'); import eedis as e; src = open('tools/eec.py').read(); \
	bad = [l for l in map(str.split, sys.stdin) if e.name(int(l[0], 16)).split('.')[0] != l[1] or repr(l[1]) not in src.split('VU0_MACRO = {')[1].split('}')[0]]; \
	print('eedis names:', 'ok' if not bad else bad); sys.exit(bool(bad))"
$(O)/vu_vif_test: tests/vu_vif_test.c runtime/vu1.c runtime/vif.c $(HDRS)
	@mkdir -p $(O)
	$(CC) $(CFLAGS) -o $@ tests/vu_vif_test.c runtime/vu1.c runtime/vif.c -lm
# iop.c is linked for one function: the sections nothing here uses are dropped
$(O)/dma_vu0_test: tests/dma_vu0_test.c runtime/dmac.c runtime/vu0_macro.c runtime/iop.c $(HDRS)
	@mkdir -p $(O)
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -Wl,--gc-sections -o $@ tests/dma_vu0_test.c runtime/dmac.c runtime/vu0_macro.c runtime/iop.c -lm
.PHONY: check check-vu check-dma
