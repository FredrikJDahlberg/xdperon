// SPDX-License-Identifier: Apache-2.0
// xdperon-ping: round-trip latency between two hosts over a kernel UDP socket or AF_XDP, or DPDK in the build of
// `make dpdk`.
#include <arpa/inet.h>
#include <errno.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../core/transport.h"
#include "histogram.h"
#include "tool.h"
#include "udp.h"
#ifdef WITH_DPDK
#include "../core/dpdk.h"
#endif

const char tool_name[] = "xdperon-ping";

#define MOST_BURST 64
#define MAX_PAYLOAD 1458 // a 1,500-byte Ethernet frame, less the headers
#define MAGIC 0x70646278u
#define REPLY_TIMEOUT_NS 100000000ull // closed loop: the ping counts as lost after this
#define DRAIN_NS 200000000ull
#define SEEN (1u << 20) // sequences back that a duplicate is recognised

struct message
{
    uint32_t magic;
    uint32_t run; // tells a late reply to an earlier run from this one's
    uint64_t sequence;
    uint64_t due_ns;
};

enum kind
{
    KERNEL_UDP,
    AF_XDP_SOCKET,
    DPDK
};

struct arguments
{
    struct transport_options transport;
    enum kind kind;
    const char* device;        // DPDK's, in place of the interface
    const char* eal_arguments; // DPDK's
    bool ping;
    struct packet_address peer;
    bool has_peer_mac;
    uint64_t rate; // 0 sends the next ping when the reply is in
    uint64_t burst; // datagrams that the card is told of at once
    uint64_t seconds;
    uint64_t warmup_seconds;
    size_t size;
};

// Sends datagrams that leave together, at the latest with flush.
struct sender
{
    struct transport* transport;
    enum kind kind;
    uint16_t port; // this side's, in network byte order
};

struct pong_state
{
    struct sender sender;
    bool burst;  // answers all that a poll brings at once
    bool queued; // answers that have not been flushed
    uint64_t replied;
    uint64_t refused;
};

struct ping_state
{
    struct histogram latency;
    uint32_t run;
    uint64_t record_from_ns;
    uint64_t received;
    uint64_t next_expected;
    uint64_t reordered;
    uint64_t duplicates;
    uint64_t seen[SEEN]; // the last sequence received in each place, plus 1
};

static bool queue(const struct sender* self, const struct packet_address* to, const uint8_t* payload, size_t length)
{
    switch (self->kind)
    {
        case AF_XDP_SOCKET:
            return xsk_queue(self->transport, self->port, to, payload, length);
#ifdef WITH_DPDK
        case DPDK:
            return dpdk_queue(self->transport, to, payload, length);
#endif
        default: // a system call for each, as a burst is not what the kernel's socket is here for
            return self->transport->send(self->transport, to, payload, length);
    }
}

static void flush(const struct sender* self)
{
    if (self->kind == AF_XDP_SOCKET)
    {
        xsk_flush(self->transport);
    }
#ifdef WITH_DPDK
    if (self->kind == DPDK)
    {
        dpdk_flush(self->transport);
    }
#endif
}

static void on_ping(void* context, const struct packet_address* from, const struct packet_address* to, uint8_t* payload,
                    size_t length)
{
    (void)to;
    struct pong_state* state = context;
    struct message message;
    if (length < sizeof(message) || length > MAX_PAYLOAD)
    {
        return;
    }
    memcpy(&message, payload, sizeof(message));
    if (message.magic != MAGIC)
    {
        return;
    }
    if (queue(&state->sender, from, payload, length))
    {
        ++state->replied;
        state->queued = true;
        if (!state->burst)
        {
            flush(&state->sender);
            state->queued = false;
        }
    }
    else
    {
        ++state->refused;
    }
}

static void on_pong(void* context, const struct packet_address* from, const struct packet_address* to, uint8_t* payload,
                    size_t length)
{
    (void)to;
    (void)from;
    struct ping_state* state = context;
    struct message message;
    if (length < sizeof(message))
    {
        return;
    }
    memcpy(&message, payload, sizeof(message));
    if (message.magic != MAGIC || message.run != state->run)
    {
        return;
    }
    uint64_t* seen = &state->seen[message.sequence % SEEN];
    if (*seen == message.sequence + 1)
    {
        ++state->duplicates;
        return;
    }
    *seen = message.sequence + 1;
    ++state->received;
    if (message.sequence < state->next_expected)
    {
        ++state->reordered;
    }
    else
    {
        state->next_expected = message.sequence + 1;
    }
    if (message.due_ns >= state->record_from_ns)
    {
        histogram_record(&state->latency, now_ns() - message.due_ns);
    }
}

