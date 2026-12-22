# make -f tests/hang.mk check: the hang watch (runtime/hang.c), about 6 s
O  ?= work/hang
CC ?= clang
$(O)/hang_test: tests/hang_test.c runtime/hang.c runtime/hang.h
	mkdir -p $(O)
	$(CC) -O1 -g -Wall -Wextra -o $@ tests/hang_test.c runtime/hang.c -lpthread
check: $(O)/hang_test
	cd $(O) && export ANTSTATION_HANG=1; for m in play frozen resume; do ./hang_test $$m 2> $$m.log & done; \
	  ANTSTATION_HANG=0 ./hang_test frozen 2> off.log & \
	  ANTSTATION_HANG_TEST=1 timeout 5 ./hang_test stop 2> stop.log & wait
	@cd $(O) && test ! -s play.log && test ! -s off.log && \
	  grep -q '^\[HANG\] no flip for 1 s (flips so far: 60)' frozen.log && grep -q '^\[HANG\] still no flip after' frozen.log && ! grep -q resumed frozen.log && \
	  grep -q '^\[HANG\] no flip for 1 s' resume.log && grep -q '^\[HANG\] flips resumed after' resume.log && \
	  grep -q '^hang test:' stop.log && grep -q '^\[HANG\] no flip for 1 s' stop.log && \
	  echo "hang test: 5 cases, 0 failed" || { echo "hang test: FAILED"; head -5 *.log; exit 1; }
.PHONY: check
