// SPDX-License-Identifier: Apache-2.0
// AF_XDP as a media transport of Aeron's C driver, loaded by name: see "With Aeron" in README.md.
//
// Each channel keeps the UDP socket that Aeron would give it. The socket reserves the port, and carries what AF_XDP
// cannot: datagrams to a peer that has not been heard from, multicast, and other interfaces. A peer's MAC address is
// learned from what it sends, so there is no address resolution here: the first datagrams go through the kernel, which
// does it, and the answers bring the address.
//
// The sender and the receiver share the AF_XDP sockets, whose rings are for one thread. So the driver must run both on
// the same one: its threading mode SHARED_NETWORK, SHARED or INVOKER. The conductor opens and closes channels on a
// thread of its own and touches only the map of ports.
//
// When AF_XDP is lost, as its interface was replaced, the kernel carries everything, and a thread that is there only
// then opens it again: see reopen.
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "aeron_driver_context.h"
#include "aeron_driver_version.h"
#include "media/aeron_udp_channel_transport.h"
#include "media/aeron_udp_channel_transport_bindings.h"
#include "media/aeron_udp_transport_poller.h"

#include "../core/peers.h"
#include "../core/transport.h"
#include "xdperon_counters.h"

enum
{
    SOCKET_ACTIVE_MS = 1000, // well above the 100 to 200 ms between Aeron's heartbeats and status messages
    COUNT_INTERVAL_MS = 1000,
    PATH_INTERVAL_MS = 1000, // between looks at the MTU of the route to a peer
    ANY_PATH_PAYLOAD = 548,  // fits every path, so it needs no look: 576 bytes, less the headers
    LONGEST_PAUSE_S = 64,    // between attempts to open AF_XDP again
    DISCARD_PORT = 9,
    IP_AND_UDP_LENGTH = 28,
    MOST_NOTICES = 100,      // of channels left to the kernel, as a driver may open them without end
    FIRST_FREE_TYPE = 1000,  // of counters: Aeron keeps those below
    MAX_FRAME_PAYLOAD = 3400 // what fits a 4,096-byte frame with the kernel's headroom, and Aeron's MTU lengths
};

// Counters of the driver's, as its own system counters are, for AeronStat and the like to show. The network thread is
// their only writer. xdperon_counters.h tells clients that the first has the registration id 0. Those from DAMAGED on
// are brought up to date once a second, as they take system calls.
enum counter
{
    SENT,
    SENT_BY_KERNEL,
    RECEIVED,
    RECEIVED_BY_KERNEL,
    UNCLAIMED,
    DAMAGED,
    BUFFERS_FULL,
    KERNEL_DROPS,
    STRAYS,
    INTERFACE_DROPS,
    KERNEL_CHANNELS,
    STATE,
    WAKE_FAILURES,
    COUNTERS
};

static const char* const counter_labels[COUNTERS] = {
    "xdperon: datagrams sent by AF_XDP",
    "xdperon: datagrams sent by the kernel",
    "xdperon: datagrams received by AF_XDP",
    "xdperon: datagrams received by the kernel",
    "xdperon: datagrams dropped, for a channel just closed",
    "xdperon: datagrams dropped, with a wrong checksum",
    "xdperon: times that no send buffer was free",
    "xdperon: datagrams dropped by the kernel before AF_XDP",
    "xdperon: datagrams on another queue, left to the kernel",
    "xdperon: packets dropped by the interface, of any traffic",
    "xdperon: open channels left to the kernel",
    "xdperon: AF_XDP is lost 0, down 1, copying 2, zero-copy 3",
    "xdperon: times that the kernel refused to send for AF_XDP",
};
_Static_assert(STATE == XDPERON_STATE_ID, "clients find it by this number");
_Static_assert((int)XDPERON_LOST == (int)XSK_LOST && (int)XDPERON_DOWN == (int)XSK_DOWN &&
                   (int)XDPERON_COPYING == (int)XSK_COPYING && (int)XDPERON_ZERO_COPY == (int)XSK_ZERO_COPY,
               "clients know the same states");

// The sender's or the receiver's poller. Either may find the other's datagrams in the ring, so each one's callback is
// kept from its last poll.
struct owner
{
    aeron_udp_transport_poller_t* poller;
    aeron_udp_transport_recv_func_t receive;
    void* clientd;
    int64_t bytes;
    int datagrams;
    int kernel_channels;     // see struct channel
    int64_t active_until_ms; // while the socket of a channel on AF_XDP is active
};

