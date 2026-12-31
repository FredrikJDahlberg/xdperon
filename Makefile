# Builds on Linux with clang, libbpf and libxdp. `make check` builds and tests in a container, from any host.
CLANG ?= clang
CC ?= cc
CXX ?= c++
CFLAGS ?= -O2 -g
BUILD := build
MULTIARCH := $(shell $(CC) -print-multiarch 2>/dev/null)
ALL_CFLAGS := -std=gnu11 -Wall -Wextra -Werror $(CFLAGS)
CORE := neighbour packet peers xsk
CORE_HEADERS := $(wildcard core/*.h)
CORE_LIBRARY := $(BUILD)/libxdperon.a
TOOL := src/tool.c src/histogram.c
TOOL_HEADERS := src/tool.h src/histogram.h
SOURCES := src/main.c src/udp.c $(TOOL)

all: $(CORE_LIBRARY) $(BUILD)/xdperon-ping

$(BUILD) $(BUILD)/core:
	mkdir -p $@

# -g gives the BTF that libbpf reads the map definitions from.
$(BUILD)/xdperon.bpf.o: core/bpf/xdperon.bpf.c | $(BUILD)
	$(CLANG) -O2 -g -Wall -Werror -target bpf $(if $(MULTIARCH),-I/usr/include/$(MULTIARCH)) -c $< -o $@

# The core, for any program: core/transport.h is its interface, and what links it needs -lxdp -lbpf too. A shared library
# may contain it, and does not export it then.
$(BUILD)/core/%.o: core/%.c $(CORE_HEADERS) | $(BUILD)/core
	$(CC) $(ALL_CFLAGS) -fPIC -fvisibility=hidden -D_GNU_SOURCE -DXDP_OBJECT='"$(BUILD)/xdperon.bpf.o"' -c $< -o $@

$(BUILD)/core/xsk.o: $(BUILD)/xdperon.bpf.o

$(CORE_LIBRARY): $(CORE:%=$(BUILD)/core/%.o)
	rm -f $@
	$(AR) rcs $@ $^

$(BUILD)/xdperon-ping: $(SOURCES) $(wildcard src/*.h) $(CORE_HEADERS) $(CORE_LIBRARY)
	$(CC) $(ALL_CFLAGS) -D_GNU_SOURCE $(SOURCES) $(CORE_LIBRARY) -o $@ -lxdp -lbpf

# A prototype of the same over DPDK, which only this needs: core/dpdk.h is its interface.
DPDK_LIBRARY := $(BUILD)/libxdperon_dpdk.a
DPDK_CFLAGS = $(patsubst -I%,-isystem %,$(or $(shell pkg-config --cflags libdpdk),\
	$(error DPDK is not installed: apt-get install libdpdk-dev pkg-config)))

dpdk: $(DPDK_LIBRARY) $(BUILD)/xdperon-ping-dpdk

$(BUILD)/core/dpdk.o: core/dpdk.c $(CORE_HEADERS) | $(BUILD)/core
	$(CC) $(ALL_CFLAGS) -fPIC -fvisibility=hidden -D_GNU_SOURCE $(DPDK_CFLAGS) -c $< -o $@

$(DPDK_LIBRARY): $(BUILD)/core/dpdk.o $(BUILD)/core/packet.o
	rm -f $@
	$(AR) rcs $@ $^

$(BUILD)/xdperon-ping-dpdk: $(SOURCES) $(wildcard src/*.h) $(CORE_HEADERS) $(CORE_LIBRARY) $(DPDK_LIBRARY)
	$(CC) $(ALL_CFLAGS) -D_GNU_SOURCE -DWITH_DPDK $(SOURCES) $(DPDK_LIBRARY) $(CORE_LIBRARY) -o $@ -lxdp -lbpf \
		$$(pkg-config --libs libdpdk)

# The example of a program on the core alone.
$(BUILD)/datagrams: examples/datagrams.c $(CORE_HEADERS) $(CORE_LIBRARY)
	$(CC) $(ALL_CFLAGS) -D_GNU_SOURCE examples/datagrams.c $(CORE_LIBRARY) -o $@ -lxdp -lbpf

# That the headers and the library work from C++.
$(BUILD)/cplusplus: test/cplusplus.cpp aeron/xdperon_counters.h $(CORE_HEADERS) $(CORE_LIBRARY)
	$(CXX) -std=c++11 -Wall -Wextra -Werror -O2 -g test/cplusplus.cpp $(CORE_LIBRARY) -o $@ -lxdp -lbpf

cplusplus: $(BUILD)/cplusplus
	$(BUILD)/cplusplus

# The transport for Aeron's C driver, and a client to measure it. AERON is an Aeron source tree, of the release that the
# driver is, and AERON_BUILD where CMake built it.
AERON ?= ../aeron
AERON_BUILD ?= $(AERON)/build
# As Aeron's own build reads it.
AERON_VERSION ?= $(or $(shell grep -m 1 -E '^[0-9]+(\.[0-9]+)+' $(AERON)/version.txt),$(error no version in $(AERON)/version.txt))
AERON_INCLUDES := -isystem $(AERON)/aeron-client/src/main/c -isystem $(AERON)/aeron-driver/src/main/c

aeron: $(BUILD)/libxdperon_aeron.so

$(BUILD)/aeron-ping: aeron/ping.c $(TOOL) $(TOOL_HEADERS) | $(BUILD)
	$(CC) $(ALL_CFLAGS) -D_GNU_SOURCE $(AERON_INCLUDES) aeron/ping.c $(TOOL) -o $@ \
		-L$(AERON_BUILD)/lib -Wl,-rpath,$(abspath $(AERON_BUILD))/lib -laeron

# Written only when it changes, so that the transport is built again for another release.
$(BUILD)/aeron-version: always | $(BUILD)
	@echo '$(AERON_VERSION)' | cmp -s - $@ || echo '$(AERON_VERSION)' >$@

$(BUILD)/libxdperon_aeron.so: aeron/transport.c aeron/xdperon_counters.h $(CORE_HEADERS) $(CORE_LIBRARY) $(BUILD)/aeron-version
	$(CC) $(ALL_CFLAGS) -fPIC -shared -fvisibility=hidden -D_GNU_SOURCE $(AERON_INCLUDES) \
		-DAERON_VERSION='"$(AERON_VERSION)"' aeron/transport.c $(CORE_LIBRARY) -o $@ -lxdp -lbpf

$(BUILD)/content: test/content.c test/contents.h $(TOOL) $(TOOL_HEADERS) | $(BUILD)
	$(CC) $(ALL_CFLAGS) -D_GNU_SOURCE $(AERON_INCLUDES) test/content.c $(TOOL) -o $@ \
		-L$(AERON_BUILD)/lib -Wl,-rpath,$(abspath $(AERON_BUILD))/lib -laeron

$(BUILD)/kernel-channels: examples/kernel_channels.c aeron/xdperon_counters.h | $(BUILD)
	$(CC) $(ALL_CFLAGS) -D_GNU_SOURCE $(AERON_INCLUDES) examples/kernel_channels.c -o $@ \
		-L$(AERON_BUILD)/lib -Wl,-rpath,$(abspath $(AERON_BUILD))/lib -laeron

# The transport for tests: it ends the driver at the first misuse of memory, which must have $(CC)'s libasan preloaded.
SANITIZE := -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
aeron-sanitized:
	$(MAKE) aeron BUILD=$(BUILD)/sanitized CFLAGS="-O1 -g $(SANITIZE)"

# And one that says it was built for another release, which the driver must refuse.
aeron-mismatched:
	$(MAKE) aeron BUILD=$(BUILD)/mismatched AERON_VERSION=0.0.0

# From the sources, not the library, so that the memory checker covers the core.
$(BUILD)/socket: test/socket.c test/contents.h core/packet.c core/xsk.c $(CORE_HEADERS) $(BUILD)/xdperon.bpf.o
	$(CC) $(ALL_CFLAGS) $(SANITIZE) -D_GNU_SOURCE -DXDP_OBJECT='"$(BUILD)/xdperon.bpf.o"' \
		test/socket.c core/packet.c core/xsk.c -o $@ -lxdp -lbpf

# The unit tests need no Linux headers.
unit: | $(BUILD)
	$(CC) $(ALL_CFLAGS) -fsanitize=address,undefined test/unit.c core/peers.c core/packet.c src/histogram.c -o $(BUILD)/unit
	$(BUILD)/unit

check: unit
	docker build -t xdperon:local .
	docker run --rm --privileged xdperon:local test/namespaces.sh build/xdperon-ping build/socket \
		build/datagrams

check-dpdk:
	docker build -f Dockerfile.dpdk -t xdperon-dpdk:local .
	docker run --rm --privileged xdperon-dpdk:local test/dpdk.sh build/xdperon-ping-dpdk

clean:
	rm -rf $(BUILD)

.PHONY: always all aeron aeron-sanitized aeron-mismatched cplusplus unit check check-dpdk dpdk clean
