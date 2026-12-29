// SPDX-License-Identifier: Apache-2.0
// The AF_XDP socket: one UMEM, its first half for receiving and the rest for sending.
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <errno.h>
#include <linux/if_link.h>
#include <linux/if_xdp.h>
#include <net/if.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <xdp/xsk.h>

#include "transport.h"

#ifndef SO_PREFER_BUSY_POLL
#define SO_PREFER_BUSY_POLL 69
#endif
#ifndef SO_BUSY_POLL_BUDGET
#define SO_BUSY_POLL_BUDGET 70
#endif

enum
{
    FRAME_SIZE = XSK_UMEM__DEFAULT_FRAME_SIZE,
    RX_FRAMES = 2048,
    TX_FRAMES = 2048,
    RING_SIZE = 2048,
    FILL_RING_SIZE = 2 * RX_FRAMES, // see refilling in xsk_poll
    UMEM_SIZE = (RX_FRAMES + TX_FRAMES) * FRAME_SIZE,
    BATCH = 64,
    BIND_ATTEMPTS = 40 // 50 ms apart
};

// The compiled XDP program, so the binary needs no other file. The symbols are global because arm64's linker gives
// local ones of a section one address between them.
__asm__(".section .rodata\n"
        ".global xdp_object, xdp_object_end\n"
        ".hidden xdp_object, xdp_object_end\n"
        ".balign 8\n"
        "xdp_object:\n"
        ".incbin \"" XDP_OBJECT "\"\n"
        "xdp_object_end:\n"
        ".previous\n");
extern const uint8_t xdp_object[] __attribute__((visibility("hidden")));
extern const uint8_t xdp_object_end[] __attribute__((visibility("hidden")));

struct xsk_transport
{
    struct transport base;
    struct bpf_object* program;
    int link;
    struct xsk_umem* umem;
    struct xsk_socket* socket;
    int fd;
    bool busy_poll;
    uint8_t* memory;
    struct xsk_ring_prod fill;
    struct xsk_ring_cons completion;
    struct xsk_ring_cons rx;
    struct xsk_ring_prod tx;
    uint64_t free_frames[TX_FRAMES];
    uint32_t free_count;
    struct packet_address local;
    uint32_t queue;
};

static void reclaim_sent(struct xsk_transport* self)
{
    uint32_t index;
    const uint32_t sent = xsk_ring_cons__peek(&self->completion, BATCH, &index);
    for (uint32_t i = 0; i < sent; ++i)
    {
        self->free_frames[self->free_count++] = *xsk_ring_cons__comp_addr(&self->completion, index + i);
    }
    xsk_ring_cons__release(&self->completion, sent);
}

static void wake_transmit(struct xsk_transport* self)
{
    if (self->busy_poll || xsk_ring_prod__needs_wakeup(&self->tx))
    {
        if (sendto(self->fd, NULL, 0, MSG_DONTWAIT, NULL, 0) < 0 && errno != EAGAIN && errno != EBUSY &&
            errno != ENOBUFS && errno != EINTR && errno != ENETDOWN)
        {
            fail("cannot wake the AF_XDP transmit queue: %s", strerror(errno));
        }
    }
}

static void xsk_poll(struct transport* base, transport_handler handler, void* context)
{
    struct xsk_transport* self = (struct xsk_transport*)base;
    reclaim_sent(self);
    // A sent frame still in the TX ring in copy mode, where the kernel sends at most a batch for each call.
    if (self->free_count < TX_FRAMES)
    {
        wake_transmit(self);
    }
    if (self->busy_poll || xsk_ring_prod__needs_wakeup(&self->fill))
    {
        recvfrom(self->fd, NULL, 0, MSG_DONTWAIT, NULL, NULL);
    }

    uint32_t rx_index;
    const uint32_t received = xsk_ring_cons__peek(&self->rx, BATCH, &rx_index);
    if (received == 0)
    {
        return;
    }
    uint64_t frames[BATCH];
    for (uint32_t i = 0; i < received; ++i)
    {
        const struct xdp_desc* descriptor = xsk_ring_cons__rx_desc(&self->rx, rx_index + i);
        frames[i] = xsk_umem__extract_addr(descriptor->addr);

        struct packet_address from;
        struct packet_address to;
        uint8_t* payload;
        size_t length;
        uint8_t* frame = xsk_umem__get_data(self->memory, xsk_umem__add_offset_to_addr(descriptor->addr));
        if (packet_parse(frame, descriptor->len, &from, &to, &payload, &length) && to.ip == self->local.ip)
        {
            handler(context, &from, payload, length);
        }
    }
    xsk_ring_cons__release(&self->rx, received);

    // There is always room. The kernel shows a received frame before it gives back the frame's place in this ring, so
    // each receive frame can hold two places for a moment.
    uint32_t fill_index;
    if (xsk_ring_prod__reserve(&self->fill, received, &fill_index) != received)
    {
        fail("the fill ring is full");
    }
    for (uint32_t i = 0; i < received; ++i)
    {
        *xsk_ring_prod__fill_addr(&self->fill, fill_index + i) = frames[i] - frames[i] % FRAME_SIZE;
    }
    xsk_ring_prod__submit(&self->fill, received);
}

