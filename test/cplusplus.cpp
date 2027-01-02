// SPDX-License-Identifier: Apache-2.0
// That a C++ program can include the headers and link the library. It needs neither root nor an interface.
#include <cstdio>
#include <cstring>

#include "../aeron/xdperon_counters.h"
#include "../core/peers.h"
#include "../core/transport.h"

static bool failed(const char* what)
{
    std::fprintf(stderr, "FAILED: %s\n", what);
    return false;
}

static bool test_packet()
{
    const packet_address from = { { 2, 0, 0, 0, 0, 1 }, htonl(0x0a000001), htons(1) };
    const packet_address to = { { 2, 0, 0, 0, 0, 2 }, htonl(0x0a000002), htons(2) };
    uint8_t frame[PACKET_HEADER_LENGTH + 4] = {};
    std::memcpy(frame + PACKET_HEADER_LENGTH, "text", 4);
    const size_t length = packet_write_headers(frame, &from, &to, 0, 4);

    packet_address read_from;
    packet_address read_to;
    uint8_t* payload;
    size_t payload_length;
    return (packet_parse(frame, length, &read_from, &read_to, &payload, &payload_length) && packet_intact(frame) &&
            payload_length == 4 && read_to.ip == to.ip) ||
           failed("packet");
}

static bool test_peers()
{
    static peers known;
    const uint8_t mac[PACKET_MAC_LENGTH] = { 2, 0, 0, 0, 0, 1 };
    peers_heard(&known, htonl(0x0a000001), mac, 0);
    return peers_find(&known, htonl(0x0a000001), 1) || failed("peers");
}

static bool test_transport()
{
    transport_options options = {};
    options.interface = "none";
    options.queue = ALL_QUEUES;
    options.copy = transport_options::COPY_AUTO;
    transport* opened = xsk_open(&options);
    if (opened)
    {
        opened->close(opened);
        return failed("opened an interface that does not exist");
    }
    return std::strstr(xsk_error(), "none") || failed("xsk_error");
}

int main()
{
    sockaddr_in address = {};
    address.sin_port = htons(7003);
    const bool passed = test_packet() && test_peers() && test_transport() &&
                        (xdperon_channel_id(&address) == 7003 || failed("xdperon_channel_id"));
    std::puts(passed ? "C++ test passed" : "C++ test failed");
    return !passed;
}
