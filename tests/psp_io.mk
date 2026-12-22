# make -f tests/psp_io.mk check: psp/runtime/io.c's path guards and stat (tests/psp_io_test.c), no game or GPU needed
O ?= work/psp_io
CC := $(if $(filter default,$(origin CC)),clang-20,$(CC))
ANTTOOLS ?= third_party/anttools
$(O)/psp_io_test: tests/psp_io_test.c psp/runtime/io.c psp/runtime/kernel.h psp/runtime/cpu.h
	mkdir -p $(O)/inc
	: > $(O)/inc/hle.h
	$(CC) -O1 -g -Wall -Wno-unused-function -I$(O)/inc -Ipsp/runtime -o $@ tests/psp_io_test.c
# utility.c for its save queries only: the sections nothing here uses are dropped
$(O)/psp_save_test: tests/psp_save_test.c psp/runtime/utility.c psp/runtime/kernel.h psp/runtime/cpu.h
	mkdir -p $(O)/inc
	: > $(O)/inc/hle.h
	$(CC) -O1 -g -Wall -Wno-unused-function -ffunction-sections -fdata-sections -Wl,--gc-sections -I$(O)/inc -Ipsp/runtime -I$(ANTTOOLS)/util -o $@ tests/psp_save_test.c $(ANTTOOLS)/util/ant_path.c
check: $(O)/psp_io_test $(O)/psp_save_test
	$(O)/psp_io_test $(O)
	rm -rf $(O)/save && mkdir -p $(O)/save && $(O)/psp_save_test $(O)/save
.PHONY: check
