// SPDX-License-Identifier: Apache-2.0
#include "histogram.h"

static unsigned bucket_of(uint64_t value)
{
    if (value < 1u << HISTOGRAM_BITS)
    {
        return (unsigned)value;
    }
    const unsigned shift = 63u - (unsigned)__builtin_clzll(value) - HISTOGRAM_BITS;
    return ((shift + 1) << HISTOGRAM_BITS) + (unsigned)(value >> shift) - (1u << HISTOGRAM_BITS);
}

static uint64_t highest_in(unsigned bucket)
{
    if (bucket < 1u << HISTOGRAM_BITS)
    {
        return bucket;
    }
    const unsigned shift = (bucket >> HISTOGRAM_BITS) - 1;
    const uint64_t mantissa = (bucket & ((1u << HISTOGRAM_BITS) - 1)) + (1u << HISTOGRAM_BITS);
    return (mantissa << shift) + ((1ull << shift) - 1);
}

void histogram_record(struct histogram* histogram, uint64_t value)
{
    ++histogram->buckets[bucket_of(value)];
    ++histogram->count;
    if (value > histogram->max)
    {
        histogram->max = value;
    }
}

uint64_t histogram_percentile(const struct histogram* histogram, double percentile)
{
    const double exact = (double)histogram->count * percentile / 100.0;
    uint64_t rank = (uint64_t)exact;
    if ((double)rank < exact || rank == 0)
    {
        ++rank;
    }
    uint64_t seen = 0;
    for (unsigned bucket = 0; bucket < HISTOGRAM_BUCKETS; ++bucket)
    {
        seen += histogram->buckets[bucket];
        if (seen >= rank)
        {
            const uint64_t value = highest_in(bucket);
            return value < histogram->max ? value : histogram->max;
        }
    }
    return histogram->max;
}
