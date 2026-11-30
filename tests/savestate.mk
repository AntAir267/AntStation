# make -f tests/savestate.mk check: runtime/savestate.c's file format
O ?= work/savestate
CC ?= cc
$(O)/savestate_test: tests/savestate_test.c runtime/savestate.c runtime/savestate.h
	mkdir -p $(O)
	$(CC) -O1 -g -Wall -o $@ tests/savestate_test.c runtime/savestate.c
check: $(O)/savestate_test
	$(O)/savestate_test $(O)
.PHONY: check
