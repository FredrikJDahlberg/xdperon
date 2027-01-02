#!/bin/bash
# The part of session.sh that runs on an instance, as root.
#
#   host.sh driver <tag> <commit>     swaps the kernel's ENA driver for that release of Amazon's, which has zero-copy
#   host.sh setup     packages, build, and the interface, which ssh shares
#   host.sh ping|pong <config> [xdperon-ping options]
#   host.sh stop                      ends pong and prints its output
#   host.sh describe                  what the results depend on
#   host.sh aeron-setup <tag> <commit>             builds that release of Aeron
#   host.sh transport                              builds the transport for it, and the one in base/ if there is one
#   host.sh aeron-driver <config>                  a media driver of its own for each run
#   host.sh aeron-pong <this address> <ping's address>
#   host.sh aeron-subscribe <this address>
#   host.sh aeron-ping <pong's address> <this address> <rate> <seconds> <bytes>
#   host.sh aeron-publish <pong's address> <messages> <bytes>
#   host.sh aeron-content send|check <arguments of test/content.c>
#   host.sh aeron-counters-check                   prints xdperon's counters; fails if they tell of trouble
#   host.sh aeron-recover                          takes the XDP program off, and prints how AF_XDP comes back
#   host.sh aeron-content-stop
#   host.sh harness-setup <archive>                Adaptive's benchmarks, as built by their deployTar
#   host.sh harness-key | harness-trust <key>      lets their script on one host reach both by ssh, as root
#   host.sh harness-prepare <config> [sampled [source port [peer]]]     for the media driver that their script starts
#                                                  next. With a source port, that is the driver's for what it sends, and
#                                                  ports.c measures others beside it: to the peer, or answering it
#   host.sh harness-ports                          what ports.c measured
#   host.sh harness-samples                        that driver's counters, each second of the run, when sampled
#   host.sh harness-log                            what that driver's settings were, and what it printed
#   host.sh harness <config> <rate> <bytes> <warm-up seconds> <seconds> <pong's address> <this address>
#   host.sh aeron-stop                             ends all of Aeron and prints the driver's output
set -euo pipefail

cd "$(dirname "$0")/.."
PING=build/xdperon-ping
CORE=4 # the driver puts a single queue's interrupts on one of the first cores
LOG=/run/xdperon-pong.log
AERON=/usr/local/src/aeron
AERON_LOG=/run/xdperon-aeron.log
AERON_CLIENT_CORE=8 # 5 to 7 are the driver's
INTERRUPT_CORE=4    # for the configurations of Adaptive's benchmark with -irq. Those with -awake leave it where it is,
                    # but keep that core from sleeping, and those with -defer also keep the kernel polling the queue
HARNESS=/opt/aeron-benchmarks
RELEASE="$(sed -n 's/^VERSION_ID="\(.*\)"/\1/p' /etc/os-release)"
OUR_CFLAGS="-O2 -g"
[[ "${RELEASE}" != 22.04 ]] || OUR_CFLAGS="${OUR_CFLAGS} -Wno-maybe-uninitialized" # its gcc is wrong about one
export AERON_DIR=/dev/shm/xdperon
[[ ! -f /run/xdperon-interface ]] || INTERFACE="$(cat /run/xdperon-interface)"

# The swap takes the network away for some seconds, so it runs on its own and falls back to the kernel's driver.
driver() {
    local tag="$1" commit="$2" source=/usr/local/src/amzn-drivers
    export DEBIAN_FRONTEND=noninteractive
    cloud-init status --wait >/dev/null || true
    apt-get update -q
    apt-get install -y -q --no-install-recommends gcc git libc6-dev make "linux-headers-$(uname -r)"
    local compiler=gcc
    if [[ "${RELEASE}" == 22.04 ]]; then # its later kernels are built with a later gcc than its own
        compiler=gcc-12
        apt-get install -y -q --no-install-recommends gcc-12
    fi
    git clone -q --depth 1 --branch "${tag}" https://github.com/amzn/amzn-drivers.git "${source}"
    [[ "$(git -C "${source}" rev-parse HEAD)" == "${commit}" ]] || {
        echo "${tag} is not at ${commit}" >&2
        exit 1
    }
    make -C "${source}/kernel/linux/ena" -j "$(nproc)" "CC=${compiler}"
    systemd-run --collect --unit=ena-swap bash -c "
        sleep 1
        rmmod ena
        insmod ${source}/kernel/linux/ena/ena.ko || modprobe ena
        sleep 2
        netplan apply"
}

