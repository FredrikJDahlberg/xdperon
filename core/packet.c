// SPDX-License-Identifier: Apache-2.0
#include "packet.h"

#include <arpa/inet.h>
#include <string.h>

enum
{
    ETHERNET_LENGTH = 14,
    IP_LENGTH = 20,
    UDP_LENGTH = 8,
    VLAN_ID_MASK = 0x0fff, // of a tag, whose other bits are a priority
    PROTOCOL_UDP = 17
};

static void put16(uint8_t* at, uint16_t host)
{
    at[0] = (uint8_t)(host >> 8);
    at[1] = (uint8_t)host;
}

static uint16_t get16(const uint8_t* at)
{
    return (uint16_t)(at[0] << 8 | at[1]);
}

// The sum behind the Internet checksum is the same in either byte order (RFC 1071). It is taken in this host's, four
// bytes at a time, and is stored without swapping.
static uint64_t sum(const uint8_t* data, size_t length, uint64_t total)
{
    for (; length >= 4; data += 4, length -= 4)
    {
        uint32_t word;
        memcpy(&word, data, 4);
        total += word;
    }
    uint32_t rest = 0;
    memcpy(&rest, data, length);
    return total + rest;
}

static uint16_t fold(uint64_t total)
{
    while (total >> 16)
    {
        total = (total & 0xffff) + (total >> 16);
    }
    return (uint16_t)~total;
}

uint16_t packet_udp_checksum(const uint8_t* ip_header, size_t udp_length)
{
    const uint64_t pseudo = sum(ip_header + 12, 8, htons((uint16_t)(PROTOCOL_UDP + udp_length)));
    return fold(sum(ip_header + IP_LENGTH, udp_length, pseudo));
}

size_t packet_write_headers(uint8_t* frame, const struct packet_address* from, const struct packet_address* to,
                            uint8_t type_of_service, size_t payload_length)
{
    memcpy(frame, to->mac, PACKET_MAC_LENGTH);
    memcpy(frame + PACKET_MAC_LENGTH, from->mac, PACKET_MAC_LENGTH);
    put16(frame + 12, 0x0800);

    uint8_t* ip = frame + ETHERNET_LENGTH;
    memset(ip, 0, IP_LENGTH);
    ip[0] = 0x45;
    ip[1] = type_of_service;
    put16(ip + 2, (uint16_t)(IP_LENGTH + UDP_LENGTH + payload_length));
    put16(ip + 6, 0x4000); // don't fragment
    ip[8] = 64;
    ip[9] = PROTOCOL_UDP;
    memcpy(ip + 12, &from->ip, 4);
    memcpy(ip + 16, &to->ip, 4);
    const uint16_t ip_checksum = fold(sum(ip, IP_LENGTH, 0));
    memcpy(ip + 10, &ip_checksum, 2);

    uint8_t* udp = ip + IP_LENGTH;
    memcpy(udp, &from->port, 2);
    memcpy(udp + 2, &to->port, 2);
    put16(udp + 4, (uint16_t)(UDP_LENGTH + payload_length));
    put16(udp + 6, 0);
    uint16_t checksum = packet_udp_checksum(ip, UDP_LENGTH + payload_length);
    checksum = checksum ? checksum : 0xffff; // 0 means "no checksum"
    memcpy(udp + 6, &checksum, 2);
    return PACKET_HEADER_LENGTH + payload_length;
}

bool packet_parse(uint8_t* frame, size_t frame_length, struct packet_address* from, struct packet_address* to,
                  uint8_t** payload, size_t* payload_length)
{
    if (frame_length < PACKET_HEADER_LENGTH || get16(frame + 12) != 0x0800)
    {
        return false;
    }
    const uint8_t* ip = frame + ETHERNET_LENGTH;
    const uint8_t* udp = ip + IP_LENGTH;
    const size_t udp_length = get16(udp + 4);
    if (ip[0] != 0x45 || ip[9] != PROTOCOL_UDP || udp_length < UDP_LENGTH ||
        ETHERNET_LENGTH + IP_LENGTH + udp_length > frame_length)
    {
        return false;
    }
    memcpy(to->mac, frame, PACKET_MAC_LENGTH);
    memcpy(from->mac, frame + PACKET_MAC_LENGTH, PACKET_MAC_LENGTH);
    memcpy(&from->ip, ip + 12, 4);
    memcpy(&to->ip, ip + 16, 4);
    memcpy(&from->port, udp, 2);
    memcpy(&to->port, udp + 2, 2);
    *payload = frame + PACKET_HEADER_LENGTH;
    *payload_length = udp_length - UDP_LENGTH;
    return true;
}

void packet_tag(uint8_t* frame, uint16_t vlan)
{
    memmove(frame, frame + PACKET_TAG_LENGTH, 2 * PACKET_MAC_LENGTH);
    put16(frame + 12, 0x8100);
    put16(frame + 14, vlan);
}

uint8_t* packet_untag(uint8_t* frame, size_t* length, uint16_t* vlan)
{
    *vlan = 0;
    if (*length < ETHERNET_LENGTH + PACKET_TAG_LENGTH || get16(frame + 12) != 0x8100)
    {
        return frame;
    }
    *vlan = get16(frame + 14) & VLAN_ID_MASK;
    memmove(frame + PACKET_TAG_LENGTH, frame, 2 * PACKET_MAC_LENGTH);
    *length -= PACKET_TAG_LENGTH;
    return frame + PACKET_TAG_LENGTH;
}

bool packet_intact(const uint8_t* frame)
{
    const uint8_t* ip = frame + ETHERNET_LENGTH;
    const uint8_t* udp = ip + IP_LENGTH;
    return fold(sum(ip, IP_LENGTH, 0)) == 0 && (get16(udp + 6) == 0 || packet_udp_checksum(ip, get16(udp + 4)) == 0);
}
