// SPDX-License-Identifier: Apache-2.0
// Tests of the parts that need no network.
#include <arpa/inet.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../core/capture.h"
#include "../core/packet.h"
#include "../core/peers.h"
#include "../src/histogram.h"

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
    const size_t length = packet_write_headers(frame, &from, &to, 0xb8, payload_length);
    CHECK(length == PACKET_HEADER_LENGTH + payload_length);
    CHECK(frame[15] == 0xb8);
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

static void tags_come_and_go(void)
{
    uint8_t frame[256] = { 0 };
    uint8_t plain[256] = { 0 };
    const struct packet_address from = { { 2, 0, 0, 0, 0, 1 }, inet_addr("10.0.0.1"), htons(40101) };
    const struct packet_address to = { { 2, 0, 0, 0, 0, 2 }, inet_addr("10.0.0.2"), htons(40100) };
    size_t length = packet_write_headers(plain, &from, &to, 0, 20);
    packet_write_headers(frame + PACKET_TAG_LENGTH, &from, &to, 0, 20);
    packet_tag(frame, 4094);
    CHECK(memcmp(frame, plain, 12) == 0 && memcmp(frame + 12, (const uint8_t[]){ 0x81, 0, 0x0f, 0xfe, 8, 0 }, 6) == 0);

    frame[14] |= 0xe0; // a priority, which is no part of the VLAN's number
    size_t tagged = length + PACKET_TAG_LENGTH;
    uint16_t vlan;
    CHECK(packet_untag(frame, &tagged, &vlan) == frame + PACKET_TAG_LENGTH && vlan == 4094 && tagged == length);
    CHECK(memcmp(frame + PACKET_TAG_LENGTH, plain, length) == 0);

    CHECK(packet_untag(plain, &length, &vlan) == plain && vlan == 0);
    size_t cut = 17;
    packet_tag(frame, 5);
    CHECK(packet_untag(frame, &cut, &vlan) == frame && vlan == 0 && cut == 17);
}

// Whatever bit changes behind the Ethernet header, the datagram is refused.
static void damage_is_noticed(size_t payload_length)
{
    uint8_t frame[256];
    memset(frame, 0x5a, sizeof(frame));
    const struct packet_address from = { { 2, 0, 0, 0, 0, 1 }, inet_addr("10.0.0.1"), htons(40101) };
    const struct packet_address to = { { 2, 0, 0, 0, 0, 2 }, inet_addr("10.0.0.2"), htons(40100) };
    const size_t length = packet_write_headers(frame, &from, &to, 0xb8, payload_length);
    CHECK(packet_intact(frame));
    struct packet_address address;
    uint8_t* payload;
    size_t read_length;
    for (size_t bit = 14 * 8; bit < length * 8; ++bit)
    {
        frame[bit / 8] ^= (uint8_t)(1 << bit % 8);
        CHECK(!packet_parse(frame, length, &address, &address, &payload, &read_length) || !packet_intact(frame));
        frame[bit / 8] ^= (uint8_t)(1 << bit % 8);
    }
    memset(frame + 40, 0, 2); // a sender may leave the checksum out
    CHECK(packet_intact(frame));
}

// Of any bytes at all, nothing outside the frame is read: the sanitizer watches the ends of the allocation.
static void any_bytes_are_safe(void)
{
    srand(1);
    int parsed = 0;
    for (int round = 0; round < 200000; ++round)
    {
        const size_t length = (size_t)(rand() % 100);
        uint8_t* frame = malloc(length ? length : 1);
        CHECK(frame);
        for (size_t i = 0; i < length; ++i)
        {
            frame[i] = (uint8_t)rand();
        }
        if (length >= PACKET_HEADER_LENGTH) // else hardly any would get past the first checks
        {
            memcpy(frame + 12, (const uint8_t[]){ 8, 0, 0x45 }, 3);
            frame[23] = 17;
            frame[38] = 0;
        }
        struct packet_address address;
        uint8_t* payload;
        size_t payload_length;
        if (packet_parse(frame, length, &address, &address, &payload, &payload_length))
        {
            CHECK(payload + payload_length <= frame + length);
            packet_intact(frame);
            ++parsed;
        }
        free(frame);
    }
    CHECK(parsed > 1000);
}

