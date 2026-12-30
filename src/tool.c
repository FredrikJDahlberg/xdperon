// SPDX-License-Identifier: Apache-2.0
#include "tool.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

volatile sig_atomic_t running = 1;

static void stop(int signal)
{
    (void)signal;
    running = 0;
}

void stop_on_signals(void)
{
    const struct sigaction action = { .sa_handler = stop };
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
}

void fail(const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    fprintf(stderr, "%s: ", tool_name);
    vfprintf(stderr, format, arguments);
    fputc('\n', stderr);
    va_end(arguments);
    exit(1);
}

uint64_t now_ns(void)
{
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (uint64_t)time.tv_sec * 1000000000ull + (uint64_t)time.tv_nsec;
}

uint64_t parse_number(const char* name, const char* text, uint64_t least, uint64_t most)
{
    char* end;
    errno = 0;
    const unsigned long long value = strtoull(text, &end, 10);
    if (errno || end == text || *end || *text == '-' || value < least || value > most)
    {
        fail("%s takes a number from %llu to %llu, not '%s'", name, (unsigned long long)least, (unsigned long long)most,
             text);
    }
    return value;
}

void print_latency(const struct histogram* latency)
{
    printf("latency us: p50 %.1f  p99 %.1f  p99.9 %.1f  max %.1f  (%llu round trips)\n",
           (double)histogram_percentile(latency, 50) / 1000, (double)histogram_percentile(latency, 99) / 1000,
           (double)histogram_percentile(latency, 99.9) / 1000, (double)latency->max / 1000,
           (unsigned long long)latency->count);
}