setup() {
    export DEBIAN_FRONTEND=noninteractive
    cloud-init status --wait >/dev/null || true
    apt-get update -q
    apt-get install -y -q --no-install-recommends clang ethtool gcc iproute2 libc6-dev linux-libc-dev make
    if [[ "${RELEASE}" == 22.04 ]]; then
        xdp_libraries
    else
        apt-get install -y -q --no-install-recommends libbpf-dev libxdp-dev
    fi
    # The unit tests want libasan, which gcc may not bring.
    make clean all unit "CFLAGS=${OUR_CFLAGS}" || make clean all "CFLAGS=${OUR_CFLAGS}"

    INTERFACE="$(ip -o route show default | awk '{print $5; exit}')"
    echo "${INTERFACE}" >/run/xdperon-interface

    systemctl disable --now irqbalance 2>/dev/null || true
    sysctl -q -w net.core.rmem_max=16777216 net.core.wmem_max=16777216 vm.swappiness=0
    ethtool -c "${INTERFACE}" >/run/xdperon-coalescing # as it came
    ip link set "${INTERFACE}" mtu 1500
    ethtool -L "${INTERFACE}" combined 1
    describe
}

# The interface's settings for a configuration, set before every run so that none carries over.
configure() {
    local usecs_rx usecs_tx adaptive defer=0 flush=0 busy_read=0 queues=1
    usecs_rx="$(awk '/^rx-usecs:/ {print $2}' /run/xdperon-coalescing)"
    usecs_tx="$(awk '/^tx-usecs:/ {print $2}' /run/xdperon-coalescing)"
    adaptive="$(awk '/^Adaptive RX:/ {print $3}' /run/xdperon-coalescing)"
    case "$1" in
        udp) ;;
        udp-tuned | udp-poll | xdp | xdp-2q | xdp-poll | xdp-copy | aeron-udp | aeron-dedicated | \
            aeron-java | aeron-xdp | aeron-xdp-2q | aeron-xdp-base)
            usecs_rx=0 usecs_tx=0 adaptive=off
            ;;
        udp-read | aeron-read | aeron-dedicated-read | aeron-java-read | aeron-udp-read)
            usecs_rx=0 usecs_tx=0 adaptive=off busy_read=50
            ;;
        *)
            echo "unknown configuration $1" >&2
            exit 2
            ;;
    esac
    if [[ "$1" == *-poll ]]; then
        # Lets the polling thread keep the interrupts off, as the kernel's documentation of busy polling advises.
        defer=2 flush=200000
    fi
    [[ "$1" != *-2q ]] || queues=2
    # Only when needed, as it resets the link, and first, as it resets other settings too.
    [[ "$(ethtool -l "${INTERFACE}" | awk '/^Combined:/ {now = $2} END {print now}')" == "${queues}" ]] ||
        ethtool -L "${INTERFACE}" combined "${queues}"
    # The network configuration may have set it back to 9001, too large for XDP. Only when needed: it resets the link.
    [[ "$(<"/sys/class/net/${INTERFACE}/mtu")" == 1500 ]] || ip link set "${INTERFACE}" mtu 1500
    # ethtool fails when nothing changes.
    ethtool -C "${INTERFACE}" adaptive-rx "${adaptive}" 2>/dev/null || true
    if [[ "${adaptive}" == off ]]; then
        ethtool -C "${INTERFACE}" rx-usecs "${usecs_rx}" 2>/dev/null || true
    fi
    ethtool -C "${INTERFACE}" tx-usecs "${usecs_tx}" 2>/dev/null || true
    sysctl -q -w net.core.busy_read="${busy_read}" # for sockets opened from now on
    echo "${defer}" >"/sys/class/net/${INTERFACE}/napi_defer_hard_irqs"
    echo "${flush}" >"/sys/class/net/${INTERFACE}/gro_flush_timeout"
}

options() {
    case "$1" in
        udp | udp-tuned | udp-read) echo "--transport udp" ;;
        udp-poll) echo "--transport udp --busy-poll 50" ;;
        xdp | xdp-2q) echo "--transport xdp" ;;
        xdp-poll) echo "--transport xdp --busy-poll 50" ;;
        xdp-copy) echo "--transport xdp --copy on" ;;
    esac
}

