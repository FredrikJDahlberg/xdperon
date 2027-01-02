#!/usr/bin/env bash
# Runs xdperon-check on a sound interface and on faulty ones: it must name each fault, and xdperon must agree.
# Needs root: `make check` runs it in a container.
set -euo pipefail

CHECK="${1:?usage: check.sh <xdperon-check> <xdperon-ping>}"
PING="${2:?no xdperon-ping given}"
SPACE="xdperon-check-$$"
OUT="$(mktemp)"

cleanup() {
    ip netns del "${SPACE}" 2>/dev/null || true
    rm -f "${OUT}"
}
trap cleanup EXIT

inside() { ip netns exec "${SPACE}" "$@"; }
fail() {
    echo "FAILED: $1"
    cat "${OUT}"
    exit 1
}

# expect <name> <exit status> <line that must be there> <command...>
expect() {
    local name="$1" status="$2" line="$3" got=0
    shift 3
    inside "$@" >"${OUT}" 2>&1 || got=$?
    ((got == status)) || fail "${name}: exit ${got}, not ${status}"
    grep -qE "${line}" "${OUT}" || fail "${name}: no line like: ${line}"
    printf '%-28s %s\n' "check, ${name}" "$(grep -m 1 -E "${line}" "${OUT}")"
}

# refuses <name> <options>: AF_XDP does not start there either
refuses() {
    local name="$1"
    shift
    ! inside timeout -s INT 2 "${PING}" pong --transport xdp "$@" >"${OUT}" 2>&1 || fail "${name}: it starts"
    ! grep -q '^pong: ready' "${OUT}" || fail "${name}: it starts"
}

ip netns add "${SPACE}"
ip -n "${SPACE}" link add good type veth peer name other
ip -n "${SPACE}" addr add 10.95.0.1/24 dev good
ip -n "${SPACE}" link set good up
ip -n "${SPACE}" link set other up

expect "sound" 0 "^ready: 0 to put right" "${CHECK}" --interface good
expect "by variable" 0 "^ok +address: 10.95.0.1 of good" env XDPERON_INTERFACE=good "${CHECK}"
expect "opened" 0 "^warn +opening: good queue 0, native XDP, copy mode" "${CHECK}" --interface good --open
expect "generic" 0 "^ok +opening: good queue 0, generic XDP" "${CHECK}" --interface good --generic-xdp --open
! ip -n "${SPACE}" link show good | grep -q prog/xdp || fail "a program was left attached"
expect "no zero-copy" 1 "^FAIL +opening: cannot bind" "${CHECK}" --interface good --copy off --open
refuses "no zero-copy" --interface good --copy off

expect "no interface given" 2 "^usage" "${CHECK}"
expect "no such interface" 1 "^FAIL +interface: there is no none" "${CHECK}" --interface none
expect "no address" 1 "^FAIL +address: other has no IPv4" "${CHECK}" --interface other
refuses "no address" --interface other
expect "no such queue" 1 "^FAIL +queues: there is no queue 7" "${CHECK}" --interface good --queue 7
refuses "no such queue" --interface good --queue 7

expect "no privileges" 1 "^FAIL +privileges: .* CAP_BPF CAP_NET_ADMIN CAP_NET_RAW" \
    setpriv --inh-caps=-all --bounding-set=-all "${CHECK}" --interface good
three=-all,+net_admin,+bpf,+net_raw
expect "three capabilities" 0 "^ok +privileges" prlimit --memlock=unlimited:unlimited \
    setpriv --inh-caps="${three}" --bounding-set="${three}" "${CHECK}" --interface good --open
expect "little memory" 1 "^FAIL +memory: may lock 8 MB, and 16" prlimit --memlock=8388608:8388608 \
    setpriv --inh-caps="${three}" --bounding-set="${three}" "${CHECK}" --interface good

