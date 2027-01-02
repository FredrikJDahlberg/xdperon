// SPDX-License-Identifier: BSD-2-Clause OR GPL-2.0-only
// Copyright 2026 Fredrik Dahlberg. Licensed apart from the rest of xdperon: see LICENSE-BSD beside this file, or
// version 2 of the GNU General Public License, at your choice.
//
// Redirects UDP datagrams for registered addresses to the AF_XDP socket of the queue they arrived on. Everything else,
// anything arriving on a queue without a socket, and what is too long for a frame of it, goes on to the kernel.
#include <linux/bpf.h>
#include <linux/if_ether.h>
#include <linux/in.h>
#include <linux/ip.h>
#include <linux/udp.h>

#include <bpf/bpf_endian.h>
#include <bpf/bpf_helpers.h>

#define MAX_QUEUES 256
#define VLAN_ID_MASK 0x0fff     // of a tag, whose other bits are a priority
#define IP_FRAGMENT_MASK 0x3fff // more-fragments and the offset
#define MAX_FRAME 3840          // what a 4,096-byte frame has room for after the kernel's headroom: see xsk.c

struct
{
    __uint(type, BPF_MAP_TYPE_XSKMAP);
    __uint(max_entries, MAX_QUEUES);
    __type(key, __u32);
    __type(value, __u32);
} sockets SEC(".maps");

// Destination addresses to redirect, in network byte order. User space has the same layout in xsk.c.
struct endpoint
{
    __u32 ip;
    __u16 port;
    __u16 vlan; // 0 without a tag
};

struct tag
{
    __u16 control;
    __u16 protocol; // of what follows
};

struct
{
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, 65536); // every port there is
    __uint(map_flags, BPF_F_NO_PREALLOC);
    __type(key, struct endpoint);
    __type(value, __u8);
} endpoints SEC(".maps");

// Datagrams for a registered address, by the queue they arrived on: shows where RSS puts a flow.
struct
{
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, MAX_QUEUES);
    __type(key, __u32);
    __type(value, __u64);
} arrivals SEC(".maps");

// Those of them that were left to the kernel, because their queue has no socket.
struct
{
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, 1);
    __type(key, __u32);
    __type(value, __u64);
} strays SEC(".maps");

SEC("xdp")
int xdperon(struct xdp_md* ctx)
{
    void* data = (void*)(long)ctx->data;
    void* end = (void*)(long)ctx->data_end;

    const struct ethhdr* eth = data;
    const struct tag* tag = (const void*)(eth + 1);
    if ((const void*)(tag + 1) > end)
    {
        return XDP_PASS;
    }
    // A card that takes the tag off tells only the kernel, so the datagram matches no address on a VLAN, and is left to
    // the kernel.
    const int tagged = eth->h_proto == bpf_htons(ETH_P_8021Q);
    const __u16 protocol = tagged ? tag->protocol : eth->h_proto;
    const struct iphdr* ip = tagged ? (const void*)(tag + 1) : (const void*)(eth + 1);
    const struct udphdr* udp = (const void*)(ip + 1);
    if ((const void*)(udp + 1) > end || protocol != bpf_htons(ETH_P_IP) || ip->version != 4 || ip->ihl != 5 ||
        ip->protocol != IPPROTO_UDP || (ip->frag_off & bpf_htons(IP_FRAGMENT_MASK)) != 0 ||
        data + MAX_FRAME < end) // without CAP_PERFMON the kernel refuses to subtract them
    {
        return XDP_PASS;
    }

    const struct endpoint endpoint = { .ip = ip->daddr,
                                       .port = udp->dest,
                                       .vlan = tagged ? tag->control & bpf_htons(VLAN_ID_MASK) : 0 };
    if (!bpf_map_lookup_elem(&endpoints, &endpoint))
    {
        return XDP_PASS;
    }

    const __u32 queue = ctx->rx_queue_index;
    __u64* count = bpf_map_lookup_elem(&arrivals, &queue);
    if (count)
    {
        ++*count;
    }
    const long action = bpf_redirect_map(&sockets, queue, XDP_PASS);
    if (action == XDP_PASS)
    {
        const __u32 only = 0;
        count = bpf_map_lookup_elem(&strays, &only);
        if (count)
        {
            ++*count;
        }
    }
    return action;
}

char LICENSE[] SEC("license") = "Dual BSD/GPL";