static bool xsk_send(struct transport* base, const struct packet_address* to, const uint8_t* payload, size_t length)
{
    struct xsk_transport* self = (struct xsk_transport*)base;
    uint32_t index;
    if (self->free_count == 0 || xsk_ring_prod__reserve(&self->tx, 1, &index) != 1)
    {
        reclaim_sent(self);
        wake_transmit(self);
        return false;
    }
    const uint64_t address = self->free_frames[--self->free_count];
    uint8_t* frame = xsk_umem__get_data(self->memory, address);
    memcpy(frame + PACKET_HEADER_LENGTH, payload, length);
    struct xdp_desc* descriptor = xsk_ring_prod__tx_desc(&self->tx, index);
    *descriptor =
        (struct xdp_desc){ .addr = address, .len = (uint32_t)packet_write_headers(frame, &self->local, to, length) };
    xsk_ring_prod__submit(&self->tx, 1);
    wake_transmit(self);
    return true;
}

static void xsk_report(struct transport* base)
{
    struct xsk_transport* self = (struct xsk_transport*)base;
    struct xdp_statistics statistics = { 0 };
    socklen_t length = sizeof(statistics);
    if (getsockopt(self->fd, SOL_XDP, XDP_STATISTICS, &statistics, &length) == 0)
    {
        printf("xsk: rx dropped %llu, rx ring full %llu, fill ring empty %llu, tx invalid %llu\n",
               (unsigned long long)statistics.rx_dropped, (unsigned long long)statistics.rx_ring_full,
               (unsigned long long)statistics.rx_fill_ring_empty_descs,
               (unsigned long long)statistics.tx_invalid_descs);
    }

    const int cpus = libbpf_num_possible_cpus();
    const int arrivals = bpf_object__find_map_fd_by_name(self->program, "arrivals");
    uint64_t* counts = cpus > 0 ? calloc((size_t)cpus, sizeof(*counts)) : NULL;
    if (!counts)
    {
        return;
    }
    // The lookup fails past the map's last queue.
    for (uint32_t queue = 0; bpf_map_lookup_elem(arrivals, &queue, counts) == 0; ++queue)
    {
        uint64_t total = 0;
        for (int cpu = 0; cpu < cpus; ++cpu)
        {
            total += counts[cpu];
        }
        if (total)
        {
            printf("xdp: %llu datagrams arrived on queue %u%s\n", (unsigned long long)total, queue,
                   queue == self->queue ? "" : ", which has no socket: use --queue or steer the flow");
        }
    }
    free(counts);
}

static void xsk_close(struct transport* base)
{
    struct xsk_transport* self = (struct xsk_transport*)base;
    close(self->link); // detaches the program
    xsk_socket__delete(self->socket);
    xsk_umem__delete(self->umem);
    bpf_object__close(self->program);
    munmap(self->memory, UMEM_SIZE);
    free(self);
}

static int print_warning(enum libbpf_print_level level, const char* format, va_list arguments)
{
    return level == LIBBPF_WARN ? vfprintf(stderr, format, arguments) : 0;
}

// Attaches through a link, which the kernel removes with the process however it ends. An XDP program already on the
// interface is left alone and makes this fail.
static void attach_program(struct xsk_transport* self, const struct transport_options* options, int interface)
{
    libbpf_set_print(print_warning);
    self->program = bpf_object__open_mem(xdp_object, (size_t)(xdp_object_end - xdp_object), NULL);
    if (!self->program || bpf_object__load(self->program))
    {
        fail("cannot load the XDP program: %s (run as root)", strerror(errno));
    }
    const uint8_t present = 1;
    if (bpf_map_update_elem(bpf_object__find_map_fd_by_name(self->program, "ports"), &options->local_port, &present,
                            BPF_ANY))
    {
        fail("cannot register the port: %s", strerror(errno));
    }
    LIBBPF_OPTS(bpf_link_create_opts, link_options,
                .flags = options->generic_xdp ? XDP_FLAGS_SKB_MODE : XDP_FLAGS_DRV_MODE);
    const int program = bpf_program__fd(bpf_object__find_program_by_name(self->program, "xdperon"));
    self->link = bpf_link_create(program, interface, BPF_XDP, &link_options);
    if (self->link < 0)
    {
        fail("cannot attach the XDP program to %s: %s%s", options->interface, strerror(errno),
             options->generic_xdp ? "" : " (the kernel log may say why; --generic-xdp avoids the driver)");
    }
}

static void enable_busy_poll(const struct xsk_transport* self, int microseconds)
{
    const int prefer = 1;
    const int budget = BATCH;
    if (setsockopt(self->fd, SOL_SOCKET, SO_PREFER_BUSY_POLL, &prefer, sizeof(prefer)) ||
        setsockopt(self->fd, SOL_SOCKET, SO_BUSY_POLL, &microseconds, sizeof(microseconds)) ||
        setsockopt(self->fd, SOL_SOCKET, SO_BUSY_POLL_BUDGET, &budget, sizeof(budget)))
    {
        fail("cannot enable busy polling: %s", strerror(errno));
    }
}

