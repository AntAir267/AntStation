# make -f tests/gsvk.mk check: the Vulkan GS against the software GS on synthetic cases
# (tests/gsvk_test.c), in check mode on this PC's GPU. Exit 77 (skipped) without a usable GPU.
# RT=dir builds against another copy of runtime/ (e.g. an older release, to see a case fail), whose ps2box.mk lies beside it.
O  ?= work/gsvk
CC ?= clang
RT ?= runtime
GLSLANG ?= glslangValidator
SHADERS := $(shell sed -n 's/^GSVK_SHADERS := //p' $(RT)/../ps2box.mk)
$(if $(SHADERS),,$(error no GSVK_SHADERS in $(RT)/../ps2box.mk))
TINY := -DMAX_CMDS=64u -DMAX_PRIMS=48u -DMAX_SETUPS=6u -DMAX_DATA=1000u -DBATCH_PRIMS=40u -DMAX_BINS=40000u -DFLUSH_CMDS=6u -DCLUT_VERS=4u
CASES := $(wildcard tests/gsvk_cases_*.h)
$(O)/gsvk_spv.h: $(wildcard $(RT)/shaders/*)
	mkdir -p $(O)
	for s in $(SHADERS); do $(GLSLANG) -V --target-env vulkan1.2 --vn spv_$$s -o $(O)/$$s.spv.h $(RT)/shaders/$$s.comp > $(O)/$$s.glslang.log || { cat $(O)/$$s.glslang.log; exit 1; }; done
	cat $(SHADERS:%=$(O)/%.spv.h) > $@
$(O)/gsvk_test: tests/gsvk_test.c $(CASES) $(O)/gsvk_spv.h $(wildcard $(RT)/gs*.c $(RT)/gs*.h $(RT)/gif.c)
	$(CC) -O1 -g -Wall -DCHECK_LOGS=1000000000u -I$(RT) -I$(O) -o $@ tests/gsvk_test.c $(RT)/gs.c $(RT)/gs_mem.c $(RT)/gs_raster.c $(RT)/gif.c $(RT)/gs_vk.c -lvulkan -lm
check: $(O)/gsvk_test
	cd $(O) && ./gsvk_test > gsvk_test.log 2>&1; rc=$$?; grep "^gsvk_test:" gsvk_test.log; exit $$rc
	@echo "again, each draw's workgroups last first (edgeread's overlap only shows then):"
	cd $(O) && PS2_GSVK_REVERSE=1 GSVK_N=1 ./gsvk_test > reverse.log 2>&1; rc=$$?; grep "^gsvk_test:.*\(FAIL\|cases\)" reverse.log; exit $$rc
	@echo "again with tiny arrays, so runs end anywhere, uploads split in the middle of a row and the CLUTs go round:"
	$(MAKE) -s -f tests/gsvk.mk O=$(O)/small CC="$(CC) $(TINY)" $(O)/small/gsvk_test
	cd $(O)/small && GSVK_N=200 ./gsvk_test > small.log 2>&1; rc=$$?; grep "^gsvk_test:.*\(FAIL\|cases\)" small.log; exit $$rc
.PHONY: check
