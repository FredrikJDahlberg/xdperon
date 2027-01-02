// SPDX-License-Identifier: Apache-2.0
// xdperon-check: whether AF_XDP will work on an interface, before anything depends on it. It takes its settings from
// the variables of Aeron's transport, or as options. It only looks, unless it is to open AF_XDP as well.
#include <errno.h>
#include <getopt.h>
#include <linux/capability.h>
#include <linux/ethtool.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <bpf/libbpf.h>

#include "../core/transport.h"
#include "tool.h"

const char tool_name[] = "xdperon-check";

enum
{
    MOST_CARDS = 4,        // the ports of a bond, as Aeron's transport takes them
    QUEUE_MEMORY_MB = 8,   // for each queue, and once more on each interface for sending
    ETHERNET_MTU = 1500,
    MOST_MTU = 3498,       // what fits the 3,512 bytes or so that drivers leave of a page; Amazon's ENA takes 3,502
    XDP_REDIRECT_BIT = 2,  // of the kernel's NETDEV_XDP_ACT_..., which older headers do not have
    XDP_ZERO_COPY_BIT = 8
};

struct settings
{
    struct transport_options transport;
    const char* address_interface;
    bool open;
};

static int failures;
static int warnings;

__attribute__((format(printf, 2, 3))) static void say(const char* verdict, const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    printf("%-5s ", verdict);
    vprintf(format, arguments);
    putchar('\n');
    va_end(arguments);
}

#define OK(...) say("ok", __VA_ARGS__)
#define WARN(...) (++warnings, say("warn", __VA_ARGS__))
#define FAIL(...) (++failures, say("FAIL", __VA_ARGS__))

// Returns -1 when there is no such file, as when there is no such interface.
static long read_attribute(const char* interface, const char* name)
{
    char path[128];
    char text[32];
    snprintf(path, sizeof(path), "/sys/class/net/%s/%s", interface, name);
    FILE* file = fopen(path, "r");
    const bool read = file && fgets(text, sizeof(text), file);
    if (file)
    {
        fclose(file);
    }
    return read ? strtol(text, NULL, 0) : -1;
}

static bool has_attribute(const char* interface, const char* name)
{
    char path[128];
    snprintf(path, sizeof(path), "/sys/class/net/%s/%s", interface, name);
    return access(path, F_OK) == 0;
}

static bool ethtool(const char* interface, void* command)
{
    struct ifreq request = { .ifr_data = command };
    strncpy(request.ifr_name, interface, IFNAMSIZ - 1);
    const int any = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    const bool done = any >= 0 && ioctl(any, SIOCETHTOOL, &request) == 0;
    if (any >= 0)
    {
        close(any);
    }
    return done;
}

// Returns major * 100 + minor.
static int check_kernel(void)
{
    struct utsname name;
    int major = 0;
    int minor = 0;
    uname(&name);
    sscanf(name.release, "%d.%d", &major, &minor);
    if (major * 100 + minor < 509)
    {
        FAIL("Linux %s: 5.9 or later is needed", name.release);
    }
    else
    {
        OK("Linux %s", name.release);
    }
    return major * 100 + minor;
}

static uint64_t read_capabilities(void)
{
    char line[128];
    unsigned long long effective = 0;
    FILE* file = fopen("/proc/self/status", "r");
    while (file && fgets(line, sizeof(line), file) && sscanf(line, "CapEff: %llx", &effective) != 1)
    {
    }
    if (file)
    {
        fclose(file);
    }
    return effective;
}