// Registers the UMEM, stocks the fill ring and binds the socket. Returns a negative errno, with nothing left open.
static int bind_queue(struct xsk_transport* self, const struct transport_options* options)
{
    const struct xsk_umem_config umem_config = {
        .fill_size = FILL_RING_SIZE, .comp_size = RING_SIZE, .frame_size = FRAME_SIZE, .frame_headroom = 0
    };
    // libxdp expects zeroed rings and would otherwise carry on from where a failed attempt left them.
    self->fill = (struct xsk_ring_prod){ 0 };
    self->completion = (struct xsk_ring_cons){ 0 };
    self->rx = (struct xsk_ring_cons){ 0 };
    self->tx = (struct xsk_ring_prod){ 0 };
    int error = xsk_umem__create(&self->umem, self->memory, UMEM_SIZE, &self->fill, &self->completion, &umem_config);
    if (error)
    {
        fail("cannot register the UMEM: %s", strerror(-error));
    }

    // Stocked before the socket is bound, so the driver finds frames at once.
    uint32_t index;
    if (xsk_ring_prod__reserve(&self->fill, RX_FRAMES, &index) != RX_FRAMES)
    {
        fail("cannot stock the fill ring");
    }
    for (uint32_t i = 0; i < RX_FRAMES; ++i)
    {
        *xsk_ring_prod__fill_addr(&self->fill, index + i) = (uint64_t)i * FRAME_SIZE;
    }
    xsk_ring_prod__submit(&self->fill, RX_FRAMES);

    const uint16_t copy = options->copy == COPY_ZERO ? XDP_ZEROCOPY : options->copy == COPY_FORCE ? XDP_COPY : 0;
    const struct xsk_socket_config config = { .rx_size = RING_SIZE,
                                              .tx_size = RING_SIZE,
                                              .libbpf_flags = XSK_LIBBPF_FLAGS__INHIBIT_PROG_LOAD,
                                              .bind_flags = (uint16_t)(XDP_USE_NEED_WAKEUP | copy) };
    error = xsk_socket__create(&self->socket, options->interface, options->queue, self->umem, &self->rx, &self->tx,
                               &config);
    if (error)
    {
        xsk_umem__delete(self->umem);
    }
    return error;
}

struct transport* xsk_open(const struct transport_options* options)
{
    struct xsk_transport* self = calloc(1, sizeof(*self));
    if (!self)
    {
        fail("out of memory");
    }
    self->base = (struct transport){ xsk_poll, xsk_send, xsk_report, xsk_close };
    self->queue = options->queue;
    self->local.ip = options->local_ip;
    self->local.port = options->local_port;

    const int interface = (int)if_nametoindex(options->interface);
    struct ifreq request = { 0 };
    strncpy(request.ifr_name, options->interface, IFNAMSIZ - 1);
    const int any = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (interface == 0 || any < 0 || ioctl(any, SIOCGIFHWADDR, &request))
    {
        fail("cannot read the address of %s: %s", options->interface, strerror(errno));
    }
    close(any);
    memcpy(self->local.mac, request.ifr_hwaddr.sa_data, PACKET_MAC_LENGTH);

    // Some drivers accept a zero-copy socket only once a program is attached.
    attach_program(self, options, interface);

    self->memory = mmap(NULL, UMEM_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
    if (self->memory == MAP_FAILED)
    {
        fail("cannot allocate the UMEM: %s", strerror(errno));
    }
    for (uint32_t i = 0; i < TX_FRAMES; ++i)
    {
        self->free_frames[self->free_count++] = (uint64_t)(RX_FRAMES + i) * FRAME_SIZE;
    }

    // The kernel lets go of the queue a moment after an earlier process's socket is closed.
    int error;
    for (int attempt = 0; (error = bind_queue(self, options)) == -EBUSY && attempt < BIND_ATTEMPTS; ++attempt)
    {
        nanosleep(&(struct timespec){ .tv_nsec = 50000000 }, NULL);
    }
    if (error)
    {
        fail("cannot bind an AF_XDP socket to %s queue %u: %s", options->interface, options->queue, strerror(-error));
    }
    self->fd = xsk_socket__fd(self->socket);
    if (options->busy_poll_us)
    {
        enable_busy_poll(self, options->busy_poll_us);
        self->busy_poll = true;
    }
    if (bpf_map_update_elem(bpf_object__find_map_fd_by_name(self->program, "sockets"), &self->queue, &self->fd,
                            BPF_ANY))
    {
        fail("cannot register the socket: %s", strerror(errno));
    }

    struct xdp_options bound = { 0 };
    socklen_t length = sizeof(bound);
    getsockopt(self->fd, SOL_XDP, XDP_OPTIONS, &bound, &length);
    printf("xsk: %s queue %u, %s XDP, %s\n", options->interface, options->queue,
           options->generic_xdp ? "generic" : "native", bound.flags & XDP_OPTIONS_ZEROCOPY ? "zero-copy" : "copy mode");
    return &self->base;
}
