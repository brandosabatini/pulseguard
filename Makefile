# PulseGuard - host (POSIX) build. For the QNX 8.0 build see qnx/Makefile.
CC      ?= cc
CFLAGS  ?= -O2 -g
CFLAGS  += -std=c11 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Wshadow -Wno-unused-parameter \
           -Iinclude -Isrc
LDLIBS  += -lm -lpthread
UNAME   := $(shell uname -s)
ifeq ($(UNAME),Linux)
LDLIBS  += -lrt
endif
B       := build/host
CORE    := src/core/pg_model.c src/pgd_core.c src/client.c

BINS    := $(B)/pulseguardd $(B)/pg_demo $(B)/pg_noisy $(B)/pg_exporter $(B)/test_core

.PHONY: all test asan qnx-check clean demo
all: $(BINS)

$(B):
	mkdir -p $@

$(B)/pulseguardd: src/posix/pulseguardd_posix.c $(CORE) | $(B)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(B)/pg_demo: src/tools/pg_demo.c src/client.c | $(B)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(B)/pg_noisy: src/tools/pg_noisy.c | $(B)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(B)/pg_exporter: src/tools/pg_exporter.c | $(B)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(B)/test_core: tests/test_core.c $(CORE) | $(B)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

test: $(B)/test_core
	./$(B)/test_core

# AddressSanitizer + UndefinedBehaviorSanitizer run of the test-suite
asan:
	mkdir -p build/asan
	$(CC) -std=c11 -D_POSIX_C_SOURCE=200809L -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
	  -Wall -Wextra -Iinclude -Isrc -o build/asan/test_core tests/test_core.c $(CORE) $(LDLIBS)
	UBSAN_OPTIONS=halt_on_error=1 ./build/asan/test_core

# Type-check the QNX-only sources against minimal stand-in headers (no SDP needed).
# This catches typos and type errors; the real build uses qcc (qnx/Makefile).
qnx-check:
	for f in src/qnx/pulseguardd_qnx.c src/qnx/pg_watch.c src/tools/pg_demo.c src/tools/pg_noisy.c src/tools/pg_exporter.c; do \
	  $(CC) -std=c11 -D_POSIX_C_SOURCE=200809L -D__QNXNTO__ -Wall -Wextra -Wno-unused-parameter -Werror \
	    -Itools/qnx-stubs -Iinclude -Isrc -fsyntax-only $$f || exit 1; done
	@echo "qnx-check: QNX sources type-check against stubs"

demo: all
	./scripts/run-host-demo.sh

clean:
	rm -rf build