static void check_privileges(uint32_t queues, uint32_t cards)
{
    static const struct
    {
        int number;
        const char* name;
    } needed[] = { { CAP_BPF, "CAP_BPF" }, { CAP_NET_ADMIN, "CAP_NET_ADMIN" }, { CAP_NET_RAW, "CAP_NET_RAW" } };
    const uint64_t held = read_capabilities();
    char missing[64] = "";
    for (size_t i = 0; i < sizeof(needed) / sizeof(needed[0]); ++i)
    {
        const bool has = held >> needed[i].number & 1 || (needed[i].number == CAP_BPF && held >> CAP_SYS_ADMIN & 1);
        if (!has)
        {
            strcat(strcat(missing, " "), needed[i].name);
        }
    }
    if (*missing)
    {
        FAIL("privileges: this process has not got%s. Run as root, or see doc/ordinary-user.md", missing);
    }
    else
    {
        OK("privileges");
    }

    struct rlimit limit;
    const rlim_t memory = (rlim_t)(queues + cards) * QUEUE_MEMORY_MB;
    if (held >> CAP_IPC_LOCK & 1 || (getrlimit(RLIMIT_MEMLOCK, &limit) == 0 &&
                                     (limit.rlim_cur == RLIM_INFINITY || limit.rlim_cur >> 20 >= memory)))
    {
        OK("memory: may lock the %llu MB for packets", (unsigned long long)memory);
    }
    else
    {
        FAIL("memory: may lock %llu MB, and %llu are needed for packets: raise the limit, ulimit -l",
             (unsigned long long)(limit.rlim_cur >> 20), (unsigned long long)memory);
    }
}

// Aeron's transport uses each port of a bond, so each is checked.
static void check_bond(const char* bond)
{
    const char* fault = find_bond_fault(bond);
    if (fault)
    {
        FAIL("bond: %s cannot be followed from port to port: %s", bond, fault);
        return;
    }
    char active[IFNAMSIZ + 1] = "";
    read_bond(bond, "active_slave", active, sizeof(active));
    if (*active)
    {
        OK("bond: %s uses %s now. Aeron's transport follows it, and xdperon-ping takes one port only", bond, active);
    }
    else
    {
        FAIL("bond: %s uses no port now", bond);
    }
}

// Returns false when there is no such interface, and the rest makes no sense.
static bool check_interface(const struct settings* settings)
{
    const char* interface = settings->transport.interface;
    if (!if_nametoindex(interface))
    {
        FAIL("interface: there is no %s here", interface);
        return false;
    }
    struct ethtool_drvinfo driver = { .cmd = ETHTOOL_GDRVINFO };
    const bool known = ethtool(interface, &driver);
    if (is_interface_up(interface))
    {
        OK("interface: %s is up, driver %s %s", interface, known ? driver.driver : "unknown",
           known ? driver.version : "");
    }
    else
    {
        FAIL("interface: %s is down", interface);
    }
    return true;
}

static void check_address(struct settings* settings)
{
    const char* interface = settings->transport.interface;
    const char* other = settings->address_interface;
    if (!find_interface_ip(other, &settings->transport.local_ip))
    {
        FAIL("address: %s has no IPv4 address%s", other,
             strcmp(other, interface) == 0 && has_attribute(interface, "master")
                 ? ". It belongs to another interface: name that one with --address-interface"
                 : "");
    }
    else
    {
        const uint8_t* ip = (const uint8_t*)&settings->transport.local_ip;
        OK("address: %u.%u.%u.%u of %s", ip[0], ip[1], ip[2], ip[3], other);
    }
}

static void check_vlan(struct settings* settings)
{
    const char* interface = settings->transport.interface;
    const int vlan = find_vlan(settings->address_interface, interface);
    if (vlan < 0)
    {
        FAIL("VLAN: %s is on a VLAN within a VLAN, which AF_XDP cannot carry", settings->address_interface);
    }
    else if (vlan && strips_tags(interface))
    {
        FAIL("VLAN: %d, and %s takes the tags off before AF_XDP sees them: ethtool -K %s rxvlan off", vlan, interface,
             interface);
    }
    else if (vlan)
    {
        OK("VLAN: %d", vlan);
    }
    settings->transport.vlan = (uint16_t)vlan;
}

static void check_mtu(const char* interface)
{
    const long mtu = read_attribute(interface, "mtu");
    if (mtu > MOST_MTU)
    {
        WARN("MTU: %ld, and most drivers take about 3,500 at the most with XDP: ip link set %s mtu %d", mtu, interface,
             ETHERNET_MTU);
    }
    else
    {
        OK("MTU: %ld", mtu);
    }
}

