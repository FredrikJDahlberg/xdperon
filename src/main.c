// SPDX-License-Identifier: Apache-2.0
// xdperon-ping: round-trip latency between two hosts over a kernel UDP socket or AF_XDP.
#include <arpa/inet.h>
#include <errno.h>
#include <getopt.h>
#include <ifaddrs.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "../core/transport.h"
#include "histogram.h"
#include "udp.h"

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

struct arguments
{
    struct transport_options transport;
    bool xdp;
    bool ping;
    struct packet_address peer;
    bool has_peer_mac;
    uint64_t rate; // 0 sends the next ping when the reply is in
    uint64_t seconds;
    uint64_t warmup_seconds;
    size_t size;
};

struct pong_state
{
    struct transport* transport;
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

static volatile sig_atomic_t running = 1;

void fail(const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    fputs("xdperon-ping: ", stderr);
    vfprintf(stderr, format, arguments);
    fputc('\n', stderr);
    va_end(arguments);
    exit(1);
}

static void stop(int signal)
{
    (void)signal;
    running = 0;
}

static uint64_t now_ns(void)
{
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (uint64_t)time.tv_sec * 1000000000ull + (uint64_t)time.tv_nsec;
}

static void on_ping(void* context, const struct packet_address* from, const struct packet_address* to,
                    uint8_t* payload, size_t length)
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
    if (state->transport->send(state->transport, from, payload, length))
    {
        ++state->replied;
    }
    else
    {
        ++state->refused;
    }
}

static void on_pong(void* context, const struct packet_address* from, const struct packet_address* to,
                    uint8_t* payload, size_t length)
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

static void run_pong(struct transport* transport)
{
    struct pong_state state = { .transport = transport };
    printf("pong: ready\n");
    while (running)
    {
        transport->poll(transport, on_ping, &state);
    }
    printf("pong: replied %llu, refused %llu\n", (unsigned long long)state.replied, (unsigned long long)state.refused);
}

static void run_ping(struct transport* transport, const struct arguments* arguments)
{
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
            // Open loop: a ping is timed from when it was due, so a stall counts for every ping due during it.
            due = start + (uint64_t)((__uint128_t)sent * 1000000000ull / arguments->rate);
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
            message.sequence = sent;
            message.due_ns = due;
            memcpy(payload, &message, sizeof(message));
            if (transport->send(transport, &arguments->peer, payload, arguments->size))
            {
                ++sent;
            }
            else
            {
                ++refused;
            }
        }
        transport->poll(transport, on_pong, &state);
    }
    for (const uint64_t drained = now_ns() + DRAIN_NS; state.received < sent && now_ns() < drained;)
    {
        transport->poll(transport, on_pong, &state);
    }

    const struct histogram* latency = &state.latency;
    printf("ping: sent %llu, lost %lld, reordered %llu, duplicated %llu, refused %llu\n", (unsigned long long)sent,
           (long long)(sent - state.received), (unsigned long long)state.reordered,
           (unsigned long long)state.duplicates, (unsigned long long)refused);
    printf("latency us: p50 %.1f  p99 %.1f  p99.9 %.1f  max %.1f  (%llu round trips)\n",
           (double)histogram_percentile(latency, 50) / 1000, (double)histogram_percentile(latency, 99) / 1000,
           (double)histogram_percentile(latency, 99.9) / 1000, (double)latency->max / 1000,
           (unsigned long long)latency->count);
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
          "ping only:\n"
          "  --peer IP[:PORT]      the pong side (default port 40100)\n"
          "  --peer-mac MAC        xdp: its MAC, or the gateway's when it is on another subnet\n"
          "  --rate N              pings a second, timed from when each was due (default: one at a time)\n"
          "  --seconds N           measured time (default 10)\n"
          "  --warmup N            seconds before it that are left out (default 2)\n"
          "  --size N              payload bytes, 24 to 1458 (default 100)\n",
          out);
}

