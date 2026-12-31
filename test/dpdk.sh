#!/usr/bin/env bash
# Runs xdperon-ping over DPDK between two network namespaces joined by a veth pair. DPDK drives a veth through its
# af_packet driver, without hugepages: this shows that datagrams get through, and nothing of a real card or its speed.
# Needs root: `make check-dpdk` runs it in a container.
set -euo pipefail

PING="$(realpath "${1:?usage: dpdk.sh <xdperon-ping-dpdk>}")"
OUT="$(mktemp -d)"
A="xdperon-da$$"
B="xdperon-db$$"
PONG=

cleanup() {
    [[ -z "${PONG}" ]] || kill "${PONG}" 2>/dev/null || true
    ip netns del "${A}" 2>/dev/null || true
    ip netns del "${B}" 2>/dev/null || true
    rm -f "${OUT:?}/ping" "${OUT:?}/pong"
    rmdir "${OUT:?}"
}
trap cleanup EXIT

fail() {
    echo "FAILED: $1"
    tail -n 50 "${OUT}/pong" "${OUT}/ping"
    exit 1
}

ip netns add "${A}"
ip netns add "${B}"
ip link add veth-a netns "${A}" type veth peer name veth-b netns "${B}"
for side in "${A} veth-a" "${B} veth-b"; do
    read -r space device <<<"${side}"
    ip -n "${space}" link set "${device}" up
    # The kernel leaves checksums to a network card, which a veth pair does not have.
    ip netns exec "${space}" ethtool -K "${device}" tx off >/dev/null
done
MAC_A="$(ip -n "${A}" -br link show veth-a | awk '{print $3}')"
MAC_B="$(ip -n "${B}" -br link show veth-b | awk '{print $3}')"

# side <a|b> <udp|xdp|dpdk>: sets OPTIONS, and gives the kernel the side's address only when the kernel is to use it.
side() {
    local space="${A}" ip=10.99.0.1 peer=10.99.0.2 mac="${MAC_B}"
    if [[ "$1" == b ]]; then
        space="${B}" ip=10.99.0.2 peer=10.99.0.1 mac="${MAC_A}"
    fi
    ip -n "${space}" addr flush dev "veth-$1"
    if [[ "$2" == dpdk ]]; then
        OPTIONS=(--transport dpdk --device "net_af_packet0,iface=veth-$1" --local-ip "${ip}" --eal "--no-huge -m 128")
    else
        ip -n "${space}" addr add "${ip}/24" dev "veth-$1"
        ip -n "${space}" neigh replace "${peer}" lladdr "${mac}" dev "veth-$1" nud permanent # DPDK answers no ARP
        OPTIONS=(--transport "$2" --interface "veth-$1")
    fi
}

# exchange <name> <ping's transport> <pong's transport> [ping options]: leaves what the two printed in OUT.
exchange() {
    local name="$1" ping="$2" pong="$3"
    shift 3
    : >"${OUT}/ping"
    : >"${OUT}/pong"
    side b "${pong}"
    ip netns exec "${B}" "${PING}" pong "${OPTIONS[@]}" --burst "${PONG_BURST:-1}" >"${OUT}/pong" 2>&1 &
    PONG=$!
    for _ in $(seq 100); do
        ! grep -q ready "${OUT}/pong" || break
        sleep 0.1
    done
    grep -q ready "${OUT}/pong" || fail "${name}: pong did not start"
    side a "${ping}"
    ip netns exec "${A}" "${PING}" ping "${OPTIONS[@]}" --peer 10.99.0.2 --peer-mac "${MAC_B}" --seconds 1 --warmup 1 \
        "$@" >"${OUT}/ping" 2>&1 || fail "${name}: ping"
    kill "${PONG}"
    wait "${PONG}" || fail "${name}: pong's exit"
    PONG=
}