// In a transport's bindings_clientd. Only the name resolver's has none: that is the conductor's, on another thread.
struct channel
{
    bool on_xdp;             // or left to Aeron's UDP transport, as AF_XDP cannot carry it
    uint16_t port;           // network byte order
    uint8_t type_of_service; // for what it sends
    int64_t active_until_ms; // its socket: see receive_from_socket
    struct owner* owner;
    // Its counter, when it is left to the kernel: 1 while it is open. NULL without.
    volatile int64_t* open;
    int32_t open_id;
    aeron_counters_manager_t* manager;
    pthread_t conductor;
};

static struct
{
    bool open;
    // AF_XDP can be used. The network thread's to write. While it is false, xsk is the reopening thread's.
    bool working;
    struct transport* xsk; // NULL while there is none. Changed, and used by the conductor, under ports_lock
    bool ports[65536];     // those that AF_XDP is to receive, under ports_lock
    struct transport_options options;
    const char* address_interface;
    cpu_set_t cores; // that the driver was started on
    pthread_t reopening;
    atomic_bool reopened;
    struct xsk_counts earlier; // of the transports before this one
    struct xsk_counts shown;
    int users;
    uint32_t ip; // network byte order
    size_t max_payload;
    int route; // a socket to ask the kernel for routes with; nothing is sent from it
    struct owner owners[2];
    int64_t now_ms;
    bool sockets_due;
    bool report; // on closing
    int32_t counter_type;
    int notices; // the conductor's
    struct peers peers;
    aeron_udp_channel_transport_t* by_port[65536];
    int64_t received; // in this poll, not counted yet
    int64_t count_at_ms;
    volatile int64_t* counters[COUNTERS];
    enum xsk_state state; // when last looked at
    aeron_distinct_error_log_t* error_log;
    volatile int64_t* errors; // the driver's count of them
    uint64_t socket_checks; // of channels that AF_XDP carries
} engine;

static pthread_mutex_t ports_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t stop_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t stop_changed = PTHREAD_COND_INITIALIZER;
static bool stop_reopening;

static int64_t coarse_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC_COARSE, &now);
    return now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static bool read_number(const char* name, long most, long* value)
{
    const char* text = getenv(name);
    if (!text)
    {
        *value = 0;
        return true;
    }
    char* end;
    errno = 0;
    *value = strtol(text, &end, 10);
    if (errno || end == text || *end || *value < 0 || *value > most)
    {
        AERON_SET_ERR(EINVAL, "%s must be a number from 0 to %ld, not '%s'", name, most, text);
        return false;
    }
    return true;
}

static void add_to(enum counter counter, int64_t more)
{
    aeron_counter_get_and_add_release(engine.counters[counter], more);
}

// In the driver's error log, where it is looked for when something is wrong. From any thread.
static void log_error(const char* text)
{
    aeron_distinct_error_log_record(engine.error_log, ENETDOWN, text);
    aeron_counter_increment(engine.errors);
}

static void tell_state(enum xsk_state state)
{
    if (state != engine.state && state <= XSK_DOWN)
    {
        log_error(state == XSK_LOST
                      ? "xdperon: AF_XDP is lost, as its interface is gone or its XDP program was taken off: the "
                        "kernel carries everything until it can be opened again"
                      : "xdperon: the interface of AF_XDP is down");
    }
    engine.state = state;
    aeron_counter_set_release(engine.counters[STATE], state);
}

static void count_the_rest(void)
{
    struct xsk_counts counts;
    xsk_count(engine.xsk, &counts);
    counts.wake_failures += engine.earlier.wake_failures;
    counts.damaged += engine.earlier.damaged;
    counts.full += engine.earlier.full;
    counts.dropped += engine.earlier.dropped;
    counts.strays += engine.earlier.strays;
    counts.interface_dropped += engine.earlier.interface_dropped;
    engine.shown = counts;
    tell_state(counts.state);
    aeron_counter_set_release(engine.counters[WAKE_FAILURES], (int64_t)counts.wake_failures);
    aeron_counter_set_release(engine.counters[DAMAGED], (int64_t)counts.damaged);
    aeron_counter_set_release(engine.counters[BUFFERS_FULL], (int64_t)counts.full);
    aeron_counter_set_release(engine.counters[KERNEL_DROPS], (int64_t)counts.dropped);
    aeron_counter_set_release(engine.counters[STRAYS], (int64_t)counts.strays);
    aeron_counter_set_release(engine.counters[INTERFACE_DROPS], (int64_t)counts.interface_dropped);
}

// The driver sets up its pollers before it starts its threads, so its counters are free to add to.
static int allocate_counters(aeron_counters_manager_t* manager)
{
    for (int32_t i = 0; i < COUNTERS; ++i)
    {
        const int32_t id = aeron_counters_manager_allocate(manager, engine.counter_type, (const uint8_t*)&i, sizeof(i),
                                                           counter_labels[i], strlen(counter_labels[i]));
        if (id < 0)
        {
            AERON_APPEND_ERR("%s", "cannot add the counters of AF_XDP");
            return -1;
        }
        aeron_counters_manager_counter_registration_id(manager, id, i);
        aeron_counters_manager_counter_owner_id(manager, id, AERON_NULL_VALUE);
        engine.counters[i] = aeron_counters_manager_addr(manager, id);
    }
    return 0;
}

