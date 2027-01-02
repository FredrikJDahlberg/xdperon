// SPDX-License-Identifier: Apache-2.0
#include "peers.h"

#include <string.h>

static uint32_t set_of(uint32_t ip)
{
    return (ip * 2654435761u) >> 25; // the top 7 bits, for PEER_SETS
}

void peers_heard(struct peers* peers, uint32_t ip, const uint8_t* mac, int64_t now_ms)
{
    struct peer* set = peers->entries[set_of(ip)];
    struct peer* chosen = &set[0];
    for (int way = 0; way < PEER_WAYS; ++way)
    {
        if (set[way].ip == ip)
        {
            chosen = &set[way];
            break;
        }
        if (set[way].ip == 0 ? chosen->ip != 0 : chosen->ip != 0 && set[way].heard_ms < chosen->heard_ms)
        {
            chosen = &set[way];
        }
    }
    if (chosen->ip != ip)
    {
        *chosen = (struct peer){ .ip = ip };
    }
    memcpy(chosen->mac, mac, PACKET_MAC_LENGTH);
    chosen->heard_ms = now_ms;
}

struct peer* peers_find(struct peers* peers, uint32_t ip, int64_t now_ms)
{
    struct peer* set = peers->entries[set_of(ip)];
    for (int way = 0; way < PEER_WAYS; ++way)
    {
        if (set[way].ip == ip)
        {
            return now_ms - set[way].heard_ms <= PEER_LIFETIME_MS ? &set[way] : NULL;
        }
    }
    return NULL;
}
