# make -f tests/mmi_hl.mk check: PMFHL/PMTHL helpers (runtime/ee.h) and eedis.py's names for them
O ?= work/mmi_hl
CC ?= cc
$(O)/mmi_hl_test: tests/mmi_hl_test.c runtime/ee.h
	mkdir -p $(O)
	$(CC) -O1 -g -Wall -Wno-unused-function -o $@ tests/mmi_hl_test.c
check: $(O)/mmi_hl_test
	$(O)/mmi_hl_test
	python3 -c "import sys; sys.path.insert(0, 'tools'); import eedis as e; \
	ws = {0x70000030 | 1 << 11 | k << 6: n for k, n in enumerate(['pmfhl.lw', 'pmfhl.uw', 'pmfhl.slw', 'pmfhl.lh', 'pmfhl.sh'])}; \
	ws[0x70000031 | 6 << 21] = 'pmthl.lw'; \
	bad = [(hex(w), e.name(w), n) for w, n in ws.items() if e.name(w) != n]; print('eedis names:', 'ok' if not bad else bad); sys.exit(bool(bad))"
.PHONY: check
