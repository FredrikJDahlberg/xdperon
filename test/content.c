// SPDX-License-Identifier: Apache-2.0
// An Aeron publisher and a subscriber that compares every byte of every message, for aeron.sh. A round is a publication
// and a subscription of its own, on a stream of its own; the rounds take turns on a few ports, so that ports are closed
// and opened again. "leave" is a subscriber that goes when it has half of a round, with the rest still on its way. The
// media driver is found by AERON_DIR.
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "aeron_client_error.h"
#include "aeronc.h"

#include "../src/tool.h"
#include "contents.h"

const char tool_name[] = "content";

enum
{
    PORTS = 8,
    MOST_BYTES = 65536,
    FRAGMENTS = 16,
    PATIENCE_S = 20
};

static uint8_t message[MOST_BYTES];
static uint64_t received;
static uint64_t round_number;
static size_t most_bytes;

static uint64_t number_of(uint64_t round, uint64_t sequence)
{
    return round << 40 | sequence;
}

static void on_message(void* context, const uint8_t* buffer, size_t length, aeron_header_t* header)
{
    (void)context;
    (void)header;
    const uint64_t number = number_of(round_number, received);
    if (length != contents_length(number, most_bytes))
    {
        fail("round %llu, message %llu: %zu bytes", (unsigned long long)round_number, (unsigned long long)received,
             length);
    }
    if (!contents_right(number, buffer, length))
    {
        fail("round %llu, message %llu: wrong contents", (unsigned long long)round_number,
             (unsigned long long)received);
    }
    ++received;
}

// Whether to ask the driver again: it refuses a channel for a moment while it still closes the last one on that port.
static bool is_still_closing(time_t give_up)
{
    return aeron_errcode() == -AERON_ERROR_CODE_RESOURCE_TEMPORARILY_UNAVAILABLE && time(NULL) <= give_up;
}

static aeron_subscription_t* subscribe(aeron_t* aeron, const char* channel, int32_t stream)
{
    const time_t give_up = time(NULL) + PATIENCE_S;
    aeron_async_add_subscription_t* adding = NULL;
    aeron_subscription_t* subscription = NULL;
    while (!subscription)
    {
        if (!adding && aeron_async_add_subscription(&adding, aeron, channel, stream, NULL, NULL, NULL, NULL) < 0)
        {
            fail("cannot subscribe: %s", aeron_errmsg());
        }
        if (aeron_async_add_subscription_poll(&subscription, adding) < 0)
        {
            if (!is_still_closing(give_up))
            {
                fail("subscription: %s", aeron_errmsg());
            }
            adding = NULL; // the client frees it
        }
        sched_yield();
    }
    return subscription;
}

static aeron_exclusive_publication_t* publish(aeron_t* aeron, const char* channel, int32_t stream)
{
    const time_t give_up = time(NULL) + PATIENCE_S;
    aeron_async_add_exclusive_publication_t* adding = NULL;
    aeron_exclusive_publication_t* publication = NULL;
    while (!publication)
    {
        if (!adding && aeron_async_add_exclusive_publication(&adding, aeron, channel, stream) < 0)
        {
            fail("cannot publish: %s", aeron_errmsg());
        }
        if (aeron_async_add_exclusive_publication_poll(&publication, adding) < 0)
        {
            if (!is_still_closing(give_up))
            {
                fail("publication: %s", aeron_errmsg());
            }
            adding = NULL; // the client frees it
        }
        sched_yield();
    }
    return publication;
}

