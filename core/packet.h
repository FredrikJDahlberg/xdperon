// SPDX-License-Identifier: Apache-2.0
// Ethernet, IPv4 and UDP framing. No system headers beyond the byte order functions, so it is tested anywhere.
#ifndef XDPERON_PACKET_H
#define XDPERON_PACKET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PACKET_MAC_LENGTH 6
#define PACKET_HEADER_LENGTH 42 // Ethernet 14, IPv4 20, UDP 8
#define PACKET_TAG_LENGTH 4     // of a VLAN

// Addresses and ports are in network byte order.
struct packet_address
{
    uint8_t mac[PACKET_MAC_LENGTH];
    uint32_t ip;
    uint16_t port;
};

// Writes the headers in front of a payload already at frame + PACKET_HEADER_LENGTH; returns the frame's length. The type
// of service is the whole byte: DSCP in the upper six bits, ECN in the others.
size_t packet_write_headers(uint8_t* frame, const struct packet_address* from, const struct packet_address* to,
                            uint8_t type_of_service, size_t payload_length);

// Reads a UDP datagram without IP options. Returns false for anything else or a frame cut short.
bool packet_parse(uint8_t* frame, size_t frame_length, struct packet_address* from, struct packet_address* to,
                  uint8_t** payload, size_t* payload_length);

// Whether the checksums of a datagram that packet_parse has read are right. A sender may leave UDP's out.
bool packet_intact(const uint8_t* frame);

// Puts a VLAN's tag into a frame that was written at frame + PACKET_TAG_LENGTH. It then starts at frame.
void packet_tag(uint8_t* frame, uint16_t vlan);

// Takes the tag out of a frame, if it has one. Returns where the frame starts then, and changes the length. The VLAN is
// 0 without a tag.
uint8_t* packet_untag(uint8_t* frame, size_t* length, uint16_t* vlan);

// The UDP checksum, in network byte order, over the pseudo-header, header and payload: 0 when the stored checksum is right.
uint16_t packet_udp_checksum(const uint8_t* ip_header, size_t udp_length);

#ifdef __cplusplus
}
#endif

#endif