// Returns how many are received on.
static uint32_t check_queues(const struct transport_options* options)
{
    struct ethtool_channels channels = { .cmd = ETHTOOL_GCHANNELS };
    uint32_t queues = ethtool(options->interface, &channels) ? channels.rx_count + channels.combined_count : 0;
    queues += queues == 0; // as xsk_open takes it
    if (options->queue != ALL_QUEUES)
    {
        if ((uint32_t)options->queue >= queues)
        {
            FAIL("queues: there is no queue %d, as %s has %u, from 0", options->queue, options->interface, queues);
        }
        else if (queues > 1)
        {
            WARN("queues: only what arrives on queue %d of %u goes by AF_XDP: steer it there", options->queue, queues);
        }
        else
        {
            OK("queues: 1");
        }
        return 1;
    }
    if (queues > XSK_MAX_QUEUES)
    {
        FAIL("queues: %u, and %d are the most: ethtool -L %s combined 1", queues, XSK_MAX_QUEUES, options->interface);
    }
    else if (queues > 1)
    {
        WARN("queues: %u, and each makes every poll longer: one is the fastest, ethtool -L %s combined 1", queues,
             options->interface);
    }
    else
    {
        OK("queues: 1");
    }
    return queues;
}

static void check_xdp(const struct transport_options* options, int kernel)
{
    LIBBPF_OPTS(bpf_xdp_query_opts, found);
    const int error = bpf_xdp_query((int)if_nametoindex(options->interface), 0, &found);
    if (error)
    {
        WARN("XDP: cannot ask about %s: %s", options->interface, strerror(-error));
        return;
    }
    const uint32_t program = found.prog_id | found.drv_prog_id | found.skb_prog_id | found.hw_prog_id;
    if (program)
    {
        FAIL("XDP: %s has a program already, number %u. Perhaps xdperon runs there", options->interface, program);
    }
    if (options->generic_xdp)
    {
        WARN("XDP: generic, which always copies and is slow");
        return;
    }
    // Drivers from outside the kernel may not say all that they can, so these are no failures.
    const char* ask = "--open tells for certain";
    if (kernel < 603)
    {
        WARN("XDP: this kernel does not tell what the driver can: %s", ask);
    }
    else if (!(found.feature_flags & XDP_REDIRECT_BIT))
    {
        WARN("XDP: the driver does not say that it has it: %s", ask);
    }
    else if (!(found.feature_flags & XDP_ZERO_COPY_BIT))
    {
        WARN("zero-copy: the driver does not say that it has it, and xdperon is slower without: %s", ask);
    }
    else
    {
        OK("zero-copy: the driver has it");
    }
}

static void check_opening(const struct transport_options* options)
{
    struct transport* transport = xsk_open(options);
    if (!transport)
    {
        FAIL("opening: %s", xsk_error());
        return;
    }
    struct xsk_counts counts;
    xsk_count(transport, &counts);
    if (counts.state == XSK_ZERO_COPY || options->copy == COPY_FORCE || options->generic_xdp)
    {
        OK("opening: %s", xsk_description(transport));
    }
    else
    {
        WARN("opening: %s. It works, but slower than with zero-copy", xsk_description(transport));
    }
    xsk_close(transport);
}

static void usage(FILE* out)
{
    fputs("usage: xdperon-check [options]\n"
          "  --interface NAME          network interface (default: XDPERON_INTERFACE)\n"
          "  --address-interface NAME  the one with the address, when that is another (XDPERON_ADDRESS_INTERFACE)\n"
          "  --queue N                 the one queue to use (XDPERON_QUEUE; default: all)\n"
          "  --copy auto|on|off        off requires zero-copy (XDPERON_COPY; default auto)\n"
          "  --generic-xdp             for drivers without XDP (XDPERON_GENERIC_XDP=1)\n"
          "  --open                    open AF_XDP too, and close it. This can interrupt the interface for a moment\n"
          "Exits with 1 if anything would keep xdperon from starting.\n",
          out);
}

static void read_copy(const char* name, const char* text, struct transport_options* options)
{
    options->copy = strcmp(text, "on") == 0 ? COPY_FORCE : strcmp(text, "off") == 0 ? COPY_ZERO : COPY_AUTO;
    if (options->copy == COPY_AUTO && strcmp(text, "auto") != 0)
    {
        fail("%s is auto, on or off, not '%s'", name, text);
    }
}

