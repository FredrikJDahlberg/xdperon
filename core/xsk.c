// SPDX-License-Identifier: Apache-2.0
// AF_XDP sockets: one for each queue to receive from, with a UMEM of its own, and the first one also sends. Nothing here
// ends the process, so that a program can be told about a failure and carry on.
#include <arpa/inet.h>
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/bpf.h>
#include <linux/ethtool.h>
#include <linux/if_link.h>
#include <linux/if_xdp.h>
#include <linux/sockios.h>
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

#include "capture.h"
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
    FILL_RING_SIZE = 2 * RX_FRAMES, // see refilling in receive
    BATCH = 64,
    BIND_ATTEMPTS = 40, // 50 ms apart
    DROP_FILES = 3,
    MAX_FRAME = FRAME_SIZE - XDP_PACKET_HEADROOM, // that can be received: the XDP program has the same number
    IP_AND_UDP_LENGTH = 28,
    ETHERNET_MTU = 1500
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

// The key of the XDP program's map of addresses to redirect.
struct endpoint
{
    uint32_t ip;
    uint16_t port;
    uint16_t vlan; // network byte order too
};

// The interface's own counts of packets that it had no room for. Drivers differ in which they use.
static const char* const drop_files[DROP_FILES] = { "rx_dropped", "rx_missed_errors", "rx_over_errors" };

static __thread char error_message[256];

struct queue
{
    struct xsk_ring_cons rx;
    struct xsk_ring_prod fill;
    struct xsk_ring_cons completion; // of what the first queue sent
    uint8_t* memory;                 // the UMEM: RX_FRAMES, and the first queue's TX_FRAMES after them
    size_t size;
    int fd;
    uint32_t id;
    struct xsk_umem* umem;
    struct xsk_socket* socket;
};

struct transport
{
    struct bpf_object* program;
    int endpoints;
    int strays;
    uint64_t* per_cpu; // room to read a map's value for each CPU
    int cpus;
    int link;
    int flags; // the interface's, an open file, or -1
    bool zero_copy; // on all queues
    bool busy_poll;
    struct queue queues[XSK_MAX_QUEUES];
    uint32_t queue_count;
    struct xsk_ring_prod tx; // of the first queue
    uint64_t free_frames[TX_FRAMES];
    uint32_t free_count;
    struct packet_address local;
    uint16_t vlan; // or 0
    struct capture* capture; // or NULL
    int capture_interface;
    size_t max_payload;
    char description[96];
    uint64_t damaged;
    uint64_t full;
    uint64_t wake_failures;
    int wake_error;        // the last one
    int drops[DROP_FILES]; // open files, or -1
    uint64_t drop_counts[DROP_FILES]; // last read: they cannot be when the interface is gone
    uint64_t drops_before;            // when the transport was opened
};

__attribute__((format(printf, 1, 2))) static bool failed(const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(error_message, sizeof(error_message), format, arguments);
    va_end(arguments);
    return false;
}

const char* xsk_error(void)
{
    return error_message;
}

// Takes back all that there is: less, and many streams would run out of buffers that the card is done with.
static void reclaim_sent(struct transport* self)
{
    struct xsk_ring_cons* completion = &self->queues[0].completion;
    uint32_t index;
    const uint32_t sent = xsk_ring_cons__peek(completion, TX_FRAMES, &index);
    for (uint32_t i = 0; i < sent; ++i)
    {
        self->free_frames[self->free_count++] = *xsk_ring_cons__comp_addr(completion, index + i);
    }
    xsk_ring_cons__release(completion, sent);
}

static void wake_transmit(struct transport* self)
{
    if (self->busy_poll || xsk_ring_prod__needs_wakeup(&self->tx))
    {
        if (sendto(self->queues[0].fd, NULL, 0, MSG_DONTWAIT, NULL, 0) < 0 && errno != EAGAIN && errno != EBUSY &&
            errno != ENOBUFS && errno != EINTR && errno != ENETDOWN)
        {
            ++self->wake_failures;
            self->wake_error = errno;
        }
    }
}

