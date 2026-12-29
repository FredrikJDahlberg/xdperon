// SPDX-License-Identifier: Apache-2.0
#include "packet.h"

#include <arpa/inet.h>
#include <string.h>

enum
{
    ETHERNET_LENGTH = 14,
    IP_LENGTH = 20,
    UDP_LENGTH = 8,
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

static uint32_t sum(const uint8_t* data, size_t length, uint32_t total)
{
    for (; length > 1; data += 2, length -= 2)
    {
        total += get16(data);
    }
    return length ? total + ((uint32_t)data[0] << 8) : total;
}

static uint16_t fold(uint32_t total)
{
    while (total >> 16)
    {
        total = (total & 0xffff) + (total >> 16);
    }
    return (uint16_t)~total;
}

uint16_t packet_udp_checksum(const uint8_t* ip_header, size_t udp_length)
{
    const uint32_t pseudo = sum(ip_header + 12, 8, PROTOCOL_UDP + (uint32_t)udp_length);
    return fold(sum(ip_header + IP_LENGTH, udp_length, pseudo));
}

size_t packet_write_headers(uint8_t* frame, const struct packet_address* from, const struct packet_address* to,
                            size_t payload_length)
{
    memcpy(frame, to->mac, PACKET_MAC_LENGTH);
    memcpy(frame + PACKET_MAC_LENGTH, from->mac, PACKET_MAC_LENGTH);
    put16(frame + 12, 0x0800);

    uint8_t* ip = frame + ETHERNET_LENGTH;
    memset(ip, 0, IP_LENGTH);
    ip[0] = 0x45;
    put16(ip + 2, (uint16_t)(IP_LENGTH + UDP_LENGTH + payload_length));
    put16(ip + 6, 0x4000); // don't fragment
    ip[8] = 64;
    ip[9] = PROTOCOL_UDP;
    memcpy(ip + 12, &from->ip, 4);
    memcpy(ip + 16, &to->ip, 4);
    put16(ip + 10, fold(sum(ip, IP_LENGTH, 0)));

    uint8_t* udp = ip + IP_LENGTH;
    memcpy(udp, &from->port, 2);
    memcpy(udp + 2, &to->port, 2);
    put16(udp + 4, (uint16_t)(UDP_LENGTH + payload_length));
    put16(udp + 6, 0);
    const uint16_t checksum = packet_udp_checksum(ip, UDP_LENGTH + payload_length);
    put16(udp + 6, checksum ? checksum : 0xffff); // 0 means "no checksum"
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