// The driver's structures are compiled in, and another release may have changed them. AERON_VERSION is the source
// tree's.
static bool is_same_release(void)
{
    const char* driver = aeron_driver_version_text();
    if (strcmp(driver, AERON_VERSION) == 0)
    {
        return true;
    }
    AERON_SET_ERR(EINVAL, "libxdperon_aeron.so was built for Aeron %s, and this driver is %s: build it again with AERON "
                          "set to the driver's source tree", AERON_VERSION, driver);
    return false;
}

static int open_route_socket(void)
{
    const struct sockaddr_in local = { .sin_family = AF_INET, .sin_addr.s_addr = engine.ip };
    const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || bind(fd, (const struct sockaddr*)&local, sizeof(local)) < 0)
    {
        AERON_SET_ERR(errno, "%s", "cannot open a socket to look routes up with");
        if (fd >= 0)
        {
            close(fd);
        }
        return -1;
    }
    return fd;
}

// The longest payload that the route to an address takes, by what the kernel knows, or 0 without a route. A router that
// had to drop one of our datagrams tells the kernel, which believes it: the channel's own socket has the source port.
// Connecting looks the route up again, and sends nothing.
static size_t find_path_payload(uint32_t ip)
{
    const struct sockaddr_in peer = { .sin_family = AF_INET, .sin_addr.s_addr = ip, .sin_port = htons(DISCARD_PORT) };
    int mtu = 0;
    socklen_t length = sizeof(mtu);
    if (connect(engine.route, (const struct sockaddr*)&peer, sizeof(peer)) < 0 ||
        getsockopt(engine.route, IPPROTO_IP, IP_MTU, &mtu, &length) < 0 || mtu < IP_AND_UDP_LENGTH)
    {
        return 0;
    }
    return (size_t)(mtu - IP_AND_UDP_LENGTH);
}

static bool fits_path(struct peer* peer, size_t length)
{
    if (length <= ANY_PATH_PAYLOAD)
    {
        return true;
    }
    if (engine.now_ms >= peer->path_due_ms)
    {
        peer->path_payload = find_path_payload(peer->ip);
        peer->path_due_ms = engine.now_ms + PATH_INTERVAL_MS;
    }
    return length <= peer->path_payload;
}

static void use_xsk(void)
{
    const size_t fits = xsk_max_payload(engine.xsk);
    engine.max_payload = fits < MAX_FRAME_PAYLOAD ? fits : MAX_FRAME_PAYLOAD;
    engine.working = true;
}

