// SPDX-License-Identifier: Apache-2.0
// Round trips between two Aeron clients at a fixed rate. Aeron's own cping sends one message at a time; here a ping is
// timed from when it was due, so a stall counts against every ping due during it. Prints what xdperon-ping prints.
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "aeronc.h"

#include "../src/histogram.h"

enum
{
    PING_STREAM = 1001,
    PONG_STREAM = 1002,
    FRAGMENTS = 16,
    MOST_BYTES = 1344 // one fragment at Aeron's default MTU
};

#define CONNECT_NS 10000000000ull
#define DRAIN_NS 1000000000ull

struct message
{
    uint64_t sequence;
    uint64_t due_ns;
};

struct state
{
    aeron_exclusive_publication_t* publication;
    struct histogram latency;
    uint64_t record_from_ns;
    uint64_t received;
    uint64_t out_of_order;
};

static struct state state;
static volatile sig_atomic_t running = 1;

__attribute__((noreturn, format(printf, 1, 2))) static void fail(const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    fputs("aeron-ping: ", stderr);
    vfprintf(stderr, format, arguments);
    fputc('\n', stderr);
    va_end(arguments);
    exit(1);
}

static void stop(int signal)
{
    (void)signal;
    running = 0;
}

static uint64_t now_ns(void)
{
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (uint64_t)time.tv_sec * 1000000000ull + (uint64_t)time.tv_nsec;
}

static void on_ping(void* context, const uint8_t* buffer, size_t length, aeron_header_t* header)
{
    (void)context;
    (void)header;
    while (running && aeron_exclusive_publication_offer(state.publication, buffer, length, NULL, NULL) < 0)
    {
        if (!aeron_exclusive_publication_is_connected(state.publication))
        {
            return;
        }
    }
}

static void on_pong(void* context, const uint8_t* buffer, size_t length, aeron_header_t* header)
{
    (void)context;
    (void)header;
    struct message message;
    if (length < sizeof(message))
    {
        return;
    }
    memcpy(&message, buffer, sizeof(message));
    state.out_of_order += message.sequence != state.received;
    ++state.received;
    if (message.due_ns >= state.record_from_ns)
    {
        histogram_record(&state.latency, now_ns() - message.due_ns);
    }
}

static void run_ping(aeron_subscription_t* pongs, uint64_t rate, uint64_t warmup, uint64_t seconds, size_t size)
{
    const uint64_t give_up = now_ns() + CONNECT_NS;
    while (running && !(aeron_subscription_is_connected(pongs) &&
                        aeron_exclusive_publication_is_connected(state.publication)))
    {
        if (now_ns() > give_up)
        {
            fail("not connected after 10 s");
        }
        sched_yield();
    }

    uint8_t payload[MOST_BYTES] = { 0 };
    const uint64_t start = now_ns();
    const uint64_t end = start + (warmup + seconds) * 1000000000ull;
    state.record_from_ns = start + warmup * 1000000000ull;
    struct message message = { 0 };
    uint64_t back_pressured = 0;
    while (running)
    {
        message.due_ns = start + (uint64_t)((__uint128_t)message.sequence * 1000000000ull / rate);
        const uint64_t now = now_ns();
        if (message.due_ns >= end || now >= end + DRAIN_NS) // the second when it cannot keep the rate
        {
            break;
        }
        if (now >= message.due_ns)
        {
            memcpy(payload, &message, sizeof(message));
            if (aeron_exclusive_publication_offer(state.publication, payload, size, NULL, NULL) >= 0)
            {
                ++message.sequence;
            }
            else
            {
                ++back_pressured;
            }
        }
        aeron_subscription_poll(pongs, on_pong, NULL, FRAGMENTS);
    }
    for (const uint64_t drained = now_ns() + DRAIN_NS; state.received < message.sequence && now_ns() < drained;)
    {
        aeron_subscription_poll(pongs, on_pong, NULL, FRAGMENTS);
    }

    printf("ping: sent %llu of %llu, lost %lld, reordered %llu, back-pressured %llu\n",
           (unsigned long long)message.sequence, (unsigned long long)(rate * (warmup + seconds)),
           (long long)(message.sequence - state.received), (unsigned long long)state.out_of_order,
           (unsigned long long)back_pressured);
    printf("latency us: p50 %.1f  p99 %.1f  p99.9 %.1f  max %.1f  (%llu round trips)\n",
           (double)histogram_percentile(&state.latency, 50) / 1000,
           (double)histogram_percentile(&state.latency, 99) / 1000,
           (double)histogram_percentile(&state.latency, 99.9) / 1000, (double)state.latency.max / 1000,
           (unsigned long long)state.latency.count);
}

