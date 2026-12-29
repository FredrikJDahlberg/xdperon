// SPDX-License-Identifier: Apache-2.0
// Tests of the parts that need no network.
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/histogram.h"
#include "../src/packet.h"

#define CHECK(condition)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(condition))                                                                                              \
        {                                                                                                              \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                            \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

static void headers_round_trip(size_t payload_length)
{
    uint8_t frame[256];
    memset(frame, 0xab, sizeof(frame));
    const struct packet_address from = { { 2, 0, 0, 0, 0, 1 }, inet_addr("10.0.0.1"), htons(40101) };
    const struct packet_address to = { { 2, 0, 0, 0, 0, 2 }, inet_addr("10.0.0.2"), htons(40100) };
    const size_t length = packet_write_headers(frame, &from, &to, payload_length);
    CHECK(length == PACKET_HEADER_LENGTH + payload_length);
    CHECK(packet_udp_checksum(frame + 14, 8 + payload_length) == 0);

    struct packet_address read_from;
    struct packet_address read_to;
    uint8_t* payload;
    size_t read_length;
    CHECK(packet_parse(frame, sizeof(frame), &read_from, &read_to, &payload,
                       &read_length)); // padded, as short frames are
    CHECK(payload == frame + PACKET_HEADER_LENGTH && read_length == payload_length);
    CHECK(memcmp(read_from.mac, from.mac, 6) == 0 && read_from.ip == from.ip && read_from.port == from.port);
    CHECK(memcmp(read_to.mac, to.mac, 6) == 0 && read_to.ip == to.ip && read_to.port == to.port);
    CHECK(!packet_parse(frame, length - 1, &read_from, &read_to, &payload, &read_length));
    frame[23] = 6; // TCP
    CHECK(!packet_parse(frame, length, &read_from, &read_to, &payload, &read_length));
}

// The example IPv4 header of RFC 1071's well-known worked case, with checksum b861.
static void ip_checksum_is_the_standard_one(void)
{
    uint8_t frame[256] = { 0 };
    const struct packet_address from = { { 0 }, inet_addr("192.168.0.1"), 0 };
    const struct packet_address to = { { 0 }, inet_addr("192.168.0.199"), 0 };
    packet_write_headers(frame, &from, &to, 0x73 - 28);
    CHECK(frame[24] == 0xb8 && frame[25] == 0x61);
}

static void percentiles(void)
{
    static struct histogram histogram;
    CHECK(histogram_percentile(&histogram, 50) == 0);
    for (uint64_t value = 1; value <= 1000; ++value)
    {
        histogram_record(&histogram, value);
    }
    CHECK(histogram_percentile(&histogram, 50) == 500);
    CHECK(histogram_percentile(&histogram, 99) == 990);
    CHECK(histogram_percentile(&histogram, 99.9) == 999);
    CHECK(histogram.max == 1000);
}

static void large_values_are_within_a_thousandth(void)
{
    for (uint64_t value = 1; value < 1ull << 62; value = value * 3 + 1)
    {
        struct histogram* histogram = calloc(1, sizeof(*histogram));
        CHECK(histogram);
        histogram_record(histogram, value);
        histogram_record(histogram, UINT64_MAX);
        const uint64_t read = histogram_percentile(histogram, 50);
        CHECK(read >= value && read - value <= value / 1000);
        CHECK(histogram_percentile(histogram, 100) == UINT64_MAX);
        free(histogram);
    }
}

int main(void)
{
    headers_round_trip(24);
    headers_round_trip(101);
    ip_checksum_is_the_standard_one();
    percentiles();
    large_values_are_within_a_thousandth();
    puts("unit tests passed");
    return 0;
}