static int open_engine(aeron_driver_context_t* context)
{
    const char* interface = getenv("XDPERON_INTERFACE");
    if (!interface)
    {
        AERON_SET_ERR(EINVAL, "%s", "XDPERON_INTERFACE must name the interface to use");
        return -1;
    }

    struct transport_options options = { .interface = interface };
    long queue;
    long busy_poll;
    long generic;
    long report;
    long counter_type;
    if (!read_number("XDPERON_QUEUE", 255, &queue) || !read_number("XDPERON_BUSY_POLL_US", 1000000, &busy_poll) ||
        !read_number("XDPERON_GENERIC_XDP", 1, &generic) || !read_number("XDPERON_REPORT", 1, &report) ||
        !read_number("XDPERON_COUNTER_TYPE", INT32_MAX - 1, &counter_type))
    {
        return -1;
    }
    if (!getenv("XDPERON_COUNTER_TYPE"))
    {
        counter_type = XDPERON_COUNTER_TYPE;
    }
    if (counter_type < FIRST_FREE_TYPE)
    {
        AERON_SET_ERR(EINVAL, "XDPERON_COUNTER_TYPE must be at least %d: Aeron keeps those below", FIRST_FREE_TYPE);
        return -1;
    }
    options.queue = getenv("XDPERON_QUEUE") ? (int)queue : ALL_QUEUES;
    options.busy_poll_us = (int)busy_poll;
    options.generic_xdp = generic;

    const char* copy = getenv("XDPERON_COPY");
    if (copy && strcmp(copy, "auto") != 0 && strcmp(copy, "on") != 0 && strcmp(copy, "off") != 0)
    {
        AERON_SET_ERR(EINVAL, "XDPERON_COPY is auto, on or off, not '%s'", copy);
        return -1;
    }
    options.copy = !copy || strcmp(copy, "auto") == 0 ? COPY_AUTO : strcmp(copy, "on") == 0 ? COPY_FORCE : COPY_ZERO;

    const char* address_interface = getenv("XDPERON_ADDRESS_INTERFACE");
    if (!address_interface)
    {
        address_interface = interface;
    }
    if (!find_interface_ip(address_interface, &options.local_ip))
    {
        AERON_SET_ERR(errno, "cannot read the IPv4 address of %s", address_interface);
        return -1;
    }

    if (is_behind_vlan(address_interface, interface))
    {
        AERON_SET_ERR(EINVAL, "%s is on a VLAN, whose tags AF_XDP on %s cannot carry", address_interface, interface);
        return -1;
    }

    memset(&engine, 0, sizeof(engine));
    engine.options = options;
    engine.address_interface = address_interface;
    if (sched_getaffinity(0, sizeof(engine.cores), &engine.cores) < 0)
    {
        AERON_SET_ERR(errno, "%s", "cannot tell the cores to run on");
        return -1;
    }
    engine.ip = options.local_ip;
    engine.now_ms = coarse_ms();
    engine.report = report;
    engine.counter_type = (int32_t)counter_type;
    engine.state = XSK_COPYING; // any that works: the first look comes at once
    engine.error_log = context->error_log;
    engine.errors = aeron_system_counter_addr(context->system_counters, AERON_SYSTEM_COUNTER_ERRORS);
    engine.xsk = xsk_open(&options);
    if (!engine.xsk)
    {
        AERON_SET_ERR(EIO, "%s", xsk_error());
        return -1;
    }
    use_xsk();
    engine.route = open_route_socket();
    if (engine.route < 0 || allocate_counters(context->counters_manager) < 0)
    {
        if (engine.route >= 0)
        {
            close(engine.route);
        }
        engine.xsk->close(engine.xsk);
        engine.xsk = NULL;
        return -1;
    }
    printf("xsk: %s\n", xsk_description(engine.xsk));
    engine.open = true;
    return 0;
}

// Returns true when it is to stop.
static bool pause_reopening(time_t seconds)
{
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += seconds;
    pthread_mutex_lock(&stop_lock);
    while (!stop_reopening && pthread_cond_timedwait(&stop_changed, &stop_lock, &until) == 0)
    {
    }
    const bool stop = stop_reopening;
    pthread_mutex_unlock(&stop_lock);
    return stop;
}

// With the address that the channels are bound to, or AF_XDP would receive nothing for them.
static bool is_interface_back(void)
{
    uint32_t ip;
    return is_interface_up(engine.options.interface) && find_interface_ip(engine.address_interface, &ip) &&
           ip == engine.ip && !is_behind_vlan(engine.address_interface, engine.options.interface);
}

// A thread of its own, as opening takes long enough to hold all channels up. The old sockets are closed first, as the
// queues may be the same ones. Each attempt can interrupt the interface, which carries the kernel's traffic meanwhile,
// so they get rarer.
static void* reopen(void* unused)
{
    (void)unused;
    pthread_setname_np(pthread_self(), "xdperon-reopen"); // or it has the network thread's
    pthread_mutex_lock(&ports_lock);
    struct transport* old = engine.xsk;
    engine.xsk = NULL;
    pthread_mutex_unlock(&ports_lock);
    old->close(old);

    struct transport* fresh = NULL;
    time_t pause = 1;
    while (!fresh)
    {
        const bool back = is_interface_back();
        fresh = back ? xsk_open(&engine.options) : NULL;
        if (back && !fresh)
        {
            char text[320];
            snprintf(text, sizeof(text), "xdperon: cannot open AF_XDP again: %s", xsk_error());
            log_error(text);
        }
        if (!fresh && pause_reopening(back ? pause : 1))
        {
            return NULL;
        }
        pause = !back ? 1 : pause < LONGEST_PAUSE_S ? 2 * pause : LONGEST_PAUSE_S;
    }

    printf("xsk: opened again: %s\n", xsk_description(fresh));
    fflush(stdout);
    pthread_mutex_lock(&ports_lock);
    for (uint32_t port = 0; port < 65536; ++port)
    {
        // One that fails is left to its socket, as it was until now.
        if (engine.ports[port] && !xsk_add_port(fresh, (uint16_t)port))
        {
            log_error("xdperon: cannot give AF_XDP all ports again");
        }
    }
    engine.xsk = fresh;
    pthread_mutex_unlock(&ports_lock);
    atomic_store_explicit(&engine.reopened, true, memory_order_release);
    return NULL;
}

