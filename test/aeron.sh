#!/usr/bin/env bash
# Runs Aeron's own samples between two unchanged media drivers, in network namespaces joined by a veth pair: over
# AF_XDP, over UDP, and mixed. It checks that messages get through, that AF_XDP carried them, and that nothing is left
# behind; veth's speed says nothing about a real network's. Needs root. DRIVER_ENV="NAME=value ..." reaches the drivers.
set -euo pipefail

BINARIES="${1:?usage: aeron.sh <aeron binaries> <libxdperon_aeron.so> [test...]}"
LIBRARY="$(realpath "${2:?no library given}")"
shift 2
ID="xa$$"
A="${ID}a"
B="${ID}b"
OUT="$(mktemp -d)"
declare -A DRIVER=()

cleanup() {
    local pid
    for pid in $(jobs -p); do
        kill -9 "${pid}" 2>/dev/null || true
    done
    ip netns del "${A}" 2>/dev/null || true
    ip netns del "${B}" 2>/dev/null || true
    rm -rf "${OUT}" "/dev/shm/${ID}"
}
trap cleanup EXIT

ip netns add "${A}"
ip netns add "${B}"
ip link add veth-a netns "${A}" type veth peer name veth-b netns "${B}"
ip -n "${A}" addr add 10.98.0.1/24 dev veth-a
ip -n "${B}" addr add 10.98.0.2/24 dev veth-b
for side in "${A} veth-a" "${B} veth-b"; do
    read -r space device <<<"${side}"
    ip -n "${space}" link set lo up
    ip -n "${space}" link set "${device}" up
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
        AERON_DIR_DELETE_ON_SHUTDOWN=true AERON_TERM_BUFFER_SPARSE_FILE=true ${DRIVER_ENV:-} "$@")
    if [[ "${kind}" == xdp ]]; then
        settings+=("AERON_DRIVER_DYNAMIC_LIBRARIES=${LIBRARY}"
            AERON_UDP_CHANNEL_TRANSPORT_BINDINGS_MEDIA=xdperon_transport
            "XDPERON_INTERFACE=veth-${side}" XDPERON_REPORT=1)
    fi
    (in_space "${side}" "${settings[@]}" "${BINARIES}/aeronmd") >"${OUT}/driver-${side}" 2>&1 &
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
    printf '%-24s passed\n' "loopback"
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

# refused <name> <message> <variables...>
refused() {
    local name="$1" message="$2"
    shift 2
    if (in_space a timeout 5 env AERON_THREADING_MODE=SHARED_NETWORK "AERON_DRIVER_DYNAMIC_LIBRARIES=${LIBRARY}" \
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
        own_address
        unbound
        refused "dedicated threads" "one thread" XDPERON_INTERFACE=veth-a AERON_THREADING_MODE=DEDICATED
        refused "no interface" "XDPERON_INTERFACE must" X=1
        refused "unknown interface" "nosuch0" XDPERON_INTERFACE=nosuch0
        refused "bad queue" "XDPERON_QUEUE must" XDPERON_INTERFACE=veth-a XDPERON_QUEUE=x
        ;;
    *) fail "no test named $1" ;;
    esac
}

(($#)) || set -- ping stream others
for name in "$@"; do
    run "${name}"
done
echo "Aeron tests passed"
