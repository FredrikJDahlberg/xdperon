// SPDX-License-Identifier: Apache-2.0
// One receive and one transmit queue of an interface that DPDK drives from user space. Framing and checksums are
// packet.c's, as for AF_XDP, so that a comparison of the two is one of how packets reach the card.
#include <errno.h>
#include <rte_eal.h>
#include <rte_errno.h>
#include <rte_ethdev.h>
#include <rte_mbuf.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dpdk.h"

enum
{
    DESCRIPTORS = 2048, // fewer when the driver has a lower limit
    BATCH = 64,
    SPARE_BUFFERS = 4 * BATCH, // received, queued to send, and in the pool's cache
    MTU = 1500,
    IP_AND_UDP_LENGTH = 28,
    MOST_ARGUMENTS = 32
};

struct dpdk_transport
{
    struct transport base;
    bool initialized; // the EAL
    bool configured;
    bool started;
    uint16_t port; // DPDK's number of the interface
    struct rte_mempool* pool;
    struct rte_mbuf* queued[BATCH]; // to send, and not handed to the card yet
    uint16_t queued_count;
    struct packet_address local;
    char description[160];
    uint64_t damaged;
    uint64_t others; // packets that were not for the local address and port
    uint64_t full;
};

static __thread char error_message[256];

__attribute__((format(printf, 1, 2))) static bool failed(const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(error_message, sizeof(error_message), format, arguments);
    va_end(arguments);
    return false;
}

const char* dpdk_error(void)
{
    return error_message;
}

void dpdk_flush(struct transport* base)
{
    struct dpdk_transport* self = (struct dpdk_transport*)base;
    if (self->queued_count == 0)
    {
        return;
    }
    // This also takes back the buffers of what the card has sent.
    const uint16_t sent = rte_eth_tx_burst(self->port, 0, self->queued, self->queued_count);
    self->queued_count = (uint16_t)(self->queued_count - sent);
    memmove(self->queued, self->queued + sent, self->queued_count * sizeof(self->queued[0]));
}

static void dpdk_poll(struct transport* base, transport_handler handler, void* context)
{
    struct dpdk_transport* self = (struct dpdk_transport*)base;
    dpdk_flush(base); // what there was no room for
    struct rte_mbuf* buffers[BATCH];
    const uint16_t received = rte_eth_rx_burst(self->port, 0, buffers, BATCH);
    for (uint16_t i = 0; i < received; ++i)
    {
        struct packet_address from;
        struct packet_address to;
        uint8_t* payload;
        size_t length;
        uint8_t* frame = rte_pktmbuf_mtod(buffers[i], uint8_t*);
        // A frame in several buffers is larger than the MTU, and its first one alone does not parse.
        if (!packet_parse(frame, rte_pktmbuf_data_len(buffers[i]), &from, &to, &payload, &length) ||
            to.ip != self->local.ip || to.port != self->local.port)
        {
            ++self->others;
        }
        else if (!packet_intact(frame))
        {
            ++self->damaged;
        }
        else
        {
            handler(context, &from, &to, payload, length);
        }
        rte_pktmbuf_free(buffers[i]);
    }
}

bool dpdk_queue(struct transport* base, const struct packet_address* to, const uint8_t* payload, size_t length)
{
    struct dpdk_transport* self = (struct dpdk_transport*)base;
    if (length > MTU - IP_AND_UDP_LENGTH)
    {
        return false;
    }
    if (self->queued_count == BATCH)
    {
        dpdk_flush(base);
    }
    struct rte_mbuf* buffer = self->queued_count < BATCH ? rte_pktmbuf_alloc(self->pool) : NULL;
    if (!buffer)
    {
        ++self->full;
        return false;
    }
    uint8_t* frame = rte_pktmbuf_mtod(buffer, uint8_t*);
    memcpy(frame + PACKET_HEADER_LENGTH, payload, length);
    const size_t frame_length = packet_write_headers(frame, &self->local, to, length);
    buffer->data_len = (uint16_t)frame_length;
    buffer->pkt_len = (uint32_t)frame_length;
    self->queued[self->queued_count++] = buffer;
    return true;
}