// A new thread would run where the network thread is pinned, and take its time.
static void start_reopening(void)
{
    engine.working = false;
    engine.earlier = engine.shown;
    atomic_store_explicit(&engine.reopened, false, memory_order_relaxed);
    stop_reopening = false;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setaffinity_np(&attributes, sizeof(engine.cores), &engine.cores);
    if (pthread_create(&engine.reopening, &attributes, reopen, NULL) != 0)
    {
        engine.working = true; // tries again when the state is next looked at
    }
    pthread_attr_destroy(&attributes);
}

static void use_reopened(void)
{
    pthread_join(engine.reopening, NULL);
    memset(&engine.peers, 0, sizeof(engine.peers)); // it may be another network
    use_xsk();
    engine.count_at_ms = 0;
}

static void close_engine(void)
{
    engine.open = false;
    if (engine.working)
    {
        count_the_rest();
    }
    else
    {
        pthread_mutex_lock(&stop_lock);
        stop_reopening = true;
        pthread_cond_signal(&stop_changed);
        pthread_mutex_unlock(&stop_lock);
        pthread_join(engine.reopening, NULL);
    }
    if (engine.report)
    {
        printf("aeron: sent %llu datagrams by AF_XDP and %llu by the kernel, received %llu and %llu, dropped %llu\n",
               (unsigned long long)*engine.counters[SENT], (unsigned long long)*engine.counters[SENT_BY_KERNEL],
               (unsigned long long)*engine.counters[RECEIVED], (unsigned long long)*engine.counters[RECEIVED_BY_KERNEL],
               (unsigned long long)*engine.counters[UNCLAIMED]);
        printf("aeron: checked those channels' sockets %llu times\n", (unsigned long long)engine.socket_checks);
        if (engine.xsk)
        {
            engine.xsk->report(engine.xsk);
        }
        fflush(stdout);
    }
    close(engine.route);
    if (engine.xsk)
    {
        engine.xsk->close(engine.xsk);
        engine.xsk = NULL;
    }
}

static struct owner* find_owner(const aeron_udp_transport_poller_t* poller)
{
    for (int i = 0; i < 2; ++i)
    {
        if (engine.owners[i].poller == poller)
        {
            return &engine.owners[i];
        }
    }
    return NULL;
}

static int poller_init(aeron_udp_transport_poller_t* poller, aeron_driver_context_t* context,
                       aeron_udp_channel_transport_affinity_t affinity)
{
    if (!is_same_release())
    {
        return -1;
    }
    if (affinity == AERON_UDP_CHANNEL_TRANSPORT_AFFINITY_CONDUCTOR) // the name resolver's, on another thread
    {
        return aeron_udp_transport_poller_init(poller, context, affinity);
    }
    if (aeron_driver_context_get_threading_mode(context) == AERON_THREADING_MODE_DEDICATED)
    {
        AERON_SET_ERR(EINVAL, "%s", "AF_XDP needs the sender and receiver on one thread: "
                                    "set AERON_THREADING_MODE to SHARED_NETWORK or SHARED");
        return -1;
    }
    struct owner* owner = &engine.owners[affinity == AERON_UDP_CHANNEL_TRANSPORT_AFFINITY_RECEIVER];
    if (engine.open && owner->poller)
    {
        AERON_SET_ERR(EBUSY, "%s", "another media driver in this process uses AF_XDP");
        return -1;
    }
    if (aeron_udp_transport_poller_init(poller, context, affinity) < 0)
    {
        return -1;
    }
    if (!engine.open && open_engine(context) < 0)
    {
        aeron_udp_transport_poller_close(poller);
        return -1;
    }
    ++engine.users;
    owner->poller = poller;
    return 0;
}

static int poller_close(aeron_udp_transport_poller_t* poller)
{
    struct owner* owner = find_owner(poller);
    if (owner)
    {
        *owner = (struct owner){ 0 };
        if (--engine.users == 0)
        {
            close_engine();
        }
    }
    return aeron_udp_transport_poller_close(poller);
}

static void count_kernel_channels(void)
{
    aeron_counter_set_release(engine.counters[KERNEL_CHANNELS],
                              engine.owners[0].kernel_channels + engine.owners[1].kernel_channels);
}

static int poller_add(aeron_udp_transport_poller_t* poller, aeron_udp_channel_transport_t* transport)
{
    if (aeron_udp_transport_poller_add(poller, transport) < 0)
    {
        return -1;
    }
    struct owner* owner = find_owner(poller);
    struct channel* channel = transport->bindings_clientd;
    if (owner && channel)
    {
        channel->owner = owner;
        if (channel->on_xdp)
        {
            engine.by_port[channel->port] = transport;
        }
        else
        {
            ++owner->kernel_channels;
            count_kernel_channels();
        }
    }
    return 0;
}

