# The Konami Python 2 layer (python2/DESIGN.md) for a game's Makefile: include it after ps2box.mk.
# Adds python2/runtime/*.c to the game's build and -I python2/runtime. Unit tests: python2/tests/python2.mk.
P2_SRC := $(wildcard $(PS2BOX)/python2/runtime/*.c)
P2_OBJ := $(P2_SRC:$(PS2BOX)/python2/runtime/%.c=$(O)/p2/%.o)
INC    += -I$(PS2BOX)/python2/runtime

$(O)/$(BIN): $(P2_OBJ)
$(O)/p2/%.o: $(PS2BOX)/python2/runtime/%.c $(wildcard $(PS2BOX)/python2/runtime/*.h) $(wildcard $(PS2BOX)/runtime/*.h) gen/image.h
	@mkdir -p $(O)/p2
	$(CC) $(RTFLAGS) -c $< -o $@
