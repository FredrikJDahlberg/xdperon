#!/usr/bin/env bash
# Runs a three-member seqeron cluster on Aeron's C driver, over AF_XDP or UDP, and disturbs it. Each member has a
# network namespace and a driver of its own; a producer must see every message once, in order, whatever happens. The
# network is simulated, so its speed says nothing. Needs root, Java 21, and a seqeron checkout with its uber jar built,
# of a version that has sequencer.externalDriver.
#
#   flat    one subnet, joined by a bridge
#   routed  a subnet for each member, joined by a router
#
#   steady     nothing goes wrong
#   loss       the network drops 1 % of all packets from here on
#   flood      a million messages, as fast as one producer can
#   driver     the leader's driver is killed; its member must exit with 70 and rejoin on a new one
#   partition  the leader is cut off for 8 s
set -euo pipefail

if (($# < 5)); then
    echo "usage: cluster.sh <aeron binaries> <libxdperon_aeron.so> <seqeron> <flat|routed> <xdp|udp> [step...]" >&2
    exit 1
fi
BINARIES="$1" LIBRARY="$(realpath "$2")" SEQERON="$3" NET="$4" KIND="$5"
shift 5
STEPS=("$@")
((${#STEPS[@]})) || STEPS=(steady loss flood driver partition)
JAR="$(find "${SEQERON}/build/libs" -name '*-uber.jar' -printf '%T@ %p\n' | sort -n | tail -n 1 | cut -d' ' -f2-)"
TOPOLOGY="${SEQERON}/seqeron-service/src/test/resources/topology-test-groups.xml"
JAVA="${JAVA_HOME:+${JAVA_HOME}/bin/}java"
ID="xc$$"
SHM="/dev/shm/${ID}"
OUT="$(mktemp -d)"
DATA="$(mktemp -d)"
mkdir -p "${SHM}"
OPTS=(-Xmx512m --add-opens=java.base/sun.nio.ch=ALL-UNNAMED --add-opens=java.base/java.lang=ALL-UNNAMED
    --add-opens=java.base/java.lang.reflect=ALL-UNNAMED --add-opens=java.base/jdk.internal.misc=ALL-UNNAMED
    --add-opens=java.base/java.util.zip=ALL-UNNAMED)
declare -a IP=() DRIVER=() MEMBER=() RUN=()

cleanup() {
    local pid m
    for pid in $(jobs -p); do
        kill -9 "${pid}" 2>/dev/null || true
    done
    for m in 0 1 2 s; do
        ip netns del "${ID}${m}" 2>/dev/null || true
    done
    rm -rf "${SHM}" "${DATA}" "${OUT}"
}
trap cleanup EXIT
say() { printf '%-12s %s\n' "${NET}, ${KIND}" "$*"; }
fail() {
    say "FAILED: $*"
    tail -n 15 "${OUT}"/*
    exit 1
}

ip netns add "${ID}s"
ip -n "${ID}s" link set lo up
if [[ "${NET}" == flat ]]; then
    ip -n "${ID}s" link add br0 type bridge
    ip -n "${ID}s" link set br0 up
fi
for m in 0 1 2; do
    ip netns add "${ID}${m}"
    ip -n "${ID}${m}" link set lo up
    ip link add "h${m}" netns "${ID}${m}" type veth peer name "p${m}" netns "${ID}s"
    if [[ "${NET}" == flat ]]; then
        IP[m]="10.97.0.$((m + 1))"
        ip -n "${ID}s" link set "p${m}" master br0
    else
        IP[m]="10.97.${m}.1"
        ip -n "${ID}s" addr add "10.97.${m}.254/24" dev "p${m}"
    fi
    ip -n "${ID}s" link set "p${m}" up
    ip -n "${ID}${m}" addr add "${IP[m]}/24" dev "h${m}"
    ip -n "${ID}${m}" link set "h${m}" up
    # The kernel leaves checksums to a network card, which veth has not: AF_XDP would see them unfinished.
    ip netns exec "${ID}${m}" ethtool -K "h${m}" tx off >/dev/null
    [[ "${NET}" == flat ]] || ip -n "${ID}${m}" route add default via "10.97.${m}.254"
done
[[ "${NET}" == flat ]] || ip netns exec "${ID}s" sysctl -qw net.ipv4.ip_forward=1
export SEQERON_HOSTS="${IP[0]},${IP[1]},${IP[2]}"

# in_host <member> <command...>
in_host() {
    local m="$1"
    shift
    exec ip netns exec "${ID}${m}" "$@"
}

start_driver() {
    local m="$1" log
    RUN[m]=$((${RUN[m]:--1} + 1))
    log="${OUT}/driver-${m}.${RUN[m]}"
    local env=(AERON_DIR="${SHM}/${m}" AERON_THREADING_MODE=SHARED_NETWORK AERON_TERM_BUFFER_SPARSE_FILE=true
        AERON_IPC_TERM_BUFFER_LENGTH=16m AERON_TIMER_INTERVAL=10ms AERON_UNTETHERED_WINDOW_LIMIT_TIMEOUT=100ms
        AERON_UNTETHERED_LINGER_TIMEOUT=100ms)
    if [[ "${KIND}" == xdp ]]; then
        env+=(AERON_DRIVER_DYNAMIC_LIBRARIES="${LIBRARY}" XDPERON_INTERFACE="h${m}" XDPERON_REPORT=1
            AERON_UDP_CHANNEL_TRANSPORT_BINDINGS_MEDIA=xdperon_transport)
    fi
    (in_host "${m}" env "${env[@]}" "${BINARIES}/aeronmd") >"${log}" 2>&1 &
    DRIVER[m]=$!
}
start_member() {
    local m="$1"
    (in_host "${m}" "${JAVA}" "${OPTS[@]}" -Daeron.archive.threading.mode=SHARED -Dsequencer.externalDriver=true \
        -Dsequencer.memberId="${m}" -Dsequencer.hosts="${SEQERON_HOSTS}" -Dsequencer.baseDir="${DATA}/${m}" \
        -Dsequencer.aeronDir="${SHM}/${m}" -jar "${JAR}") >"${OUT}/member-${m}.${RUN[$m]}" 2>&1 &
    MEMBER[m]=$!
}
await() { # <seconds> <what> <command...>
    local tries=$(($1 * 5)) what="$2"
    shift 2
    while ((tries-- > 0)); do
        "$@" && return 0
        sleep 0.2
    done
    fail "no ${what}"
}
in_log() { grep -q -- "$2" "$1" 2>/dev/null; }
leader() { # the member that the newest leadership change names, by the running members' logs
    local m
    for m in 0 1 2; do
        if kill -0 "${MEMBER[$m]}" 2>/dev/null; then
            grep -ho 'term [0-9]*, new leader is memberId=[0-9]' "${OUT}/member-${m}.${RUN[$m]}" || true
        fi
    done | sed -E 's/term ([0-9]*).*=([0-9])/\1 \2/' | sort -n | tail -1 | cut -d' ' -f2
}
probe() { # <name> <member> <mode> [properties...]
    local name="$1" m="$2" mode="$3"
    shift 3
    (in_host "${m}" "${JAVA}" "${OPTS[@]}" -Dprobe.memberId="${m}" -Dprobe.aeronDir="${SHM}/${m}" \
        -Dprobe.egressHost="${IP[m]}" "$@" -cp "${JAR}" org.limitless.seqeron.tools.ClusterProbe "${mode}") \
        >"${OUT}/${name}" 2>&1 &
    PROBE=$!
}
await_probe() { # <name> <seconds>
    local status=0
    await "$2" "end of $1" ended "${PROBE}"
    wait "${PROBE}" || status=$?
    ((status == 0)) || fail "$1: the producer exited with ${status}"
    say "$1: $(grep -h 'confirm: EXACT' "${OUT}/$1" | sed 's/.*queue showed //')"
}
ended() { ! kill -0 "$1" 2>/dev/null; }
follower() { echo $((($(leader) + 1) % 3)); }
rejoined() { # <member>
    await 60 "member $1 serving again" in_log "${OUT}/member-$1.${RUN[$1]}" 'serving replay'
    probe "follow-$1.${RUN[$1]}" "$1" follow -Dprobe.clientId=9
    await 40 "consumer on member $1 caught up" in_log "${OUT}/follow-$1.${RUN[$1]}" 'following live'
    kill "${PROBE}"
    wait "${PROBE}" 2>/dev/null || true
}

steady() {
    probe steady "$(follower)" confirm -Dprobe.count=50000 -Dprobe.pacingMicros=50 -Dprobe.clientId=11
    await_probe steady 60
}
flood() { # as fast as the probe can
    probe flood "$(follower)" confirm -Dprobe.count=1000000 -Dprobe.pacingMicros=0 -Dprobe.clientId=16
    await_probe flood 60
}
driver() { # the leader's driver killed mid-stream
    local old f status=0
    old="$(leader)"; f="$(follower)"
    probe driver-killed "${f}" confirm -Dprobe.count=20000 -Dprobe.pacingMicros=100 -Dprobe.clientId=12
    await 20 "stream" in_log "${OUT}/driver-killed" 'confirm: sending'
    sleep 1
    kill -9 "${DRIVER[$old]}"
    wait "${DRIVER[$old]}" 2>/dev/null || true
    await_probe driver-killed 60
    wait "${MEMBER[$old]}" || status=$?
    say "leader ${old}'s driver killed: member exited ${status}, new leader $(leader)"
    ((status == 70)) || fail "member ${old}'s status"
    start_driver "${old}"
    sleep 0.5
    start_member "${old}"
    rejoined "${old}"
    say "member ${old} rejoined on a new driver"
}
forgotten() { # whether an election ended a producer, and nothing worse
    in_log "$1" 'cluster connect timeout' || in_log "$1" 'SESSION LOST.*duplicated 0, out of order 0'
}
partition() { # the leader's cable pulled for 8 s, mid-stream
    local old f
    old="$(leader)"; f="$(follower)"
    probe partition "${f}" confirm -Dprobe.count=20000 -Dprobe.pacingMicros=100 -Dprobe.clientId=13
    await 20 "stream" in_log "${OUT}/partition" 'confirm: sending'
    sleep 1
    ip -n "${ID}s" link set "p${old}" down
    sleep 8
    ip -n "${ID}s" link set "p${old}" up
    await_probe partition 60
    say "leader ${old} cut off for 8 s: leader is now $(leader)"
    kill -0 "${MEMBER[$old]}" 2>/dev/null || fail "member ${old} did not survive the cut"
    # The leader's return forces an election, in which Aeron forgets a client that connects just before it.
    local try name
    for try in 1 2 3; do
        name="after-partition.${try}"
        probe "${name}" "${old}" confirm -Dprobe.count=2000 -Dprobe.pacingMicros=100 -Dprobe.clientId=$((20 + try))
        await 60 "end of ${name}" ended "${PROBE}"
        if ((try == 3)) || ! forgotten "${OUT}/${name}"; then
            break
        fi
        say "${name}: forgotten in the election, once more"
    done
    await_probe "${name}" 1
}
loss() { # in the bridge or router, since AF_XDP's sends pass a host's own queueing by
    local m lost
    for m in 0 1 2; do
        ip netns exec "${ID}s" tc qdisc add dev "p${m}" root netem loss 1% limit 100000 || fail "netem"
    done
    probe loss "$(follower)" confirm -Dprobe.count=50000 -Dprobe.pacingMicros=50 -Dprobe.clientId=15
    await_probe loss 90
    lost="$(ip netns exec "${ID}s" tc -s qdisc show | awk '/dropped/ { sub(",", "", $7); n += $7 } END { print n }')"
    ((lost > 100)) || fail "the network dropped only ${lost} packets"
}

for m in 0 1 2; do
    start_driver "${m}"
    await 5 "driver ${m}" test -s "${SHM}/${m}/cnc.dat"
    start_member "${m}"
done
for m in 0 1 2; do
    await 40 "leader" in_log "${OUT}/member-${m}.0" 'new leader'
done
(in_host 0 "${JAVA}" "${OPTS[@]}" -Dclusterctl.memberId=0 -Dclusterctl.baseDir="${DATA}/0" \
    -Dclusterctl.aeronDir="${SHM}/0" -cp "${JAR}" org.limitless.seqeron.tools.ClusterCtl load-topology "${TOPOLOGY}") \
    >"${OUT}/topology" 2>&1 || fail "load-topology"
for m in 0 1 2; do
    await 20 "Replayer ${m}" in_log "${OUT}/member-${m}.0" 'serving replay'
done

for step in "${STEPS[@]}"; do
    "${step}"
done

for m in 0 1 2; do
    kill "${MEMBER[$m]}"
    wait "${MEMBER[$m]}" || true
    kill -INT "${DRIVER[$m]}"
    wait "${DRIVER[$m]}" || true
    [[ "${KIND}" == xdp ]] || continue
    # The kernel carries what a member sends to its own address, and to a peer that is gone: up to 40 % or so
    # when the driver is a new one and its member leads through the cut.
    line="$(grep '^aeron: sent' "${OUT}/driver-${m}.${RUN[$m]}")" || fail "driver ${m} did not report"
    read -r sent sent_kernel _ <<<"$(tr -c '0-9\n' ' ' <<<"${line}")"
    ((sent > 100 && 2 * sent > sent_kernel)) || fail "driver ${m}: ${line}"
done
say "passed"
