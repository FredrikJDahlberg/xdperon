// Preloaded into a media driver: a UDP socket that may have any port gets SOURCE_PORT, for `session.sh ports`.
// Aeron's own setting, AERON_SENDER_WILDCARD_PORT_RANGE, is only for channels with an explicit control address.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

int bind(int fd, const struct sockaddr* address, socklen_t length)
{
    int (*real)(int, const struct sockaddr*, socklen_t);
    *(void**)&real = dlsym(RTLD_NEXT, "bind");

    const char* port = getenv("SOURCE_PORT");
    struct sockaddr_in chosen;
    int type = 0;
    socklen_t size = sizeof(type);
    if (port && address && address->sa_family == AF_INET && length >= sizeof(chosen) &&
        getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size) == 0 && type == SOCK_DGRAM)
    {
        memcpy(&chosen, address, sizeof(chosen));
        if (chosen.sin_port == 0)
        {
            chosen.sin_port = htons((uint16_t)atoi(port));
            return real(fd, (const struct sockaddr*)&chosen, sizeof(chosen));
        }
    }
    return real(fd, address, length);
}
