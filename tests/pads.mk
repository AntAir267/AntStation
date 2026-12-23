# make -f tests/pads.mk check: runtime/pads.c against SDL virtual gamepads (no window, no real pads)
SDL3 ?= $(firstword $(wildcard third_party/sdl3/include $(CURDIR)/../*/third_party/sdl3/include))/..
O ?= work/pads
CC ?= clang
$(O)/pads_test: tests/pads_test.c runtime/pads.c runtime/pads.h
	mkdir -p $(O)
	$(CC) -O1 -g -Wall -I$(SDL3)/include -o $@ tests/pads_test.c runtime/pads.c -L$(SDL3)/lib -lSDL3 -lm -Wl,-rpath,$(abspath $(SDL3))/lib
check: $(O)/pads_test
	SDL_VIDEODRIVER=dummy $(O)/pads_test
	SDL_VIDEODRIVER=dummy $(O)/pads_test pedals
.PHONY: check
