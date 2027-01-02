// SPDX-License-Identifier: Apache-2.0
// Takes the XDP program off an interface, whoever attached it, so that xdperon loses AF_XDP as when the interface is
// replaced. Prints nothing; fails when there was none.
#include <bpf/bpf.h>
#include <net/if.h>
#include <stdio.h>
#include <unistd.h>

int main(int count, char** arguments)
{
    const unsigned interface = count == 2 ? if_nametoindex(arguments[1]) : 0;
    if (!interface)
    {
        fputs("usage: detach <interface>\n", stderr);
        return 2;
    }
    for (__u32 id = 0; bpf_link_get_next_id(id, &id) == 0;)
    {
        struct bpf_link_info link = { 0 };
        __u32 length = sizeof(link);
        const int fd = bpf_link_get_fd_by_id(id);
        if (fd >= 0 && bpf_obj_get_info_by_fd(fd, &link, &length) == 0 && link.type == BPF_LINK_TYPE_XDP &&
            link.xdp.ifindex == interface)
        {
            if (bpf_link_detach(fd) == 0)
            {
                return 0;
            }
            perror("detach");
            return 1;
        }
        if (fd >= 0)
        {
            close(fd);
        }
    }
    fputs("detach: no XDP program is attached there\n", stderr);
    return 1;
}