static int poller_remove(aeron_udp_transport_poller_t* poller, aeron_udp_channel_transport_t* transport)
{
    struct owner* owner = find_owner(poller);
    const struct channel* channel = transport->bindings_clientd;
    if (owner && channel && channel->on_xdp && engine.by_port[channel->port] == transport)
    {
        engine.by_port[channel->port] = NULL;
    }
    if (owner && channel && !channel->on_xdp)
    {
        --owner->kernel_channels;
        count_kernel_channels();
    }
    return aeron_udp_transport_poller_remove(poller, transport);
}

static void on_datagram(void* context, const struct packet_address* from, const struct packet_address* to,
                        uint8_t* payload, size_t length)
{
    (void)context;
    peers_heard(&engine.peers, from->ip, from->mac, engine.now_ms);
    aeron_udp_channel_transport_t* transport = engine.by_port[to->port];
    struct owner* owner = transport ? ((struct channel*)transport->bindings_clientd)->owner : NULL;
    if (!owner || !owner->receive)
    {
        add_to(UNCLAIMED, 1);
        return;
    }
    struct sockaddr_storage source;
    *(struct sockaddr_in*)&source =
        (struct sockaddr_in){ .sin_family = AF_INET, .sin_addr.s_addr = from->ip, .sin_port = from->port };
    owner->receive(transport->data_paths, transport, owner->clientd, transport->dispatch_clientd,
                   transport->destination_clientd, payload, length, &source, NULL);
    owner->bytes += (int64_t)length;
    ++owner->datagrams;
    ++engine.received;
}

// Called by Aeron's poller for each channel. One on AF_XDP gets little through its socket: what comes from this host
// itself, on a queue without an AF_XDP socket or in fragments. A look costs a system call, so there is one at each tick
// of the coarse clock, every few milliseconds, and on every pass only for a while after the socket had something.
// Aeron's heartbeats keep it so for as long as a stream uses it.
static int receive_from_socket(aeron_udp_channel_transport_t* transport, struct mmsghdr* messages, size_t count,
                               int64_t* bytes, aeron_udp_transport_recv_func_t receive, void* clientd)
{
    struct channel* channel = transport->bindings_clientd;
    const bool on_xdp = channel && channel->on_xdp;
    if (on_xdp && engine.working && !engine.sockets_due && engine.now_ms >= channel->active_until_ms)
    {
        return 0;
    }
    engine.socket_checks += on_xdp;
    const int received = aeron_udp_channel_transport_recvmmsg(transport, messages, count, bytes, receive, clientd);
    if (channel && received > 0)
    {
        add_to(RECEIVED_BY_KERNEL, received);
        if (on_xdp)
        {
            channel->active_until_ms = engine.now_ms + SOCKET_ACTIVE_MS;
            channel->owner->active_until_ms = channel->active_until_ms;
        }
    }
    return received;
}

static int poller_poll(aeron_udp_transport_poller_t* poller, struct mmsghdr* messages, size_t count, int64_t* bytes,
                       aeron_udp_transport_recv_func_t receive, aeron_udp_channel_transport_recvmmsg_func_t from_socket,
                       void* clientd)
{
    struct owner* owner = find_owner(poller);
    if (!owner)
    {
        return aeron_udp_transport_poller_poll(poller, messages, count, bytes, receive,
                                               aeron_udp_channel_transport_recvmmsg, clientd);
    }
    owner->receive = receive;
    owner->clientd = clientd;

    static __thread int64_t looked_ms[2];
    int64_t* looked = &looked_ms[owner - engine.owners];
    engine.now_ms = coarse_ms();
    engine.sockets_due = *looked != engine.now_ms;
    *looked = engine.now_ms;

    if (!engine.working && atomic_load_explicit(&engine.reopened, memory_order_acquire))
    {
        use_reopened();
    }
    if (engine.working)
    {
        engine.xsk->poll(engine.xsk, on_datagram, NULL);
        if (engine.received)
        {
            add_to(RECEIVED, engine.received);
            engine.received = 0;
        }
        if (engine.now_ms >= engine.count_at_ms)
        {
            count_the_rest();
            engine.count_at_ms = engine.now_ms + COUNT_INTERVAL_MS;
            if (engine.state == XSK_LOST)
            {
                start_reopening();
            }
        }
    }
    const int datagrams = owner->datagrams;
    *bytes += owner->bytes;
    owner->datagrams = 0;
    owner->bytes = 0;

    if (engine.working && !engine.sockets_due && owner->kernel_channels == 0 && engine.now_ms >= owner->active_until_ms)
    {
        return datagrams;
    }
    const int more = aeron_udp_transport_poller_poll(poller, messages, count, bytes, receive, from_socket, clientd);
    return more < 0 ? more : datagrams + more;
}