# Not by way of inside: that would leave a shell to be killed in its place.
ip netns exec "${SPACE}" "${PING}" pong --interface good --transport xdp >/dev/null 2>&1 &
pong=$!
sleep 1
expect "in use" 1 "^FAIL +XDP: good has a program already" "${CHECK}" --interface good --open
grep -q "opening: not tried" "${OUT}" || fail "in use: opened all the same"
kill "${pong}"
wait "${pong}" || fail "in use: the program that was there did not go on"

ip -n "${SPACE}" link add good.5 link good type vlan id 5
ip -n "${SPACE}" addr add 10.94.0.1/24 dev good.5
ip -n "${SPACE}" link set good.5 up
expect "VLAN, tags taken off" 1 "^FAIL +VLAN: 5, and good takes" "${CHECK}" --interface good --address-interface good.5
refuses "VLAN, tags taken off" --interface good --address-interface good.5
inside ethtool -K good rxvlan off >/dev/null
expect "VLAN" 0 "^warn +opening: good .*, VLAN 5" "${CHECK}" --interface good --address-interface good.5 --open
ip -n "${SPACE}" link add good.5.6 link good.5 type vlan id 6
ip -n "${SPACE}" addr add 10.91.0.1/24 dev good.5.6
expect "VLAN in a VLAN" 1 "^FAIL +VLAN: good.5.6 is on" "${CHECK}" --interface good --address-interface good.5.6
refuses "VLAN in a VLAN" --interface good --address-interface good.5.6

ip -n "${SPACE}" link add br0 type bridge
ip -n "${SPACE}" link set other master br0
expect "address elsewhere" 1 "^FAIL +address: other has no .*--address-interface" "${CHECK}" --interface other

ip -n "${SPACE}" link set good mtu 9000
ip -n "${SPACE}" link set other mtu 9000
expect "large MTU" 0 "^warn +MTU: 9000" "${CHECK}" --interface good
expect "large MTU, opened" 1 "^FAIL +opening: .*its MTU is 9000" "${CHECK}" --interface good --open

ip -n "${SPACE}" link add wide numrxqueues 17 numtxqueues 17 type veth peer name wide-end numrxqueues 17 numtxqueues 17
ip -n "${SPACE}" addr add 10.93.0.1/24 dev wide
ip -n "${SPACE}" link set wide up
expect "too many queues" 1 "^FAIL +queues: 17" "${CHECK}" --interface wide
expect "one of many queues" 0 "^warn +queues: only .* queue 3 of 17" "${CHECK}" --interface wide --queue 3
ip -n "${SPACE}" link set wide down
expect "down" 1 "^FAIL +interface: wide is down" "${CHECK}" --interface wide --queue 3
if ip -n "${SPACE}" link add bond0 type bond mode active-backup miimon 50 2>/dev/null; then
    for port in port1 port2; do
        ip -n "${SPACE}" link add "${port}" type veth peer name "${port}-end"
        ip -n "${SPACE}" link set "${port}-end" up
        ip -n "${SPACE}" link set "${port}" master bond0
    done
    ip -n "${SPACE}" addr add 10.92.0.1/24 dev bond0
    ip -n "${SPACE}" link set bond0 up
    sleep 1
    expect "bond" 0 "^ok +bond: bond0 uses port1 now" "${CHECK}" --interface bond0 --open
    (($(grep -cE "^warn +opening: port[12] queue 0, native XDP" "${OUT}") == 2)) || fail "bond: not both ports opened"
    refuses "bond" --interface bond0
    grep -q "bond0 is a bond" "${OUT}" || fail "bond: no reason"
    expect "port of a bond" 0 "^warn +bond: port1 is in one" \
        "${CHECK}" --interface port1 --address-interface bond0 --open
    ip -n "${SPACE}" link add shared type bond mode balance-rr
    ip -n "${SPACE}" link set shared up
    expect "bond of another mode" 1 "^FAIL +bond: shared .* not active-backup" "${CHECK}" --interface shared
else
    echo "check, bond: skipped, as this kernel has none"
fi
echo "check tests passed"