static bool dpdk_send(struct transport* base, const struct packet_address* to, const uint8_t* payload, size_t length)
{
    if (!dpdk_queue(base, to, payload, length))
    {
        return false;
    }
    dpdk_flush(base);
    return true;
}

static void dpdk_report(struct transport* base)
{
    const struct dpdk_transport* self = (struct dpdk_transport*)base;
    struct rte_eth_stats counts = { 0 };
    if (rte_eth_stats_get(self->port, &counts) == 0)
    {
        printf("dpdk: the interface received %llu and sent %llu; missed %llu, bad %llu, without a buffer %llu, not "
               "sent %llu\n",
               (unsigned long long)counts.ipackets, (unsigned long long)counts.opackets,
               (unsigned long long)counts.imissed, (unsigned long long)counts.ierrors,
               (unsigned long long)counts.rx_nombuf, (unsigned long long)counts.oerrors);
    }
    printf("dpdk: dropped %llu datagrams with a wrong checksum and %llu packets for others, no room to send %llu "
           "times\n",
           (unsigned long long)self->damaged, (unsigned long long)self->others, (unsigned long long)self->full);
}

static void dpdk_close(struct transport* base)
{
    struct dpdk_transport* self = (struct dpdk_transport*)base;
    rte_pktmbuf_free_bulk(self->queued, self->queued_count);
    if (self->started)
    {
        rte_eth_dev_stop(self->port);
    }
    if (self->configured)
    {
        rte_eth_dev_close(self->port);
    }
    rte_mempool_free(self->pool);
    if (self->initialized)
    {
        rte_eal_cleanup();
    }
    free(self);
}

// DPDK would pin the calling thread to one core and start a thread on each other core. This gives it one "lcore" that
// may run wherever the process already may.
static bool describe_cores(char* text, size_t size)
{
    cpu_set_t cores;
    if (sched_getaffinity(0, sizeof(cores), &cores))
    {
        return failed("cannot read which cores the process may use: %s", strerror(errno));
    }
    size_t used = (size_t)snprintf(text, size, "0@(");
    const char* separator = "";
    for (int core = 0; core < CPU_SETSIZE; ++core)
    {
        if (CPU_ISSET(core, &cores))
        {
            used += (size_t)snprintf(text + used, size - used, "%s%d", separator, core);
            separator = ",";
            if (used + 2 > size)
            {
                return failed("the process may use too many cores to name");
            }
        }
    }
    snprintf(text + used, size - used, ")");
    return true;
}

static bool initialize(struct dpdk_transport* self, const struct dpdk_options* options)
{
    char cores[4096];
    if (!describe_cores(cores, sizeof(cores)))
    {
        return false;
    }
    char device[256];
    char more[512] = "";
    if (snprintf(device, sizeof(device), "%s", options->device) >= (int)sizeof(device) ||
        (options->eal_arguments &&
         snprintf(more, sizeof(more), "%s", options->eal_arguments) >= (int)sizeof(more)))
    {
        return failed("the device or the arguments for DPDK are too long");
    }
    const bool is_virtual = strncmp(device, "net_", 4) == 0;

    // Nothing in the file system, where two processes would meet. DPDK has another option for that without hugepages.
    char* alone = strstr(more, "--no-huge") ? "--no-shconf" : "--in-memory";
    char* arguments[MOST_ARGUMENTS + 1] = { "xdperon", alone, "--no-telemetry", "--log-level=warning",
                                            "--lcores", cores, is_virtual ? "--vdev" : "-a", device };
    int count = 8;
    if (is_virtual)
    {
        arguments[count++] = "--no-pci";
    }
    char* rest;
    for (char* word = strtok_r(more, " ", &rest); word; word = strtok_r(NULL, " ", &rest))
    {
        if (count == MOST_ARGUMENTS)
        {
            return failed("too many arguments for DPDK");
        }
        arguments[count++] = word;
    }
    if (rte_eal_init(count, arguments) < 0)
    {
        return failed("cannot start DPDK: %s (it needs root and hugepages, and may say more above)",
                      rte_strerror(rte_errno));
    }
    self->initialized = true;
    return true;
}

