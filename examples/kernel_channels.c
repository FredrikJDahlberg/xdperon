// SPDX-License-Identifier: Apache-2.0
// Lists the channels that xdperon leaves to the kernel, of all clients of a media driver. With an address and a port it
// tells of that channel alone. It ends with 0 if there are none, 1 if there are, and 2 if it cannot tell.
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aeronc.h"

#include "../aeron/xdperon_counters.h"

struct search
{
    int32_t type;
    int found;
};

static void show(int64_t value, int32_t id, int32_t type, const uint8_t* key, size_t key_length, const char* label,
                 size_t label_length, void* clientd)
{
    (void)id;
    struct search* search = clientd;
    struct xdperon_channel_key channel;
    if (type != search->type || value != 1 || key_length < sizeof(channel) || label_length < strlen(XDPERON_LABEL) ||
        strncmp(label, XDPERON_LABEL, strlen(XDPERON_LABEL)) != 0)
    {
        return;
    }
    memcpy(&channel, key, sizeof(channel));
    printf("port %" PRId32 ", reason %" PRId32 ": %.*s\n", channel.port, channel.reason, (int)label_length, label);
    ++search->found;
}

static int list(aeron_counters_reader_t* counters, int32_t first_type, const struct sockaddr_in* wanted)
{
    if (aeron_counters_reader_find_by_type_id_and_registration_id(counters, first_type, 0) == AERON_NULL_COUNTER_ID)
    {
        fprintf(stderr, "the driver has no counters of xdperon's with type %" PRId32 "\n", first_type);
        return 2;
    }
    if (!wanted)
    {
        struct search search = { .type = first_type + 1 };
        aeron_counters_reader_foreach_counter(counters, show, &search);
        return search.found > 0;
    }
    const int32_t id =
        aeron_counters_reader_find_by_type_id_and_registration_id(counters, first_type + 1, xdperon_channel_id(wanted));
    const int left = id != AERON_NULL_COUNTER_ID && *aeron_counters_reader_addr(counters, id) == 1;
    puts(left ? "left to the kernel" : "not left to the kernel");
    return left;
}

int main(int argc, char** argv)
{
    struct sockaddr_in wanted = { .sin_family = AF_INET };
    if ((argc != 2 && argc != 4) || (argc == 4 && inet_pton(AF_INET, argv[2], &wanted.sin_addr) != 1))
    {
        fprintf(stderr, "usage: kernel-channels <aeron directory> [<IPv4 address> <port>]\n");
        return 2;
    }
    if (argc == 4)
    {
        wanted.sin_port = htons((uint16_t)atoi(argv[3]));
    }
    const char* type = getenv("XDPERON_COUNTER_TYPE"); // as the driver has it

    aeron_context_t* context = NULL;
    aeron_t* client = NULL;
    int result = 2;
    if (aeron_context_init(&context) < 0 || aeron_context_set_dir(context, argv[1]) < 0 ||
        aeron_init(&client, context) < 0 || aeron_start(client) < 0)
    {
        fprintf(stderr, "%s\n", aeron_errmsg());
    }
    else
    {
        result =
            list(aeron_counters_reader(client), type ? atoi(type) : XDPERON_COUNTER_TYPE, argc == 4 ? &wanted : NULL);
    }
    aeron_close(client);
    aeron_context_close(context);
    return result;
}
