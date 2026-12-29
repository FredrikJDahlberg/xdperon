#!/bin/bash
# The part of session.sh that runs on an instance, as root.
#
#   host.sh driver <tag> <commit>     swaps the kernel's ENA driver for that release of Amazon's, which has zero-copy
#   host.sh setup     packages, build, and the interface, which ssh shares
#   host.sh ping|pong <config> [xdperon-ping options]
#   host.sh stop                      ends pong and prints its output
#   host.sh describe                  what the results depend on
set -euo pipefail

cd "$(dirname "$0")/.."
PING=build/xdperon-ping
CORE=4 # the driver puts a single queue's interrupts on one of the first cores
LOG=/run/xdperon-pong.log
[[ ! -f /run/xdperon-interface ]] || INTERFACE="$(cat /run/xdperon-interface)"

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
    echo "${INTERFACE}" >/run/xdperon-interface

    systemctl disable --now irqbalance 2>/dev/null || true
    sysctl -q -w net.core.rmem_max=16777216 net.core.wmem_max=16777216
    ethtool -c "${INTERFACE}" >/run/xdperon-coalescing # as it came
    ip link set "${INTERFACE}" mtu 1500
    ethtool -L "${INTERFACE}" combined 1
    describe
}

# The interface's settings for a configuration, set before every run so that none carries over.
configure() {
    local usecs_rx usecs_tx adaptive defer=0 flush=0 busy_read=0
    usecs_rx="$(awk '/^rx-usecs:/ {print $2}' /run/xdperon-coalescing)"
    usecs_tx="$(awk '/^tx-usecs:/ {print $2}' /run/xdperon-coalescing)"
    adaptive="$(awk '/^Adaptive RX:/ {print $3}' /run/xdperon-coalescing)"
    case "$1" in
        udp) ;;
        udp-tuned | udp-poll | xdp | xdp-poll | xdp-copy)
            usecs_rx=0 usecs_tx=0 adaptive=off
            ;;
        udp-read)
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
        xdp) echo "--transport xdp" ;;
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

describe() {
    uname -r
    lscpu | grep 'Model name'
    ethtool -i "${INTERFACE}" | grep -E '^(driver|version|firmware)'
    cat /run/xdperon-coalescing
    ethtool -l "${INTERFACE}"
    ip link show "${INTERFACE}"
    grep -E "${INTERFACE}" /proc/interrupts || true
    ethtool -S "${INTERFACE}" | grep -E 'allowance_exceeded|xsk' || true
}

command="$1"
shift
case "${command}" in
    driver | setup | ping | pong | stop | describe) "${command}" "$@" ;;
    *) echo "unknown command ${command}" >&2 && exit 2 ;;
esac