settings() {
    ethtool -c "${INTERFACE}" | awk '/^Adaptive RX|^rx-usecs:|^tx-usecs:/ {gsub("\t", " "); printf "%s  ", $0} END {print ""}'
}

ping() {
    local config="$1"
    shift
    configure "${config}"
    # Again during the warm-up: ENA resets its settings when an XDP program is attached.
    { sleep 1 && configure "${config}" && settings; } &
    # shellcheck disable=SC2046 # a list of options
    taskset -c "${CORE}" "${PING}" ping --interface "${INTERFACE}" $(options "${config}") "$@"
    wait
}

pong() {
    local config="$1"
    shift
    configure "${config}"
    rm -f "${LOG}" # or the last run's "ready" would do
    # shellcheck disable=SC2046
    setsid taskset -c "${CORE}" "${PING}" pong --interface "${INTERFACE}" $(options "${config}") "$@" \
        >>"${LOG}" 2>&1 </dev/null &
    for _ in $(seq 100); do
        if grep -qs '^pong: ready' "${LOG}"; then
            configure "${config}" # again, as for ping
            settings >>"${LOG}"
            return 0
        fi
        sleep 0.1
    done
    cat "${LOG}" >&2
    return 1
}

stop() {
    pkill -INT -x xdperon-ping || true
    while pgrep -x xdperon-ping >/dev/null; do
        sleep 0.1
    done
    cat "${LOG}"
}

# Ubuntu 22.04 has no libxdp, and too old a libbpf for it: those of 24.04, from their sources.
xdp_libraries() {
    local sources=/usr/local/src
    local to=(PREFIX=/usr "LIBDIR=/usr/lib/$(gcc -print-multiarch)")
    apt-get install -y -q --no-install-recommends ca-certificates git libelf-dev llvm m4 pkg-config zlib1g-dev
    git clone -q --depth 1 --branch v1.3.0 https://github.com/libbpf/libbpf.git "${sources}/libbpf"
    git clone -q --depth 1 --branch v1.4.2 https://github.com/xdp-project/xdp-tools.git "${sources}/xdp-tools"
    [[ "$(git -C "${sources}/libbpf" rev-parse HEAD)" == 20c0a9e3d7e7d4aeb283eae982543c9cacc29477 &&
        "$(git -C "${sources}/xdp-tools" rev-parse HEAD)" == 009f4568dfe240c777394f79b67f512d15a5c49c ]] || {
        echo "libbpf or xdp-tools is not at the expected commit" >&2
        exit 1
    }
    make -s -C "${sources}/libbpf/src" -j "$(nproc)" install install_uapi_headers "${to[@]}"
    (cd "${sources}/xdp-tools" && ./configure && make -s libxdp && make -s libxdp_install "${to[@]}")
    ldconfig
}

describe() {
    uname -r
    cat /proc/cmdline
    lscpu | grep 'Model name'
    ethtool -i "${INTERFACE}" | grep -E '^(driver|version|firmware)'
    cat /run/xdperon-coalescing
    ethtool -l "${INTERFACE}"
    ip link show "${INTERFACE}"
    grep -E "${INTERFACE}" /proc/interrupts || true
    ethtool -S "${INTERFACE}" | grep -E 'allowance_exceeded|xsk' || true
}

aeron-setup() {
    export DEBIAN_FRONTEND=noninteractive
    apt-get install -y -q --no-install-recommends g++ git python3-venv uuid-dev
    python3 -m venv /opt/cmake # Aeron wants a later one than Ubuntu 24.04 has
    /opt/cmake/bin/pip install -q 'cmake>=3.30,<4.1'
    git clone -q --depth 1 --branch "$1" https://github.com/aeron-io/aeron.git "${AERON}"
    [[ "$(git -C "${AERON}" rev-parse HEAD)" == "$2" ]] || {
        echo "Aeron $1 is not at $2" >&2
        exit 1
    }
    /opt/cmake/bin/cmake -S "${AERON}" -B "${AERON}/build" -DCMAKE_BUILD_TYPE=Release -DAERON_TESTS=OFF \
        -DAERON_UNIT_TESTS=OFF -DAERON_SYSTEM_TESTS=OFF -DBUILD_AERON_ARCHIVE_API=OFF -DAERON_BUILD_DOCUMENTATION=OFF
    /opt/cmake/bin/cmake --build "${AERON}/build" -j "$(nproc)" \
        --target aeronmd AeronStat streaming_publisher rate_subscriber
}