static bool is_captured(const struct transport* self)
{
    return self->capture && capture_is_on(self->capture);
}

static uint64_t real_time_ns(void)
{
    struct timespec time;
    clock_gettime(CLOCK_REALTIME, &time);
    return (uint64_t)time.tv_sec * 1000000000u + (uint64_t)time.tv_nsec;
}

static void receive(struct transport* self, struct queue* queue, transport_handler handler, void* context)
{
    if (self->busy_poll || xsk_ring_prod__needs_wakeup(&queue->fill))
    {
        recvfrom(queue->fd, NULL, 0, MSG_DONTWAIT, NULL, NULL);
    }

    uint32_t rx_index;
    const uint32_t received = xsk_ring_cons__peek(&queue->rx, BATCH, &rx_index);
    if (received == 0)
    {
        return;
    }
    uint64_t frames[BATCH];
    const bool captured = is_captured(self);
    const uint64_t time_ns = captured ? real_time_ns() : 0;
    for (uint32_t i = 0; i < received; ++i)
    {
        const struct xdp_desc* descriptor = xsk_ring_cons__rx_desc(&queue->rx, rx_index + i);
        frames[i] = xsk_umem__extract_addr(descriptor->addr);

        struct packet_address from;
        struct packet_address to;
        uint8_t* payload;
        size_t length;
        uint16_t vlan;
        size_t frame_length = descriptor->len;
        uint8_t* frame = xsk_umem__get_data(queue->memory, xsk_umem__add_offset_to_addr(descriptor->addr));
        if (captured)
        {
            capture_add(self->capture, self->capture_interface, false, frame, frame_length, time_ns);
        }
        frame = packet_untag(frame, &frame_length, &vlan);
        if (packet_parse(frame, frame_length, &from, &to, &payload, &length) && to.ip == self->local.ip &&
            vlan == self->vlan)
        {
            // The kernel would have checked this, but XDP comes before it.
            if (packet_intact(frame))
            {
                handler(context, &from, &to, payload, length);
            }
            else
            {
                ++self->damaged;
            }
        }
    }
    xsk_ring_cons__release(&queue->rx, received);

    // There is always room. The kernel shows a received frame before it gives back the frame's place in this ring, so
    // each receive frame can hold two places for a moment.
    uint32_t fill_index;
    if (xsk_ring_prod__reserve(&queue->fill, received, &fill_index) != received)
    {
        abort();
    }
    for (uint32_t i = 0; i < received; ++i)
    {
        *xsk_ring_prod__fill_addr(&queue->fill, fill_index + i) = frames[i] - frames[i] % FRAME_SIZE;
    }
    xsk_ring_prod__submit(&queue->fill, received);
}

void xsk_poll(struct transport* self, transport_handler handler, void* context)
{
    reclaim_sent(self);
    // A sent frame still in the TX ring in copy mode, where the kernel sends at most a batch for each call.
    if (self->free_count < TX_FRAMES)
    {
        wake_transmit(self);
    }
    for (uint32_t i = 0; i < self->queue_count; ++i)
    {
        receive(self, &self->queues[i], handler, context);
    }
}

bool xsk_has_room(struct transport* self, uint32_t count)
{
    if (self->free_count < count)
    {
        reclaim_sent(self);
    }
    if (self->free_count < count)
    {
        ++self->full;
        wake_transmit(self);
        return false;
    }
    return true;
}

