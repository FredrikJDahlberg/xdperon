#!/usr/bin/env bash
# Runs xdperon-ping between two network namespaces joined by a veth pair, over every mix of transports. It checks that
# datagrams get through and that the interface is left clean; veth's latency says nothing about a real network's.
# Needs root: `make check` runs it in a container.
set -euo pipefail

PING="${1:?usage: namespaces.sh <xdperon-ping> <socket test> <datagrams example>}"
SOCKET="${2:?no socket test given}"
DATAGRAMS="${3:?no datagrams example given}"
OUT="$(mktemp -d)"
PONG=

cleanup() {
    [[ -z "${PONG}" ]] || kill "${PONG}" 2>/dev/null || true
    ip netns del xdperon-a 2>/dev/null || true
    ip netns del xdperon-b 2>/dev/null || true
    ip netns del xdperon-c 2>/dev/null || true
    rm -rf "${OUT}"
}
trap cleanup EXIT

ip netns add xdperon-a
ip netns add xdperon-b
ip link add veth-a netns xdperon-a type veth peer name veth-b netns xdperon-b
ip -n xdperon-a addr add 10.99.0.1/24 dev veth-a
ip -n xdperon-b addr add 10.99.0.2/24 dev veth-b
ip -n xdperon-a link set veth-a up
ip -n xdperon-b link set veth-b up
# The kernel leaves checksums to a network card, which a veth pair does not have: AF_XDP would see them unfinished.
ip netns exec xdperon-a ethtool -K veth-a tx off >/dev/null
ip netns exec xdperon-b ethtool -K veth-b tx off >/dev/null