run() {
    exchange "$@"
    grep -qE 'sent [1-9][0-9]*, lost 0, reordered 0, duplicated 0' "${OUT}/ping" || fail "$1: datagrams missing"
    printf '%-28s %s\n' "$1" "$(grep latency "${OUT}/ping")"
}

run "dpdk"                 dpdk dpdk
run "dpdk at 5k/s"         dpdk dpdk --rate 5000
run "dpdk, 24 bytes"       dpdk dpdk --size 24
run "dpdk, 1458 bytes"     dpdk dpdk --size 1458
run "dpdk ping, udp pong"  dpdk udp
run "udp ping, dpdk pong"  udp dpdk
run "dpdk ping, xdp pong"  dpdk xdp
run "xdp ping, dpdk pong"  xdp dpdk

# Bursts, also of a size that the last one does not fill, and more than there is room for.
PONG_BURST=16
run "dpdk, bursts of 16"   dpdk dpdk --rate 20000 --burst 16
run "dpdk, bursts of 64"   dpdk dpdk --rate 20000 --burst 64
run "dpdk, bursts of 7"    dpdk xdp --rate 20000 --burst 7
run "xdp, bursts of 16"    xdp dpdk --rate 20000 --burst 16
exchange "too fast" dpdk dpdk --rate 20000000 --burst 64
grep -qE 'sent 40000000, lost [0-9]+, reordered 0, duplicated 0' "${OUT}/ping" || fail "too fast: not all sent in order"
printf '%-28s %s\n' "too fast" "$(grep 'ping: sent' "${OUT}/ping")"
PONG_BURST=1

# Damaged datagrams are dropped and counted: here, those that the kernel sends with the checksum left unfinished.
ip netns exec "${A}" ethtool -K veth-a tx on >/dev/null
exchange "wrong checksums" udp dpdk
ip netns exec "${A}" ethtool -K veth-a tx off >/dev/null
grep -q '^pong: replied 0,' "${OUT}/pong" || fail "wrong checksums: some were answered"
grep -qE 'dropped [1-9][0-9]* datagrams with a wrong checksum' "${OUT}/pong" || fail "wrong checksums: not counted"
printf '%-28s dropped\n' "wrong checksums"

# What comes for another port is dropped, as there is no kernel to take it.
exchange "another port" udp dpdk --peer 10.99.0.2:40199
grep -q '^pong: replied 0,' "${OUT}/pong" || fail "another port: answered"
grep -qE '[1-9][0-9]* packets for others' "${OUT}/pong" || fail "another port: not counted"
printf '%-28s dropped\n' "another port"

# refused <name> <message> <options>
refused() {
    local name="$1" message="$2"
    shift 2
    if ip netns exec "${A}" timeout 20 "${PING}" "$@" >"${OUT}/ping" 2>&1 ||
        ! grep -q -- "${message}" "${OUT}/ping"; then
        fail "${name}: not refused, or not with '${message}'"
    fi
    printf '%-28s refused\n' "${name}"
}
EAL=(--eal "--no-huge -m 128")
VETH=(--transport dpdk --device "net_af_packet0,iface=veth-a" "${EAL[@]}")
refused "no address"         "needs --local-ip"  pong "${VETH[@]}"
refused "no peer's MAC"      "needs --peer-mac"  ping "${VETH[@]}" --local-ip 10.99.0.1 --peer 10.99.0.2
refused "a burst without a rate" "needs --rate"  ping "${VETH[@]}" --local-ip 10.99.0.1 --peer 10.99.0.2 \
    --peer-mac "${MAC_B}" --burst 2
refused "no such interface"  "xdperon-ping: "    pong --transport dpdk --device net_af_packet0,iface=none \
    --local-ip 10.99.0.1 "${EAL[@]}"
refused "no such PCI device" "DPDK finds 0"      pong --transport dpdk --device 0000:7f:1f.7 --local-ip 10.99.0.1 \
    "${EAL[@]}"
echo "DPDK tests passed"