transport() {
    make aeron build/aeron-ping build/content AERON="${AERON}" "CFLAGS=${OUR_CFLAGS}"
    [[ ! -d base ]] || make -C base aeron AERON="${AERON}" "CFLAGS=${OUR_CFLAGS}"
}

# Every configuration has a window for full rate and threads that never sleep, each on a core of its own.
aeron-driver() {
    local config="$1" mode=SHARED_NETWORK thread name core tree="${PWD}"
    configure "${config}"
    local settings=()
    case "${config}" in
        aeron-dedicated*) mode=DEDICATED ;;
        aeron-xdp | aeron-xdp-2q | aeron-xdp-base)
            [[ "${config}" != aeron-xdp-base ]] || tree="${PWD}/base"
            settings=("AERON_DRIVER_DYNAMIC_LIBRARIES=${tree}/build/libxdperon_aeron.so"
                AERON_UDP_CHANNEL_TRANSPORT_BINDINGS_MEDIA=xdperon_transport "XDPERON_INTERFACE=${INTERFACE}"
                "XDPERON_COPY=${XDPERON_COPY:-off}" XDPERON_REPORT=1)
            ;;
    esac
    rm -rf "${AERON_DIR}"
    : >"${AERON_LOG}"
    env "AERON_THREADING_MODE=${mode}" AERON_TERM_BUFFER_SPARSE_FILE=false \
        AERON_RCV_INITIAL_WINDOW_LENGTH=2097152 AERON_SOCKET_SO_RCVBUF=16777216 AERON_SOCKET_SO_SNDBUF=2097152 \
        AERON_SHAREDNETWORK_IDLE_STRATEGY=noop AERON_SENDER_IDLE_STRATEGY=noop AERON_RECEIVER_IDLE_STRATEGY=noop \
        "${settings[@]}" setsid "${AERON}/build/binaries/aeronmd" >>"${AERON_LOG}" 2>&1 </dev/null &
    for _ in $(seq 100); do
        [[ ! -s "${AERON_DIR}/cnc.dat" ]] || break
        sleep 0.1
    done
    sleep 0.5
    pgrep -x aeronmd >/dev/null || {
        cat "${AERON_LOG}" >&2
        return 1
    }
    for thread in "/proc/$(pgrep -x aeronmd)"/task/*; do
        name="$(<"${thread}/comm")"
        case "${name}" in
            *sender*) core=5 ;; # and the receiver, when they share a thread
            *receiver*) core=6 ;;
            *) core=7 ;;
        esac
        taskset -cp "${core}" "${thread##*/}" >/dev/null
        echo "thread ${name}: core ${core}" >>"${AERON_LOG}"
    done
    configure "${config}" # again: ENA resets its settings when an XDP program is attached
    settings >>"${AERON_LOG}"
}

aeron_client() { # aeron_client <program> <arguments>: in the background, until aeron-stop
    setsid taskset -c "${AERON_CLIENT_CORE},$((AERON_CLIENT_CORE + 1))" stdbuf -oL "$@" >"${LOG}" 2>&1 </dev/null &
    for _ in $(seq 100); do
        ! grep -qsE '^pong: ready|channel status' "${LOG}" || return 0
        sleep 0.1
    done
    cat "${LOG}" >&2
    return 1
}

aeron-pong() { # aeron-pong <this address> <ping's address>
    rm -f "${LOG}"
    aeron_client build/aeron-ping pong "aeron:udp?endpoint=$1:20123" "aeron:udp?endpoint=$2:20124"
}

aeron-ping() {
    taskset -c "${AERON_CLIENT_CORE},$((AERON_CLIENT_CORE + 1))" build/aeron-ping ping \
        "aeron:udp?endpoint=$1:20123" "aeron:udp?endpoint=$2:20124" "$3" 2 "$4" "$5"
    aeron_counters
}

aeron-subscribe() {
    rm -f "${LOG}"
    aeron_client "${AERON}/build/binaries/rate_subscriber" -c "aeron:udp?endpoint=$1:20125"
}

aeron-publish() {
    timeout 60 taskset -c "${AERON_CLIENT_CORE},$((AERON_CLIENT_CORE + 1))" \
        "${AERON}/build/binaries/streaming_publisher" -c "aeron:udp?endpoint=$1:20125" -m "$2" -L "$3" -l 0 |
        grep '^Total'
    aeron_counters
}