static void run_pong(const struct sender* sender, bool burst)
{
    struct transport* transport = sender->transport;
    struct pong_state state = { .sender = *sender, .burst = burst };
    printf("pong: ready\n");
    while (running)
    {
        transport->poll(transport, on_ping, &state);
        if (state.queued)
        {
            flush(sender);
            state.queued = false;
        }
    }
    printf("pong: replied %llu, refused %llu\n", (unsigned long long)state.replied, (unsigned long long)state.refused);
}

static void run_ping(const struct sender* sender, const struct arguments* arguments)
{
    struct transport* transport = sender->transport;
    static struct ping_state state;
    uint8_t payload[MAX_PAYLOAD] = { 0 };
    const uint64_t start = now_ns();
    const uint64_t end = start + (arguments->warmup_seconds + arguments->seconds) * 1000000000ull;
    state.run = (uint32_t)start ^ (uint32_t)getpid();
    state.record_from_ns = start + arguments->warmup_seconds * 1000000000ull;

    struct message message = { .magic = MAGIC, .run = state.run };
    uint64_t sent = 0;
    uint64_t refused = 0;
    uint64_t due = start;
    while (running)
    {
        const uint64_t now = now_ns();
        bool send;
        if (arguments->rate)
        {
            // Open loop: a ping is timed from when it was due, so a stall counts for every ping due during it. All of a
            // burst are due with its first.
            const uint64_t first = sent - sent % arguments->burst;
            due = start + (uint64_t)((__uint128_t)first * 1000000000ull / arguments->rate);
            send = now >= due;
        }
        else
        {
            send = state.next_expected == sent || now - due > REPLY_TIMEOUT_NS;
            due = send ? now : due;
        }
        if (send && due >= end)
        {
            break;
        }
        if (send)
        {
            bool queued;
            do
            {
                message.sequence = sent;
                message.due_ns = due;
                memcpy(payload, &message, sizeof(message));
                queued = queue(sender, &arguments->peer, payload, arguments->size);
                sent += queued;
                refused += !queued;
            } while (queued && sent % arguments->burst); // the rest of a burst that is refused stays due
            flush(sender);
        }
        transport->poll(transport, on_pong, &state);
    }
    for (const uint64_t drained = now_ns() + DRAIN_NS; state.received < sent && now_ns() < drained;)
    {
        transport->poll(transport, on_pong, &state);
    }

    printf("ping: sent %llu, lost %lld, reordered %llu, duplicated %llu, refused %llu\n", (unsigned long long)sent,
           (long long)(sent - state.received), (unsigned long long)state.reordered,
           (unsigned long long)state.duplicates, (unsigned long long)refused);
    print_latency(&state.latency);
}

static void usage(FILE* out)
{
    fputs("usage: xdperon-ping pong|ping --interface NAME [options]\n"
          "  --transport udp|xdp   the kernel's socket or AF_XDP (default udp)\n"
          "  --interface NAME      network interface\n"
          "  --port N              this side's UDP port (default 40100 for pong, 40101 for ping)\n"
          "  --queue N             xdp: use one queue of the interface (default: receive on all)\n"
          "  --copy auto|on|off    xdp: off requires zero-copy (default auto)\n"
          "  --generic-xdp         xdp: for drivers without XDP; slow\n"
          "  --busy-poll USEC      poll the driver from this thread instead of waiting for interrupts\n"
          "  --burst N             send N at a time, 64 at the most, and tell the card once; a pong with more than 1\n"
          "                        answers all that it finds at once (default 1; udp: still one by one)\n"
#ifdef WITH_DPDK
          "for --transport dpdk, which takes no --interface and needs --peer-mac to ping:\n"
          "  --device DEVICE       a PCI address, or a virtual device such as net_af_packet0,iface=veth0\n"
          "  --local-ip IP         this side's address, as the kernel has none for the interface\n"
          "  --eal \"ARGUMENTS\"     more arguments for DPDK itself\n"
#endif
          "ping only:\n"
          "  --peer IP[:PORT]      the pong side (default port 40100)\n"
          "  --peer-mac MAC        xdp: its MAC, or the gateway's when it is on another subnet\n"
          "  --rate N              pings a second, timed from when each was due (default: one at a time)\n"
          "  --seconds N           measured time (default 10)\n"
          "  --warmup N            seconds before it that are left out (default 2)\n"
          "  --size N              payload bytes, 24 to 1458 (default 100)\n",
          out);
}

