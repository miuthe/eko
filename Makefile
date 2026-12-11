# eKo: cross-compile for QNX OS 8.0 x86_64.
# Run "source ~/qnx800/qnxsdp-env.sh" first.

CC      := qcc -Vgcc_ntox86_64
CFLAGS  := -std=c11 -D_QNX_SOURCE -Wall -Wextra -O2 -g -Isrc/common
LDLIBS  := -lm
HOSTCC  ?= gcc

OUT     := build/x86_64
COMMON  := $(addprefix src/common/,config.c fault.c ini.c sensor.c)
WORKER  := $(wildcard src/workers/*.c) src/common/ctlnode.c
HEADERS := $(wildcard src/common/*.h src/workers/*.h)
BINS    := $(addprefix $(OUT)/,hello eko-worker ekod ekoctl eko-tui i2c-probe can-monitor demo-ecu)

.PHONY: all test clean check-sdp

all: check-sdp $(BINS)

check-sdp:
	@command -v qcc >/dev/null || { echo "qcc not found: run 'source ~/qnx800/qnxsdp-env.sh' first"; exit 1; }

$(OUT):
	mkdir -p $@

$(OUT)/hello:       src/hello/hello.c
$(OUT)/eko-worker: $(WORKER) $(COMMON)
$(OUT)/ekod:       src/ekod/ekod.c src/common/ctlnode.c src/common/ini.c
$(OUT)/ekoctl:     src/tools/ekoctl.c
$(OUT)/eko-tui:    src/tools/eko_tui.c
$(OUT)/i2c-probe:   src/tools/i2c_probe.c
$(OUT)/can-monitor: src/tools/can_monitor.c
$(OUT)/demo-ecu:    src/demo/demo_ecu.c

$(BINS): $(HEADERS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $(filter %.c,$^) $(LDLIBS)

# Host-side unit test of the portable code (no QNX needed).
test: tests/test_sensor.c $(COMMON) $(HEADERS)
	mkdir -p build/host
	$(HOSTCC) -std=c11 -D_GNU_SOURCE -Wall -Wextra -Isrc/common -o build/host/test_sensor $(filter %.c,$^) -lm
	./build/host/test_sensor

clean:
	rm -rf build