aeron-content() {
    timeout 90 taskset -c "${AERON_CLIENT_CORE},$((AERON_CLIENT_CORE + 1))" build/content "$@"
}

# On a sound network nearly everything goes by AF_XDP, and nothing is damaged or on another queue.
aeron-counters-check() {
    sleep 1.5 # some are brought up to date each second
    "${AERON}/build/binaries/AeronStat" -d "${AERON_DIR}" -w false | awk -F ' - ' -v copy="${XDPERON_COPY:-}" '
        $2 ~ /^xdperon: / {
            sub(/.*:/, "", $1); gsub(/[^0-9]/, "", $1); count[$2] = $1 + 0; ++shown
            printf "  %14d  %s\n", $1, $2
        }
        END {
            split("sent received", ways, " ")
            for (i in ways) {
                fast = count["xdperon: datagrams " ways[i] " by AF_XDP"]
                slow = count["xdperon: datagrams " ways[i] " by the kernel"]
                if (fast < 1000 || slow > fast / 100) { print "  too few " ways[i] " by AF_XDP"; bad = 1 }
            }
            if (count["xdperon: datagrams dropped, with a wrong checksum"]) { print "  damaged datagrams"; bad = 1 }
            if (count["xdperon: datagrams on another queue, left to the kernel"]) { print "  another queue"; bad = 1 }
            if (shown != 13) { print "  " shown + 0 " counters, not 13"; bad = 1 }
            state = count["xdperon: AF_XDP is lost 0, down 1, copying 2, zero-copy 3"]
            if (state != 3 && !(copy && state == 2)) { print "  state " state; bad = 1 }
            exit bad
        }'
}

aeron-content-stop() {
    pkill -INT -x content
}

counter() { # counter <its label>
    "${AERON}/build/binaries/AeronStat" -d "${AERON_DIR}" -w false |
        awk -F ' - ' -v label="$1" '$2 == label {sub(/.*:/, "", $1); gsub(/[^0-9]/, "", $1); print $1}'
}

milliseconds() {
    echo $(($(date +%s%N) / 1000000))
}

# Run while a stream arrives here. The driver looks at the state once a second, which is part of the times.
aeron-recover() {
    local received="xdperon: datagrams received by AF_XDP" start before changes reopened= state= now=
    [[ -x build/detach ]] || gcc -O2 -Wall -Wextra -Werror -o build/detach ec2/detach.c -lbpf
    changes="$(<"/sys/class/net/${INTERFACE}/carrier_changes")"
    echo "settings before: $(settings)"
    start="$(milliseconds)"
    build/detach "${INTERFACE}"
    while (($(milliseconds) - start < 30000)); do
        if ip link show dev "${INTERFACE}" | grep -q 'prog/xdp'; then
            reopened=$(($(milliseconds) - start))
            break
        fi
        sleep 0.01
    done
    [[ -n "${reopened}" ]] || {
        echo "the XDP program did not come back"
        return 1
    }
    sleep 1.5 # until the driver has told the state
    before="$(counter "${received}")"
    while (($(milliseconds) - start < 30000)); do
        now="$(counter "${received}")"
        ((now < before + 1000)) || break
        sleep 0.1
    done
    state="$(counter "xdperon: AF_XDP is lost 0, down 1, copying 2, zero-copy 3")"
    echo "recovery: XDP program back after ${reopened} ms, state ${state}, link changes" \
        "$(($(<"/sys/class/net/${INTERFACE}/carrier_changes") - changes)), datagrams by AF_XDP since $((now - before))"
    echo "settings after: $(settings)"
    ((now >= before + 1000 && state >= 2)) && [[ "${state}" == 3 || -n "${XDPERON_COPY:-}" ]]
}

# The driver's counters that explain a slow run.
aeron_counters() {
    { timeout 1 "${AERON}/build/binaries/AeronStat" -d "${AERON_DIR}" || true; } |
        grep -E ' - (Errors|NAK|Retransmit|Short sends|Bytes sent|Loss|xdperon)' | sort -u | sed 's/^/counter:/' || true
}