bool xsk_queue(struct transport* self, uint16_t from_port, uint8_t type_of_service, const struct packet_address* to,
               const uint8_t* payload, size_t length)
{
    if (length > self->max_payload || !xsk_has_room(self, 1))
    {
        return false;
    }
    // There is always a place, as the ring has one for each send buffer.
    uint32_t index;
    if (xsk_ring_prod__reserve(&self->tx, 1, &index) != 1)
    {
        abort();
    }
    struct packet_address from = self->local;
    from.port = from_port;
    const uint64_t address = self->free_frames[--self->free_count];
    uint8_t* frame = xsk_umem__get_data(self->queues[0].memory, address);
    const size_t before = self->vlan ? PACKET_TAG_LENGTH : 0;
    memcpy(frame + before + PACKET_HEADER_LENGTH, payload, length);
    struct xdp_desc* descriptor = xsk_ring_prod__tx_desc(&self->tx, index);
    const size_t frame_length = before + packet_write_headers(frame + before, &from, to, type_of_service, length);
    if (self->vlan)
    {
        packet_tag(frame, self->vlan);
    }
    if (is_captured(self))
    {
        capture_add(self->capture, self->capture_interface, true, frame, frame_length, real_time_ns());
    }
    *descriptor = (struct xdp_desc){ .addr = address, .len = (uint32_t)frame_length };
    xsk_ring_prod__submit(&self->tx, 1);
    return true;
}

void xsk_flush(struct transport* self)
{
    wake_transmit(self);
}

bool xsk_send(struct transport* self, const struct packet_address* to, const uint8_t* payload, size_t length)
{
    if (!xsk_queue(self, self->local.port, 0, to, payload, length))
    {
        return false;
    }
    xsk_flush(self);
    return true;
}

bool xsk_add_port(struct transport* self, uint16_t port)
{
    const struct endpoint endpoint = { .ip = self->local.ip, .port = port, .vlan = htons(self->vlan) };
    const uint8_t present = 1;
    return bpf_map_update_elem(self->endpoints, &endpoint, &present, BPF_ANY) == 0 ||
           failed("cannot register the port: %s", strerror(errno));
}

void xsk_remove_port(struct transport* self, uint16_t port)
{
    const struct endpoint endpoint = { .ip = self->local.ip, .port = port, .vlan = htons(self->vlan) };
    bpf_map_delete_elem(self->endpoints, &endpoint);
}

// The kernel's values of a per-CPU map entry, added up.
static bool read_sum(const struct transport* self, int map, uint32_t key, uint64_t* total)
{
    *total = 0;
    if (bpf_map_lookup_elem(map, &key, self->per_cpu) != 0)
    {
        return false;
    }
    for (int cpu = 0; cpu < self->cpus; ++cpu)
    {
        *total += self->per_cpu[cpu];
    }
    return true;
}

// The kernel's counts of all the sockets, added up.
static struct xdp_statistics read_statistics(const struct transport* self)
{
    struct xdp_statistics total = { 0 };
    for (uint32_t i = 0; i < self->queue_count; ++i)
    {
        struct xdp_statistics one = { 0 };
        socklen_t length = sizeof(one);
        getsockopt(self->queues[i].fd, SOL_XDP, XDP_STATISTICS, &one, &length);
        total.rx_dropped += one.rx_dropped;
        total.rx_ring_full += one.rx_ring_full;
        total.rx_fill_ring_empty_descs += one.rx_fill_ring_empty_descs;
        total.tx_invalid_descs += one.tx_invalid_descs;
    }
    return total;
}

// Read from files, as asking over netlink would wait for whoever is changing a network setting.
static uint64_t read_interface_drops(struct transport* self)
{
    uint64_t total = 0;
    for (int i = 0; i < DROP_FILES; ++i)
    {
        char text[32];
        const ssize_t length = self->drops[i] < 0 ? -1 : pread(self->drops[i], text, sizeof(text) - 1, 0);
        if (length > 0)
        {
            text[length] = '\0';
            self->drop_counts[i] = strtoull(text, NULL, 10);
        }
        total += self->drop_counts[i];
    }
    return total;
}

// The kernel detaches the link when the interface goes, and it stays so if one of the same name comes. A question that
// fails is no sign of trouble.
static enum xsk_state read_state(const struct transport* self)
{
    struct bpf_link_info link = { 0 };
    uint32_t length = sizeof(link);
    if (bpf_obj_get_info_by_fd(self->link, &link, &length) == 0 && link.xdp.ifindex == 0)
    {
        return XSK_LOST;
    }
    char text[32];
    const ssize_t read = self->flags < 0 ? -1 : pread(self->flags, text, sizeof(text) - 1, 0);
    if (read > 0)
    {
        text[read] = '\0';
        if (!(strtoul(text, NULL, 16) & IFF_UP))
        {
            return XSK_DOWN;
        }
    }
    return self->zero_copy ? XSK_ZERO_COPY : XSK_COPYING;
}