// The example IPv4 header of RFC 1071's well-known worked case, with checksum b861.
static void ip_checksum_is_the_standard_one(void)
{
    uint8_t frame[256] = { 0 };
    const struct packet_address from = { { 0 }, inet_addr("192.168.0.1"), 0 };
    const struct packet_address to = { { 0 }, inet_addr("192.168.0.199"), 0 };
    packet_write_headers(frame, &from, &to, 0, 0x73 - 28);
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

static void a_peer_is_known_until_it_falls_silent(void)
{
    static struct peers peers;
    const uint8_t first[PACKET_MAC_LENGTH] = { 2, 0, 0, 0, 0, 1 };
    const uint8_t second[PACKET_MAC_LENGTH] = { 2, 0, 0, 0, 0, 2 };
    CHECK(!peers_find(&peers, 7, 0));
    peers_heard(&peers, 7, first, 100);
    CHECK(memcmp(peers_find(&peers, 7, 100 + PEER_LIFETIME_MS)->mac, first, PACKET_MAC_LENGTH) == 0);
    CHECK(!peers_find(&peers, 7, 101 + PEER_LIFETIME_MS));
    peers_heard(&peers, 7, second, 5000);
    CHECK(memcmp(peers_find(&peers, 7, 5000)->mac, second, PACKET_MAC_LENGTH) == 0);
}

static void a_path_is_kept_for_its_peer_alone(void)
{
    static struct peers peers;
    const uint8_t mac[PACKET_MAC_LENGTH] = { 2 };
    peers_heard(&peers, 1, mac, 1);
    peers_find(&peers, 1, 1)->path_payload = 1372;
    peers_find(&peers, 1, 1)->path_due_ms = 1001;
    peers_heard(&peers, 1, mac, 2);
    CHECK(peers_find(&peers, 1, 2)->path_payload == 1372 && peers_find(&peers, 1, 2)->path_due_ms == 1001);
    // Many more than there is room for, so that every place is taken over.
    for (uint32_t ip = 2; ip <= 4 * PEER_SETS * PEER_WAYS; ++ip)
    {
        peers_heard(&peers, ip, mac, ip);
        struct peer* peer = peers_find(&peers, ip, ip);
        CHECK(peer->path_payload == 0 && peer->path_due_ms == 0);
        peer->path_payload = 1;
        peer->path_due_ms = 1;
    }
}

static void the_newest_peers_are_kept(void)
{
    static struct peers peers;
    const uint8_t mac[PACKET_MAC_LENGTH] = { 2 };
    for (uint32_t ip = 1; ip <= 4 * PEER_SETS * PEER_WAYS; ++ip)
    {
        peers_heard(&peers, ip, mac, ip);
        CHECK(peers_find(&peers, ip, ip));
        CHECK(ip < 2 || peers_find(&peers, ip - 1, ip));
    }
}

// Reads one record as xdperon-capture does, and says whether it is the one of that number.
static bool is_captured(struct capture_control* control, const uint8_t* ring, uint32_t number, size_t length)
{
    const uint8_t* at = ring + control->head % CAPTURE_RING_SIZE;
    struct capture_record record;
    uint32_t first;
    memcpy(&record, at, sizeof(record));
    memcpy(&first, at + sizeof(record), sizeof(first));
    control->head += capture_record_size(length);
    return record.length == length && record.time_ns == number && record.interface == 1 &&
           record.sent == (number % 2 == 1) && first == number && at[sizeof(record) + length - 1] == 0x5a;
}

static void frames_are_captured_while_there_is_a_reader(void)
{
    char path[64];
    snprintf(path, sizeof(path), "/tmp/xdperon-unit-%d", (int)getpid());
    struct capture* capture = capture_open(path, (const char* const[]){ "one", "two" }, 2);
    CHECK(capture && capture_find(capture, "two") == 1 && capture_find(capture, "three") == -1);
    const int file = open(path, O_RDWR);
    struct capture_control* control = mmap(NULL, sizeof(*control), PROT_READ | PROT_WRITE, MAP_SHARED, file, 0);
    const uint8_t* ring = capture_map_ring(file);
    CHECK(control != MAP_FAILED && ring && control->magic == CAPTURE_MAGIC && control->writer_ms);

    capture_look(capture, 10000);
    CHECK(!capture_is_on(capture));
    control->reader_ms = 10000;
    capture_look(capture, 10000 + CAPTURE_READER_LIFETIME_MS - 1);
    CHECK(capture_is_on(capture) && control->writing);

    // More than the ring holds, three times over, with a length that puts records across its end
    uint8_t frame[1501];
    memset(frame, 0x5a, sizeof(frame));
    const uint32_t fit = CAPTURE_RING_SIZE / (uint32_t)capture_record_size(sizeof(frame));
    uint32_t number = 0;
    for (uint64_t left_out = 5; left_out <= 15; left_out += 5)
    {
        const uint32_t first = number;
        for (uint32_t i = 0; i < fit + 5; ++i, ++number)
        {
            memcpy(frame, &number, sizeof(number));
            capture_add(capture, 1, number % 2 == 1, frame, sizeof(frame), number);
        }
        CHECK(control->left_out == left_out);
        for (uint32_t i = 0; i < fit; ++i)
        {
            CHECK(is_captured(control, ring, first + i, sizeof(frame)));
        }
        CHECK(control->head == control->tail);
    }

    // What a reader could write there does no harm.
    control->head = control->tail + 8;
    capture_add(capture, 1, false, frame, sizeof(frame), 0);
    control->head = control->tail - CAPTURE_RING_SIZE - 8;
    capture_add(capture, 1, false, frame, sizeof(frame), 0);
    CHECK(control->left_out == 17);

    capture_look(capture, 10000 + CAPTURE_READER_LIFETIME_MS);
    CHECK(!capture_is_on(capture) && !control->writing);
    capture_close(capture);
    CHECK(access(path, F_OK) != 0);
    munmap(control, sizeof(*control));
    munmap((void*)ring, 2 * (size_t)CAPTURE_RING_SIZE);
    close(file);
}

int main(void)
{
    frames_are_captured_while_there_is_a_reader();
    a_peer_is_known_until_it_falls_silent();
    a_path_is_kept_for_its_peer_alone();
    the_newest_peers_are_kept();
    headers_round_trip(24);
    headers_round_trip(101);
    tags_come_and_go();
    damage_is_noticed(24);
    damage_is_noticed(101);
    damage_is_noticed(103);
    any_bytes_are_safe();
    ip_checksum_is_the_standard_one();
    percentiles();
    large_values_are_within_a_thousandth();
    puts("unit tests passed");
    return 0;
}
