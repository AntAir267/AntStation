# make -f tests/psp_io.mk check: psp/runtime/io.c's path guards and stat (tests/psp_io_test.c), no game or GPU needed
O ?= work/psp_io
CC ?= clang
$(O)/psp_io_test: tests/psp_io_test.c psp/runtime/io.c psp/runtime/kernel.h psp/runtime/cpu.h
	mkdir -p $(O)/inc
	: > $(O)/inc/hle.h
	$(CC) -O1 -g -Wall -Wno-unused-function -I$(O)/inc -Ipsp/runtime -o $@ tests/psp_io_test.c
check: $(O)/psp_io_test
	$(O)/psp_io_test $(O)
.PHONY: check