static void open_interface_files(struct transport* self, const char* interface)
{
    for (int i = 0; i < DROP_FILES; ++i)
    {
        char path[128];
        snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/%s", interface, drop_files[i]);
        self->drops[i] = open(path, O_RDONLY | O_CLOEXEC);
    }
    self->drops_before = read_interface_drops(self);
    char path[128];
    snprintf(path, sizeof(path), "/sys/class/net/%s/flags", interface);
    self->flags = open(path, O_RDONLY | O_CLOEXEC);
}

static bool has_queue(const struct transport* self, uint32_t id)
{
    for (uint32_t i = 0; i < self->queue_count; ++i)
    {
        if (self->queues[i].id == id)
        {
            return true;
        }
    }
    return false;
}

void xsk_count(struct transport* self, struct xsk_counts* counts)
{
    const struct xdp_statistics statistics = read_statistics(self);
    *counts = (struct xsk_counts){ .state = read_state(self),
                                   .wake_failures = self->wake_failures,
                                   .damaged = self->damaged,
                                   .full = self->full,
                                   .dropped = statistics.rx_dropped + statistics.rx_ring_full,
                                   .interface_dropped = read_interface_drops(self) - self->drops_before };
    read_sum(self, self->strays, 0, &counts->strays);
}

void xsk_report(struct transport* self)
{
    const struct xdp_statistics statistics = read_statistics(self);
    printf("xsk: rx dropped %llu, rx ring full %llu, fill ring empty %llu, tx invalid %llu\n",
           (unsigned long long)statistics.rx_dropped, (unsigned long long)statistics.rx_ring_full,
           (unsigned long long)statistics.rx_fill_ring_empty_descs, (unsigned long long)statistics.tx_invalid_descs);
    printf("xsk: the interface dropped %llu packets, of any traffic\n",
           (unsigned long long)(read_interface_drops(self) - self->drops_before));
    if (self->damaged)
    {
        printf("xsk: dropped %llu datagrams with a wrong checksum\n", (unsigned long long)self->damaged);
    }
    if (self->wake_failures)
    {
        printf("xsk: waking the transmit queue failed %llu times, last with: %s\n",
               (unsigned long long)self->wake_failures, strerror(self->wake_error));
    }

    const int arrivals = bpf_object__find_map_fd_by_name(self->program, "arrivals");
    uint64_t total;
    // The lookup fails past the map's last queue.
    for (uint32_t id = 0; read_sum(self, arrivals, id, &total); ++id)
    {
        if (total)
        {
            printf("xdp: %llu datagrams arrived on queue %u%s\n", (unsigned long long)total, id,
                   has_queue(self, id) ? "" : ", which has no socket: use --queue or steer the flow");
        }
    }
}

const char* xsk_description(const struct transport* self)
{
    return self->description;
}

size_t xsk_max_payload(const struct transport* self)
{
    return self->max_payload;
}

void xsk_close(struct transport* self)
{
    if (self->link >= 0)
    {
        close(self->link); // detaches the program
    }
    for (uint32_t i = 0; i < self->queue_count; ++i)
    {
        struct queue* queue = &self->queues[i];
        xsk_socket__delete(queue->socket);
        if (queue->umem)
        {
            xsk_umem__delete(queue->umem);
        }
        if (queue->memory)
        {
            munmap(queue->memory, queue->size);
        }
    }
    for (int i = 0; i < DROP_FILES; ++i)
    {
        if (self->drops[i] >= 0)
        {
            close(self->drops[i]);
        }
    }
    if (self->flags >= 0)
    {
        close(self->flags);
    }
    bpf_object__close(self->program);
    free(self->per_cpu);
    free(self);
}

