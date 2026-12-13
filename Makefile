# TwinPath: build for QNX 8.0 with qcc from SDP 8.0.
# First open the SDP environment (source qnxsdp-env.sh, or qnxsdp-env.bat on Windows), then: make
ARCH    ?= x86_64
OUT     := build/$(ARCH)
CC      := qcc -Vgcc_nto$(ARCH)
CFLAGS  ?= -O2 -g -Wall -Wextra -std=gnu11

all: $(OUT)/twinpath $(OUT)/relay $(OUT)/breaker $(OUT)/tpsup $(OUT)/tpview $(OUT)/test_prp

$(OUT)/twinpath: src/twinpath.c src/prp.c src/prp.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ src/twinpath.c src/prp.c -lsocket

$(OUT)/relay: apps/relay.c apps/trip.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ apps/relay.c

$(OUT)/breaker: apps/breaker.c apps/trip.h apps/view.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ apps/breaker.c

$(OUT)/tpsup: apps/tpsup.c | $(OUT)
	$(CC) $(CFLAGS) -o $@ apps/tpsup.c

$(OUT)/tpview: apps/tpview.c apps/view.h | $(OUT)
	$(CC) $(CFLAGS) -o $@ apps/tpview.c -lsocket

$(OUT)/test_prp: tests/test_prp.c src/prp.c src/prp.h | $(OUT)
	$(CC) $(CFLAGS) -Isrc -o $@ tests/test_prp.c src/prp.c

$(OUT):
	mkdir -p $(OUT)

clean:
	rm -rf build

.PHONY: all clean
