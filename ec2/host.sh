#!/bin/bash
# The part of session.sh that runs on an instance, as root.
#
#   host.sh keep <MAC address>        keeps Ubuntu's own network set-up off the second interface; the first of all
#   host.sh driver <tag> <commit>     swaps the kernel's ENA driver for that release of Amazon's, which has zero-copy
#   host.sh setup     packages, build, and the interface, which ssh shares
#   host.sh setup <MAC address> <address/length>   the same with a second interface, which is given that address
#   host.sh dpdk-setup <commit>       DPDK, that commit of its kernel modules, and xdperon-ping with it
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
#   host.sh aeron-stop                             ends all of Aeron and prints the driver's output
set -euo pipefail

cd "$(dirname "$0")/.."
PING=build/xdperon-ping
CORE=4 # the driver puts a single queue's interrupts on one of the first cores
LOG=/run/xdperon-pong.log
AERON=/usr/local/src/aeron
AERON_LOG=/run/xdperon-aeron.log
AERON_CLIENT_CORE=8 # 5 to 7 are the driver's
export AERON_DIR=/dev/shm/xdperon
[[ ! -f /run/xdperon-interface ]] || INTERFACE="$(cat /run/xdperon-interface)"
DPDK_PING=build/xdperon-ping-dpdk
KMODS=/usr/local/src/dpdk-kmods
SECOND_ADDRESS= # of the second interface, and its place on the PCI bus
PCI=
[[ ! -f /run/xdperon-second ]] || read -r SECOND_ADDRESS PCI </run/xdperon-second

# cloud-init sets the whole network up again when an interface appears, which is at each change of its driver too: ssh's
# interface loses its address for a moment, and it takes seconds of processor time.
keep() {
    cloud-init status --wait >/dev/null || true
    sleep 5 # the interface has just been attached, and what that started must be over
    systemctl mask --now cloud-init-hotplugd.socket
    while systemctl -q is-active cloud-init-hotplugd.service; do
        sleep 0.5
    done
    # Before netplan's file for it in the order of names.
    printf '[Match]\nPermanentMACAddress=%s\n[Link]\nUnmanaged=yes\n' "$1" >/etc/systemd/network/00-xdperon.network
    networkctl reload
}

# The swap takes the network away for some seconds, so it runs on its own and falls back to the kernel's driver.
driver() {
    local tag="$1" commit="$2" source=/usr/local/src/amzn-drivers
    export DEBIAN_FRONTEND=noninteractive
    cloud-init status --wait >/dev/null || true
    apt-get update -q
    apt-get install -y -q --no-install-recommends gcc git libc6-dev make "linux-headers-$(uname -r)"
    git clone -q --depth 1 --branch "${tag}" https://github.com/amzn/amzn-drivers.git "${source}"
    [[ "$(git -C "${source}" rev-parse HEAD)" == "${commit}" ]] || {
        echo "${tag} is not at ${commit}" >&2
        exit 1
    }
    make -C "${source}/kernel/linux/ena" -j "$(nproc)"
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
    apt-get install -y -q --no-install-recommends clang ethtool gcc iproute2 libbpf-dev libc6-dev libxdp-dev \
        linux-libc-dev make
    make clean all unit CFLAGS="-O2 -g" || make clean all # the unit tests want libasan, which gcc may not bring

    INTERFACE="$(ip -o route show default | awk '{print $5; exit}')"
    [[ -z "${1:-}" ]] || second_interface "$1" "$2"
    echo "${INTERFACE}" >/run/xdperon-interface

    systemctl disable --now irqbalance 2>/dev/null || true
    sysctl -q -w net.core.rmem_max=16777216 net.core.wmem_max=16777216
    ethtool -c "${INTERFACE}" >/run/xdperon-coalescing # as it came
    ip link set "${INTERFACE}" mtu 1500
    ethtool -L "${INTERFACE}" combined 1
    describe
}