// A multicast channel's socket is itself at any address. One that sends has a second socket to receive with.
static bool is_multicast(const aeron_udp_channel_transport_t* transport, const struct sockaddr_storage* opened_with)
{
    return transport->fd != transport->recv_fd ||
           (opened_with->ss_family == AF_INET &&
            IN_MULTICAST(ntohl(((const struct sockaddr_in*)opened_with)->sin_addr.s_addr)));
}

static const char* const reasons[] = {
    [XDPERON_IPV6] = "IPv6",
    [XDPERON_MULTICAST] = "multicast",
    [XDPERON_MEDIA_TIMESTAMPS] = "media timestamps",
    [XDPERON_OTHER_ADDRESS] = "not the interface's address",
};

// Why AF_XDP cannot carry a channel, or 0 when it can. The address is the one the socket has now, with the port the
// kernel chose, and the interface's for a connected one.
static enum xdperon_reason why_not(bool multicast, const aeron_udp_channel_transport_params_t* params,
                                   const struct sockaddr_storage* local)
{
    if (local->ss_family == AF_INET6)
    {
        return XDPERON_IPV6;
    }
    if (multicast)
    {
        return XDPERON_MULTICAST;
    }
    if (params->is_media_timestamping)
    {
        return XDPERON_MEDIA_TIMESTAMPS;
    }
    const uint32_t ip = ((const struct sockaddr_in*)local)->sin_addr.s_addr;
    return ip == engine.ip || ip == INADDR_ANY ? 0 : XDPERON_OTHER_ADDRESS;
}

// The channel works all the same, only slower, so this is told in the driver's output and in a counter of the channel's
// own, which clients can read. Without room for a counter the channel is still opened.
static void show_kernel_channel(struct channel* channel, const struct sockaddr_storage* shown,
                                enum xdperon_reason reason, aeron_counters_manager_t* manager)
{
    struct sockaddr_in address4 = *(const struct sockaddr_in*)shown;
    address4.sin_port = channel->port;
    int64_t channel_id = xdperon_channel_id(&address4);
    const void* ip = &address4.sin_addr;
    if (shown->ss_family == AF_INET6)
    {
        ip = &((const struct sockaddr_in6*)shown)->sin6_addr;
        channel_id = XDPERON_NO_CHANNEL_ID;
    }
    char address[INET6_ADDRSTRLEN] = "";
    char label[128];
    inet_ntop(shown->ss_family, ip, address, sizeof(address));
    const int length = snprintf(label, sizeof(label), "xdperon: channel left to the kernel: %s port %u, %s", address,
                                ntohs(channel->port), reasons[reason]);

    const struct xdperon_channel_key key = { .port = ntohs(channel->port), .reason = reason };
    const int32_t id = aeron_counters_manager_allocate(manager, engine.counter_type + 1, (const uint8_t*)&key,
                                                       sizeof(key), label, (size_t)length);
    if (id < 0)
    {
        aeron_err_clear();
    }
    else
    {
        aeron_counters_manager_counter_registration_id(manager, id, channel_id);
        aeron_counters_manager_counter_owner_id(manager, id, AERON_NULL_VALUE);
        channel->open = aeron_counters_manager_addr(manager, id);
        aeron_counter_set_release(channel->open, 1);
        channel->open_id = id;
        channel->manager = manager;
        channel->conductor = pthread_self();
    }

    if (engine.notices < MOST_NOTICES)
    {
        printf("%s\n%s", label, ++engine.notices == MOST_NOTICES ? "xdperon: more are only in the counters\n" : "");
        fflush(stdout);
    }
}

// Aeron may close a channel on the network's thread when something fails, and only the conductor may free a counter. It
// then stays, at 0.
static void hide_kernel_channel(const struct channel* channel)
{
    if (channel->open)
    {
        aeron_counter_set_release(channel->open, 0);
        if (pthread_equal(channel->conductor, pthread_self()))
        {
            aeron_counters_manager_free(channel->manager, channel->open_id);
        }
    }
}

// While there is no AF_XDP, the port is only remembered.
static bool open_port(uint16_t port)
{
    pthread_mutex_lock(&ports_lock);
    engine.ports[port] = !engine.xsk || xsk_add_port(engine.xsk, port);
    const bool opened = engine.ports[port];
    pthread_mutex_unlock(&ports_lock);
    return opened;
}

static void close_port(uint16_t port)
{
    pthread_mutex_lock(&ports_lock);
    engine.ports[port] = false;
    if (engine.xsk)
    {
        xsk_remove_port(engine.xsk, port);
    }
    pthread_mutex_unlock(&ports_lock);
}