static uint64_t number(const char* text, uint64_t least, uint64_t most)
{
    char* end;
    errno = 0;
    const uint64_t value = strtoull(text, &end, 10);
    if (errno || end == text || *end || value < least || value > most)
    {
        fail("expected a number from %llu to %llu, not '%s'", (unsigned long long)least, (unsigned long long)most,
             text);
    }
    return value;
}

int main(int count, char** arguments)
{
    const bool ping = count == 8 && strcmp(arguments[1], "ping") == 0;
    if (!ping && !(count == 4 && strcmp(arguments[1], "pong") == 0))
    {
        fputs("usage: aeron-ping pong <ping channel> <pong channel>\n"
              "       aeron-ping ping <ping channel> <pong channel> <rate> <warm-up s> <seconds> <bytes>\n"
              "The media driver is found by AERON_DIR.\n",
              stderr);
        return 2;
    }
    const uint64_t rate = ping ? number(arguments[4], 1, 100000000) : 0;
    const uint64_t warmup = ping ? number(arguments[5], 0, 3600) : 0;
    const uint64_t seconds = ping ? number(arguments[6], 1, 3600) : 0;
    const size_t size = ping ? number(arguments[7], sizeof(struct message), MOST_BYTES) : 0;
    const struct sigaction action = { .sa_handler = stop };
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);

    aeron_context_t* context;
    aeron_t* aeron;
    if (aeron_context_init(&context) < 0 || aeron_init(&aeron, context) < 0 || aeron_start(aeron) < 0)
    {
        fail("cannot reach the media driver: %s", aeron_errmsg());
    }
    aeron_async_add_subscription_t* adding_subscription;
    aeron_async_add_exclusive_publication_t* adding_publication;
    if (aeron_async_add_subscription(&adding_subscription, aeron, arguments[ping ? 3 : 2],
                                     ping ? PONG_STREAM : PING_STREAM, NULL, NULL, NULL, NULL) < 0 ||
        aeron_async_add_exclusive_publication(&adding_publication, aeron, arguments[ping ? 2 : 3],
                                              ping ? PING_STREAM : PONG_STREAM) < 0)
    {
        fail("cannot add the channels: %s", aeron_errmsg());
    }
    aeron_subscription_t* subscription = NULL;
    while (!subscription)
    {
        if (aeron_async_add_subscription_poll(&subscription, adding_subscription) < 0)
        {
            fail("subscription: %s", aeron_errmsg());
        }
        sched_yield();
    }
    while (!state.publication)
    {
        if (aeron_async_add_exclusive_publication_poll(&state.publication, adding_publication) < 0)
        {
            fail("publication: %s", aeron_errmsg());
        }
        sched_yield();
    }

    if (ping)
    {
        run_ping(subscription, rate, warmup, seconds, size);
    }
    else
    {
        printf("pong: ready\n");
        fflush(stdout);
        while (running)
        {
            aeron_subscription_poll(subscription, on_ping, NULL, FRAGMENTS);
        }
    }
    aeron_subscription_close(subscription, NULL, NULL);
    aeron_exclusive_publication_close(state.publication, NULL, NULL);
    aeron_close(aeron);
    aeron_context_close(context);
    return 0;
}