second_interface() { # second_interface <MAC address> <address/length>
    INTERFACE=
    for _ in $(seq 60); do # it is attached while the instance starts
        INTERFACE="$(ip -br link | awk -v mac="$1" '$3 == mac {print $1; exit}')"
        [[ -z "${INTERFACE}" ]] || break
        sleep 1
    done
    [[ -n "${INTERFACE}" ]] || {
        echo "no interface has the address $1" >&2
        exit 1
    }
    SECOND_ADDRESS="$2"
    PCI="$(basename "$(readlink -f "/sys/class/net/${INTERFACE}/device")")"
    echo "${SECOND_ADDRESS} ${PCI}" >/run/xdperon-second
    raise_second
}

raise_second() {
    ip addr flush dev "${INTERFACE}"
    ip addr add "${SECOND_ADDRESS}" dev "${INTERFACE}"
    ip link set "${INTERFACE}" up
    for _ in $(seq 100); do
        [[ "$(<"/sys/class/net/${INTERFACE}/operstate")" != up ]] || return 0
        sleep 0.1
    done
    echo "${INTERFACE} does not come up" >&2
    return 1
}

dpdk-setup() {
    export DEBIAN_FRONTEND=noninteractive
    [[ -n "${PCI}" ]] || {
        echo "DPDK would take the interface that ssh uses: setup needs a second one" >&2
        exit 1
    }
    apt-get install -y -q --no-install-recommends dpdk git libdpdk-dev "linux-headers-$(uname -r)" pkg-config
    git clone -q https://dpdk.org/git/dpdk-kmods "${KMODS}"
    git -C "${KMODS}" checkout -q "$1"
    make -C "/lib/modules/$(uname -r)/build" "M=${KMODS}/linux/igb_uio" modules
    modprobe uio
    # ENA sends with less delay when its memory is mapped write-combined, which vfio-pci does not do.
    insmod "${KMODS}/linux/igb_uio/igb_uio.ko" wc_activate=1
    sysctl -q -w vm.nr_hugepages=256
    (($(awk '/^HugePages_Free:/ {print $2}' /proc/meminfo) >= 64)) || {
        echo "too few hugepages" >&2
        exit 1
    }
    make dpdk
    use_driver igb_uio # to find out now whether it can be taken and given back
    use_driver ena
}

# Gives the second interface to DPDK's kernel module or back to the kernel's driver, unless that has it already.
use_driver() { # use_driver <igb_uio|ena>
    [[ -n "${PCI}" ]] || return 0
    local now=
    [[ ! -e "/sys/bus/pci/devices/${PCI}/driver" ]] ||
        now="$(basename "$(readlink -f "/sys/bus/pci/devices/${PCI}/driver")")"
    if [[ "${now}" != "$1" ]]; then
        [[ "$1" == ena ]] || ip link set "${INTERFACE}" down # or dpdk-devbind.py takes it to be in use
        dpdk-devbind.py --bind="$1" "${PCI}"
        [[ "$(basename "$(readlink -f "/sys/bus/pci/devices/${PCI}/driver")")" == "$1" ]] || {
            echo "${PCI} is not bound to $1" >&2
            return 1
        }
        if [[ "$1" == ena ]]; then
            for _ in $(seq 100); do # udev gives it its name
                [[ ! -e "/sys/class/net/${INTERFACE}" ]] || break
                sleep 0.1
            done
            udevadm settle
        fi
    fi
    [[ "$1" != ena ]] || raise_second
}

# The second interface's interrupts, away from the cores that are measured: they are new each time that it changes
# drivers, and may be on any core.
place_interrupts() {
    [[ -n "${PCI}" ]] || return 0
    local irq
    for irq in "/sys/bus/pci/devices/${PCI}/msi_irqs"/*; do
        echo 1 >"/proc/irq/${irq##*/}/smp_affinity_list" 2>/dev/null || true # some are not in use
    done
}