// Attaches through a link, which the kernel removes with the process however it ends. An XDP program already on the
// interface is left alone and makes this fail.
static bool attach_program(struct transport* self, const struct transport_options* options, int interface,
                           size_t mtu)
{
    self->program = bpf_object__open_mem(xdp_object, (size_t)(xdp_object_end - xdp_object), NULL);
    if (!self->program || bpf_object__load(self->program))
    {
        return failed("cannot load the XDP program: %s (run as root)", strerror(errno));
    }
    self->endpoints = bpf_object__find_map_fd_by_name(self->program, "endpoints");
    self->strays = bpf_object__find_map_fd_by_name(self->program, "strays");
    self->cpus = libbpf_num_possible_cpus();
    self->per_cpu = self->cpus > 0 ? calloc((size_t)self->cpus, sizeof(*self->per_cpu)) : NULL;
    if (!self->per_cpu)
    {
        return failed("cannot count the CPUs, or out of memory");
    }
    if (options->local_port && !xsk_add_port(self, options->local_port))
    {
        return false;
    }
    LIBBPF_OPTS(bpf_link_create_opts, link_options,
                .flags = options->generic_xdp ? XDP_FLAGS_SKB_MODE : XDP_FLAGS_DRV_MODE);
    const int program = bpf_program__fd(bpf_object__find_program_by_name(self->program, "xdperon"));
    self->link = bpf_link_create(program, interface, BPF_XDP, &link_options);
    if (self->link < 0 && mtu > ETHERNET_MTU && errno != EBUSY && errno != EPERM)
    {
        return failed("cannot attach the XDP program to %s: %s (its MTU is %zu, and drivers take about 3,500 at the "
                      "most, or less: try 1500. The kernel log may say more)",
                      options->interface, strerror(errno), mtu);
    }
    if (self->link < 0)
    {
        return failed("cannot attach the XDP program to %s: %s%s", options->interface, strerror(errno),
                      options->generic_xdp ? "" : " (the kernel log may say why; generic XDP avoids the driver)");
    }
    return true;
}

static bool enable_busy_poll(int fd, int microseconds)
{
    const int prefer = 1;
    const int budget = BATCH;
    if (setsockopt(fd, SOL_SOCKET, SO_PREFER_BUSY_POLL, &prefer, sizeof(prefer)) ||
        setsockopt(fd, SOL_SOCKET, SO_BUSY_POLL, &microseconds, sizeof(microseconds)) ||
        setsockopt(fd, SOL_SOCKET, SO_BUSY_POLL_BUDGET, &budget, sizeof(budget)))
    {
        return failed("cannot enable busy polling: %s", strerror(errno));
    }
    return true;
}

_Static_assert(RING_SIZE >= TX_FRAMES, "the TX ring has a place for each send buffer");

// Registers the UMEM, stocks the fill ring and binds the socket. Returns a negative errno, with nothing left open.
static int bind_queue(struct transport* self, struct queue* queue, const struct transport_options* options)
{
    const struct xsk_umem_config umem_config = {
        .fill_size = FILL_RING_SIZE, .comp_size = RING_SIZE, .frame_size = FRAME_SIZE, .frame_headroom = 0
    };
    // libxdp expects zeroed rings and would otherwise carry on from where a failed attempt left them.
    queue->fill = (struct xsk_ring_prod){ 0 };
    queue->completion = (struct xsk_ring_cons){ 0 };
    queue->rx = (struct xsk_ring_cons){ 0 };
    struct xsk_ring_prod* tx = queue == &self->queues[0] ? &self->tx : NULL;
    if (tx)
    {
        *tx = (struct xsk_ring_prod){ 0 };
    }
    int error =
        xsk_umem__create(&queue->umem, queue->memory, queue->size, &queue->fill, &queue->completion, &umem_config);
    if (error)
    {
        queue->umem = NULL;
        return error;
    }

    // Stocked before the socket is bound, so the driver finds frames at once.
    uint32_t index;
    if (xsk_ring_prod__reserve(&queue->fill, RX_FRAMES, &index) != RX_FRAMES)
    {
        abort();
    }
    for (uint32_t i = 0; i < RX_FRAMES; ++i)
    {
        *xsk_ring_prod__fill_addr(&queue->fill, index + i) = (uint64_t)i * FRAME_SIZE;
    }
    xsk_ring_prod__submit(&queue->fill, RX_FRAMES);

    // Left to choose, the kernel takes zero-copy from a driver that has it even for generic XDP, and nothing arrives.
    const uint16_t copy = options->copy == COPY_ZERO                            ? XDP_ZEROCOPY
                          : options->copy == COPY_FORCE || options->generic_xdp ? XDP_COPY
                                                                                : 0;
    const struct xsk_socket_config config = { .rx_size = RING_SIZE,
                                              .tx_size = RING_SIZE,
                                              .libbpf_flags = XSK_LIBBPF_FLAGS__INHIBIT_PROG_LOAD,
                                              .bind_flags = (uint16_t)(XDP_USE_NEED_WAKEUP | copy) };
    error = xsk_socket__create(&queue->socket, options->interface, queue->id, queue->umem, &queue->rx, tx, &config);
    if (error)
    {
        queue->socket = NULL;
        xsk_umem__delete(queue->umem);
        queue->umem = NULL;
    }
    return error;
}