fail() {
    echo "FAILED: $1"
    cat "${OUT}"/*
    exit 1
}

# run <name> <pong options> <ping options>
run() {
    local name="$1" pong_options="$2" ping_options="$3"
    rm -f "${OUT}"/*
    # shellcheck disable=SC2086 # the options are lists
    ip netns exec xdperon-b "${PING}" pong --interface veth-b ${pong_options} >"${OUT}/pong" 2>&1 &
    PONG=$!
    for _ in $(seq 50); do
        grep -q ready "${OUT}/pong" && break
        sleep 0.1
    done
    grep -q ready "${OUT}/pong" || fail "${name}: pong did not start"
    # shellcheck disable=SC2086
    ip netns exec xdperon-a "${PING}" ping --interface veth-a --peer 10.99.0.2 --seconds 1 --warmup 1 \
        ${ping_options} >"${OUT}/ping" 2>&1 || fail "${name}: ping"
    kill "${PONG}"
    wait "${PONG}" || fail "${name}: pong's exit"
    PONG=
    grep -qE 'sent [1-9][0-9]*, lost 0, reordered 0, duplicated 0' "${OUT}/ping" || fail "${name}: datagrams missing"
    if ip -n xdperon-a link show veth-a | grep -q prog/xdp || ip -n xdperon-b link show veth-b | grep -q prog/xdp; then
        fail "${name}: an XDP program was left attached"
    fi
    printf '%-28s %s\n' "${name}" "$(grep latency "${OUT}/ping")"
}

# The open-loop rate is low enough for a virtual machine's pauses of tens of milliseconds to lose nothing.
run "udp"                     "--transport udp"                 "--transport udp"
run "udp at 5k/s"             "--transport udp"                 "--transport udp --rate 5000"
run "xdp"                     "--transport xdp"                 "--transport xdp"
run "xdp at 5k/s"             "--transport xdp"                 "--transport xdp --rate 5000"
run "xdp, busy poll"          "--transport xdp --busy-poll 20"  "--transport xdp --busy-poll 20"
run "xdp, generic"            "--transport xdp --generic-xdp"   "--transport xdp --generic-xdp"
run "xdp ping, udp pong"      "--transport udp"                 "--transport xdp"
run "udp ping, xdp pong"      "--transport xdp"                 "--transport udp"
run "xdp, 1458 bytes"         "--transport xdp"                 "--transport xdp --size 1458"
run "xdp, 24 bytes"           "--transport xdp"                 "--transport xdp --size 24"

# An interface whose address is on another: here the bridge that it is a port of.
for side in a b; do
    ip -n "xdperon-${side}" addr flush dev "veth-${side}"
    ip -n "xdperon-${side}" link add "bridge-${side}" type bridge
    ip -n "xdperon-${side}" link set "veth-${side}" master "bridge-${side}"
    ip -n "xdperon-${side}" link set "bridge-${side}" up
    ip netns exec "xdperon-${side}" ethtool -K "bridge-${side}" tx off >/dev/null
done
ip -n xdperon-a addr add 10.99.0.1/24 dev bridge-a
ip -n xdperon-b addr add 10.99.0.2/24 dev bridge-b
if ip netns exec xdperon-b timeout 5 "${PING}" pong --interface veth-b --transport xdp >"${OUT}/none" 2>&1 ||
    ! grep -q "cannot read the IPv4 address of veth-b" "${OUT}/none"; then
    fail "an interface without an address was not refused"
fi
run "xdp, address elsewhere"  "--transport xdp --address-interface bridge-b" \
    "--transport xdp --address-interface bridge-a"
for side in a b; do
    ip -n "xdperon-${side}" link del "bridge-${side}"
done
ip -n xdperon-a addr add 10.99.0.1/24 dev veth-a
ip -n xdperon-b addr add 10.99.0.2/24 dev veth-b

# An address on a VLAN, also below a bridge. Cards that take the tags off are refused, and so is a VLAN within a VLAN.
for side in a b; do
    ip -n "xdperon-${side}" link add link "veth-${side}" name tagged type vlan id 100
    ip -n "xdperon-${side}" link set tagged up
    ip -n "xdperon-${side}" addr flush dev "veth-${side}"
done
ip -n xdperon-a addr add 10.99.0.1/24 dev tagged
ip -n xdperon-b link add over type bridge
ip -n xdperon-b link set over up
ip -n xdperon-b addr add 10.99.0.2/24 dev tagged
for holder in tagged over; do
    if ip netns exec xdperon-b timeout 5 "${PING}" pong --interface veth-b --transport xdp \
        --address-interface "${holder}" >"${OUT}/vlan" 2>&1 ||
        ! grep -q "ethtool -K veth-b rxvlan off" "${OUT}/vlan"; then
        fail "a card that takes tags off was not refused: ${holder}"
    fi
    ip -n xdperon-b addr flush dev tagged
    ip -n xdperon-b link set tagged master over
    ip -n xdperon-b addr replace 10.99.0.2/24 dev over
done
# A virtual link otherwise hands the tags over beside the packets, which a network does not.
ip netns exec xdperon-a ethtool -K veth-a txvlan off rxvlan off >/dev/null
ip netns exec xdperon-b ethtool -K veth-b txvlan off rxvlan off >/dev/null
run "xdp, VLAN below a bridge" "--transport xdp --address-interface over" "--transport xdp --address-interface tagged"
ip -n xdperon-b link del over
ip -n xdperon-b addr add 10.99.0.2/24 dev tagged
run "xdp, VLAN"           "--transport xdp --address-interface tagged" "--transport xdp --address-interface tagged"
run "xdp, VLAN, 1458 B"   "--transport xdp --address-interface tagged" \
    "--transport xdp --address-interface tagged --size 1458"
run "udp to xdp, VLAN"    "--transport xdp --address-interface tagged" "--transport udp --address-interface tagged"
run "xdp to udp, VLAN"    "--transport udp --address-interface tagged" "--transport xdp --address-interface tagged"
run "xdp, VLAN, generic"  "--transport xdp --address-interface tagged --generic-xdp" \
    "--transport xdp --address-interface tagged --generic-xdp"

# foreign <name> <interface>: pings from there to the same address and port must not reach AF_XDP on VLAN 100.
foreign() {
    ip -n xdperon-a addr flush dev tagged
    ip -n xdperon-a addr add 10.99.0.1/24 dev "$2"
    ip -n xdperon-a neigh replace 10.99.0.2 dev "$2" lladdr \
        "$(ip netns exec xdperon-b cat /sys/class/net/veth-b/address)"
    ip netns exec xdperon-b "${PING}" pong --interface veth-b --transport xdp --address-interface tagged \
        >"${OUT}/pong" 2>&1 &
    PONG=$!
    sleep 1
    ip netns exec xdperon-a "${PING}" ping --interface veth-a --address-interface "$2" --peer 10.99.0.2 --rate 1000 \
        --seconds 1 --warmup 0 >"${OUT}/ping" 2>&1 || true
    kill "${PONG}"
    wait "${PONG}" || fail "$1: pong's exit"
    PONG=
    grep -qE "sent [1-9][0-9]*, lost [1-9]" "${OUT}/ping" || fail "$1: no pings sent, or answered"
    grep -q "replied 0," "${OUT}/pong" || fail "$1: was accepted"
    ip -n xdperon-a addr flush dev "$2"
    printf '%-28s %s\n' "$1" "not accepted"
}
ip -n xdperon-a link add link veth-a name foreign type vlan id 200
ip -n xdperon-a link set foreign up
foreign "from another VLAN" foreign
foreign "from no VLAN" veth-a
ip -n xdperon-a link del foreign

ip -n xdperon-b link add link tagged name inner type vlan id 7
ip -n xdperon-b addr add 10.96.0.2/24 dev inner
if ip netns exec xdperon-b timeout 5 "${PING}" pong --interface veth-b --transport xdp --address-interface inner \
    >"${OUT}/vlan" 2>&1 || ! grep -q "inner is on a VLAN within a VLAN" "${OUT}/vlan"; then
    fail "a VLAN within a VLAN was not refused"
fi
ip -n xdperon-a link del tagged
ip -n xdperon-b link del tagged
ip -n xdperon-a addr add 10.99.0.1/24 dev veth-a
ip -n xdperon-b addr add 10.99.0.2/24 dev veth-b

if ip netns exec xdperon-b timeout 5 "${PING}" pong --interface veth-b --transport xdp --generic-xdp --copy off \
    >"${OUT}/both" 2>&1 || ! grep -q "generic XDP always copies" "${OUT}/both"; then
    fail "generic XDP with zero-copy was not refused"
fi

# An ordinary user with the capabilities of doc/ordinary-user.md, and then with too little memory that it may lock.
# The limit counts all of the user's processes: 16 MB for each side.
# as_user <bytes of locked memory> <namespace> <command...>: takes the place of the subshell it is called in, so that a
# signal reaches the command.
as_user() {
    local memory="$1" space="$2" capabilities='-all,+net_admin,+bpf,+net_raw'
    shift 2
    exec ip netns exec "${space}" prlimit "--memlock=${memory}:${memory}" setpriv --reuid=65534 --regid=65534 \
        --clear-groups --no-new-privs "--inh-caps=${capabilities}" "--ambient-caps=${capabilities}" \
        "--bounding-set=${capabilities}" "$@"
}
rm -f "${OUT}"/*
(as_user 33554432 xdperon-b "${PING}" pong --interface veth-b --transport xdp) >"${OUT}/pong" 2>&1 &
PONG=$!
for _ in $(seq 50); do
    grep -q ready "${OUT}/pong" && break
    sleep 0.1
done
(as_user 33554432 xdperon-a "${PING}" ping --interface veth-a --transport xdp --peer 10.99.0.2 --seconds 1 \
    --warmup 1) >"${OUT}/ping" 2>&1 || fail "ordinary user: ping"
kill "${PONG}"
wait "${PONG}" || fail "ordinary user: pong's exit"
PONG=
grep -qE 'sent [1-9][0-9]*, lost 0, ' "${OUT}/ping" || fail "ordinary user: datagrams missing"
printf '%-28s %s\n' "xdp, ordinary user" "$(grep latency "${OUT}/ping")"
if (as_user 8388608 xdperon-b timeout 5 "${PING}" pong --interface veth-b --transport xdp) >"${OUT}/locked" 2>&1 ||
    ! grep -q "cannot lock the 16 MB" "${OUT}/locked"; then
    fail "the limit on locked memory was not named"
fi

# The example of a program on the library alone.
rm -f "${OUT}"/*
ip netns exec xdperon-b "${DATAGRAMS}" veth-b 40200 >"${OUT}/echo" 2>&1 &
PONG=$!
for _ in $(seq 50); do
    grep -q ready "${OUT}/echo" && break
    sleep 0.1
done
grep -q ready "${OUT}/echo" || fail "example: the answering side did not start"
ip netns exec xdperon-a "${DATAGRAMS}" veth-a 40201 10.99.0.2 40200 "a text" >"${OUT}/ask" 2>&1 ||
    fail "example: no answer"
kill "${PONG}"
wait "${PONG}" || fail "example: the answering side's exit"
PONG=
grep -qE '^sent back [1-9][0-9]* datagrams$' "${OUT}/echo" || fail "example: nothing was sent back"
printf '%-28s %s\n' "example" "$(tail -n 1 "${OUT}/ask")"

# A program already on the interface must be left alone.
ip netns exec xdperon-b "${PING}" pong --interface veth-b --transport xdp >"${OUT}/pong" 2>&1 &
PONG=$!
sleep 1
if ip netns exec xdperon-b "${PING}" pong --interface veth-b --transport xdp --port 40102 >"${OUT}/second" 2>&1; then
    fail "a second program replaced the first"
fi
# The kernel removes the program even when the process has no chance to.
kill -9 "${PONG}"
wait "${PONG}" 2>/dev/null || true
PONG=
sleep 0.5
if ip -n xdperon-b link show veth-b | grep -q prog/xdp; then
    fail "the program outlived a killed process"
fi

# Both ends in one namespace, for one process.
ip netns add xdperon-c
ip -n xdperon-c link add veth-c type veth peer name veth-d
ip -n xdperon-c link set veth-c up
ip -n xdperon-c link set veth-d up
printf '%-28s %s\n' "contents, all lengths" "$(ip netns exec xdperon-c "${SOCKET}" veth-c veth-d | tail -n 1)"
printf '%-28s %s\n' "contents, generic" "$(ip netns exec xdperon-c "${SOCKET}" veth-c veth-d generic | tail -n 1)"

# add_pair <interface> <the one at its other end> <queues>
add_pair() {
    ip -n xdperon-c link add "$1" numrxqueues "$3" numtxqueues "$3" type veth peer name "$2" numrxqueues "$3" \
        numtxqueues "$3"
    ip -n xdperon-c link set "$1" up
    ip -n xdperon-c link set "$2" up
}
add_pair veth-e veth-f 4
ip netns exec xdperon-c "${SOCKET}" veth-e veth-f queues >"${OUT}/queues" 2>&1 || fail "contents, four queues"
for queue in 0 1 2 3; do
    grep -qE "^xdp: [1-9][0-9]* datagrams arrived on queue ${queue}$" "${OUT}/queues" ||
        fail "nothing on queue ${queue}"
done
printf '%-28s %s\n' "contents, four queues" "$(tail -n 1 "${OUT}/queues")"

# More queues than one thread should look at are refused, unless one is named.
add_pair veth-g veth-h 17
ip -n xdperon-c addr add 10.97.0.1/24 dev veth-g
if ip netns exec xdperon-c timeout 5 "${PING}" pong --interface veth-g --transport xdp >"${OUT}/many" 2>&1 ||
    ! grep -q "has 17 queues" "${OUT}/many"; then
    fail "17 queues were not refused"
fi
status=0
ip netns exec xdperon-c timeout -s INT 2 "${PING}" pong --interface veth-g --transport xdp --queue 16 \
    >"${OUT}/many" 2>&1 || status=$?
((status == 124)) || fail "one queue of 17: ${status}"
grep -q "^xsk: veth-g queue 16," "${OUT}/many" || fail "one queue of 17"

# An MTU that no driver takes is named in the message. This one goes by the other end's.
ip -n xdperon-c link set veth-g mtu 9000
ip -n xdperon-c link set veth-h mtu 9000
if ip netns exec xdperon-c timeout 5 "${PING}" pong --interface veth-g --transport xdp --queue 0 >"${OUT}/jumbo" 2>&1 ||
    ! grep -q "its MTU is 9000" "${OUT}/jumbo"; then
    fail "an MTU of 9000 was not named"
fi

# A payload that the interface's MTU has no room for is refused at once.
ip -n xdperon-c link set veth-h mtu 1500
ip -n xdperon-c link set veth-g mtu 1000
if ip netns exec xdperon-c timeout 5 "${PING}" ping --interface veth-g --transport xdp --queue 0 --peer 10.97.0.2 \
    --size 973 >"${OUT}/large" 2>&1 || ! grep -q "at most 972" "${OUT}/large"; then
    fail "a payload larger than the MTU was not refused"
fi
echo "namespace tests passed"
