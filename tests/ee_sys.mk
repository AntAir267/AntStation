# make -f tests/ee_sys.mk check: EE timers (hw.c), the newer file protocol and modules from memory (iop.c), the $gp of interrupt handlers
# (kernel.c), eec.py's switch tables
O ?= work/ee_sys
CC ?= clang-20
ifeq ($(origin CC),default)
CC = clang-20
endif
PY ?= $(shell test -x .venv/bin/python && echo .venv/bin/python || echo python3)
CFLAGS = -O1 -g -fsanitize=address,undefined -fno-sanitize=alignment -fno-sanitize-recover=undefined -fno-strict-aliasing -fwrapv -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Iruntime
all: $(O)/ee_timer_test $(O)/ee_files_test $(O)/irq_gp_test
$(O)/ee_timer_test: tests/ee_timer_test.c runtime/hw.c runtime/ee.h
	@mkdir -p $(O)
	$(CC) $(CFLAGS) -o $@ $<
$(O)/ee_files_test: tests/ee_files_test.c runtime/iop.c runtime/iofs.c runtime/iop.h runtime/iofs.h runtime/game.h
	@mkdir -p $(O)
	$(CC) $(CFLAGS) -o $@ $< runtime/iofs.c
$(O)/irq_gp_test: tests/irq_gp_test.c runtime/kernel.c runtime/mem.c $(wildcard runtime/*.h)
	@mkdir -p $(O)
	$(CC) $(CFLAGS) -o $@ $< runtime/mem.c
check: all
	$(O)/ee_timer_test
	$(O)/ee_files_test
	$(O)/irq_gp_test
	$(PY) -I tests/eec_tables_test.py
.PHONY: all check