static struct settings read_settings(int argc, char** argv)
{
    const char* queue = getenv("XDPERON_QUEUE");
    const char* copy = getenv("XDPERON_COPY");
    const char* generic = getenv("XDPERON_GENERIC_XDP");
    struct settings settings = { .transport.interface = getenv("XDPERON_INTERFACE"),
                                 .transport.queue = ALL_QUEUES,
                                 .address_interface = getenv("XDPERON_ADDRESS_INTERFACE") };
    if (queue)
    {
        settings.transport.queue = (int)parse_number("XDPERON_QUEUE", queue, 0, 255);
    }
    if (copy)
    {
        read_copy("XDPERON_COPY", copy, &settings.transport);
    }
    settings.transport.generic_xdp = generic && parse_number("XDPERON_GENERIC_XDP", generic, 0, 1);

    static const struct option options[] = { { "interface", required_argument, NULL, 'i' },
                                             { "address-interface", required_argument, NULL, 'I' },
                                             { "queue", required_argument, NULL, 'q' },
                                             { "copy", required_argument, NULL, 'c' },
                                             { "generic-xdp", no_argument, NULL, 'g' },
                                             { "open", no_argument, NULL, 'o' },
                                             { "help", no_argument, NULL, 'h' },
                                             { 0 } };
    int option;
    while ((option = getopt_long(argc, argv, "h", options, NULL)) != -1)
    {
        switch (option)
        {
            case 'i':
                settings.transport.interface = optarg;
                break;
            case 'I':
                settings.address_interface = optarg;
                break;
            case 'q':
                settings.transport.queue = (int)parse_number("--queue", optarg, 0, 255);
                break;
            case 'c':
                read_copy("--copy", optarg, &settings.transport);
                break;
            case 'g':
                settings.transport.generic_xdp = true;
                break;
            case 'o':
                settings.open = true;
                break;
            case 'h':
                usage(stdout);
                exit(0);
            default:
                usage(stderr);
                exit(2);
        }
    }
    if (optind != argc || !settings.transport.interface)
    {
        usage(stderr);
        exit(2);
    }
    if (!settings.address_interface)
    {
        settings.address_interface = settings.transport.interface;
    }
    return settings;
}

// What is opened: the interface named, or a port of the bond that is. Returns the queues received on.
static uint32_t check_card(struct settings* settings, int kernel)
{
    if (!check_interface(settings))
    {
        return 0;
    }
    check_address(settings);
    check_vlan(settings);
    check_mtu(settings->transport.interface);
    const uint32_t queues = check_queues(&settings->transport);
    check_xdp(&settings->transport, kernel);
    return queues;
}

int main(int argc, char** argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct settings settings = read_settings(argc, argv);
    const int kernel = check_kernel();
    const char* interface = settings.transport.interface;
    char names[512] = "";
    if (is_bond(interface))
    {
        check_bond(interface);
        read_bond(interface, "slaves", names, sizeof(names));
    }
    else
    {
        snprintf(names, sizeof(names), "%s", interface);
        if (has_attribute(interface, "master/bonding"))
        {
            WARN("bond: %s is in one, and AF_XDP stays on it when the bond changes to another port: name the bond",
                 interface);
        }
    }

    const char* cards[MOST_CARDS];
    int count = 0;
    char* rest = NULL;
    for (char* name = strtok_r(names, " ", &rest); name && count < MOST_CARDS; name = strtok_r(NULL, " ", &rest))
    {
        cards[count++] = name;
    }
    uint32_t queues = 0;
    for (int i = 0; i < count; ++i)
    {
        settings.transport.interface = cards[i];
        queues += check_card(&settings, kernel);
    }
    if (queues)
    {
        check_privileges(queues, (uint32_t)count);
    }
    if (settings.transport.generic_xdp && settings.transport.copy == COPY_ZERO)
    {
        FAIL("zero-copy: required, which generic XDP never has");
    }
    if (settings.open && failures)
    {
        say("-", "opening: not tried, because of the above");
    }
    else if (settings.open)
    {
        for (int i = 0; i < count; ++i)
        {
            settings.transport.interface = cards[i]; // on the same VLAN as the others
            check_opening(&settings.transport);
        }
    }
    printf("%s: %d to put right, %d to know about\n", failures ? "not ready" : "ready", failures, warnings);
    return failures != 0;
}
