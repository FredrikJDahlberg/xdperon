// SPDX-License-Identifier: Apache-2.0
// Messages whose length and every byte follow from their number, so that a receiver knows what it should have got.
#ifndef XDPERON_CONTENTS_H
#define XDPERON_CONTENTS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static inline uint64_t contents_next(uint64_t* state) // splitmix64
{
    uint64_t z = *state += 0x9e3779b97f4a7c15u;
    z = (z ^ z >> 30) * 0xbf58476d1ce4e5b9u;
    z = (z ^ z >> 27) * 0x94d049bb133111ebu;
    return z ^ z >> 31;
}

static inline size_t contents_length(uint64_t number, size_t most)
{
    uint64_t state = ~number;
    return (size_t)(contents_next(&state) % (most + 1));
}

static inline void contents_write(uint64_t number, uint8_t* buffer, size_t length)
{
    uint64_t state = number;
    for (size_t at = 0; at < length; at += 8)
    {
        const uint64_t word = contents_next(&state);
        memcpy(buffer + at, &word, length - at < 8 ? length - at : 8);
    }
}

static inline bool contents_right(uint64_t number, const uint8_t* buffer, size_t length)
{
    uint64_t state = number;
    for (size_t at = 0; at < length; at += 8)
    {
        const uint64_t word = contents_next(&state);
        if (memcmp(buffer + at, &word, length - at < 8 ? length - at : 8) != 0)
        {
            return false;
        }
    }
    return true;
}

#endif
