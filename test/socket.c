// SPDX-License-Identifier: Apache-2.0
// Two AF_XDP sockets of this process, on the two ends of a veth pair. Every byte of every datagram is compared, over
// all lengths and with the send buffers filled again and again: a buffer used too early, or lost, shows. Needs root;
// namespaces.sh runs it.
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../core/transport.h"
#include "contents.h"

#define CHECK(condition, ...)                                                                                          \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(condition))                                                                                              \
        {                                                                                                              \
            fprintf(stderr, "%s:%d: %s: ", __FILE__, __LINE__, #condition);                                            \
            fprintf(stderr, __VA_ARGS__);                                                                              \
            fputc('\n', stderr);                                                                                       \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

enum
{
    MOST_BYTES = 1472, // a 1,500-byte MTU, less the IP and UDP headers
    SEND_BUFFERS = 2048,
    ROUNDS = 40
};

struct side
{
    struct transport* transport;
    struct packet_address address;
    uint64_t sent;
    uint64_t received;
    size_t fixed_length; // SIZE_MAX for lengths that follow from the number
};

static size_t length_of(const struct side* sender, uint64_t number)
{
    return sender->fixed_length == SIZE_MAX ? contents_length(number, MOST_BYTES) : sender->fixed_length;
}

// The context is the sender. The veth pair keeps datagrams in order.
static void on_datagram(void* context, const struct packet_address* from, const struct packet_address* to,
                        uint8_t* payload, size_t length)
{
    (void)to;
    struct side* sender = context;
    const uint64_t number = sender->received++;
    CHECK(from->ip == sender->address.ip && from->port == sender->address.port, "datagram %llu's sender",
          (unsigned long long)number);
    CHECK(length == length_of(sender, number), "datagram %llu has %zu bytes", (unsigned long long)number, length);
    CHECK(contents_right(number, payload, length), "datagram %llu of %zu bytes", (unsigned long long)number, length);
}

static bool queue_next(struct side* sender, const struct side* receiver)
{
    uint8_t payload[MOST_BYTES];
    const size_t length = length_of(sender, sender->sent);
    contents_write(sender->sent, payload, length);
    if (!xsk_queue(sender->transport, sender->address.port, &receiver->address, payload, length))
    {
        return false;
    }
    ++sender->sent;
    return true;
}

static void await_all(struct side* sender, struct side* receiver)
{
    const time_t give_up = time(NULL) + 5;
    while (sender->received < sender->sent)
    {
        CHECK(time(NULL) < give_up, "%llu of %llu datagrams arrived", (unsigned long long)sender->received,
              (unsigned long long)sender->sent);
        sender->transport->poll(sender->transport, on_datagram, receiver);
        receiver->transport->poll(receiver->transport, on_datagram, sender);
    }
}

static void every_length(struct side* sender, struct side* receiver)
{
    for (size_t length = 0; length <= MOST_BYTES; ++length)
    {
        sender->fixed_length = length;
        CHECK(queue_next(sender, receiver), "no room for %zu bytes", length);
        xsk_flush(sender->transport);
        await_all(sender, receiver);
    }
    sender->fixed_length = SIZE_MAX;
}

static void fill(struct side* sender, struct side* receiver)
{
    const uint64_t before = sender->sent;
    while (queue_next(sender, receiver))
    {
        CHECK(sender->sent - before <= SEND_BUFFERS, "more datagrams than buffers");
    }
    // Fewer would mean that buffers were lost.
    CHECK(sender->sent - before == SEND_BUFFERS, "room for only %llu", (unsigned long long)(sender->sent - before));
    await_all(sender, receiver);
    for (int i = 0; i < SEND_BUFFERS / 16; ++i) // the last buffers come back
    {
        sender->transport->poll(sender->transport, on_datagram, receiver);
    }
}

// The buffers are counted afterwards, by fill().
static void too_long(struct side* sender, const struct side* receiver)
{
    static const uint8_t payload[XSK_MAX_PAYLOAD + 1];
    CHECK(!xsk_queue(sender->transport, sender->address.port, &receiver->address, payload, sizeof(payload)), "queued");
    CHECK(!sender->transport->send(sender->transport, &receiver->address, payload, sizeof(payload)), "sent");
}

static void open_side(struct side* side, const char* interface, const char* ip, uint8_t mac, bool generic)
{
    side->address = (struct packet_address){ { 2, 0, 0, 0, 0, mac }, inet_addr(ip), htons(40100) };
    side->fixed_length = SIZE_MAX;
    side->transport = xsk_open(&(struct transport_options){ .interface = interface,
                                                            .local_ip = side->address.ip,
                                                            .local_port = side->address.port,
                                                            .generic_xdp = generic });
    CHECK(side->transport, "%s: %s", interface, xsk_error());
}

int main(int count, char** arguments)
{
    if (count != 3 && count != 4)
    {
        fputs("usage: socket <interface> <the interface at its other end> [generic]\n", stderr);
        return 2;
    }
    struct side a = { 0 };
    struct side b = { 0 };
    open_side(&a, arguments[1], "10.96.0.1", 1, count == 4);
    open_side(&b, arguments[2], "10.96.0.2", 2, count == 4);
    every_length(&a, &b);
    every_length(&b, &a);
    too_long(&a, &b);
    too_long(&b, &a);
    for (int round = 0; round < ROUNDS; ++round)
    {
        fill(&a, &b);
        fill(&b, &a);
    }
    struct xsk_counts counts;
    xsk_count(a.transport, &counts);
    CHECK(counts.full == ROUNDS && counts.damaged == 0 && counts.dropped == 0 && counts.strays == 0,
          "%llu full, %llu damaged, %llu dropped, %llu strays", (unsigned long long)counts.full,
          (unsigned long long)counts.damaged, (unsigned long long)counts.dropped, (unsigned long long)counts.strays);
    a.transport->close(a.transport);
    b.transport->close(b.transport);
    printf("%llu datagrams compared\n", (unsigned long long)(a.received + b.received));
    return 0;
}
