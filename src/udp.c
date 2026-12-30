// SPDX-License-Identifier: Apache-2.0
// The kernel socket, polled without blocking as Aeron's C media driver does.
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "tool.h"
#include "udp.h"

enum
{
    BATCH = 16,
    SOCKET_BUFFER = 2 * 1024 * 1024
};

struct udp_transport
{
    struct transport base;
    int fd;
    struct packet_address local;
    struct mmsghdr messages[BATCH];
    struct iovec vectors[BATCH];
    struct sockaddr_in senders[BATCH];
    uint8_t buffers[BATCH][2048];
};

static void udp_poll(struct transport* base, transport_handler handler, void* context)
{
    struct udp_transport* self = (struct udp_transport*)base;
    for (int i = 0; i < BATCH; ++i)
    {
        self->messages[i].msg_hdr.msg_namelen = sizeof(self->senders[i]);
    }
    const int received = recvmmsg(self->fd, self->messages, BATCH, MSG_DONTWAIT, NULL);
    if (received < 0 && errno != EAGAIN && errno != EINTR && errno != ECONNREFUSED)
    {
        fail("recvmmsg: %s", strerror(errno));
    }
    for (int i = 0; i < received; ++i)
    {
        const struct packet_address from = { .ip = self->senders[i].sin_addr.s_addr,
                                             .port = self->senders[i].sin_port };
        handler(context, &from, &self->local, self->buffers[i], self->messages[i].msg_len);
    }
}

static bool udp_send(struct transport* base, const struct packet_address* to, const uint8_t* payload, size_t length)
{
    struct udp_transport* self = (struct udp_transport*)base;
    const struct sockaddr_in address = { .sin_family = AF_INET, .sin_addr.s_addr = to->ip, .sin_port = to->port };
    if (sendto(self->fd, payload, length, MSG_DONTWAIT, (const struct sockaddr*)&address, sizeof(address)) >= 0)
    {
        return true;
    }
    if (errno != EAGAIN && errno != ENOBUFS && errno != EINTR && errno != ECONNREFUSED)
    {
        fail("sendto: %s", strerror(errno));
    }
    return false;
}

static void udp_report(struct transport* base)
{
    (void)base;
}

static void udp_close(struct transport* base)
{
    close(((struct udp_transport*)base)->fd);
    free(base);
}

struct transport* udp_open(const struct transport_options* options)
{
    struct udp_transport* self = calloc(1, sizeof(*self));
    if (!self)
    {
        fail("out of memory");
    }
    self->base = (struct transport){ udp_poll, udp_send, udp_report, udp_close };
    self->local.ip = options->local_ip;
    self->local.port = options->local_port;
    for (int i = 0; i < BATCH; ++i)
    {
        self->vectors[i] = (struct iovec){ self->buffers[i], sizeof(self->buffers[i]) };
        self->messages[i].msg_hdr =
            (struct msghdr){ .msg_name = &self->senders[i], .msg_iov = &self->vectors[i], .msg_iovlen = 1 };
    }

    self->fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    const struct sockaddr_in address = { .sin_family = AF_INET,
                                         .sin_addr.s_addr = options->local_ip,
                                         .sin_port = options->local_port };
    if (self->fd < 0 || bind(self->fd, (const struct sockaddr*)&address, sizeof(address)))
    {
        fail("cannot bind the UDP socket: %s", strerror(errno));
    }
    const int buffer = SOCKET_BUFFER;
    setsockopt(self->fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer));
    setsockopt(self->fd, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer));
    int granted = 0;
    socklen_t length = sizeof(granted);
    getsockopt(self->fd, SOL_SOCKET, SO_RCVBUF, &granted, &length);
    if (granted / 2 < SOCKET_BUFFER) // the kernel reports twice what it grants
    {
        printf("udp: receive buffer capped at %d bytes, so a stall loses datagrams sooner: raise net.core.rmem_max "
               "to %d\n",
               granted / 2, SOCKET_BUFFER);
    }
    if (options->busy_poll_us &&
        setsockopt(self->fd, SOL_SOCKET, SO_BUSY_POLL, &options->busy_poll_us, sizeof(options->busy_poll_us)))
    {
        fail("SO_BUSY_POLL: %s", strerror(errno));
    }
    return &self->base;
}