static void parse_peer(const char* text, struct packet_address* peer)
{
    char host[INET_ADDRSTRLEN] = "";
    const char* colon = strchr(text, ':');
    const size_t length = colon ? (size_t)(colon - text) : strlen(text);
    if (length < sizeof(host))
    {
        memcpy(host, text, length);
    }
    if (inet_pton(AF_INET, host, &peer->ip) != 1)
    {
        fail("--peer takes an IPv4 address and an optional port, not '%s'", text);
    }
    if (colon)
    {
        peer->port = htons((uint16_t)parse_number("--peer", colon + 1, 1, 65535));
    }
}

static void parse_mac(const char* text, uint8_t* mac)
{
    unsigned bytes[PACKET_MAC_LENGTH];
    char rest;
    if (sscanf(text, "%2x:%2x:%2x:%2x:%2x:%2x%c", &bytes[0], &bytes[1], &bytes[2], &bytes[3], &bytes[4], &bytes[5],
               &rest) != PACKET_MAC_LENGTH)
    {
        fail("--peer-mac takes a MAC address, not '%s'", text);
    }
    for (int i = 0; i < PACKET_MAC_LENGTH; ++i)
    {
        mac[i] = (uint8_t)bytes[i];
    }
}

static enum kind parse_kind(const char* text)
{
    if (strcmp(text, "udp") == 0)
    {
        return KERNEL_UDP;
    }
    if (strcmp(text, "xdp") == 0)
    {
        return AF_XDP_SOCKET;
    }
#ifdef WITH_DPDK
    if (strcmp(text, "dpdk") == 0)
    {
        return DPDK;
    }
    fail("--transport is udp, xdp or dpdk, not '%s'", text);
#else
    fail("--transport is udp or xdp, not '%s'%s", text,
         strcmp(text, "dpdk") == 0 ? ": `make dpdk` builds an xdperon-ping that has it" : "");
#endif
}

