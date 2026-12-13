# PulseGuard - QNX 8.0 build with the QNX SDP toolchain (qcc).
#
#   source ~/qnx800/qnxsdp-env.sh      # sets QNX_HOST / QNX_TARGET, puts qcc on PATH
#   make -C qnx                        # x86_64 (QEMU target)
#   make -C qnx ARCH=aarch64le         # Raspberry Pi 4/5 and other ARM boards
#
# Output: qnx/build/<arch>/{pulseguardd,pg_watch,pg_demo,pg_noisy,pg_exporter,test_core}
ARCH    ?= x86_64
ifeq ($(ARCH),x86_64)
  VARIANT := gcc_ntox86_64
else
  VARIANT := gcc_ntoaarch64le
endif
CC      := qcc -V$(VARIANT)
ROOT    := ..
CFLAGS  := -O2 -g -std=gnu11 -D_QNX_SOURCE -Wall -Wextra -Wno-unused-parameter \
           -I$(ROOT)/include -I$(ROOT)/src
LDLIBS  := -lm
B       := build/$(ARCH)
CORE    := $(ROOT)/src/core/pg_model.c $(ROOT)/src/pgd_core.c $(ROOT)/src/client.c

.PHONY: all clean
all: $(B)/pulseguardd $(B)/pg_watch $(B)/pg_demo $(B)/pg_noisy $(B)/pg_exporter $(B)/test_core

$(B):
	mkdir -p $@
$(B)/pulseguardd: $(ROOT)/src/qnx/pulseguardd_qnx.c $(CORE) | $(B)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(B)/pg_watch: $(ROOT)/src/qnx/pg_watch.c | $(B)
	$(CC) $(CFLAGS) -o $@ $^
$(B)/pg_demo: $(ROOT)/src/tools/pg_demo.c $(ROOT)/src/client.c | $(B)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
$(B)/pg_noisy: $(ROOT)/src/tools/pg_noisy.c | $(B)
	$(CC) $(CFLAGS) -o $@ $^
$(B)/pg_exporter: $(ROOT)/src/tools/pg_exporter.c | $(B)
	$(CC) $(CFLAGS) -o $@ $^ -lsocket
$(B)/test_core: $(ROOT)/tests/test_core.c $(CORE) | $(B)
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)
clean:
	rm -rf build
