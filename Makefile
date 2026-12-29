# Builds on Linux with clang, libbpf and libxdp. `make check` builds and tests in a container, from any host.
CLANG ?= clang
CC ?= cc
CFLAGS ?= -O2 -g
BUILD := build
MULTIARCH := $(shell $(CC) -print-multiarch 2>/dev/null)
ALL_CFLAGS := -std=gnu11 -Wall -Wextra -Werror $(CFLAGS)
SOURCES := src/main.c src/histogram.c src/neighbour.c src/packet.c src/udp.c src/xsk.c
HEADERS := $(wildcard src/*.h)

all: $(BUILD)/xdperon-ping

$(BUILD):
	mkdir -p $@

# -g gives the BTF that libbpf reads the map definitions from.
$(BUILD)/xdperon.bpf.o: bpf/xdperon.bpf.c | $(BUILD)
	$(CLANG) -O2 -g -Wall -Werror -target bpf $(if $(MULTIARCH),-I/usr/include/$(MULTIARCH)) -c $< -o $@

$(BUILD)/xdperon-ping: $(SOURCES) $(HEADERS) $(BUILD)/xdperon.bpf.o
	$(CC) $(ALL_CFLAGS) -D_GNU_SOURCE -DXDP_OBJECT='"$(BUILD)/xdperon.bpf.o"' $(SOURCES) -o $@ -lxdp -lbpf

# The unit tests need no Linux headers.
unit: | $(BUILD)
	$(CC) $(ALL_CFLAGS) -fsanitize=address,undefined test/unit.c src/histogram.c src/packet.c -o $(BUILD)/unit
	$(BUILD)/unit

check: unit
	docker build -t xdperon:local .
	docker run --rm --privileged xdperon:local test/namespaces.sh build/xdperon-ping

clean:
	rm -rf $(BUILD)

.PHONY: all unit check clean
