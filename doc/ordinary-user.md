# Running without root

Only Aeron's media driver touches the network card, so only its process needs privileges, and three are enough. The
applications need none: they reach the driver through its files in shared memory.

| Capability | Needed to | Without it |
| --- | --- | --- |
| `CAP_BPF` | load the XDP program | `Error in bpf_object__probe_loading(): Operation not permitted` |
| `CAP_NET_ADMIN` | create the map of sockets, and attach the program to the interface | `map 'sockets': failed to create: Operation not permitted` |
| `CAP_NET_RAW` | use AF_XDP sockets | `cannot bind an AF_XDP socket to ... Operation not permitted` |

The process also **locks the memory of its packet buffers**: 16 MB, and 8 MB more for each queue of the interface after
the first. The limit counts all of the user's processes together. An ordinary user may often lock only 8 MB in all. The start then fails with `cannot lock the 16 MB of memory
for ...`, so raise the limit, as the service below does. The capability `CAP_IPC_LOCK` lifts it too, but is one more.

`CAP_BPF` came with Linux 5.8.

## The set-up

1. Make a user for the driver. The applications may run as the same one: the capabilities belong to the service's
   process, not to the user, so they do not get them.

   ```sh
   sudo useradd --system trading
   ```

2. Install `aeronmd` and `libxdperon_aeron.so` where only root can write, here in `/opt/aeron` and `/opt/xdperon`.
   Whoever can replace either has the service's capabilities. The same goes for the service's file.

3. Write `/etc/systemd/system/aeronmd.service`:

   ```ini
   [Unit]
   Description=Aeron media driver over AF_XDP
   After=network-online.target
   Wants=network-online.target

   [Service]
   User=trading
   AmbientCapabilities=CAP_NET_ADMIN CAP_BPF CAP_NET_RAW
   CapabilityBoundingSet=CAP_NET_ADMIN CAP_BPF CAP_NET_RAW
   NoNewPrivileges=yes
   LimitMEMLOCK=infinity
   UMask=0007
   Environment=AERON_DIR=/dev/shm/aeron-trading
   Environment=AERON_THREADING_MODE=SHARED_NETWORK
   Environment=AERON_DRIVER_DYNAMIC_LIBRARIES=/opt/xdperon/libxdperon_aeron.so
   Environment=AERON_UDP_CHANNEL_TRANSPORT_BINDINGS_MEDIA=xdperon_transport
   Environment=XDPERON_INTERFACE=ens5
   Environment=XDPERON_COPY=off
   ExecStart=/opt/aeron/aeronmd
   KillSignal=SIGINT
   SuccessExitStatus=2

   [Install]
   WantedBy=multi-user.target
   ```

   `XDPERON_COPY=off` refuses to start without zero-copy, rather than run slower unnoticed. `aeronmd` returns the number
   of the signal that stopped it, 2 for `SIGINT`.

4. Start it, and the applications with the same `AERON_DIR`:

   ```sh
   sudo systemctl daemon-reload
   sudo systemctl enable --now aeronmd
   ```

**With an application of another user**, add that user to the driver's group: `sudo usermod -aG trading NAME`. With
`UMask=0007` the group may use the driver's files and others may not.

## What this does not do

`CAP_NET_ADMIN` is less than root, but not little: its holder can change addresses, routes and the firewall's rules. It
is needed for as long as the driver may attach its program. Nor does an ordinary user change what the readme says of the
host's firewall: it does not see this traffic.

## How it was tested

On 1 January 2027, with Linux 6.8 and Aeron 1.54.4, in a container. Two network namespaces were joined by a virtual
link, so this is about privileges and not about speed, and in copy mode, as such a link has no zero-copy. The processes
had the capabilities given and no others, in the bounding set as well, and `no_new_privs`.

`xdperon-ping`, both sides as an ordinary user, one measured second each:

| Capabilities | Locked memory | Result |
| --- | --- | --- |
| none | unlimited | refused |
| all three | unlimited | passed, none lost; also with generic XDP, and with busy polling |
| without `CAP_NET_ADMIN` | unlimited | refused |
| without `CAP_BPF` | unlimited | refused |
| without `CAP_NET_RAW` | unlimited | refused |
| all three | 8 MB | refused |
| all three, and `CAP_IPC_LOCK` | 64 KB | passed, none lost |

Aeron, with both drivers as the user `trading` and the three capabilities, and the applications with none. They sent
20,000 messages of up to 5,000 bytes, and every byte was compared:

| The application's user | Driver's umask | Result |
| --- | --- | --- |
| the driver's own | 022 | passed |
| another, in the driver's group | 007 | passed |
| another, outside the group | 007 | refused: it cannot open the driver's files |

AF_XDP carried all but one of some 45,000 datagrams each time. No program was left on the interface.

The service above was run as it stands here under systemd, with its interface a virtual link. It refused to start, as
it should where zero-copy is missing. With `XDPERON_COPY=on` instead, it ran as `trading` with the three capabilities,
passed the same comparison of contents, and stopped cleanly.

`make check` repeats the main case, an ordinary user with the three capabilities and 16 MB for each side, and that too
little memory is named. Not tested: an ordinary user on a real network card with zero-copy.