static bool open_queue(struct transport* self, struct queue* queue, const struct transport_options* options)
{
    queue->size = (size_t)(RX_FRAMES + (queue == &self->queues[0] ? TX_FRAMES : 0)) * FRAME_SIZE;
    queue->memory =
        mmap(NULL, queue->size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
    if (queue->memory == MAP_FAILED)
    {
        queue->memory = NULL;
        return failed("cannot allocate the UMEM: %s", strerror(errno));
    }

    // The kernel lets go of the queue a moment after an earlier process's socket is closed.
    int error;
    for (int attempt = 0; (error = bind_queue(self, queue, options)) == -EBUSY && attempt < BIND_ATTEMPTS; ++attempt)
    {
        nanosleep(&(struct timespec){ .tv_nsec = 50000000 }, NULL);
    }
    if (error == -ENOBUFS)
    {
        return failed("cannot lock the %zu MB of memory for %s queue %u: raise the limit, ulimit -l", queue->size >> 20,
                      options->interface, queue->id);
    }
    if (error)
    {
        return failed("cannot bind an AF_XDP socket to %s queue %u: %s", options->interface, queue->id,
                      strerror(-error));
    }
    queue->fd = xsk_socket__fd(queue->socket);
    if (options->busy_poll_us && !enable_busy_poll(queue->fd, options->busy_poll_us))
    {
        return false;
    }
    return bpf_map_update_elem(bpf_object__find_map_fd_by_name(self->program, "sockets"), &queue->id, &queue->fd,
                               BPF_ANY) == 0 ||
           failed("cannot register the socket: %s", strerror(errno));
}

static bool is_zero_copy(const struct queue* queue)
{
    struct xdp_options bound = { 0 };
    socklen_t length = sizeof(bound);
    getsockopt(queue->fd, SOL_XDP, XDP_OPTIONS, &bound, &length);
    return bound.flags & XDP_OPTIONS_ZEROCOPY;
}

// Reads the interface's MAC address, its MTU, and how many queues it receives on: 1 when its driver does not say.
static bool read_interface(const char* interface, uint8_t* mac, size_t* mtu, uint32_t* queues)
{
    struct ifreq request = { 0 };
    strncpy(request.ifr_name, interface, IFNAMSIZ - 1);
    const int any = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    struct ifreq mtu_request = request;
    if (any < 0 || ioctl(any, SIOCGIFHWADDR, &request) || ioctl(any, SIOCGIFMTU, &mtu_request))
    {
        failed("cannot read the address and MTU of %s: %s", interface, strerror(errno));
        if (any >= 0)
        {
            close(any);
        }
        return false;
    }
    memcpy(mac, request.ifr_hwaddr.sa_data, PACKET_MAC_LENGTH);
    *mtu = (size_t)mtu_request.ifr_mtu;

    struct ethtool_channels channels = { .cmd = ETHTOOL_GCHANNELS };
    request.ifr_data = (void*)&channels;
    *queues = ioctl(any, SIOCETHTOOL, &request) == 0 ? channels.rx_count + channels.combined_count : 0;
    *queues += *queues == 0;
    close(any);
    return true;
}

static bool open_sockets(struct transport* self, const struct transport_options* options)
{
    self->local.ip = options->local_ip;
    self->local.port = options->local_port;
    size_t mtu;
    uint32_t queues;
    if (!read_interface(options->interface, self->local.mac, &mtu, &queues))
    {
        return false;
    }
    if (is_bond(options->interface))
    {
        return failed("%s is a bond, where AF_XDP would lose everything: use its active port, and the bond as the "
                      "interface with the address. Aeron's transport takes the bond",
                      options->interface);
    }
    self->capture = options->capture;
    self->capture_interface = self->capture ? capture_find(self->capture, options->interface) : 0;
    if (self->capture_interface < 0)
    {
        return failed("the capture was not opened for %s", options->interface);
    }
    self->vlan = options->vlan;
    if (self->vlan && strips_tags(options->interface))
    {
        return failed("%s takes VLAN tags off before AF_XDP sees them: ethtool -K %s rxvlan off", options->interface,
                      options->interface);
    }
    const size_t tag = self->vlan ? PACKET_TAG_LENGTH : 0;
    const size_t most = MAX_FRAME - tag - PACKET_HEADER_LENGTH; // or a peer on AF_XDP could not receive it
    self->max_payload = mtu - IP_AND_UDP_LENGTH < most ? mtu - IP_AND_UDP_LENGTH : most;
    uint32_t first = 0;
    if (options->queue != ALL_QUEUES)
    {
        first = (uint32_t)options->queue;
        queues = 1;
    }
    if (queues > XSK_MAX_QUEUES)
    {
        return failed("%s has %u queues, and %d are the most to receive on: give it fewer with ethtool -L, or name one",
                      options->interface, queues, XSK_MAX_QUEUES);
    }

    // Some drivers accept a zero-copy socket only once a program is attached.
    if (!attach_program(self, options, (int)if_nametoindex(options->interface), mtu))
    {
        return false;
    }
    bool zero_copy = true;
    while (self->queue_count < queues)
    {
        struct queue* queue = &self->queues[self->queue_count];
        queue->id = first + self->queue_count;
        ++self->queue_count; // so that closing takes care of it, even if it fails to open
        if (!open_queue(self, queue, options))
        {
            return false;
        }
        zero_copy = zero_copy && is_zero_copy(queue);
    }
    for (uint32_t i = 0; i < TX_FRAMES; ++i)
    {
        self->free_frames[self->free_count++] = (uint64_t)(RX_FRAMES + i) * FRAME_SIZE;
    }
    self->busy_poll = options->busy_poll_us != 0;
    self->zero_copy = zero_copy;
    open_interface_files(self, options->interface);

    char last[16] = "";
    if (queues > 1)
    {
        snprintf(last, sizeof(last), " to %u", first + queues - 1);
    }
    char vlan[16] = "";
    if (self->vlan)
    {
        snprintf(vlan, sizeof(vlan), ", VLAN %u", self->vlan);
    }
    snprintf(self->description, sizeof(self->description), "%s queue %u%s, %s XDP, %s%s", options->interface, first,
             last, options->generic_xdp ? "generic" : "native", zero_copy ? "zero-copy" : "copy mode", vlan);
    return true;
}

struct transport* xsk_open(const struct transport_options* options)
{
    if (options->generic_xdp && options->copy == COPY_ZERO)
    {
        failed("generic XDP always copies: it cannot be used with zero-copy required");
        return NULL;
    }
    struct transport* self = calloc(1, sizeof(*self));
    if (!self)
    {
        failed("out of memory");
        return NULL;
    }
    self->link = -1;
    self->flags = -1;
    for (int i = 0; i < DROP_FILES; ++i)
    {
        self->drops[i] = -1;
    }
    if (!open_sockets(self, options))
    {
        xsk_close(self);
        return NULL;
    }
    return self;
}
