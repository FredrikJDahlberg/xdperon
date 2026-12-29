// SPDX-License-Identifier: Apache-2.0
// Counts of latencies in nanoseconds, to within 0.1 %, in fixed memory.
#ifndef XDPERON_HISTOGRAM_H
#define XDPERON_HISTOGRAM_H

#include <stdint.h>

#define HISTOGRAM_BITS 10 // 1,024 buckets for each doubling
#define HISTOGRAM_BUCKETS ((64 - HISTOGRAM_BITS + 1) << HISTOGRAM_BITS)

struct histogram
{
    uint64_t count;
    uint64_t max;
    uint64_t buckets[HISTOGRAM_BUCKETS];
};

void histogram_record(struct histogram* histogram, uint64_t value);

// The value that at least percentile % of the values are at or below; 0 when there are none.
uint64_t histogram_percentile(const struct histogram* histogram, double percentile);

#endif
