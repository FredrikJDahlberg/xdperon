// SPDX-License-Identifier: Apache-2.0
// Looks a peer's MAC address up in the kernel's ARP table, after sending it a datagram to make the kernel ask.
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "transport.h"

enum
{
    ATTEMPTS = 50, // 100 ms apart
    DISCARD_PORT = 9,
    ARP_COMPLETE = 0x2
};

static bool look_up(const char* interface, const char* ip, uint8_t* mac)
{
    FILE* table = fopen("/proc/net/arp", "r");
    if (!table)
    {
        return false;
    }
    char line[256];
    bool found = false;
    while (!found && fgets(line, sizeof(line), table))
    {
        char row_ip[64];
        char row_interface[64];
        unsigned flags;
        unsigned bytes[PACKET_MAC_LENGTH];
        if (sscanf(line, "%63s 0x%*x 0x%x %2x:%2x:%2x:%2x:%2x:%2x %*s %63s", row_ip, &flags, &bytes[0], &bytes[1],
                   &bytes[2], &bytes[3], &bytes[4], &bytes[5], row_interface) == 9 &&
            strcmp(row_ip, ip) == 0 && strcmp(row_interface, interface) == 0 && (flags & ARP_COMPLETE))
        {
            for (int i = 0; i < PACKET_MAC_LENGTH; ++i)
            {
                mac[i] = (uint8_t)bytes[i];
            }
            found = true;
        }
    }
    fclose(table);
    return found;
}

bool resolve_mac(const char* interface, struct packet_address* peer)
{
    char ip[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &peer->ip, ip, sizeof(ip));
    const struct sockaddr_in address = { .sin_family = AF_INET,
                                         .sin_addr.s_addr = peer->ip,
                                         .sin_port = htons(DISCARD_PORT) };
    const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    bool found = false;
    for (int attempt = 0; fd >= 0 && !found && attempt < ATTEMPTS; ++attempt)
    {
        found = look_up(interface, ip, peer->mac);
        if (!found)
        {
            sendto(fd, "", 1, MSG_DONTWAIT, (const struct sockaddr*)&address, sizeof(address));
            nanosleep(&(struct timespec){ .tv_nsec = 100000000 }, NULL);
        }
    }
    if (fd >= 0)
    {
        close(fd);
    }
    return found;
}