static uint64_t number(const char* option, const char* text, uint64_t least, uint64_t most)
{
    char* end;
    errno = 0;
    const unsigned long long value = strtoull(text, &end, 10);
    if (errno || end == text || *end || *text == '-' || value < least || value > most)
    {
        fail("--%s takes a number from %llu to %llu, not '%s'", option, (unsigned long long)least,
             (unsigned long long)most, text);
    }
    return value;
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
        peer->port = htons((uint16_t)number("peer", colon + 1, 1, 65535));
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

static uint32_t interface_address(const char* interface)
{
    struct ifaddrs* all;
    uint32_t address = 0;
    if (getifaddrs(&all))
    {
        fail("getifaddrs: %s", strerror(errno));
    }
    for (const struct ifaddrs* one = all; one && !address; one = one->ifa_next)
    {
        if (one->ifa_addr && one->ifa_addr->sa_family == AF_INET && strcmp(one->ifa_name, interface) == 0)
        {
            address = ((const struct sockaddr_in*)(const void*)one->ifa_addr)->sin_addr.s_addr;
        }
    }
    freeifaddrs(all);
    if (!address)
    {
        fail("%s has no IPv4 address", interface);
    }
    return address;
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
                                             { "rate", required_argument, NULL, 'r' },
                                             { "seconds", required_argument, NULL, 's' },
                                             { "warmup", required_argument, NULL, 'w' },
                                             { "size", required_argument, NULL, 'z' },
                                             { "help", no_argument, NULL, 'h' },
                                             { 0 } };
    struct arguments arguments = { .transport.queue = ALL_QUEUES,
                                   .peer.port = htons(40100),
                                   .seconds = 10,
                                   .warmup_seconds = 2,
                                   .size = 100 };
    int option;
    while ((option = getopt_long(argc, argv, "h", options, NULL)) != -1)
    {
        switch (option)
        {
            case 't':
                arguments.xdp = strcmp(optarg, "xdp") == 0;
                if (!arguments.xdp && strcmp(optarg, "udp") != 0)
                {
                    fail("--transport is udp or xdp, not '%s'", optarg);
                }
                break;
            case 'i':
                arguments.transport.interface = optarg;
                break;
            case 'p':
                arguments.transport.local_port = htons((uint16_t)number("port", optarg, 1, 65535));
                break;
            case 'q':
                arguments.transport.queue = (int)number("queue", optarg, 0, 255);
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
                arguments.transport.busy_poll_us = (int)number("busy-poll", optarg, 0, 10000);
                break;
            case 'a':
                parse_peer(optarg, &arguments.peer);
                break;
            case 'm':
                parse_mac(optarg, arguments.peer.mac);
                arguments.has_peer_mac = true;
                break;
            case 'r':
                arguments.rate = number("rate", optarg, 0, 100000000);
                break;
            case 's':
                arguments.seconds = number("seconds", optarg, 1, 86400);
                break;
            case 'w':
                arguments.warmup_seconds = number("warmup", optarg, 0, 3600);
                break;
            case 'z':
                arguments.size = (size_t)number("size", optarg, sizeof(struct message), MAX_PAYLOAD);
                break;
            case 'h':
                usage(stdout);
                exit(0);
            default:
                usage(stderr);
                exit(2);
        }
    }
    if (optind + 1 != argc || !arguments.transport.interface ||
        (strcmp(argv[optind], "ping") != 0 && strcmp(argv[optind], "pong") != 0))
    {
        usage(stderr);
        exit(2);
    }
    arguments.ping = strcmp(argv[optind], "ping") == 0;
    if (arguments.ping && !arguments.peer.ip)
    {
        fail("ping needs --peer");
    }
    if (!arguments.transport.local_port)
    {
        arguments.transport.local_port = htons(arguments.ping ? 40101 : 40100);
    }
    arguments.transport.local_ip = interface_address(arguments.transport.interface);
    return arguments;
}

int main(int argc, char** argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct arguments arguments = parse_arguments(argc, argv);

    const struct sigaction action = { .sa_handler = stop };
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);

    struct transport* transport = arguments.xdp ? xsk_open(&arguments.transport) : udp_open(&arguments.transport);
    if (!transport)
    {
        fail("%s", xsk_error());
    }
    if (arguments.ping)
    {
        // Attaching a program can reset the link, so the peer is looked up after it.
        if (arguments.xdp && !arguments.has_peer_mac && !resolve_mac(arguments.transport.interface, &arguments.peer))
        {
            fail("no MAC address found for the peer: give --peer-mac");
        }
        run_ping(transport, &arguments);
    }
    else
    {
        run_pong(transport);
    }
    transport->report(transport);
    transport->close(transport);
    return 0;
}
