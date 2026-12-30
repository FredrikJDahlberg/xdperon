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

# The transport for Aeron's C driver, and a client to measure it. AERON is an Aeron source tree, of the release that the
# driver is, and AERON_BUILD where CMake built it.
AERON ?= ../aeron
AERON_BUILD ?= $(AERON)/build
AERON_SOURCES := aeron/transport.c aeron/peers.c src/packet.c src/xsk.c
AERON_INCLUDES := -isystem $(AERON)/aeron-client/src/main/c -isystem $(AERON)/aeron-driver/src/main/c

aeron: $(BUILD)/libxdperon_aeron.so

$(BUILD)/aeron-ping: aeron/ping.c src/histogram.c src/histogram.h | $(BUILD)
	$(CC) $(ALL_CFLAGS) -D_GNU_SOURCE $(AERON_INCLUDES) aeron/ping.c src/histogram.c -o $@ \
		-L$(AERON_BUILD)/lib -Wl,-rpath,$(abspath $(AERON_BUILD))/lib -laeron

$(BUILD)/libxdperon_aeron.so: $(AERON_SOURCES) $(HEADERS) $(wildcard aeron/*.h) $(BUILD)/xdperon.bpf.o
	$(CC) $(ALL_CFLAGS) -fPIC -shared -fvisibility=hidden -D_GNU_SOURCE -DXDP_OBJECT='"$(BUILD)/xdperon.bpf.o"' \
		$(AERON_INCLUDES) $(AERON_SOURCES) -o $@ -lxdp -lbpf

$(BUILD)/content: test/content.c test/contents.h | $(BUILD)
	$(CC) $(ALL_CFLAGS) -D_GNU_SOURCE $(AERON_INCLUDES) test/content.c -o $@ \
		-L$(AERON_BUILD)/lib -Wl,-rpath,$(abspath $(AERON_BUILD))/lib -laeron

# The transport for tests: it ends the driver at the first misuse of memory, which must have $(CC)'s libasan preloaded.
SANITIZE := -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
aeron-sanitized:
	$(MAKE) aeron BUILD=$(BUILD)/sanitized CFLAGS="-O1 -g $(SANITIZE)"

$(BUILD)/socket: test/socket.c test/contents.h src/packet.c src/xsk.c $(HEADERS) $(BUILD)/xdperon.bpf.o
	$(CC) $(ALL_CFLAGS) $(SANITIZE) -D_GNU_SOURCE -DXDP_OBJECT='"$(BUILD)/xdperon.bpf.o"' \
		test/socket.c src/packet.c src/xsk.c -o $@ -lxdp -lbpf

# The unit tests need no Linux headers.
unit: | $(BUILD)
	$(CC) $(ALL_CFLAGS) -fsanitize=address,undefined test/unit.c aeron/peers.c src/histogram.c src/packet.c -o $(BUILD)/unit
	$(BUILD)/unit

check: unit
	docker build -t xdperon:local .
	docker run --rm --privileged xdperon:local test/namespaces.sh build/xdperon-ping build/socket

clean:
	rm -rf $(BUILD)

.PHONY: all aeron aeron-sanitized unit check clean