static struct arguments parse_arguments(int argc, char** argv)
{
    static const struct option options[] = { { "transport", required_argument, NULL, 't' },
                                             { "interface", required_argument, NULL, 'i' },
                                             { "port", required_argument, NULL, 'p' },
                                             { "queue", required_argument, NULL, 'q' },
                                             { "copy", required_argument, NULL, 'c' },
                                             { "generic-xdp", no_argument, NULL, 'g' },
                                             { "busy-poll", required_argument, NULL, 'b' },
                                             { "peer", required_argument, NULL, 'a' },
                                             { "peer-mac", required_argument, NULL, 'm' },
                                             { "burst", required_argument, NULL, 'n' },
                                             { "rate", required_argument, NULL, 'r' },
                                             { "seconds", required_argument, NULL, 's' },
                                             { "warmup", required_argument, NULL, 'w' },
                                             { "size", required_argument, NULL, 'z' },
                                             { "device", required_argument, NULL, 'd' },
                                             { "local-ip", required_argument, NULL, 'l' },
                                             { "eal", required_argument, NULL, 'e' },
                                             { "help", no_argument, NULL, 'h' },
                                             { 0 } };
    struct arguments arguments = { .transport.queue = ALL_QUEUES,
                                   .peer.port = htons(40100),
                                   .seconds = 10,
                                   .warmup_seconds = 2,
                                   .size = 100,
                                   .burst = 1 };
    int option;
    while ((option = getopt_long(argc, argv, "h", options, NULL)) != -1)
    {
        switch (option)
        {
            case 't':
                arguments.kind = parse_kind(optarg);
                break;
            case 'd':
                arguments.device = optarg;
                break;
            case 'l':
                if (inet_pton(AF_INET, optarg, &arguments.transport.local_ip) != 1)
                {
                    fail("--local-ip takes an IPv4 address, not '%s'", optarg);
                }
                break;
            case 'e':
                arguments.eal_arguments = optarg;
                break;
            case 'i':
                arguments.transport.interface = optarg;
                break;
            case 'p':
                arguments.transport.local_port = htons((uint16_t)parse_number("--port", optarg, 1, 65535));
                break;
            case 'q':
                arguments.transport.queue = (int)parse_number("--queue", optarg, 0, 255);
                break;
            case 'c':
                arguments.transport.copy = strcmp(optarg, "on") == 0    ? COPY_FORCE
                                           : strcmp(optarg, "off") == 0 ? COPY_ZERO
                                                                        : COPY_AUTO;
                if (arguments.transport.copy == COPY_AUTO && strcmp(optarg, "auto") != 0)
                {
                    fail("--copy is auto, on or off, not '%s'", optarg);
                }
                break;
            case 'g':
                arguments.transport.generic_xdp = true;
                break;
            case 'b':
                arguments.transport.busy_poll_us = (int)parse_number("--busy-poll", optarg, 0, 10000);
                break;
            case 'a':
                parse_peer(optarg, &arguments.peer);
                break;
            case 'm':
                parse_mac(optarg, arguments.peer.mac);
                arguments.has_peer_mac = true;
                break;
            case 'n':
                arguments.burst = parse_number("--burst", optarg, 1, MOST_BURST);
                break;
            case 'r':
                arguments.rate = parse_number("--rate", optarg, 0, 100000000);
                break;
            case 's':
                arguments.seconds = parse_number("--seconds", optarg, 1, 86400);
                break;
            case 'w':
                arguments.warmup_seconds = parse_number("--warmup", optarg, 0, 3600);
                break;
            case 'z':
                arguments.size = (size_t)parse_number("--size", optarg, sizeof(struct message), MAX_PAYLOAD);
                break;
            case 'h':
                usage(stdout);
                exit(0);
            default:
                usage(stderr);
                exit(2);
        }
    }
    const bool dpdk = arguments.kind == DPDK;
    if (optind + 1 != argc || !(dpdk ? arguments.device : arguments.transport.interface) ||
        (strcmp(argv[optind], "ping") != 0 && strcmp(argv[optind], "pong") != 0))
    {
        usage(stderr);
        exit(2);
    }
    arguments.ping = strcmp(argv[optind], "ping") == 0;
    if (arguments.ping && arguments.burst > 1 && !arguments.rate)
    {
        fail("ping needs --rate with --burst");
    }
    if (arguments.ping && !arguments.peer.ip)
    {
        fail("ping needs --peer");
    }
    if (!arguments.transport.local_port)
    {
        arguments.transport.local_port = htons(arguments.ping ? 40101 : 40100);
    }
    if (dpdk && !arguments.transport.local_ip)
    {
        fail("dpdk needs --local-ip");
    }
    if (dpdk && arguments.ping && !arguments.has_peer_mac)
    {
        fail("dpdk needs --peer-mac to ping, as it cannot look the address up");
    }
    if (!dpdk && !find_interface_ip(arguments.transport.interface, &arguments.transport.local_ip))
    {
        fail("cannot read the IPv4 address of %s: %s", arguments.transport.interface, strerror(errno));
    }
    return arguments;
}

static struct transport* open_transport(const struct arguments* arguments)
{
    if (arguments->kind == KERNEL_UDP)
    {
        return udp_open(&arguments->transport);
    }
    struct transport* transport;
    size_t most;
#ifdef WITH_DPDK
    if (arguments->kind == DPDK)
    {
        const struct dpdk_options options = { .device = arguments->device,
                                              .eal_arguments = arguments->eal_arguments,
                                              .local_ip = arguments->transport.local_ip,
                                              .local_port = arguments->transport.local_port };
        transport = dpdk_open(&options);
        if (!transport)
        {
            fail("%s", dpdk_error());
        }
        printf("dpdk: %s\n", dpdk_description(transport));
        most = dpdk_max_payload(transport);
    }
    else
#endif
    {
        transport = xsk_open(&arguments->transport);
        if (!transport)
        {
            fail("%s", xsk_error());
        }
        printf("xsk: %s\n", xsk_description(transport));
        most = xsk_max_payload(transport);
    }
    if (arguments->ping && arguments->size > most)
    {
        fail("--size is at most %zu with this interface's MTU", most);
    }
    return transport;
}

int main(int argc, char** argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct arguments arguments = parse_arguments(argc, argv);

    stop_on_signals();

    struct transport* transport = open_transport(&arguments);
    const struct sender sender = { transport, arguments.kind, arguments.transport.local_port };
    if (arguments.ping)
    {
        // Attaching a program can reset the link, so the peer is looked up after it.
        if (arguments.kind == AF_XDP_SOCKET && !arguments.has_peer_mac &&
            !resolve_mac(arguments.transport.interface, &arguments.peer))
        {
            fail("no MAC address found for the peer: give --peer-mac");
        }
        run_ping(&sender, &arguments);
    }
    else
    {
        run_pong(&sender, arguments.burst > 1);
    }
    transport->report(transport);
    transport->close(transport);
    return 0;
}