aeron-stop() {
    pkill -INT -x 'aeron-ping|rate_subscriber' || true
    sleep 0.2
    aeron_counters
    pkill -INT -x aeronmd || true
    while pgrep -x aeronmd >/dev/null; do
        sleep 0.1
    done
    cat "${AERON_LOG}"
}

# Adaptive's benchmarks (github.com/aeron-io/benchmarks), run by their own scripts. Only the driver that these start is
# ec2/harness-aeronmd in place of Aeron's, which adds the transport to it when the configuration has one.
harness-setup() {
    export DEBIAN_FRONTEND=noninteractive
    apt-get install -y -q --no-install-recommends hwloc jq numactl openjdk-17-jdk-headless openssh-client procps
    mkdir -p "${HARNESS}"
    tar -C "${HARNESS}" -xf "$1"
    ln -sf "${PWD}/ec2/harness-aeronmd" "${HARNESS}/scripts/aeron/aeronmd"
}

harness-key() {
    install -d -m 700 /root/.ssh
    [[ -s /root/.ssh/harness ]] || ssh-keygen -q -t ed25519 -N '' -C harness -f /root/.ssh/harness
    cat /root/.ssh/harness.pub
}

harness-trust() {
    install -d -m 700 /root/.ssh
    echo "$*" >>/root/.ssh/authorized_keys
}

harness-prepare() {
    local config="${1%-irq}" core awake=0 defer=
    config="${config%-touched}" # see `harness`
    [[ "$1" != *-awake && "$1" != *-defer ]] || awake=1
    [[ "$1" != *-defer ]] || defer=defer
    config="${config%-awake}"
    config="${config%-defer}"
    [[ -s /run/xdperon-interrupt ]] || cat "/proc/irq/$(interrupt)/effective_affinity_list" >/run/xdperon-interrupt
    core="$(</run/xdperon-interrupt)" # where the driver put it
    if [[ "$1" == *-irq ]]; then
        isolate "${INTERRUPT_CORE}"
        core="${INTERRUPT_CORE}"
    fi
    sleep_states "${core}" "${awake}"
    configure "${config/#harness/aeron}"
    [[ -z "${defer}" ]] || defer_interrupts
    echo "${core}" >"/proc/irq/$(interrupt)/smp_affinity_list"
    echo "${config}" >/run/xdperon-harness
    rm -rf /dev/shm/aeron
    rm -f /run/xdperon-samples /run/xdperon-ports
    echo "${3:-}" >/run/xdperon-source-port
    echo "${4:-}" >/run/xdperon-ports-peer
    if [[ -n "${3:-}" ]]; then
        [[ -x build/ports ]] || gcc -O2 -Wall -Wextra -Werror -o build/ports ec2/ports.c
        [[ -s build/source-port.so ]] ||
            gcc -O2 -Wall -Wextra -Werror -shared -fPIC -o build/source-port.so ec2/source-port.c -ldl
        if [[ -z "${4:-}" ]] && ! pgrep -x ports >/dev/null; then # not with ||: the list would keep ssh's output open
            setsid taskset -c "$(ports_core)" build/ports echo "$(this_address)" 14000 >/run/xdperon-echo.log 2>&1 </dev/null &
        fi
    fi
    setsid "${PWD}/ec2/host.sh" harness-settle "${config/#harness/aeron}" "${core}" "${2:-}" "${defer}" \
        >/run/xdperon-harness.log 2>&1 </dev/null &
}

ports_core() { # the last one, which ISOLATE should have too
    echo $(($(getconf _NPROCESSORS_ONLN) - 1))
}

this_address() {
    ip -4 -o addr show dev "${INTERFACE}" | awk '{sub("/.*", "", $4); print $4; exit}'
}

# The number of the first queue's interrupt.
interrupt() {
    awk -v name="${INTERFACE}-Tx-Rx-0" '$NF == name {sub(":", "", $1); print $1}' /proc/interrupts
}

# sleep_states <core> <1 to forbid them, 0 to allow them>: all but POLL, which is not a sleep.
sleep_states() {
    local state
    for state in "/sys/devices/system/cpu/cpu$1/cpuidle/state"[1-9]*; do
        [[ ! -e "${state}/disable" ]] || echo "$2" >"${state}/disable"
    done
}

