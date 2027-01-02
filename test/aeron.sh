#!/usr/bin/env bash
# Runs Aeron's own samples and test/content.c between two unchanged media drivers, in network namespaces joined by a
# bridge: over AF_XDP, over UDP, and mixed. It checks that messages get through, that AF_XDP carried them, and that
# nothing is left behind; this network's speed says nothing about a real one's. Needs root.
# DRIVER_ENV="NAME=value ..." reaches the drivers. MISMATCHED=<library> is one built for another release of Aeron, for
# "others" to see it refused, and KERNEL_CHANNELS=<build/kernel-channels> the example, for "others" to try it.
#
#   ping      round trips, by every mix of transports
#   stream    one way, as fast as it goes
#   others    a killed peer, channels that AF_XDP cannot carry, and settings that must be refused
#   contents  every byte compared, over a network that loses, repeats, reorders and damages packets
#   churn     channels opened and closed beside a stream at full speed, some with datagrams still on their way, and
#             every byte compared
#   counters  what AeronStat shows of the transport while the drivers run
#   queues    every byte compared, while the datagrams arrive on two queues at random
#   paths     a router with a smaller MTU on the way, and datagrams too long for AF_XDP
#   health    an interface that goes down, comes back, and is replaced while the driver runs
#   bond      an active-backup bond that changes from port to port under a stream, and every byte compared
#   vlan      every byte compared on a VLAN, also on one over a bond that changes its port
#   capture   xdperon-capture beside the drivers, and tcpdump reading what it wrote
#   service   the type of service, as a driver's setting and as a channel's
#   unbound   round trips from sockets bound to no address, and what they cost in system calls
set -euo pipefail

BINARIES="${1:?usage: aeron.sh <aeron binaries> <libxdperon_aeron.so> <content test> [test...]}"
LIBRARY="$(realpath "${2:?no library given}")"
CONTENT="$(realpath "${3:?no content test given}")"
CAPTURE="${CAPTURE:-$(dirname "${CONTENT}")/xdperon-capture}"
shift 3
ID="xa$$"
A="${ID}a"
B="${ID}b"
NETWORK="${ID}n"
OUT="$(mktemp -d)"
declare -A DRIVER=()

cleanup() {
    local pid
    for pid in $(jobs -p); do
        kill -9 "${pid}" 2>/dev/null || true
    done
    ip netns del "${A}" 2>/dev/null || true
    ip netns del "${B}" 2>/dev/null || true
    ip netns del "${NETWORK}" 2>/dev/null || true
    rm -rf "${OUT}" "/dev/shm/${ID}"
}
trap cleanup EXIT

ip netns add "${A}"
ip netns add "${B}"
ip netns add "${NETWORK}"
ip -n "${NETWORK}" link add bridge type bridge
ip -n "${NETWORK}" link set bridge up
ip link add veth-a netns "${A}" type veth peer name to-a netns "${NETWORK}"
# The second has two queues, of which the bridge uses the first but in the test "queues".
ip link add veth-b netns "${B}" numrxqueues 2 numtxqueues 2 type veth peer name to-b netns "${NETWORK}" \
    numrxqueues 1 numtxqueues 2
ip netns exec "${NETWORK}" ethtool -L to-b tx 1
ip -n "${A}" addr add 10.98.0.1/24 dev veth-a
ip -n "${B}" addr add 10.98.0.2/24 dev veth-b
for side in "${A} veth-a" "${B} veth-b"; do
    read -r space device <<<"${side}"
    ip -n "${space}" link set lo up
    ip -n "${space}" link set "${device}" up
    ip -n "${NETWORK}" link set "to-${device#veth-}" master bridge up
    # The kernel leaves checksums to a network card, which veth has not: AF_XDP would see them unfinished.
    ip netns exec "${space}" ethtool -K "${device}" tx off >/dev/null
    # Half a datagram whose other fragment is lost waits 30 s for it. With the usual 4 MB for them, a second or two of
    # losses stops all datagrams that are split, over UDP as well.
    ip netns exec "${space}" sysctl -qw net.ipv4.ipfrag_high_thresh=268435456
done
mkdir -p "/dev/shm/${ID}"