# The interface's settings for a configuration, set before every run so that none carries over.
configure() {
    local usecs_rx usecs_tx adaptive defer=0 flush=0 busy_read=0 queues=1
    if [[ "$1" == dpdk || "$1" == dpdk-large ]]; then
        [[ -n "${PCI}" ]] || {
            echo "DPDK needs a second interface" >&2
            exit 2
        }
        use_driver igb_uio # and the kernel has no more to set
        return
    fi
    use_driver ena
    usecs_rx="$(awk '/^rx-usecs:/ {print $2}' /run/xdperon-coalescing)"
    usecs_tx="$(awk '/^tx-usecs:/ {print $2}' /run/xdperon-coalescing)"
    adaptive="$(awk '/^Adaptive RX:/ {print $3}' /run/xdperon-coalescing)"
    case "$1" in
        udp) ;;
        udp-tuned | udp-poll | xdp | xdp-2q | xdp-poll | xdp-copy | aeron-udp | aeron-dedicated | aeron-xdp | \
            aeron-xdp-2q | aeron-xdp-base)
            usecs_rx=0 usecs_tx=0 adaptive=off
            ;;
        udp-read | aeron-read | aeron-dedicated-read)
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
    place_interrupts
}

options() {
    [[ "$1" == dpdk* ]] || echo "--interface ${INTERFACE}"
    case "$1" in
        dpdk) echo "--transport dpdk --device ${PCI} --local-ip ${SECOND_ADDRESS%/*}" ;;
        # Hands the card up to 224 bytes of a packet with its descriptor, and not 96: it need not fetch small ones then.
        dpdk-large) echo "--transport dpdk --device ${PCI},large_llq_hdr=1 --local-ip ${SECOND_ADDRESS%/*}" ;;
        udp | udp-tuned | udp-read) echo "--transport udp" ;;
        udp-poll) echo "--transport udp --busy-poll 50" ;;
        xdp | xdp-2q) echo "--transport xdp" ;;
        xdp-poll) echo "--transport xdp --busy-poll 50" ;;
        xdp-copy) echo "--transport xdp --copy on" ;;
    esac
}

settings() {
    [[ -e "/sys/class/net/${INTERFACE}" ]] || {
        echo "${PCI} is DPDK's"
        return
    }
    ethtool -c "${INTERFACE}" | awk '/^Adaptive RX|^rx-usecs:|^tx-usecs:/ {gsub("\t", " "); printf "%s  ", $0} END {print ""}'
}

ping() {
    local config="$1"
    shift
    configure "${config}"
    [[ "${config}" != dpdk* ]] || PING="${DPDK_PING}"
    # Again during the warm-up: ENA resets its settings when an XDP program is attached.
    { sleep 1 && configure "${config}" && settings; } &
    # shellcheck disable=SC2046 # a list of options
    taskset -c "${CORE}" "${PING}" ping $(options "${config}") "$@"
    wait
}

pong() {
    local config="$1"
    shift
    configure "${config}"
    [[ "${config}" != dpdk* ]] || PING="${DPDK_PING}"
    rm -f "${LOG}" # or the last run's "ready" would do
    # shellcheck disable=SC2046
    setsid taskset -c "${CORE}" "${PING}" pong $(options "${config}") "$@" \
        >>"${LOG}" 2>&1 </dev/null &
    for _ in $(seq 200); do # DPDK may wait nine seconds for the link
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
    local name='xdperon-ping.*' # and xdperon-ping-dpdk, of which the kernel keeps 15 characters
    pkill -INT -x "${name}" || true
    while pgrep -x "${name}" >/dev/null; do
        sleep 0.1
    done
    cat "${LOG}"
}

describe() {
    use_driver ena
    uname -r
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
    make aeron build/aeron-ping build/content AERON="${AERON}"
    [[ ! -d base ]] || make -C base aeron AERON="${AERON}"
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
    "${AERON}/build/binaries/AeronStat" -d "${AERON_DIR}" -w false | awk -F ' - ' '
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
            if (shown != 11) { print "  " shown + 0 " counters, not 11"; bad = 1 }
            exit bad
        }'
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

command="$1"
shift
case "${command}" in
    aeron-setup | aeron-driver | aeron-pong | aeron-ping | aeron-subscribe | aeron-publish | aeron-content | \
        aeron-counters-check | aeron-stop)
        "${command}" "$@"
        ;;
    keep | driver | setup | dpdk-setup | transport | ping | pong | stop | describe) "${command}" "$@" ;;
    *) echo "unknown command ${command}" >&2 && exit 2 ;;
esac
