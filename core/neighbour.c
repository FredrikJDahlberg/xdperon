// SPDX-License-Identifier: Apache-2.0
// This host's address, and its neighbours' MAC addresses: those are looked up in the kernel's ARP table, after sending
// a datagram to make the kernel ask.
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <linux/ethtool.h>
#include <linux/if_vlan.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "transport.h"

enum
{
    ATTEMPTS = 50, // 100 ms apart
    DISCARD_PORT = 9,
    ARP_COMPLETE = 0x2,
    MOST_LAYERS = 8 // of interfaces on each other, as the kernel allows
};

bool find_interface_ip(const char* interface, uint32_t* ip)
{
    struct ifreq request = { .ifr_addr.sa_family = AF_INET };
    strncpy(request.ifr_name, interface, IFNAMSIZ - 1);
    const int any = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (any < 0)
    {
        return false;
    }
    const bool found = ioctl(any, SIOCGIFADDR, &request) == 0;
    const int reason = errno;
    close(any);
    errno = reason;
    *ip = found ? ((const struct sockaddr_in*)&request.ifr_addr)->sin_addr.s_addr : 0;
    return found;
}

bool is_interface_up(const char* interface)
{
    struct ifreq request = { 0 };
    strncpy(request.ifr_name, interface, IFNAMSIZ - 1);
    const int any = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    const bool up = any >= 0 && ioctl(any, SIOCGIFFLAGS, &request) == 0 && request.ifr_flags & IFF_UP;
    if (any >= 0)
    {
        close(any);
    }
    return up;
}

bool is_bond(const char* interface)
{
    char path[128];
    snprintf(path, sizeof(path), "/sys/class/net/%s/bonding", interface);
    return access(path, F_OK) == 0;
}

bool read_bond(const char* bond, const char* setting, char* text, size_t size)
{
    char path[128];
    snprintf(path, sizeof(path), "/sys/class/net/%s/bonding/%s", bond, setting);
    FILE* file = fopen(path, "r");
    if (!file)
    {
        return false;
    }
    if (!fgets(text, (int)size, file)) // no port is active, or there are none
    {
        *text = '\0';
    }
    fclose(file);
    text[strcspn(text, "\n")] = '\0';
    return true;
}

const char* find_bond_fault(const char* bond)
{
    char text[64];
    if (!read_bond(bond, "mode", text, sizeof(text)) || strncmp(text, "active-backup ", 14) != 0)
    {
        return "its mode is not active-backup";
    }
    if (!read_bond(bond, "fail_over_mac", text, sizeof(text)) || strncmp(text, "follow ", 7) == 0)
    {
        return "its fail_over_mac is follow";
    }
    return NULL;
}

static bool is_vlan(const char* interface)
{
    char path[128];
    snprintf(path, sizeof(path), "/sys/class/net/%s/uevent", interface);
    FILE* file = fopen(path, "r");
    if (!file)
    {
        return false;
    }
    char line[128];
    bool found = false;
    while (!found && fgets(line, sizeof(line), file))
    {
        found = strcmp(line, "DEVTYPE=vlan\n") == 0;
    }
    fclose(file);
    return found;
}

static int read_vlan(const char* interface)
{
    struct vlan_ioctl_args request = { .cmd = GET_VLAN_VID_CMD };
    strncpy(request.device1, interface, sizeof(request.device1) - 1);
    const int any = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    const bool found = any >= 0 && ioctl(any, SIOCGIFVLAN, &request) == 0;
    if (any >= 0)
    {
        close(any);
    }
    return found ? request.u.VID : -1;
}

// Goes down from one interface to those it is built on, which the kernel lists as lower_<name>. Returns false when the
// one looked for is not among them.
static bool find_vlan_above(const char* from, const char* interface, int* vlan, int layers)
{
    if (strcmp(from, interface) == 0)
    {
        *vlan = 0;
        return true;
    }
    char path[128];
    snprintf(path, sizeof(path), "/sys/class/net/%s", from);
    DIR* directory = layers ? opendir(path) : NULL;
    if (!directory)
    {
        return false;
    }
    bool found = false;
    for (const struct dirent* entry; !found && (entry = readdir(directory));)
    {
        if (strncmp(entry->d_name, "lower_", 6) == 0)
        {
            found = find_vlan_above(entry->d_name + 6, interface, vlan, layers - 1);
        }
    }
    closedir(directory);
    if (found && is_vlan(from))
    {
        *vlan = *vlan ? -1 : read_vlan(from);
    }
    return found;
}

int find_vlan(const char* address_interface, const char* interface)
{
    int vlan = 0;
    find_vlan_above(address_interface, interface, &vlan, MOST_LAYERS);
    return vlan;
}

bool strips_tags(const char* interface)
{
    struct ethtool_value flags = { .cmd = ETHTOOL_GFLAGS };
    struct ifreq request = { .ifr_data = (void*)&flags };
    strncpy(request.ifr_name, interface, IFNAMSIZ - 1);
    const int any = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    const bool strips = any >= 0 && ioctl(any, SIOCETHTOOL, &request) == 0 && flags.data & ETH_FLAG_RXVLAN;
    if (any >= 0)
    {
        close(any);
    }
    return strips;
}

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