fail() {
    echo "FAILED: $1"
    tail -n 25 "${OUT}"/*
    exit 1
}

# in_space <a|b> <command...>
in_space() {
    local side="$1"
    shift
    local space="${A}"
    [[ "${side}" == a ]] || space="${B}"
    exec ip netns exec "${space}" env "AERON_DIR=/dev/shm/${ID}/${side}" "$@"
}

# start_driver <a|b> <xdp|udp> [variables...]
start_driver() {
    local side="$1" kind="$2"
    shift 2
    rm -rf "/dev/shm/${ID:?}/${side}" # a killed driver's would look like the new one's
    # shellcheck disable=SC2206 # DRIVER_ENV is a list
    local settings=(AERON_THREADING_MODE=SHARED_NETWORK AERON_DIR_DELETE_ON_START=true
        AERON_DIR_DELETE_ON_SHUTDOWN=true AERON_TERM_BUFFER_SPARSE_FILE=true ${DRIVER_ENV:-})
    if [[ "${kind}" == xdp ]]; then
        settings+=("AERON_DRIVER_DYNAMIC_LIBRARIES=${LIBRARY}"
            AERON_UDP_CHANNEL_TRANSPORT_BINDINGS_MEDIA=xdperon_transport
            "XDPERON_INTERFACE=veth-${side}" XDPERON_REPORT=1)
    fi
    (in_space "${side}" "${settings[@]}" "$@" "${BINARIES}/aeronmd") >"${OUT}/driver-${side}" 2>&1 &
    DRIVER[${side}]=$!
    for _ in $(seq 100); do
        [[ -s "/dev/shm/${ID}/${side}/cnc.dat" ]] && return
        kill -0 "${DRIVER[${side}]}" 2>/dev/null || fail "driver ${side} ended"
        sleep 0.05
    done
    fail "driver ${side} did not start"
}

stop_driver() {
    kill -INT "${DRIVER[$1]}"
    for _ in $(seq 100); do
        kill -0 "${DRIVER[$1]}" 2>/dev/null || break
        sleep 0.05
    done
    local status=0
    wait "${DRIVER[$1]}" || status=$?
    ((status == 2)) || fail "driver $1's exit: ${status}" # it returns the signal's number
    local space="${A}"
    [[ "$1" == a ]] || space="${B}"
    if ip -n "${space}" link show "veth-$1" | grep -q prog/xdp; then
        fail "driver $1 left its XDP program attached"
    fi
}

# Most of a driver's datagrams must have gone by AF_XDP, both ways.
carried_by_xdp() {
    local line sent sent_kernel received received_kernel
    line="$(grep '^aeron: sent' "${OUT}/driver-$1")" || fail "driver $1 did not report"
    read -r sent sent_kernel received received_kernel _ \
        <<<"$(tr -c '0-9\n' ' ' <<<"${line}")"
    ((sent > 100 && sent > 50 * sent_kernel && received > 100 && received > 50 * received_kernel)) ||
        fail "driver $1: ${line}"
}

PING_CHANNEL='aeron:udp?endpoint=10.98.0.2:20123'
PONG_CHANNEL='aeron:udp?endpoint=10.98.0.1:20124'

# ping_pong <name> <a's transport> <b's transport> <messages> <bytes> [variables...]
ping_pong() {
    local name="$1" kind_a="$2" kind_b="$3" messages="$4" bytes="$5"
    shift 5
    rm -f "${OUT}"/*
    start_driver a "${kind_a}" "$@"
    start_driver b "${kind_b}" "$@"
    (in_space b "${BINARIES}/cpong" -c "${PING_CHANNEL}" -C "${PONG_CHANNEL}") >"${OUT}/pong" 2>&1 &
    local pong=$!
    (in_space a timeout 40 "${BINARIES}/cping" -c "${PING_CHANNEL}" -C "${PONG_CHANNEL}" -m "${messages}" \
        -w 1000 -L "${bytes}") >"${OUT}/ping" 2>&1 || fail "${name}: ping"
    kill -INT "${pong}"
    wait "${pong}" || true
    stop_driver a
    stop_driver b
    [[ "${kind_a}" == udp ]] || carried_by_xdp a
    [[ "${kind_b}" == udp ]] || carried_by_xdp b
    printf '%-24s passed\n' "${name}"
}

STREAM_CHANNEL='aeron:udp?endpoint=10.98.0.2:20125'

# stream <name> <transport> <messages> <bytes> [variables...]: a publishes to b as fast as flow control lets it.
stream() {
    local name="$1" kind="$2" messages="$3" bytes="$4"
    shift 4
    rm -f "${OUT}"/*
    start_driver a "${kind}" "$@"
    start_driver b "${kind}" "$@"
    (in_space b "${BINARIES}/rate_subscriber" -c "${STREAM_CHANNEL}") >"${OUT}/subscriber" 2>&1 &
    local subscriber=$!
    (in_space a timeout 40 "${BINARIES}/streaming_publisher" -c "${STREAM_CHANNEL}" -m "${messages}" \
        -L "${bytes}" -l 0) >"${OUT}/publisher" 2>&1 || fail "${name}: publisher"
    sleep 1.5
    kill -INT "${subscriber}"
    wait "${subscriber}" || true
    stop_driver a
    stop_driver b
    [[ "${kind}" == udp ]] || {
        carried_by_xdp a
        carried_by_xdp b
    }
    # The subscriber prints its total each second.
    grep -q "totals ${messages} messages" "${OUT}/subscriber" || fail "${name}: messages missing"
    printf '%-24s passed: %s\n' "${name}" "$(grep -o '^Total: .*msgs/sec' "${OUT}/publisher")"
}

# The peer is killed and comes back with another MAC address, as a replaced host would, while the pinging side's driver
# stays up.
restart() {
    rm -f "${OUT}"/*
    start_driver a xdp
    local round pong
    for round in 1 2; do
        start_driver b xdp
        (in_space b "${BINARIES}/cpong" -c "${PING_CHANNEL}" -C "${PONG_CHANNEL}") >"${OUT}/pong${round}" 2>&1 &
        pong=$!
        (in_space a timeout 20 "${BINARIES}/cping" -c "${PING_CHANNEL}" -C "${PONG_CHANNEL}" -m 2000 -w 100) \
            >"${OUT}/ping${round}" 2>&1 || fail "restart: ping ${round}"
        sleep 2 # until the ping's publication is gone: the next cpong would answer to it alone
        kill -9 "${pong}" "${DRIVER[b]}"
        wait "${pong}" "${DRIVER[b]}" 2>/dev/null || true
        sleep 0.5
        ! ip -n "${B}" link show veth-b | grep -q prog/xdp || fail "restart: a killed driver left its XDP program"
        ip -n "${B}" link set veth-b address "02:00:00:00:00:0${round}"
    done
    stop_driver a
    carried_by_xdp a
    ip -n "${A}" neigh flush dev veth-a # or the next test's datagrams go to the old address for up to a minute
    printf '%-24s passed\n' "restart of the peer"
}

# Channels that AF_XDP cannot carry still work on a driver that uses it.
loopback() {
    rm -f "${OUT}"/*
    start_driver a xdp
    local ping='aeron:udp?endpoint=127.0.0.1:20123' pong='aeron:udp?endpoint=10.98.0.1:20124'
    (in_space a "${BINARIES}/cpong" -c "${ping}" -C "${pong}") >"${OUT}/pong" 2>&1 &
    local process=$!
    (in_space a timeout 20 "${BINARIES}/cping" -c "${ping}" -C "${pong}" -m 200 -w 10) >"${OUT}/ping" 2>&1 ||
        fail "loopback: ping"
    kill -INT "${process}"
    wait "${process}" || true
    stop_driver a
    grep -q "channel left to the kernel: 127.0.0.1 port 20123, not the interface's address$" "${OUT}/driver-a" ||
        fail "loopback: the driver did not say so"
    printf '%-24s passed\n' "loopback"
}

# example <exit status> <output> <variable> [arguments...], of driver b
example() {
    local expected="$1" output="$2" variable="$3" status=0
    shift 3
    [[ -n "${KERNEL_CHANNELS:-}" ]] || return 0
    env "${variable}" "${KERNEL_CHANNELS}" "/dev/shm/${ID}/b" "$@" >"${OUT}/example" 2>&1 || status=$?
    ((status == expected)) || fail "example, ${variable} $*: ${status}"
    grep -q "${output}" "${OUT}/example" || [[ -z "${output}" && ! -s "${OUT}/example" ]] ||
        fail "example, ${variable} $*: output"
}

# AF_XDP cannot carry it, and the driver must say so in its log and its counters.
multicast() {
    rm -f "${OUT}"/*
    start_driver a xdp
    start_driver b xdp XDPERON_COUNTER_TYPE=9000
    local ping='aeron:udp?endpoint=224.20.30.39:20123|interface=10.98.0.0/24' side process
    local left="channel left to the kernel"
    local pong='aeron:udp?endpoint=224.20.30.41:20124|interface=10.98.0.0/24'
    [[ "$(shown a "open channels left to the kernel")" == 0 ]] || fail "multicast: channels before there are any"
    (in_space b "${BINARIES}/cpong" -c "${ping}" -C "${pong}") >"${OUT}/pong" 2>&1 &
    process=$!
    (in_space a timeout 20 "${BINARIES}/cping" -c "${ping}" -C "${pong}" -m 1000 -w 10) >"${OUT}/ping" 2>&1 ||
        fail "multicast: ping"
    at_least b 2 "open channels left to the kernel"
    for side in a b; do
        at_least "${side}" 1000 "datagrams sent by the kernel"
        at_least "${side}" 1000 "datagrams received by the kernel"
    done
    grep -q "${left}: 224.20.30.39 port 20123, multicast$" "${OUT}/driver-b" ||
        fail "multicast: driver b did not say so"
    at_least b 1 "${left}: 224.20.30.39 port 20123, multicast"
    example 1 "^port 20123, reason 2: xdperon: ${left}: 224.20.30.39 " XDPERON_COUNTER_TYPE=9000
    example 1 "^left to the kernel" XDPERON_COUNTER_TYPE=9000 224.20.30.39 20123
    example 0 "^not left" XDPERON_COUNTER_TYPE=9000 224.20.30.39 20125
    example 2 "no counters of xdperon's with type 7880" XDPERON_COUNTER_TYPE=7880
    kill -INT "${process}"
    wait "${process}" || true
    for _ in $(seq 100); do
        [[ "$(shown b "open channels left to the kernel")" != 0 ]] || break
        sleep 0.2
    done
    [[ "$(shown b "open channels left to the kernel")" == 0 ]] || fail "multicast: closed channels are counted"
    sleep 1 # the conductor frees them after the network's thread has let go
    [[ -z "$(shown b "${left}: 224.20.30.39 port 20123, multicast")" ]] || fail "multicast: a closed channel is shown"
    example 0 "" XDPERON_COUNTER_TYPE=9000
    stop_driver a
    stop_driver b
    printf '%-24s passed\n' "multicast"
}

# This host's own address is not AF_XDP's to carry either, but its channels are bound to the interface that is.
own_address() {
    rm -f "${OUT}"/*
    start_driver a xdp
    local ping='aeron:udp?endpoint=10.98.0.1:20123' pong='aeron:udp?endpoint=10.98.0.1:20124' mean
    (in_space a "${BINARIES}/cpong" -c "${ping}" -C "${pong}") >"${OUT}/pong" 2>&1 &
    local process=$!
    (in_space a timeout 20 "${BINARIES}/cping" -c "${ping}" -C "${pong}" -m 1000 -w 10) >"${OUT}/ping" 2>&1 ||
        fail "own address: ping"
    kill -INT "${process}"
    wait "${process}" || true
    stop_driver a
    mean="$(sed -n 's/^#\[Mean *= *\([0-9]*\)\..*/\1/p' "${OUT}/ping")"
    ((mean < 1000)) || fail "own address: a round trip took ${mean} us"
    printf '%-24s passed\n' "own address"
}

