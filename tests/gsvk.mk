# make -f tests/gsvk.mk check: the Vulkan GS against the software GS on synthetic cases
# (tests/gsvk_test.c), in check mode on this PC's GPU. Exit 77 (skipped) without a usable GPU.
# RT=dir builds against another copy of runtime/ (e.g. an older release, to see a case fail).
O  ?= work/gsvk
CC ?= clang
RT ?= runtime
GLSLANG ?= glslangValidator
SHADERS := gs_draw gs_write gs_copy gs_clut gs_selftest
$(O)/gsvk_spv.h: $(wildcard $(RT)/shaders/*)
	mkdir -p $(O)
	for s in $(SHADERS); do $(GLSLANG) -V --target-env vulkan1.2 --vn spv_$$s -o $(O)/$$s.spv.h $(RT)/shaders/$$s.comp > $(O)/$$s.glslang.log || { cat $(O)/$$s.glslang.log; exit 1; }; done
	cat $(SHADERS:%=$(O)/%.spv.h) > $@
$(O)/gsvk_test: tests/gsvk_test.c $(O)/gsvk_spv.h $(wildcard $(RT)/gs*.c $(RT)/gs*.h $(RT)/gif.c)
	$(CC) -O1 -g -Wall -I$(RT) -I$(O) -o $@ tests/gsvk_test.c $(RT)/gs.c $(RT)/gs_mem.c $(RT)/gs_raster.c $(RT)/gif.c $(RT)/gs_vk.c -lvulkan -lm
check: $(O)/gsvk_test
	cd $(O) && ./gsvk_test > gsvk_test.log 2>&1; rc=$$?; grep "^gsvk_test:" gsvk_test.log; exit $$rc
	@echo "again, each draw's workgroups last first (edgeread's overlap only shows then):"
	cd $(O) && PS2_GSVK_REVERSE=1 GSVK_N=1 ./gsvk_test > reverse.log 2>&1; rc=$$?; grep "^gsvk_test:.*\(FAIL\|cases\)" reverse.log; exit $$rc
.PHONY: check