# isolate <core>: keeps every other program off it from now on, as the kernel's isolcpus does, but without a restart.
isolate() {
    local group=/sys/fs/cgroup/xdperon-isolated
    mkdir -p "${group}"
    [[ "$(<"${group}/cpuset.cpus.partition")" != isolated ]] || return 0
    echo "$1" >"${group}/cpuset.cpus"
    echo isolated >"${group}/cpuset.cpus.partition"
    [[ "$(<"${group}/cpuset.cpus.partition")" == isolated ]] || {
        echo "core $1 is not isolated: $(<"${group}/cpuset.cpus.partition")" >&2
        return 1
    }
}

# Lets the kernel look at the queue again after 5 us instead of turning the interrupt back on, until it has found nothing
# 100 times in a row.
defer_interrupts() {
    echo 100 >"/sys/class/net/${INTERFACE}/napi_defer_hard_irqs"
    echo 5000 >"/sys/class/net/${INTERFACE}/gro_flush_timeout"
}

# harness-settle <config> <interrupt's core> [sampled] [defer]
# ENA resets its settings when an XDP program is attached, which is when the driver starts: set again in the warm-up.
harness-settle() {
    for _ in $(seq 600); do
        [[ ! -s /dev/shm/aeron/cnc.dat ]] || break
        sleep 0.1
    done
    sleep 2
    configure "$1"
    [[ -z "${4:-}" ]] || defer_interrupts
    echo "$2" >"/proc/irq/$(interrupt)/smp_affinity_list"
    settings
    echo "interrupt: core $2, sleep states off: $(cat "/sys/devices/system/cpu/cpu$2/cpuidle/state"*/disable | tr -d '\n')," \
        "deferred $(<"/sys/class/net/${INTERFACE}/napi_defer_hard_irqs") times" \
        "for $(<"/sys/class/net/${INTERFACE}/gro_flush_timeout") ns"
    grep -hE '^aeron\.(file\.page|term\.buffer\.sparse|pre\.touch)' \
        "${HARNESS}/scripts/aeron/benchmark.properties" | tr '\n' ' '
    echo
    local thread driver # not the shells and ssh that have its name in their commands
    driver="$(pgrep -xn aeronmd || pgrep -fn '^[^ ]*/java .*io.aeron.driver.MediaDriver')"
    for thread in "/proc/${driver}"/task/*; do
        echo "thread $(<"${thread}/comm"): $(taskset -cp "${thread##*/}" | sed 's/.*: /cores /')"
    done
    # From here it is some 8 s of warm-up at a low rate and then the 10 s that are measured.
    [[ ! -s /run/xdperon-ports-peer || -z "$(</run/xdperon-ports-peer)" ]] ||
        taskset -c "$(ports_core)" build/ports ping "$(this_address)" "$(</run/xdperon-ports-peer)" 14000 42000 20 100 19 \
            >/run/xdperon-ports 2>&1 &
    [[ "${3:-}" != sampled ]] || sample "${driver}" "$2" >/run/xdperon-samples 2>&1
    wait
}

# sample <driver> <interrupt's core>: once a second until it ends, what the interface and Aeron have counted, how far
# each stage has got, and how that core has spent its time. Runs on the cores that are left over, as all but the pinned threads do.
sample() {
    while kill -0 "$1" 2>/dev/null; do
        echo "sample ${EPOCHREALTIME}"
        echo "interface $(<"/sys/class/net/${INTERFACE}/statistics/tx_packets")" \
            "$(<"/sys/class/net/${INTERFACE}/statistics/rx_packets")"
        echo "interrupt $(<"/proc/irq/$(interrupt)/effective_affinity_list") $(grep "^cpu$2 " /proc/stat)"
        # How often it has entered each sleep state: POLL, C1, C1E, C6. Waking from the last takes long.
        echo "sleeps $(cat "/sys/devices/system/cpu/cpu$2/cpuidle/state"*/usage 2>/dev/null | tr '\n' ' ')"
        timeout 1 "${AERON}/build/binaries/AeronStat" -d /dev/shm/aeron -w false 2>/dev/null |
            grep -E ' - (Bytes (sent|received)|NAKs|Retransmits|Status Mess|Sender flow|[A-Z][a-z]+ (max|work) cycle|(pub|snd|sub|rcv)-|xdperon: (datagrams|times))' ||
            true
        echo "clock $(awk '/^cpu MHz/ {printf "%d ", $4}' /proc/cpuinfo)" # of each core, in MHz
        echo "threads $(ps -L -o psr=,pcpu=,comm= -p "$(pgrep -fn '^[^ ]*java .*io\.aeron\.benchmarks\.')" 2>/dev/null |
            sort -k2 -rn | head -3 | tr -s '\n ' '; ')" # the application's busiest: core, share, name
        # Pages used for the first time, and those of them read from a disk: by the driver, then by the application.
        echo "faults $(faults "$1") $(faults "$(pgrep -fn '^[^ ]*java .*io\.aeron\.benchmarks\.')")"
        sleep 1
    done
}