# A publication to several destinations has a socket bound to no address, as every one has with AERON_DRIVER_CONNECT
# off. AF_XDP carries it, so its socket must not cost a system call on every pass.
unbound() {
    ping_pong "unbound sockets" xdp xdp 200000 100 AERON_DRIVER_CONNECT=false AERON_SHAREDNETWORK_IDLE_STRATEGY=noop
    local side checks
    for side in a b; do
        checks="$(sed -n 's/^aeron: checked .* \([0-9]*\) times$/\1/p' "${OUT}/driver-${side}")"
        ((checks < 20000)) || fail "unbound sockets: driver ${side} checked them ${checks} times"
    done
}

# contents <name> <a's transport> <b's transport> <rounds> <messages> <most bytes> [variables...]
contents() {
    local name="$1" kind_a="$2" kind_b="$3"
    local test=(10.98.0.2 20130 3000 "$4" "$5" "$6")
    shift 6
    rm -f "${OUT}"/*
    start_driver a "${kind_a}" "$@"
    start_driver b "${kind_b}" "$@"
    (in_space a timeout 60 "${CONTENT}" send "${test[@]}") >"${OUT}/sender" 2>&1 &
    local sender=$!
    (in_space b timeout 60 "${CONTENT}" check "${test[@]}") >"${OUT}/checker" 2>&1 || fail "${name}: checker"
    wait "${sender}" || fail "${name}: sender"
    stop_driver a
    stop_driver b
    printf '%-24s passed: %s\n' "${name}" "$(cat "${OUT}/checker")"
}

# The bridge does the harm, as AF_XDP's sends pass a host's own queueing by. Of the packets that are held back a
# millisecond, those behind overtake them. "corrupt" changes one bit. ARP has no checksum, so the hosts are told each
# other's address: a damaged one would stop everything for a while.
mac_of() { # <a|b>
    ip netns exec "${ID}$1" cat "/sys/class/net/veth-$1/address"
}
harm_network() { # [share of packets to damage]
    local port damage="${1:-1%}"
    ip -n "${A}" neigh replace 10.98.0.2 lladdr "$(mac_of b)" dev veth-a nud permanent
    ip -n "${B}" neigh replace 10.98.0.1 lladdr "$(mac_of a)" dev veth-b nud permanent
    for port in to-a to-b; do
        ip netns exec "${NETWORK}" tc qdisc replace dev "${port}" root netem limit 100000 \
            loss 1% duplicate 1% corrupt "${damage}" delay 1ms reorder 90% || fail "netem"
    done
}
heal_network() {
    local port
    for port in to-a to-b; do
        ip netns exec "${NETWORK}" tc qdisc del dev "${port}" root
    done
    ip -n "${A}" neigh del 10.98.0.2 dev veth-a
    ip -n "${B}" neigh del 10.98.0.1 dev veth-b
}
noticed_damage() {
    grep -q '^xsk: dropped [1-9][0-9]* datagrams with a wrong checksum' "${OUT}/driver-$1" ||
        fail "driver $1 noticed no damage"
}

# A stream runs until it is told to stop, and must still be right.
churn() {
    rm -f "${OUT}"/*
    start_driver a xdp
    start_driver b xdp
    local stream=(10.98.0.2 20140 5000 1 0 200) channels=(10.98.0.2 20130 3000 200 50 3000)
    local cut_short=(10.98.0.2 20150 4000 50 400 3000) sender checker opener leaver
    (in_space a "${CONTENT}" send "${stream[@]}") >"${OUT}/sender" 2>&1 &
    sender=$!
    (in_space b "${CONTENT}" check "${stream[@]}") >"${OUT}/checker" 2>&1 &
    checker=$!
    (in_space a timeout 60 "${CONTENT}" send "${channels[@]}") >"${OUT}/opener" 2>&1 &
    opener=$!
    (in_space a timeout 60 "${CONTENT}" send "${cut_short[@]}") >"${OUT}/cut-short" 2>&1 &
    (in_space b timeout 60 "${CONTENT}" leave "${cut_short[@]}") >"${OUT}/leaver" 2>&1 &
    leaver=$!
    (in_space b timeout 60 "${CONTENT}" check "${channels[@]}") >"${OUT}/channels" 2>&1 || fail "churn: channels"
    wait "${opener}" || fail "churn: opener"
    wait "${leaver}" || fail "churn: leaver"
    kill -INT "${checker}" || fail "churn: the stream ended"
    wait "${checker}" || fail "churn: the stream"
    kill -INT "${sender}"
    wait "${sender}" || fail "churn: the stream's sender"
    stop_driver a
    stop_driver b
    carried_by_xdp a
    carried_by_xdp b
    printf '%-24s passed: %s, beside a stream that %s\n' "channels under load" "$(cat "${OUT}/channels")" \
        "$(cat "${OUT}/checker")"
}

# shown <a|b> <label>: the counter's value
shown() {
    "${BINARIES}/AeronStat" -d "/dev/shm/${ID}/$1" -w false |
        awk -v label="xdperon: $2" -F ' - ' '$2 == label { sub(/.*:/, "", $1); gsub(/[^0-9]/, "", $1); print $1 }'
}
at_least() { # <a|b> <least> <label>
    local value
    value="$(shown "$1" "$3")"
    ((${value:--1} >= $2)) || fail "counters: driver $1, $3: ${value:-not shown}"
}

counters() {
    local side
    rm -f "${OUT}"/*
    harm_network
    start_driver a xdp
    start_driver b xdp
    local test=(10.98.0.2 20130 3000 1 20000 1000)
    (in_space a timeout 40 "${CONTENT}" send "${test[@]}") >"${OUT}/sender" 2>&1 &
    (in_space b timeout 40 "${CONTENT}" check "${test[@]}") >"${OUT}/checker" 2>&1 || fail "counters: checker"
    heal_network
    sleep 1.5 # some are brought up to date each second
    for side in a b; do
        at_least "${side}" 100 "datagrams sent by AF_XDP"
        at_least "${side}" 100 "datagrams received by AF_XDP"
        at_least "${side}" 0 "times that no send buffer was free"
        at_least "${side}" 0 "datagrams dropped by the kernel before AF_XDP"
        at_least "${side}" 0 "packets dropped by the interface, of any traffic"
    done
    at_least a 1 "datagrams sent by the kernel"
    at_least b 10 "datagrams dropped, with a wrong checksum"
    [[ "$(shown b "datagrams on another queue, left to the kernel")" == 0 ]] || fail "counters: strays"
    stop_driver a
    stop_driver b

    # Here everything comes on another queue than the socket's, and still gets through.
    rm -f "${OUT}"/*
    start_driver a xdp
    start_driver b xdp XDPERON_QUEUE=1
    (in_space b "${BINARIES}/cpong" -c "${PING_CHANNEL}" -C "${PONG_CHANNEL}") >"${OUT}/pong" 2>&1 &
    local pong=$!
    (in_space a timeout 40 "${BINARIES}/cping" -c "${PING_CHANNEL}" -C "${PONG_CHANNEL}" -m 500 -w 10) \
        >"${OUT}/ping" 2>&1 || fail "another queue: ping"
    kill -INT "${pong}"
    wait "${pong}" || true
    sleep 1.5
    at_least b 500 "datagrams on another queue, left to the kernel"
    at_least b 500 "datagrams received by the kernel"
    [[ "$(shown b "datagrams received by AF_XDP")" == 0 ]] || fail "another queue: AF_XDP received"
    stop_driver a
    stop_driver b
    printf '%-24s passed\n' "counters"
}

# The lowest bit of a datagram's checksum chooses its queue, so a stream's datagrams overtake each other too.
queues() {
    local queue
    ip netns exec "${NETWORK}" ethtool -L to-b tx 2
    ip netns exec "${NETWORK}" tc qdisc add dev to-b clsact || fail "clsact"
    for queue in 0 1; do
        ip netns exec "${NETWORK}" tc filter add dev to-b egress protocol ip prio 1 u32 \
            match ip protocol 17 0xff match u16 "${queue}" 1 at 26 action skbedit queue_mapping "${queue}" ||
            fail "queues: filter"
    done
    contents "contents, two queues" xdp xdp 1 20000 5000
    carried_by_xdp b
    for queue in 0 1; do
        grep -qE "^xdp: [0-9]{3,} datagrams arrived on queue ${queue}$" "${OUT}/driver-b" ||
            fail "queues: nothing on queue ${queue}"
    done
    ip netns exec "${NETWORK}" tc qdisc del dev to-b clsact
    ip netns exec "${NETWORK}" ethtool -L to-b tx 1
}

# The interfaces are ports of a bridge on their own host, which has the address.
address_elsewhere() {
    local side space device address
    for side in "${A} veth-a 10.98.0.1" "${B} veth-b 10.98.0.2"; do
        read -r space device address <<<"${side}"
        ip -n "${space}" addr flush dev "${device}"
        ip -n "${space}" link add holder type bridge
        ip -n "${space}" link set "${device}" master holder
        ip -n "${space}" link set holder up
        ip netns exec "${space}" ethtool -K holder tx off >/dev/null
        ip -n "${space}" addr add "${address}/24" dev holder
    done
    ping_pong "ping, address elsewhere" xdp xdp 5000 100 XDPERON_ADDRESS_INTERFACE=holder
    for side in "${A} veth-a 10.98.0.1" "${B} veth-b 10.98.0.2"; do
        read -r space device address <<<"${side}"
        ip -n "${space}" link del holder
        ip -n "${space}" addr add "${address}/24" dev "${device}"
    done
}

# round_trips <name> <bytes>: between the drivers that run, whatever carries it
round_trips() {
    (in_space b "${BINARIES}/cpong" -c "${PING_CHANNEL}" -C "${PONG_CHANNEL}") >"${OUT}/pong" 2>&1 &
    local pong=$!
    (in_space a timeout 20 "${BINARIES}/cping" -c "${PING_CHANNEL}" -C "${PONG_CHANNEL}" -m 2000 -w 10 -L "$2") \
        >"${OUT}/ping" 2>&1 || fail "$1: ping"
    kill -INT "${pong}"
    wait "${pong}" || true
    sleep 2 # until the ping's publication is gone: the next cpong would answer to it alone
}

# The way from a to b's second address is through a router, whose next link takes 1,400 bytes. What b sends from that
# address goes back the same way, so a learns the router's MAC address for it.
smaller_mtu() {
    local PING_CHANNEL='aeron:udp?endpoint=10.96.0.2:20123'
    rm -f "${OUT}"/*
    ip link add veth-far netns "${B}" mtu 1400 type veth peer name to-far netns "${NETWORK}" mtu 1400
    ip -n "${B}" addr add 10.96.0.2/24 dev veth-far
    ip -n "${NETWORK}" addr add 10.96.0.1/24 dev to-far
    ip -n "${NETWORK}" addr add 10.98.0.254/24 dev bridge
    ip -n "${B}" link set veth-far up
    ip -n "${NETWORK}" link set to-far up
    ip netns exec "${B}" ethtool -K veth-far tx off >/dev/null
    ip netns exec "${NETWORK}" ethtool -K to-far tx off >/dev/null
    ip netns exec "${NETWORK}" ethtool -K bridge tx off >/dev/null
    ip netns exec "${NETWORK}" sysctl -qw net.ipv4.ip_forward=1
    ip -n "${A}" route add 10.96.0.0/24 via 10.98.0.254
    ip -n "${B}" route add default via 10.96.0.1 table 96
    ip -n "${B}" rule add from 10.96.0.2 lookup 96
    start_driver a xdp
    start_driver b udp
    round_trips "smaller MTU, short" 100
    at_least a 2000 "datagrams sent by AF_XDP"
    round_trips "smaller MTU, long" 1376
    at_least a 2000 "datagrams sent by the kernel"
    stop_driver a
    stop_driver b
    ip -n "${B}" rule del from 10.96.0.2 lookup 96
    ip -n "${B}" link del veth-far
    ip -n "${A}" route del 10.96.0.0/24
    ip -n "${NETWORK}" addr del 10.98.0.254/24 dev bridge
    printf '%-24s passed\n' "smaller MTU on the way"
}

# Generic XDP takes an interface with any MTU, but a datagram may be too long for AF_XDP's frames.
long_datagrams() {
    local bytes
    rm -f "${OUT}"/*
    set_mtu 9000
    start_driver a udp AERON_MTU_LENGTH=8192
    start_driver b xdp AERON_MTU_LENGTH=8192 XDPERON_GENERIC_XDP=1
    # The longest that fits, the next, and a much longer one: 32 bytes are added, the sum is rounded up to a multiple of
    # 32, and the headers are 42.
    for bytes in 3744 3745 6000; do
        round_trips "long datagrams, ${bytes}" "${bytes}"
    done
    at_least b 2000 "datagrams received by AF_XDP"
    at_least b 4000 "datagrams received by the kernel"
    stop_driver a
    stop_driver b
    grep -q '^xsk: rx dropped 0,' "${OUT}/driver-b" || fail "long datagrams: dropped"
    set_mtu 1500
    printf '%-24s passed\n' "long datagrams"
}
set_mtu() {
    ip -n "${A}" link set veth-a mtu "$1"
    ip -n "${B}" link set veth-b mtu "$1"
    ip -n "${NETWORK}" link set to-a mtu "$1"
    ip -n "${NETWORK}" link set to-b mtu "$1"
    ip -n "${NETWORK}" link set bridge mtu "$1"
}

# count_marked <port at the bridge> <UDP port> <type of service>: counts what leaves there for the UDP port, with that
# type of service and with others
count_marked() {
    local match=(u32 match ip protocol 17 0xff match ip dport "$2" 0xffff)
    ip netns exec "${NETWORK}" tc qdisc add dev "$1" clsact || fail "clsact"
    ip netns exec "${NETWORK}" tc filter add dev "$1" egress protocol ip prio 1 "${match[@]}" \
        match ip dsfield "$3" 0xff action ok || fail "service: filter"
    ip netns exec "${NETWORK}" tc filter add dev "$1" egress protocol ip prio 2 "${match[@]}" action ok ||
        fail "service: filter"
}
all_marked() { # <port at the bridge>
    local with without
    with="$(ip netns exec "${NETWORK}" tc -s filter show dev "$1" egress prio 1 |
        sed -n 's/.* bytes \([0-9]*\) pkt.*/\1/p')"
    without="$(ip netns exec "${NETWORK}" tc -s filter show dev "$1" egress prio 2 |
        sed -n 's/.* bytes \([0-9]*\) pkt.*/\1/p')"
    ((${with:-0} >= 2000 && ${without:--1} == 0)) || fail "service: $1 passed ${with} marked and ${without} not"
    ip netns exec "${NETWORK}" tc qdisc del dev "$1" clsact
}
service() {
    local PING_CHANNEL="${PING_CHANNEL}|so-tos=184"
    count_marked to-b 20123 184
    count_marked to-a 20124 72
    ping_pong "type of service" xdp xdp 2000 100 AERON_SOCKET_TOS=72
    all_marked to-b
    all_marked to-a
}

