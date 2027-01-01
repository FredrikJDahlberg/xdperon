// Round trips over the kernel's UDP from several source ports in turn, to see whether latency differs between them.
//
//   ports echo <address> <port>                                      until it is killed
//   ports ping <address> <peer> <port> <first source port> <how many> <a second, each> <seconds>
//
// For each second and source port, ping prints: the time, the port, how many answers, and the fastest and the median
// round trip in ns. Both ends spin, so give each a core of its own.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum
{
    MOST_PORTS = 64,
    MOST_SAMPLES = 4096,
    LENGTH = 100
};

static int64_t now(clockid_t clock)
{
    struct timespec time;
    clock_gettime(clock, &time);
    return time.tv_sec * 1000000000LL + time.tv_nsec;
}

static struct sockaddr_in address(const char* ip, int port)
{
    struct sockaddr_in result = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    if (inet_pton(AF_INET, ip, &result.sin_addr) != 1)
    {
        fprintf(stderr, "not an address: %s\n", ip);
        exit(2);
    }
    return result;
}

static int open_socket(const char* ip, int port)
{
    const struct sockaddr_in local = address(ip, port);
    const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    if (fd < 0 || bind(fd, (const struct sockaddr*)&local, sizeof(local)))
    {
        perror("cannot open a socket");
        exit(1);
    }
    return fd;
}

static void echo(const char* ip, int port)
{
    const int fd = open_socket(ip, port);
    for (;;)
    {
        char data[LENGTH];
        struct sockaddr_in from;
        socklen_t size = sizeof(from);
        const ssize_t length = recvfrom(fd, data, sizeof(data), 0, (struct sockaddr*)&from, &size);
        if (length > 0)
        {
            sendto(fd, data, (size_t)length, 0, (const struct sockaddr*)&from, size);
        }
    }
}

static int compare(const void* a, const void* b)
{
    const int64_t left = *(const int64_t*)a;
    const int64_t right = *(const int64_t*)b;
    return (left > right) - (left < right);
}

static void shuffle(int* numbers, int count)
{
    for (int i = count - 1; i > 0; --i)
    {
        const int other = (int)(random() % (i + 1));
        const int number = numbers[i];
        numbers[i] = numbers[other];
        numbers[other] = number;
    }
}

static void ping(char** args)
{
    static int64_t samples[MOST_PORTS][MOST_SAMPLES];
    int counts[MOST_PORTS] = { 0 };
    int sockets[MOST_PORTS];
    const struct sockaddr_in peer = address(args[1], atoi(args[2]));
    const int first = atoi(args[3]);
    const int ports = atoi(args[4]);
    const int rate = atoi(args[5]);
    if (ports < 1 || ports > MOST_PORTS || rate < 1 || rate > MOST_SAMPLES)
    {
        fprintf(stderr, "1 to %d ports, and 1 to %d a second\n", MOST_PORTS, MOST_SAMPLES);
        exit(2);
    }
    // The ports are opened in a random order, and each round has another, so that only a port's number can matter.
    int order[MOST_PORTS];
    for (int i = 0; i < ports; ++i)
    {
        order[i] = i;
    }
    srandom((unsigned)now(CLOCK_REALTIME));
    shuffle(order, ports);
    for (int turn = 0; turn < ports; ++turn)
    {
        const int i = order[turn];
        sockets[i] = open_socket(args[0], first + i);
        if (connect(sockets[i], (const struct sockaddr*)&peer, sizeof(peer)))
        {
            perror("cannot connect");
            exit(1);
        }
    }

    const int64_t interval = 1000000000LL / ((int64_t)rate * ports);
    const int64_t per_second = (int64_t)rate * ports;
    const int64_t total = per_second * atoi(args[6]);
    int64_t due = now(CLOCK_MONOTONIC);
    for (int64_t number = 0; number < total; ++number, due += interval)
    {
        if (number % ports == 0)
        {
            shuffle(order, ports);
        }
        const int port = order[number % ports];
        while (now(CLOCK_MONOTONIC) < due)
        {
        }
        int64_t data[LENGTH / sizeof(int64_t)] = { number };
        const int64_t sent = now(CLOCK_MONOTONIC);
        if (send(sockets[port], data, sizeof(data), 0) == (ssize_t)sizeof(data))
        {
            // An answer that comes later than 2 ms counts as none, and its number keeps it from counting for another.
            int64_t passed;
            do
            {
                int64_t answer[LENGTH / sizeof(int64_t)];
                const ssize_t length = recv(sockets[port], answer, sizeof(answer), 0);
                passed = now(CLOCK_MONOTONIC) - sent;
                if (length == (ssize_t)sizeof(answer) && answer[0] == number)
                {
                    samples[port][counts[port]++] = passed;
                    break;
                }
            } while (passed < 2000000);
        }
        if ((number + 1) % per_second == 0)
        {
            const double time = (double)now(CLOCK_REALTIME) / 1e9;
            for (int i = 0; i < ports; ++i)
            {
                qsort(samples[i], (size_t)counts[i], sizeof(samples[i][0]), compare);
                printf("%.3f %d %d %lld %lld\n", time, first + i, counts[i],
                       counts[i] ? (long long)samples[i][0] : -1, counts[i] ? (long long)samples[i][counts[i] / 2] : -1);
                counts[i] = 0;
            }
            fflush(stdout);
        }
    }
}

int main(int count, char** args)
{
    if (count == 4 && strcmp(args[1], "echo") == 0)
    {
        echo(args[2], atoi(args[3]));
    }
    else if (count == 9 && strcmp(args[1], "ping") == 0)
    {
        ping(args + 2);
        return 0;
    }
    fprintf(stderr, "usage: ports echo <address> <port>\n"
                    "       ports ping <address> <peer> <port> <first source port> <how many> <a second, each> <seconds>\n");
    return 2;
}
