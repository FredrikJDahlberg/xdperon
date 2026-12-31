// SPDX-License-Identifier: Apache-2.0
// Datagrams over AF_XDP with libxdperon.a alone. With an interface and a port it sends back whatever arrives there,
// until it is interrupted. With a peer and a text as well, it sends the text until the same comes back, and ends with 0
// then and 1 if nothing does. Only one program at a time can use an interface, so the two sides need a host each. It
// needs root.
#include <arpa/inet.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../core/transport.h"

enum
{
    ATTEMPTS = 20,
    ATTEMPT_MS = 250
};

struct echo
{
    struct transport* transport;
    unsigned long long returned;
};

struct request
{
    struct packet_address peer;
    const uint8_t* text;
    size_t length;
    bool answered;
};

static volatile sig_atomic_t running = 1;

static void stop(int signal)
{
    (void)signal;
    running = 0;
}

static int64_t now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

// A handler is called from within poll. The payload is only there until it returns. `from` has the MAC address that the
// datagram came from, so an answer needs no lookup, through a gateway either.
static void send_back(void* context, const struct packet_address* from, const struct packet_address* to,
                      uint8_t* payload, size_t length)
{
    (void)to;
    struct echo* echo = context;
    // False means that no send buffer is free. As with any UDP, the datagram is lost then, unless the program keeps it.
    echo->returned += echo->transport->send(echo->transport, from, payload, length);
}

static void check_answer(void* context, const struct packet_address* from, const struct packet_address* to,
                         uint8_t* payload, size_t length)
{
    (void)to;
    struct request* request = context;
    // Anyone can send to the port.
    if (from->ip == request->peer.ip && from->port == request->peer.port && length == request->length &&
        memcmp(payload, request->text, length) == 0)
    {
        request->answered = true;
    }
}

static int answer(struct transport* transport)
{
    struct echo echo = { .transport = transport };
    puts("ready");
    // Polling does not block, so this keeps a core busy: that is what saves the time of waking up.
    while (running)
    {
        transport->poll(transport, send_back, &echo);
    }
    printf("sent back %llu datagrams\n", echo.returned);
    return 0;
}

static int ask(struct transport* transport, const char* interface, struct request* request)
{
    if (request->length > xsk_max_payload(transport))
    {
        fprintf(stderr, "the text is too long: %zu bytes are the most\n", xsk_max_payload(transport));
        return 2;
    }
    // After opening, as attaching the XDP program can reset the interface. A peer on another subnet needs its gateway's
    // MAC address here instead.
    if (!resolve_mac(interface, &request->peer))
    {
        fprintf(stderr, "no MAC address found for the peer\n");
        return 2;
    }
    // Nothing is sent again by the library.
    for (int attempt = 0; running && attempt < ATTEMPTS; ++attempt)
    {
        transport->send(transport, &request->peer, request->text, request->length);
        for (const int64_t end = now_ms() + ATTEMPT_MS; running && now_ms() < end;)
        {
            transport->poll(transport, check_answer, request);
            if (request->answered)
            {
                puts("answered");
                return 0;
            }
        }
    }
    puts("no answer");
    return 1;
}

// In network byte order, or 0 if it is no port.
static uint16_t parse_port(const char* text)
{
    char* end;
    const long port = strtol(text, &end, 10);
    return *end == '\0' && port > 0 && port <= UINT16_MAX ? htons((uint16_t)port) : 0;
}

int main(int argc, char** argv)
{
    // ALL_QUEUES, as the interface chooses the queue that a datagram arrives on.
    struct transport_options options = { .queue = ALL_QUEUES };
    struct request request = { 0 };
    const bool asking = argc == 6;
    if ((argc != 3 && !asking) || (options.local_port = parse_port(argv[2])) == 0 ||
        (asking &&
         (inet_pton(AF_INET, argv[3], &request.peer.ip) != 1 || (request.peer.port = parse_port(argv[4])) == 0)))
    {
        fprintf(stderr, "usage: datagrams <interface> <port> [<peer's IPv4 address> <peer's port> <text>]\n");
        return 2;
    }
    options.interface = argv[1];
    if (!find_interface_ip(options.interface, &options.local_ip))
    {
        fprintf(stderr, "cannot read the IPv4 address of %s: %s\n", options.interface, strerror(errno));
        return 2;
    }

    setvbuf(stdout, NULL, _IOLBF, 0);
    const struct sigaction action = { .sa_handler = stop };
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);

    struct transport* transport = xsk_open(&options);
    if (!transport)
    {
        fprintf(stderr, "%s\n", xsk_error());
        return 2;
    }
    puts(xsk_description(transport));

    int result;
    if (asking)
    {
        request.text = (const uint8_t*)argv[5];
        request.length = strlen(argv[5]);
        result = ask(transport, options.interface, &request);
    }
    else
    {
        result = answer(transport);
    }
    transport->close(transport);
    return result;
}