STATE="AF_XDP is lost 0, down 1, copying 2, zero-copy 3"
# has_state <value>: driver b's, within the second or so that it takes to notice
has_state() {
    local value
    for _ in $(seq 40); do
        value="$(shown b "${STATE}")"
        [[ "${value}" != "$1" ]] || return 0
        sleep 0.1
    done
    fail "health: state ${value:-not shown}, not $1"
}
DOWN="the interface of AF_XDP is down"
LOST="AF_XDP is lost, as" # the counter's label, in the same file, begins like it
logged() { # <message>
    grep -qa "xdperon: $1" "/dev/shm/${ID}/b/cnc.dat"
}
health() {
    rm -f "${OUT}"/*
    start_driver a xdp
    start_driver b xdp
    has_state 2 # a virtual link has no zero-copy
    ! logged "${DOWN}" && ! logged "${LOST}" || fail "health: an error before there is any"
    ip -n "${B}" link set veth-b down
    has_state 1
    logged "${DOWN}" || fail "health: down, and not logged"
    ip -n "${B}" link set veth-b up
    has_state 2
    round_trips "health, up again" 100
    at_least b 1000 "datagrams received by AF_XDP"
    ! logged "${LOST}" || fail "health: lost too early"

    # Another of the same name, as when a cloud's host takes its network card away and gives it back.
    ip -n "${B}" link del veth-b
    has_state 0
    logged "${LOST}" || fail "health: lost, and not logged"
    new_interface
    ip -n "${B}" link set veth-b up
    has_state 2
    sleep 2 # until a has forgotten the old one's MAC address
    round_trips "health, replaced" 100
    at_least b 3000 "datagrams received by AF_XDP"
    stop_driver a
    stop_driver b
    grep -q "^xsk: opened again: veth-b queue 0 to 1, native XDP, copy mode" "${OUT}/driver-b" ||
        fail "health: the driver did not say that it opened AF_XDP again"
    recovery
    printf '%-24s passed\n' "health"
}

# b's interface, as another one of the same name, which is still down
new_interface() {
    ip link add veth-b netns "${B}" numrxqueues 2 numtxqueues 2 type veth peer name to-b netns "${NETWORK}" \
        numrxqueues 1 numtxqueues 2
    ip netns exec "${NETWORK}" ethtool -L to-b tx 1
    ip -n "${B}" addr add 10.98.0.2/24 dev veth-b
    ip -n "${NETWORK}" link set to-b master bridge up
    ip netns exec "${B}" ethtool -K veth-b tx off >/dev/null
    ip -n "${A}" neigh flush dev veth-a
}

# A stream goes on while the interface is replaced, over and over, and every byte must be right.
recovery() {
    rm -f "${OUT}"/*
    start_driver a xdp
    start_driver b xdp
    local stream=(10.98.0.2 20140 5000 1 0 1000) sender checker before
    (in_space a "${CONTENT}" send "${stream[@]}") >"${OUT}/sender" 2>&1 &
    sender=$!
    (in_space b "${CONTENT}" check "${stream[@]}") >"${OUT}/checker" 2>&1 &
    checker=$!
    sleep 1
    for _ in 1 2 3; do
        at_least b 100 "datagrams received by AF_XDP"
        ip -n "${B}" link del veth-b
        has_state 0
        new_interface
        ip -n "${B}" link set veth-b up
        has_state 2
        before="$(shown b "datagrams received by AF_XDP")"
        sleep 1
        at_least b $((before + 100)) "datagrams received by AF_XDP"
    done

    # One that AF_XDP cannot open at first, and a channel that is opened meanwhile.
    ip -n "${B}" link del veth-b
    has_state 0
    new_interface
    ip -n "${B}" link set veth-b mtu 9000
    ip -n "${NETWORK}" link set to-b mtu 9000
    ip -n "${B}" link set veth-b up
    (in_space b "${BINARIES}/cpong" -c "${PING_CHANNEL}" -C "${PONG_CHANNEL}") >"${OUT}/pong" 2>&1 &
    local pong=$!
    sleep 2
    has_state 0
    logged "cannot open AF_XDP again: .*its MTU is 9000" || fail "recovery: no reason logged"
    ip -n "${NETWORK}" link set to-b mtu 1500
    ip -n "${B}" link set veth-b mtu 1500
    sleep 4 # the pause may have grown to that
    has_state 2
    (in_space a timeout 20 "${BINARIES}/cping" -c "${PING_CHANNEL}" -C "${PONG_CHANNEL}" -m 2000 -w 10) \
        >"${OUT}/ping" 2>&1 || fail "recovery: ping"
    kill -INT "${pong}"
    wait "${pong}" || true
    kill -INT "${checker}" || fail "recovery: the stream ended"
    wait "${checker}" || fail "recovery: the stream"
    kill -INT "${sender}"
    wait "${sender}" || fail "recovery: the stream's sender"

    # Stopped while AF_XDP is lost
    ip -n "${B}" link del veth-b
    has_state 0
    stop_driver a
    kill -INT "${DRIVER[b]}"
    for _ in $(seq 50); do
        kill -0 "${DRIVER[b]}" 2>/dev/null || break
        sleep 0.1
    done
    ! kill -0 "${DRIVER[b]}" 2>/dev/null || fail "recovery: the driver does not stop"
    wait "${DRIVER[b]}" || (($? == 2)) || fail "recovery: the driver's exit"
    new_interface
    ip -n "${B}" link set veth-b up
}

# refused <name> <message> <variables...>
# b's interface becomes a port of a bond, beside another, and is an ordinary one again afterwards.
bond() {
    rm -f "${OUT}"/*
    if ! ip -n "${B}" link add bond0 type bond mode active-backup miimon 20 2>/dev/null; then
        echo "bond                     skipped, as this kernel has none"
        return
    fi
    ip link add veth-c netns "${B}" type veth peer name to-c netns "${NETWORK}"
    ip netns exec "${B}" ethtool -K veth-c tx off >/dev/null
    ip -n "${B}" link set veth-b down
    ip -n "${B}" addr flush dev veth-b
    ip -n "${B}" link set veth-b master bond0
    ip -n "${B}" link set veth-c master bond0
    ip -n "${NETWORK}" link set to-c master bridge up
    ip -n "${B}" addr add 10.98.0.2/24 dev bond0
    ip -n "${B}" link set bond0 up
    ip netns exec "${B}" ethtool -K bond0 tx off >/dev/null
    ip -n "${A}" neigh flush dev veth-a
    sleep 1

    local stream=(10.98.0.2 20150 5000 1 0 1000) sender checker port other before by_kernel
    start_driver a xdp
    start_driver b xdp XDPERON_INTERFACE=bond0
    local opened=0
    for _ in $(seq 50); do
        opened="$(grep -cE "^xsk: veth-[bc] queue .*, native XDP" "${OUT}/driver-b" || true)"
        ((opened < 2)) || break
        sleep 0.1
    done
    ((opened == 2)) || fail "bond: not open on both ports"
    (in_space a "${CONTENT}" send "${stream[@]}") >"${OUT}/sender" 2>&1 &
    sender=$!
    (in_space b "${CONTENT}" check "${stream[@]}") >"${OUT}/checker" 2>&1 &
    checker=$!
    sleep 2
    at_least b 1000 "datagrams received by AF_XDP"
    for _ in 1 2 3 4; do
        port="$(active_port)"
        other=veth-b
        [[ "${port}" == veth-c ]] || other=veth-c
        before="$(shown b "datagrams received by AF_XDP")"
        by_kernel="$(shown b "datagrams received by the kernel")"
        ip -n "${NETWORK}" link set "to-${port#veth-}" down
        sleep 1.5
        [[ "$(active_port)" == "${other}" ]] || fail "bond: it did not change from ${port}"
        logged "the bond bond0 uses ${other} now" || fail "bond: changed to ${other}, and not logged"
        has_state 2
        at_least b $((before + 1000)) "datagrams received by AF_XDP"
        (($(shown b "datagrams received by the kernel") - by_kernel < 100)) || fail "bond: the kernel took over"
        ip -n "${NETWORK}" link set "to-${port#veth-}" up
        sleep 0.5
    done

    # Without either
    ip -n "${NETWORK}" link set to-b down
    ip -n "${NETWORK}" link set to-c down
    has_state 1
    ip -n "${NETWORK}" link set to-c up
    has_state 2
    ip -n "${NETWORK}" link set to-b up

    # The card of the port not in use is replaced. AF_XDP is on the new one before the bond comes to use it.
    sleep 0.5
    port="$(active_port)"
    [[ "${port}" == veth-c ]] || fail "bond: it uses ${port}"
    ip -n "${B}" link del veth-b
    sleep 1.5
    logged "AF_XDP is lost on a port that the bond does not use now" || fail "bond: lost, and not logged"
    has_state 2
    new_interface
    ip -n "${B}" addr flush dev veth-b
    ip -n "${B}" link set veth-b master bond0
    for _ in $(seq 50); do
        ! ip -n "${B}" link show veth-b | grep -q prog/xdp || break
        sleep 0.1
    done
    ip -n "${B}" link show veth-b | grep -q prog/xdp || fail "bond: AF_XDP is not on the new card"
    sleep 1
    before="$(shown b "datagrams received by AF_XDP")"
    ip -n "${NETWORK}" link set to-c down
    sleep 1.5
    has_state 2
    at_least b $((before + 1000)) "datagrams received by AF_XDP"
    kill -INT "${checker}" || fail "bond: the stream ended"
    wait "${checker}" || fail "bond: the stream"
    kill -INT "${sender}"
    wait "${sender}" || fail "bond: the stream's sender"
    stop_driver a
    stop_driver b

    ip -n "${B}" link del bond0
    ip -n "${B}" link add bond0 type bond mode balance-rr
    (in_space b timeout 5 env AERON_THREADING_MODE=SHARED_NETWORK "AERON_DRIVER_DYNAMIC_LIBRARIES=${LIBRARY}" \
        ${DRIVER_ENV:-} AERON_UDP_CHANNEL_TRANSPORT_BINDINGS_MEDIA=xdperon_transport XDPERON_INTERFACE=bond0 \
        XDPERON_ADDRESS_INTERFACE=lo "${BINARIES}/aeronmd") >"${OUT}/refused" 2>&1 || true
    grep -q "its mode is not active-backup" "${OUT}/refused" || fail "bond: another mode is not refused"
    ip -n "${B}" link del bond0
    ip -n "${B}" link del veth-c
    ip -n "${B}" addr add 10.98.0.2/24 dev veth-b
    ip -n "${B}" link set veth-b up
    ip -n "${A}" neigh flush dev veth-a
    printf '%-24s passed: %s\n' "bond" "$(tail -n 1 "${OUT}/checker")"
}

# start_capture <name> <a|b> <file> [options...]: its messages go to ${OUT}/<name>.
start_capture() {
    local name="$1" side="$2" file="$3"
    shift 3
    (in_space "${side}" "${CAPTURE}" --write "${file}" "$@") >"${OUT}/${name}" 2>&1 &
    CAPTURING=$!
    for _ in $(seq 100); do
        ! grep -q "^capturing$" "${OUT}/${name}" || return 0
        kill -0 "${CAPTURING}" 2>/dev/null || fail "capture: ${name} ended"
        sleep 0.05
    done
    fail "capture: ${name} did not start"
}

end_capture() { # <name> <process> <what it says>
    wait "$2" || fail "capture: $1's exit: $?"
    grep -qE "^$3: [1-9][0-9]* frames written, 0 left out$" "${OUT}/$1" || fail "capture: $1 said something else"
}

refuses_capture() { # <message> <options...>
    local message="$1"
    shift
    if (in_space a timeout 10 "${CAPTURE}" "$@") >"${OUT}/refused" 2>&1; then
        fail "capture: not refused: ${message}"
    fi
    grep -q "${message}" "${OUT}/refused" || fail "capture: refused, but not as ${message}"
}

# The frames from an address, one on a line, without the times.
frames_from() { # <file> <address>
    tcpdump -nn -t -xx -r "$1" src host "$2" 2>/dev/null |
        awk '/^\t0x/ { sub(/^[^:]*:/, ""); gsub(/ /, ""); line = line $0; next }
             { if (line) print line; line = "" }
             END { if (line) print line }'
}

capture() {
    local files="${OUT}/files" a b checker sender sent received missing
    local test=(10.98.0.2 20170 3000 1 20000 5000)
    rm -rf "${OUT:?}"/*
    mkdir "${files}"
    start_driver a xdp
    start_driver b xdp
    start_capture capture-a a "${files}/a"
    a="${CAPTURING}"
    start_capture capture-b b "${files}/b"
    b="${CAPTURING}"
    refuses_capture "another xdperon-capture" --write "${files}/c"
    (in_space a timeout 60 "${CONTENT}" send "${test[@]}") >"${OUT}/sender" 2>&1 &
    sender=$!
    (in_space b timeout 60 "${CONTENT}" check "${test[@]}") >"${OUT}/checker" 2>&1 || fail "capture: checker"
    wait "${sender}" || fail "capture: sender"
    sleep 1.5 # the counts are shown every second
    sent="$(shown a "datagrams sent by AF_XDP")"
    received="$(shown a "datagrams received by AF_XDP")"
    kill -INT "${a}" "${b}"
    end_capture capture-a "${a}" stopped
    end_capture capture-b "${b}" stopped

    # As many as the driver counts, and what the one sent is what the other received, to the byte.
    frames_from "${files}/a" 10.98.0.1 >"${files}/sent"
    frames_from "${files}/a" 10.98.0.2 >"${files}/received"
    ((sent > 100 && $(wc -l <"${files}/sent") == sent)) || fail "capture: not the ${sent} sent"
    (($(wc -l <"${files}/received") == received)) || fail "capture: not the ${received} received"
    missing="$(comm -23 <(sort "${files}/sent") <(frames_from "${files}/b" 10.98.0.1 | sort) | wc -l)"
    ((missing < 10)) || fail "capture: ${missing} frames sent are not among those received" # the kernel takes the first
    ! tcpdump -nn -vv -r "${files}/a" 2>/dev/null | grep -qi "bad udp cksum\|bad cksum" || fail "capture: checksums"
    rm "${files}"/*

    # Beside a stream: one that is killed, the next, one with a small limit, and one that the driver ends before
    local stream=(10.98.0.2 20171 5000 1 0 1000)
    (in_space a "${CONTENT}" send "${stream[@]}") >"${OUT}/sender" 2>&1 &
    sender=$!
    (in_space b "${CONTENT}" check "${stream[@]}") >"${OUT}/checker" 2>&1 &
    checker=$!
    sleep 1
    start_capture killed a "${files}/killed"
    sleep 0.5
    kill -9 "${CAPTURING}"
    wait "${CAPTURING}" 2>/dev/null || true
    start_capture next a "${files}/next" --seconds 1
    end_capture next "${CAPTURING}" stopped
    refuses_capture "File exists" --write "${files}/next"
    start_capture limited a "${files}/limited" --max-size 1
    end_capture limited "${CAPTURING}" "the file is as long as --max-size lets it be"
    (($(stat -c %s "${files}/limited") <= 1 << 20)) || fail "capture: longer than --max-size"
    # Held up for longer than the driver believes in it
    start_capture held a "${files}/held"
    kill -STOP "${CAPTURING}"
    sleep 4
    kill -CONT "${CAPTURING}"
    sleep 0.5
    kill -INT "${CAPTURING}"
    local status=0
    wait "${CAPTURING}" || status=$?
    ((status == 2)) || fail "capture: held up, and the exit was ${status}"
    grep -q "held up for seconds" "${OUT}/held" || fail "capture: held up, and not said"
    (in_space a "${CAPTURE}" --write - --seconds 1 2>/dev/null) | tcpdump -nn -r - 2>/dev/null >"${files}/text"
    for file in next limited; do
        tcpdump -nn -r "${files}/${file}" >"${files}/text-${file}" 2>"${OUT}/tcpdump" || fail "capture: ${file}"
    done
    for file in text text-next text-limited; do
        (($(wc -l <"${files}/${file}") > 100)) || fail "capture: too little in ${file}"
    done
    kill -INT "${checker}" || fail "capture: the stream ended"
    wait "${checker}" || fail "capture: the stream"
    kill -INT "${sender}"
    wait "${sender}" || fail "capture: the stream's sender"
    start_capture last b "${files}/last"
    b="${CAPTURING}"
    stop_driver a
    stop_driver b
    wait "${b}" || fail "capture: the exit after the driver's"
    grep -q "^the driver ended: " "${OUT}/last" || fail "capture: the driver's end"
    refuses_capture "no driver with AF_XDP" --write "${files}/none"
    rm -r "${files}"
    printf '%-24s passed: %s frames compared; %s\n' "capture" "${sent}" "$(tail -n 1 "${OUT}/checker")"
}

# A virtual link otherwise hands the tags over beside the packets, which a network does not.
keep_tags() { # <namespace> <interface>
    ip netns exec "$1" ethtool -K "$2" txvlan off rxvlan off >/dev/null
}

add_vlan() { # <namespace> <interface> <address>
    ip -n "$1" link add link "$2" name tagged type vlan id 100
    ip -n "$1" link set tagged up
    ip netns exec "$1" ethtool -K tagged tx off >/dev/null
    ip -n "$1" addr add "$3/24" dev tagged
}

vlan() {
    local elsewhere=XDPERON_ADDRESS_INTERFACE=tagged
    keep_tags "${A}" veth-a
    keep_tags "${B}" veth-b
    keep_tags "${NETWORK}" to-a
    keep_tags "${NETWORK}" to-b
    ip -n "${A}" addr flush dev veth-a
    ip -n "${B}" addr flush dev veth-b
    add_vlan "${A}" veth-a 10.98.0.1
    add_vlan "${B}" veth-b 10.98.0.2
    contents "VLAN, xdp" xdp xdp 1 20000 5000 "${elsewhere}"
    carried_by_xdp a
    grep -q "^xsk: veth-a queue 0, native XDP, copy mode, VLAN 100$" "${OUT}/driver-a" || fail "vlan: not shown"
    contents "VLAN, xdp to udp" xdp udp 1 20000 5000 "${elsewhere}"
    contents "VLAN, udp to xdp" udp xdp 1 20000 5000 "${elsewhere}"
    # The largest datagrams that AF_XDP carries, and the smallest that the kernel must split.
    contents "VLAN, MTU 1472" xdp xdp 1 20000 5000 "${elsewhere}" AERON_MTU_LENGTH=1472
    carried_by_xdp a
    contents "VLAN, MTU 1504" xdp xdp 1 20000 5000 "${elsewhere}" AERON_MTU_LENGTH=1504

    ip -n "${B}" link del tagged
    if ip -n "${B}" link add bond0 type bond mode active-backup miimon 20 2>/dev/null; then
        vlan_on_bond "${elsewhere}"
        ip -n "${B}" link del bond0
        ip -n "${B}" link del veth-c
    fi
    ip -n "${A}" link del tagged
    ip -n "${A}" addr add 10.98.0.1/24 dev veth-a
    ip -n "${B}" addr add 10.98.0.2/24 dev veth-b
    ip -n "${B}" link set veth-b up
}

vlan_on_bond() {
    local sender checker port other before
    local stream=(10.98.0.2 20160 5000 1 0 1000)
    rm -f "${OUT}"/*
    ip link add veth-c netns "${B}" type veth peer name to-c netns "${NETWORK}"
    ip netns exec "${B}" ethtool -K veth-c tx off >/dev/null
    keep_tags "${B}" veth-c
    keep_tags "${NETWORK}" to-c
    ip -n "${B}" link set veth-b down
    ip -n "${B}" link set veth-b master bond0
    ip -n "${B}" link set veth-c master bond0
    ip -n "${NETWORK}" link set to-c master bridge up
    ip -n "${B}" link set bond0 up
    add_vlan "${B}" bond0 10.98.0.2
    ip -n "${A}" neigh flush dev tagged
    sleep 1
    start_driver a xdp "$1"
    start_driver b xdp "$1" XDPERON_INTERFACE=bond0
    start_capture capture b "${OUT}/frames"
    (in_space a "${CONTENT}" send "${stream[@]}") >"${OUT}/sender" 2>&1 &
    sender=$!
    (in_space b "${CONTENT}" check "${stream[@]}") >"${OUT}/checker" 2>&1 &
    checker=$!
    sleep 2
    for _ in 1 2; do
        at_least b 1000 "datagrams received by AF_XDP"
        port="$(active_port)"
        other=veth-b
        [[ "${port}" == veth-c ]] || other=veth-c
        before="$(shown b "datagrams received by AF_XDP")"
        ip -n "${NETWORK}" link set "to-${port#veth-}" down
        sleep 1.5
        [[ "$(active_port)" == "${other}" ]] || fail "vlan: the bond did not change from ${port}"
        has_state 2
        at_least b $((before + 1000)) "datagrams received by AF_XDP"
        ip -n "${NETWORK}" link set "to-${port#veth-}" up
        sleep 0.5
    done
    kill -INT "${checker}" || fail "vlan: the stream ended"
    wait "${checker}" || fail "vlan: the stream"
    kill -INT "${sender}"
    wait "${sender}" || fail "vlan: the stream's sender"
    kill -INT "${CAPTURING}" 2>/dev/null || true # a fast stream fills its file before
    wait "${CAPTURING}" || fail "vlan: the capture's exit: $?"
    tcpdump -nn -e -r "${OUT}/frames" 2>/dev/null >"${OUT}/shown"
    rm "${OUT}/frames"
    for address in 10.98.0.1 10.98.0.2; do
        (($(grep -c "vlan 100, .* ${address}[.][0-9]* >" "${OUT}/shown") > 100)) ||
            fail "vlan: captured too little from ${address}"
    done
    ! grep -qv "vlan 100, " "${OUT}/shown" || fail "vlan: captured without a tag"
    stop_driver a
    stop_driver b
    printf '%-24s passed: %s\n' "VLAN, bond" "$(tail -n 1 "${OUT}/checker")"
}

active_port() {
    ip netns exec "${B}" cat /sys/class/net/bond0/bonding/active_slave
}

refused() {
    local name="$1" message="$2"
    shift 2
    # shellcheck disable=SC2086 # DRIVER_ENV is a list
    if (in_space a timeout 5 env ${DRIVER_ENV:-} AERON_THREADING_MODE=SHARED_NETWORK \
        "AERON_DRIVER_DYNAMIC_LIBRARIES=${LIBRARY}" \
        AERON_UDP_CHANNEL_TRANSPORT_BINDINGS_MEDIA=xdperon_transport "$@" "${BINARIES}/aeronmd") \
        >"${OUT}/refused" 2>&1 || ! grep -q "${message}" "${OUT}/refused"; then
        fail "refusal: ${name}"
    fi
    printf '%-24s refused\n' "${name}"
}

run() {
    case "$1" in
    ping)
        ping_pong "ping, udp" udp udp 5000 100
        ping_pong "ping, xdp" xdp xdp 5000 100
        ping_pong "ping, xdp to udp" xdp udp 5000 100
        ping_pong "ping, udp to xdp" udp xdp 5000 100
        ping_pong "ping, 20,000 bytes" xdp xdp 5000 20000
        ping_pong "ping, generic xdp" xdp xdp 5000 100 XDPERON_GENERIC_XDP=1
        address_elsewhere
        ;;
    stream)
        # The default window, 128 KB, would set the rate for both. This one
        # fits the largest buffer a stock kernel gives.
        local settings=(AERON_SOCKET_SO_RCVBUF=212992 AERON_RCV_INITIAL_WINDOW_LENGTH=212992
            AERON_SHAREDNETWORK_IDLE_STRATEGY=noop)
        local kind
        for kind in udp xdp; do
            stream "stream, ${kind}, 100 bytes" "${kind}" 5000000 100 "${settings[@]}"
            stream "stream, ${kind}, 1344 bytes" "${kind}" 500000 1344 "${settings[@]}"
        done
        ;;
    others)
        restart
        loopback
        multicast
        own_address
        refused "dedicated threads" "one thread" XDPERON_INTERFACE=veth-a AERON_THREADING_MODE=DEDICATED
        refused "no interface" "XDPERON_INTERFACE must" X=1
        refused "unknown interface" "nosuch0" XDPERON_INTERFACE=nosuch0
        ip -n "${A}" link add link veth-a name tagged type vlan id 100
        ip -n "${A}" addr add 10.97.0.1/24 dev tagged
        refused "VLAN, tags taken off" "ethtool -K veth-a rxvlan off" XDPERON_INTERFACE=veth-a \
            XDPERON_ADDRESS_INTERFACE=tagged
        ip -n "${A}" link add link tagged name inner type vlan id 7
        ip -n "${A}" addr add 10.96.0.1/24 dev inner
        refused "VLAN in a VLAN" "VLAN within a VLAN" XDPERON_INTERFACE=veth-a XDPERON_ADDRESS_INTERFACE=inner
        ip -n "${A}" link del tagged
        refused "bad queue" "XDPERON_QUEUE must" XDPERON_INTERFACE=veth-a XDPERON_QUEUE=x
        refused "bad report" "XDPERON_REPORT must" XDPERON_INTERFACE=veth-a XDPERON_REPORT=yes
        refused "Aeron's counter type" "at least 1000" XDPERON_INTERFACE=veth-a XDPERON_COUNTER_TYPE=999
        [[ -z "${MISMATCHED:-}" ]] ||
            refused "another release" "built for Aeron 0.0.0" XDPERON_INTERFACE=veth-a \
                "AERON_DRIVER_DYNAMIC_LIBRARIES=$(realpath "${MISMATCHED}")"
        ;;
    contents)
        harm_network
        contents "contents, udp" udp udp 1 20000 5000
        contents "contents, xdp" xdp xdp 1 20000 5000
        noticed_damage a
        noticed_damage b
        contents "contents, xdp to udp" xdp udp 1 20000 5000
        contents "contents, udp to xdp" udp xdp 1 20000 5000
        # The largest datagrams that AF_XDP carries, 1,472 bytes, and the smallest that the kernel must split.
        contents "contents, MTU 1472" xdp xdp 1 20000 5000 AERON_MTU_LENGTH=1472
        carried_by_xdp a
        # Those without damage: of two flipped bits, one in each packet, UDP's checksum misses 1 pair in 32.
        harm_network 0%
        contents "contents, MTU 1504" xdp xdp 1 20000 5000 AERON_MTU_LENGTH=1504
        harm_network
        contents "contents, many channels" xdp xdp 40 50 5000
        heal_network
        ;;
    churn) churn ;;
    counters) counters ;;
    queues) queues ;;
    paths)
        smaller_mtu
        long_datagrams
        ;;
    health) health ;;
    bond) bond ;;
    vlan) vlan ;;
    capture) capture ;;
    service) service ;;
    unbound) unbound ;;
    *) fail "no test named $1" ;;
    esac
}

(($#)) || set -- ping stream others contents churn counters queues paths health bond vlan capture service unbound
for name in "$@"; do
    run "${name}"
done
echo "Aeron tests passed"