static bool start_interface(struct dpdk_transport* self, const struct dpdk_options* options)
{
    const uint16_t found = rte_eth_dev_count_avail();
    if (found != 1)
    {
        return failed("DPDK finds %u interfaces for %s, not one: is it bound to vfio-pci?", found, options->device);
    }
    self->port = (uint16_t)rte_eth_find_next(0);

    struct rte_eth_dev_info info;
    int error = rte_eth_dev_info_get(self->port, &info);
    if (error)
    {
        return failed("cannot ask about %s: %s", options->device, strerror(-error));
    }
    struct rte_eth_conf config = { .rxmode.mtu = MTU };
    // All buffers are from one pool and have one owner.
    config.txmode.offloads = info.tx_offload_capa & RTE_ETH_TX_OFFLOAD_MBUF_FAST_FREE;
    error = rte_eth_dev_configure(self->port, 1, 1, &config);
    if (error)
    {
        return failed("cannot configure %s: %s", options->device, strerror(-error));
    }
    self->configured = true;

    uint16_t receive = DESCRIPTORS;
    uint16_t transmit = DESCRIPTORS;
    error = rte_eth_dev_adjust_nb_rx_tx_desc(self->port, &receive, &transmit);
    if (error)
    {
        return failed("cannot size the queues of %s: %s", options->device, strerror(-error));
    }
    // Enough for both queues to be full, so that sending never takes the buffers that receiving needs.
    const int node = rte_eth_dev_socket_id(self->port);
    self->pool = rte_pktmbuf_pool_create("xdperon", (unsigned)receive + transmit + SPARE_BUFFERS, BATCH, 0,
                                         RTE_MBUF_DEFAULT_BUF_SIZE, node);
    if (!self->pool)
    {
        return failed("cannot allocate the packet buffers: %s", rte_strerror(rte_errno));
    }
    struct rte_eth_txconf transmit_config = info.default_txconf;
    transmit_config.offloads = config.txmode.offloads;
    if ((error = rte_eth_rx_queue_setup(self->port, 0, receive, (unsigned)node, NULL, self->pool)) ||
        (error = rte_eth_tx_queue_setup(self->port, 0, transmit, (unsigned)node, &transmit_config)) ||
        (error = rte_eth_dev_start(self->port)))
    {
        return failed("cannot start %s: %s", options->device, strerror(-error));
    }
    self->started = true;

    struct rte_eth_link link = { 0 };
    error = rte_eth_link_get(self->port, &link); // waits up to nine seconds for it
    if (error || link.link_status != RTE_ETH_LINK_UP)
    {
        return failed("the link of %s is down", options->device);
    }
    struct rte_ether_addr mac;
    error = rte_eth_macaddr_get(self->port, &mac);
    if (error)
    {
        return failed("cannot read the MAC address of %s: %s", options->device, strerror(-error));
    }
    memcpy(self->local.mac, mac.addr_bytes, PACKET_MAC_LENGTH);
    snprintf(self->description, sizeof(self->description),
             "%.64s, driver %.32s, MAC %02x:%02x:%02x:%02x:%02x:%02x, %u and %u descriptors", options->device,
             info.driver_name, mac.addr_bytes[0], mac.addr_bytes[1], mac.addr_bytes[2], mac.addr_bytes[3],
             mac.addr_bytes[4], mac.addr_bytes[5], receive, transmit);
    return true;
}

struct transport* dpdk_open(const struct dpdk_options* options)
{
    struct dpdk_transport* self = calloc(1, sizeof(*self));
    if (!self)
    {
        failed("out of memory");
        return NULL;
    }
    self->base = (struct transport){ dpdk_poll, dpdk_send, dpdk_report, dpdk_close };
    self->local.ip = options->local_ip;
    self->local.port = options->local_port;
    if (!initialize(self, options) || !start_interface(self, options))
    {
        dpdk_close(&self->base);
        return NULL;
    }
    return &self->base;
}

const char* dpdk_description(const struct transport* base)
{
    return ((const struct dpdk_transport*)base)->description;
}

size_t dpdk_max_payload(const struct transport* self)
{
    (void)self;
    return MTU - IP_AND_UDP_LENGTH;
}