static uint64_t check(aeron_t* aeron, const char* channel, int32_t stream, uint64_t messages, size_t fragments)
{
    aeron_subscription_t* subscription = subscribe(aeron, channel, stream);
    aeron_fragment_assembler_t* assembler;
    if (aeron_fragment_assembler_create(&assembler, on_message, NULL) < 0)
    {
        fail("%s", aeron_errmsg());
    }
    received = 0;
    time_t give_up = time(NULL) + PATIENCE_S;
    while (running && (!messages || received < messages))
    {
        if (aeron_subscription_poll(subscription, aeron_fragment_assembler_handler, assembler, fragments) > 0)
        {
            give_up = time(NULL) + PATIENCE_S;
        }
        else if (time(NULL) > give_up)
        {
            fail("round %llu: only %llu messages came", (unsigned long long)round_number, (unsigned long long)received);
        }
    }
    if (messages && received > messages)
    {
        fail("round %llu: %llu messages", (unsigned long long)round_number, (unsigned long long)received);
    }
    aeron_subscription_close(subscription, NULL, NULL);
    aeron_fragment_assembler_delete(assembler);
    return received;
}

static uint64_t check_all(aeron_t* aeron, const char* channel, int32_t stream, uint64_t messages)
{
    return check(aeron, channel, stream, messages, FRAGMENTS);
}

static uint64_t leave(aeron_t* aeron, const char* channel, int32_t stream, uint64_t messages)
{
    return check(aeron, channel, stream, messages / 2, 1);
}

static uint64_t send(aeron_t* aeron, const char* channel, int32_t stream, uint64_t messages)
{
    aeron_exclusive_publication_t* publication = publish(aeron, channel, stream);
    time_t give_up = time(NULL) + PATIENCE_S;
    uint64_t sent = 0;
    while (running && (!messages || sent < messages))
    {
        const uint64_t number = number_of(round_number, sent);
        const size_t length = contents_length(number, most_bytes);
        contents_write(number, message, length);
        while (running && aeron_exclusive_publication_offer(publication, message, length, NULL, NULL) < 0)
        {
            if (time(NULL) > give_up)
            {
                fail("round %llu: stuck at message %llu", (unsigned long long)round_number, (unsigned long long)sent);
            }
            sched_yield();
        }
        ++sent;
        give_up = time(NULL) + PATIENCE_S;
    }
    // The driver goes on until the subscriber has it all.
    aeron_exclusive_publication_close(publication, NULL, NULL);
    return sent;
}

int main(int count, char** arguments)
{
    uint64_t (*const run)(aeron_t*, const char*, int32_t, uint64_t) = count != 8                           ? NULL
                                                                      : strcmp(arguments[1], "send") == 0  ? send
                                                                      : strcmp(arguments[1], "check") == 0 ? check_all
                                                                      : strcmp(arguments[1], "leave") == 0 ? leave
                                                                                                           : NULL;
    if (!run)
    {
        fputs("usage: content send|check|leave <subscriber's address> <first port> <first stream> <rounds>\n"
              "           <messages a round, or 0 until SIGINT> <most bytes>\n",
              stderr);
        return 2;
    }
    const int port = atoi(arguments[3]);
    const int stream = atoi(arguments[4]);
    const uint64_t rounds = strtoull(arguments[5], NULL, 10);
    const uint64_t messages = strtoull(arguments[6], NULL, 10);
    most_bytes = strtoull(arguments[7], NULL, 10);
    if (most_bytes > MOST_BYTES)
    {
        fail("at most %d bytes", MOST_BYTES);
    }
    stop_on_signals();

    aeron_context_t* context;
    aeron_t* aeron;
    if (aeron_context_init(&context) < 0 || aeron_init(&aeron, context) < 0 || aeron_start(aeron) < 0)
    {
        fail("cannot reach the media driver: %s", aeron_errmsg());
    }
    uint64_t total = 0;
    for (round_number = 0; running && round_number < rounds; ++round_number)
    {
        char channel[128];
        snprintf(channel, sizeof(channel), "aeron:udp?endpoint=%s:%d", arguments[2],
                 port + (int)(round_number % PORTS));
        total += run(aeron, channel, stream + (int32_t)round_number, messages);
    }
    printf("%s %llu messages in %llu rounds\n", run == send ? "sent" : "compared", (unsigned long long)total,
           (unsigned long long)round_number);
    aeron_close(aeron);
    aeron_context_close(context);
    return 0;
}