static int channel_init(aeron_udp_channel_transport_t* transport, struct sockaddr_storage* bind_address,
                        struct sockaddr_storage* multicast_interface, struct sockaddr_storage* connect_address,
                        aeron_udp_channel_transport_params_t* params, aeron_driver_context_t* context,
                        aeron_udp_channel_transport_affinity_t affinity)
{
    if (aeron_udp_channel_transport_init(transport, bind_address, multicast_interface, connect_address, params, context,
                                         affinity) < 0)
    {
        return -1;
    }

    if (affinity == AERON_UDP_CHANNEL_TRANSPORT_AFFINITY_CONDUCTOR || !engine.open)
    {
        return 0;
    }

    struct sockaddr_storage local = { 0 };
    socklen_t length = sizeof(local);
    if (getsockname(transport->recv_fd, (struct sockaddr*)&local, &length) < 0)
    {
        AERON_SET_ERR(errno, "%s", "cannot tell a channel's address");
        aeron_udp_channel_transport_close(transport);
        return -1;
    }
    const uint16_t port = ((struct sockaddr_in*)&local)->sin_port; // where IPv6 has it too
    const bool multicast = is_multicast(transport, bind_address);
    const enum xdperon_reason reason = why_not(multicast, params, &local);
    struct channel* channel = calloc(1, sizeof(*channel));
    if (!channel || (!reason && !open_port(port)))
    {
        AERON_SET_ERR(channel ? EIO : ENOMEM, "%s", channel ? xsk_error() : "out of memory");
        free(channel);
        aeron_udp_channel_transport_close(transport);
        return -1;
    }
    channel->on_xdp = !reason;
    channel->port = port;
    channel->type_of_service = params->socket_tos == AERON_NULL_VALUE ? 0 : (uint8_t)params->socket_tos;
    transport->bindings_clientd = channel;
    if (reason)
    {
        show_kernel_channel(channel, multicast ? bind_address : &local, reason, context->counters_manager);
    }
    return 0;
}

static int channel_close(aeron_udp_channel_transport_t* transport)
{
    struct channel* channel = transport->bindings_clientd;
    if (channel && transport->fd != -1)
    {
        if (engine.open && channel->on_xdp)
        {
            close_port(channel->port);
        }
        hide_kernel_channel(channel);
        free(channel);
        transport->bindings_clientd = NULL;
    }
    return aeron_udp_channel_transport_close(transport);
}

static int channel_send(aeron_udp_channel_data_paths_t* data_paths, aeron_udp_channel_transport_t* transport,
                        struct sockaddr_storage* address, struct iovec* messages, size_t count, int64_t* bytes)
{
    const struct channel* channel = transport->bindings_clientd;
    const struct sockaddr_in* to =
        (const struct sockaddr_in*)(transport->connected_address ? transport->connected_address : address);
    struct peer* peer = engine.working && channel && channel->on_xdp && to->sin_family == AF_INET
                            ? peers_find(&engine.peers, to->sin_addr.s_addr, engine.now_ms)
                            : NULL;
    for (size_t i = 0; peer && i < count; ++i)
    {
        if (messages[i].iov_len > engine.max_payload || !fits_path(peer, messages[i].iov_len)) // the kernel's to split
        {
            peer = NULL;
        }
    }
    if (!peer)
    {
        const int sent = aeron_udp_channel_transport_send(data_paths, transport, address, messages, count, bytes);
        if (channel && sent > 0)
        {
            add_to(SENT_BY_KERNEL, sent);
        }
        return sent;
    }

    // All or none: after a part, Aeron would send the whole again.
    if (!xsk_has_room(engine.xsk, (uint32_t)count))
    {
        return 0;
    }
    struct packet_address destination = { .ip = to->sin_addr.s_addr, .port = to->sin_port };
    memcpy(destination.mac, peer->mac, PACKET_MAC_LENGTH);
    size_t sent = 0;
    while (sent < count && xsk_queue(engine.xsk, channel->port, channel->type_of_service, &destination,
                                     messages[sent].iov_base, messages[sent].iov_len))
    {
        *bytes += (int64_t)messages[sent].iov_len;
        ++sent;
    }
    if (sent)
    {
        xsk_flush(engine.xsk);
        add_to(SENT, (int64_t)sent);
    }
    return (int)sent;
}

__attribute__((visibility("default"))) aeron_udp_channel_transport_bindings_t xdperon_transport = {
    channel_init,
    aeron_udp_channel_transport_reconnect,
    channel_close,
    receive_from_socket,
    channel_send,
    aeron_udp_channel_transport_get_so_rcvbuf,
    aeron_udp_channel_transport_bind_addr_and_port,
    poller_init,
    poller_close,
    poller_add,
    poller_remove,
    poller_poll,
    { "xdperon", "media", NULL },
};