faults() { # faults <process, or nothing>
    cat "/proc/${1:-none}/stat" 2>/dev/null |
        awk '{sub(/.*\) /, ""); print $8, $10; found = 1} END {if (!found) print "- -"}'
}

harness-ports() {
    cat /run/xdperon-ports
}

harness-samples() {
    cat /run/xdperon-samples
}

# What the last run left on this host: the settings and threads as they were, and what the server's side printed.
harness-log() {
    cat /run/xdperon-harness.log
    grep -shE '^(xdp|aeron):|ERROR|WARN' /tmp/benchmarks-server.log || true
}

harness() { # harness <config> <rate> <bytes> <warm-up seconds> <seconds> <pong's address> <this address>
    local driver=c java cores side
    [[ "$1" != harness-java* ]] || driver=java
    java="$(dirname "$(dirname "$(readlink -f "$(command -v java)")")")"
    # The conductor's, sender's, receiver's and client's cores, and those for the rest.
    local last
    last="$(ports_core)"
    [[ -z "$(cat /run/xdperon-source-port 2>/dev/null)" ]] || last=$((last - 1)) # that one is for ports.c
    read -r -a cores <<<"${HARNESS_CORES:-7 5 6 8 9-${last}}"
    for side in CLIENT SERVER; do
        export "SSH_${side}_USER=root" "SSH_${side}_KEY_FILE=/root/.ssh/harness" "${side}_JAVA_HOME=${java}" \
            "${side}_BENCHMARKS_PATH=${HARNESS}" "${side}_CPU_NODE=0" "${side}_DRIVER_CONDUCTOR_CPU_CORE=${cores[0]}" \
            "${side}_DRIVER_SENDER_CPU_CORE=${cores[1]}" "${side}_DRIVER_RECEIVER_CPU_CORE=${cores[2]}" \
            "${side}_NON_ISOLATED_CPU_CORES=${cores[4]}" "${side}_AERON_DPDK_GATEWAY_IPV4_ADDRESS=" \
            "${side}_AERON_DPDK_LOCAL_IPV4_ADDRESS=" "${side}_SOURCE_CHANNEL=aeron:udp?endpoint=$7:13100|interface=$7/24" \
            "${side}_DESTINATION_CHANNEL=aeron:udp?endpoint=$6:13000|interface=$6/24"
    done
    export CLIENT_LOAD_TEST_RIG_MAIN_CPU_CORE="${cores[3]}" SERVER_ECHO_CPU_CORE="${cores[3]}" \
        SSH_CLIENT_NODE="$7" SSH_SERVER_NODE="$6" RUNS=1 MESSAGE_RATE="$2" MESSAGE_LENGTH="$3" \
        WARMUP_ITERATIONS="$4" ITERATIONS="$5"
    unset AERON_DIR # theirs is /dev/shm/aeron
    # Aeron's buffers get all their memory at the start, and not as they are first used.
    [[ "$1" != *-touched ]] || export AERON_TERM_BUFFER_SPARSE_FILE=false AERON_PRE_TOUCH_MAPPED_MEMORY=true
    "${HARNESS}/scripts/aeron/remote-echo-benchmarks" --client-drivers "${driver}" --server-drivers "${driver}" \
        --context "$1" --download-dir "${HARNESS}/results"
}

command="$1"
shift
case "${command}" in
    aeron-setup | aeron-driver | aeron-pong | aeron-ping | aeron-subscribe | aeron-publish | aeron-content | \
        aeron-counters-check | aeron-recover | aeron-content-stop | aeron-stop | harness-setup | \
        harness-key | harness-trust | harness-prepare | harness-settle | harness-log | harness-samples | harness-ports | harness)
        "${command}" "$@"
        ;;
    driver | setup | transport | ping | pong | stop | describe) "${command}" "$@" ;;
    *) echo "unknown command ${command}" >&2 && exit 2 ;;
esac
