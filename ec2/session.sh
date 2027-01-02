#!/bin/bash
# Compares UDP and AF_XDP between two EC2 instances. Costs money from `up` until `down`.
#
#   ec2/session.sh plan     what `up` would create, checked against AWS; creates nothing
#   ec2/session.sh up       a network and two instances, set up and built
#   ec2/session.sh run      the comparison; can be repeated
#   ec2/session.sh aeron    Aeron over each transport: round trips at each rate, then one stream as fast as it goes
#   ec2/session.sh limit    climbs from a rate in small steps until Aeron falls behind, for each of LIMITS
#   ec2/session.sh contents compares every byte of Aeron's messages over AF_XDP, both ways; checks the counters
#   ec2/session.sh recover  takes the XDP program off under a stream, on either host in turn, and shows how long AF_XDP
#                           is gone, whether the link went down, and how long pings by the kernel went unanswered
#   ec2/session.sh harness  Adaptive's own echo benchmark over each transport, run by their scripts
#   ec2/session.sh starts   the same benchmark started afresh many times and run briefly, to find starts that stay slow.
#                           Samples the counters of both hosts each second, to see where such a start falls behind
#   ec2/session.sh ports    starts over AF_XDP with a source port each, and pings from other ports beside them, to see
#                           whether a slow start is slow for its ports or for all. Needs the last core in ISOLATE too
#   ec2/session.sh down     removes what `up` created, but for its placement group, which is free
#
#   TYPE=c6in.8xlarge  CORES=16  AZ=us-east-1a  MINUTES=45 (the instances terminate themselves after this)
#   RELEASE=24.04      of Ubuntu, or 22.04
#   ISOLATE=5-8        cores that the kernel keeps for what is pinned there, after a restart during `up` (default: none).
#                      These are the media driver's and the client's in `aeron` and `harness`
#   RATES="100000"  REPEATS=5  SECONDS_EACH=10  CONFIGS="udp udp-tuned udp-poll xdp xdp-poll"
#   ENA_DRIVER="ena_linux_3.0.0 443c002ee8f2e195457414026880806d6a91a788"   a release and commit of Amazon's driver to
#                      build and load at `up`, for zero-copy (default: the kernel's own)
#   ALLOW_COPY=1       run even where the driver has no zero-copy
#   AERON="1.54.4 ae882895af221bb397874f70c426fd7d73977399"   a release and commit of Aeron to build at `up`
#   AERON_CONFIGS="aeron-udp aeron-read aeron-dedicated aeron-dedicated-read aeron-xdp"  STREAM=20000000 (0 for none)
#   LIMITS="aeron-xdp:4000000:100000 aeron-udp:800000:40000"   configuration, first rate, step   CLIMBS=3
#   CONTENTS_CONFIGS="aeron-xdp"
#   The configurations xdp-2q and aeron-xdp-2q give the interface two queues; all others have one.
#   HARNESS=<archive>  Adaptive's benchmarks (github.com/aeron-io/benchmarks), as their `gradlew deployTar` builds them,
#                      to set up at `up` for `harness`. Needs AERON too. Tested with their commit 53577e1
#   HARNESS_CONFIGS="harness-java harness-udp harness-xdp"  HARNESS_RATES="100K 1M"  HARNESS_BYTES=288
#                      With -irq after it, a configuration has the card's interrupts on an isolated core; with -awake,
#                      that core never sleeps; with -defer, NAPI deferral as well, which AF_XDP does not stand on ENA;
#                      with -touched, Aeron's buffers get all their memory at the start, not as they are first used
#                      `harness` keeps to the run lengths of their script: REPEATS=3  WARMUP=30  SECONDS_EACH=60
#                      `starts` has its own: REPEATS=30  WARMUP=10  SECONDS_EACH=10, at 1M, of harness-udp and harness-xdp
#   BASE=<commit>      builds that version of the transport too, at `up`, for the configuration aeron-xdp-base
set -euo pipefail

TYPE="${TYPE:-c6in.8xlarge}"
CORES="${CORES:-16}"
AZ="${AZ:-us-east-1a}"
export AWS_REGION="${AZ%?}" AWS_DEFAULT_REGION="${AZ%?}" AWS_PAGER=
MINUTES="${MINUTES:-45}"
RATES="${RATES:-100000}"
case "${1:-}" in
    harness) # as Adaptive's script has them: leave these alone, for results that compare with theirs
        REPEATS="${REPEATS:-3}" WARMUP="${WARMUP:-30}" SECONDS_EACH="${SECONDS_EACH:-60}"
        ;;
    starts)
        REPEATS="${REPEATS:-30}" WARMUP="${WARMUP:-10}" SECONDS_EACH="${SECONDS_EACH:-10}"
        HARNESS_RATES="${HARNESS_RATES:-1M}" HARNESS_CONFIGS="${HARNESS_CONFIGS:-harness-udp harness-xdp}"
        ;;
esac
REPEATS="${REPEATS:-5}"
SECONDS_EACH="${SECONDS_EACH:-10}"
CONFIGS="${CONFIGS:-udp udp-tuned udp-poll xdp xdp-poll}"
AERON_CONFIGS="${AERON_CONFIGS:-aeron-udp aeron-read aeron-dedicated aeron-dedicated-read aeron-xdp}"
STREAM="${STREAM:-20000000}"
LIMITS="${LIMITS:-aeron-xdp:4000000:100000 aeron-udp:800000:40000}"
CLIMBS="${CLIMBS:-3}"
CONTENTS="${CONTENTS:-20000000}"
HARNESS_CONFIGS="${HARNESS_CONFIGS:-harness-java harness-udp harness-xdp}"
HARNESS_RATES="${HARNESS_RATES:-100K 1M}"
HARNESS_BYTES="${HARNESS_BYTES:-288}"
CONTENTS_CONFIGS="${CONTENTS_CONFIGS:-aeron-xdp}"

NAME=xdperon
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
WORK="${ROOT}/build/ec2"
STATE="${WORK}/state"
RELEASE="${RELEASE:-24.04}"
DISK=gp3
[[ "${RELEASE}" != 22.04 ]] || DISK=gp2 # only in the image's name
AMI_PARAMETER="/aws/service/canonical/ubuntu/server/${RELEASE}/stable/current/amd64/hvm/ebs-${DISK}/ami-id"

die() {
    echo "session.sh: $*" >&2
    exit 1
}

# What is being measured, for the results.
versions() {
    local changes='' base=''
    [[ -z "$(git -C "${ROOT}" status --porcelain)" ]] || changes=" with changes"
    [[ -z "${BASE:-}" ]] || base=", base $(git -C "${ROOT}" rev-parse --short "${BASE}^{commit}")"
    echo "$(git -C "${ROOT}" rev-parse --short HEAD)${changes}${base}"
}

tags() {
    echo "ResourceType=$1,Tags=[{Key=project,Value=${NAME}},{Key=Name,Value=${NAME}}]"
}

# Each id is written down as soon as it exists, so `down` finds it even when `up` fails half way.
remember() {
    [[ -n "$2" && "$2" != None ]] || die "AWS returned no id for $1"
    echo "$1=$2" >>"${STATE}"
    eval "$1=\$2"
}

load_state() {
    [[ -s "${STATE}" ]] || die "no session: ${STATE} is missing"
    # shellcheck disable=SC1090
    source "${STATE}"
}

on() { # on <public address> <command>
    local host="$1"
    shift
    ssh -i "${WORK}/key" -o BatchMode=yes -o StrictHostKeyChecking=accept-new -o ConnectTimeout=5 \
        -o UserKnownHostsFile="${WORK}/known_hosts" -o LogLevel=ERROR \
        -o ControlMaster=auto -o ControlPersist=120 -o ControlPath="/tmp/xdperon-%C" "ubuntu@${host}" "$@"
}

run_instances() { # run_instances <extra arguments>
    aws ec2 run-instances --instance-type "${TYPE}" --count 2 \
        --cpu-options "CoreCount=${CORES},ThreadsPerCore=1" \
        --instance-initiated-shutdown-behavior terminate \
        --block-device-mappings 'DeviceName=/dev/sda1,Ebs={VolumeSize=10,VolumeType=gp3,DeleteOnTermination=true}' \
        --tag-specifications "$(tags instance)" "$(tags volume)" "$@"
}

# What an instance does at its first start. Its end is planned again after each start, as a restart forgets that.
user_data() {
    local end
    end=$(($(date +%s) + MINUTES * 60))
    cat <<EOF
#!/bin/bash
cat >/usr/local/sbin/xdperon-end <<'END'
#!/bin/bash
left=\$(((${end} - \$(date +%s)) / 60))
shutdown -h "+\$((left > 0 ? left : 0))"
END
chmod +x /usr/local/sbin/xdperon-end
cat >/etc/systemd/system/xdperon-end.service <<'END'
[Service]
Type=oneshot
ExecStart=/usr/local/sbin/xdperon-end
[Install]
WantedBy=multi-user.target
END
systemctl enable xdperon-end.service
/usr/local/sbin/xdperon-end
EOF
    [[ -n "${ISOLATE:-}" ]] || return 0
    cat <<EOF
cat >/etc/default/grub.d/99-xdperon.cfg <<'END'
GRUB_CMDLINE_LINUX_DEFAULT="\$GRUB_CMDLINE_LINUX_DEFAULT isolcpus=managed_irq,domain,${ISOLATE} rcu_nocbs=${ISOLATE}"
END
update-grub
reboot
EOF
}

plan() {
    aws sts get-caller-identity --query Account --output text >/dev/null || die "sign in first: aws login"
    echo "running or stopped instances in the account, of any project:"
    aws ec2 describe-instances --filters Name=instance-state-name,Values=pending,running,stopping,stopped \
        --query 'Reservations[].Instances[].[InstanceId,InstanceType,State.Name]' --output text
    echo "vCPU quota: $(aws service-quotas get-service-quota --service-code ec2 --quota-code L-1216C47A \
        --query Quota.Value --output text), needed: $((CORES * 4))"
    echo "${TYPE} offered in ${AZ}: $(aws ec2 describe-instance-type-offerings --location-type availability-zone \
        --filters "Name=instance-type,Values=${TYPE}" "Name=location,Values=${AZ}" \
        --query 'length(InstanceTypeOfferings)' --output text) (1 is yes)"
    echo "image: $(aws ssm get-parameter --name "${AMI_PARAMETER}" --query Parameter.Value --output text)"
    echo "would build: $(versions)"
    echo "would launch: 2 x ${TYPE} in ${AZ}, terminating themselves after ${MINUTES} minutes"
}

up() {
    [[ ! -s "${STATE}" ]] || die "a session exists already: run down first (${STATE})"
    [[ -z "${BASE:-}" ]] || git -C "${ROOT}" rev-parse --quiet --verify "${BASE}^{commit}" >/dev/null ||
        die "no commit ${BASE}"
    [[ -z "${HARNESS:-}" || -n "${AERON:-}" && -s "${HARNESS}" ]] || die "HARNESS needs AERON, and to be a file"
    mkdir -p "${WORK}"
    rm -f "${WORK}/key" "${WORK}/known_hosts"
    local ami my_ip
    ami="$(aws ssm get-parameter --name "${AMI_PARAMETER}" --query Parameter.Value --output text)"
    my_ip="$(curl -fsS https://checkip.amazonaws.com)"

    (umask 077 && aws ec2 create-key-pair --key-name "${NAME}" --key-type ed25519 \
        --tag-specifications "$(tags key-pair)" --query KeyMaterial --output text >"${WORK}/key")
    remember KEY "${NAME}"
    remember VPC "$(aws ec2 create-vpc --cidr-block 10.97.0.0/16 --tag-specifications "$(tags vpc)" \
        --query Vpc.VpcId --output text)"
    remember GATEWAY "$(aws ec2 create-internet-gateway --tag-specifications "$(tags internet-gateway)" \
        --query InternetGateway.InternetGatewayId --output text)"
    aws ec2 attach-internet-gateway --internet-gateway-id "${GATEWAY}" --vpc-id "${VPC}"
    remember SUBNET "$(aws ec2 create-subnet --vpc-id "${VPC}" --cidr-block 10.97.0.0/24 \
        --availability-zone "${AZ}" --tag-specifications "$(tags subnet)" --query Subnet.SubnetId --output text)"
    local routes
    routes="$(aws ec2 describe-route-tables --filters "Name=vpc-id,Values=${VPC}" \
        --query 'RouteTables[0].RouteTableId' --output text)"
    aws ec2 create-route --route-table-id "${routes}" --destination-cidr-block 0.0.0.0/0 \
        --gateway-id "${GATEWAY}" >/dev/null
    remember GROUP "$(aws ec2 create-security-group --group-name "${NAME}" --description "${NAME}" --vpc-id "${VPC}" \
        --tag-specifications "$(tags security-group)" --query GroupId --output text)"
    aws ec2 authorize-security-group-ingress --group-id "${GROUP}" --protocol tcp --port 22 \
        --cidr "${my_ip}/32" >/dev/null
    aws ec2 authorize-security-group-ingress --group-id "${GROUP}" --protocol=-1 --source-group "${GROUP}" >/dev/null
    # Kept between sessions: it is free, and an account's policy may forbid deleting it.
    aws ec2 describe-placement-groups --group-names "${NAME}" >/dev/null 2>&1 ||
        aws ec2 create-placement-group --group-name "${NAME}" --strategy cluster \
            --tag-specifications "$(tags placement-group)" >/dev/null

    user_data >"${WORK}/user-data"
    local ids
    ids="$(run_instances --image-id "${ami}" --key-name "${NAME}" --subnet-id "${SUBNET}" \
        --security-group-ids "${GROUP}" --associate-public-ip-address \
        --placement "GroupName=${NAME},AvailabilityZone=${AZ}" --user-data "file://${WORK}/user-data" \
        --query 'Instances[].InstanceId' --output text)"
    remember VERSIONS "'$(versions)'"
    remember PING_ID "$(echo "${ids}" | awk '{print $1}')"
    remember PONG_ID "$(echo "${ids}" | awk '{print $2}')"
    # shellcheck disable=SC2153 # set by remember
    aws ec2 wait instance-running --instance-ids "${PING_ID}" "${PONG_ID}"
    remember PING_HOST "$(address "${PING_ID}" PublicIpAddress)"
    remember PONG_HOST "$(address "${PONG_ID}" PublicIpAddress)"
    remember PING_IP "$(address "${PING_ID}" PrivateIpAddress)"
    remember PONG_IP "$(address "${PONG_ID}" PrivateIpAddress)"

    set_up "${PING_HOST}" >"${WORK}/setup-ping.log" 2>&1 &
    local first=$!
    set_up "${PONG_HOST}" >"${WORK}/setup-pong.log" 2>&1 & # not "set_up || die", which would go on after an error
    local second=$! failed=
    wait "${first}" || failed="${WORK}/setup-ping.log"
    wait "${second}" || failed="${failed} ${WORK}/setup-pong.log"
    [[ -z "${failed}" ]] || die "set-up failed: ${failed}"
    if [[ -n "${HARNESS:-}" ]]; then
        local key
        key="$(on "${PING_HOST}" "sudo xdperon/ec2/host.sh harness-key")"
        both "harness-trust ${key}"
        remember HARNESS_READY 1
    fi
    echo "ready: ${PING_HOST} and ${PONG_HOST}"
}

address() { # address <instance> <PublicIpAddress|PrivateIpAddress>
    aws ec2 describe-instances --instance-ids "$1" --query "Reservations[0].Instances[0].$2" --output text
}

set_up() { # set_up <public address>
    local attempt
    for attempt in $(seq 80); do
        on "$1" "grep -q '${ISOLATE:+isolcpus=managed_irq,domain,${ISOLATE} }' /proc/cmdline" 2>/dev/null && break
        [[ "${attempt}" -lt 80 ]] || die "$1 does not answer ssh${ISOLATE:+, or has not isolated its cores}"
        on "$1" -O exit 2>/dev/null || true # a restart breaks the shared connection
        sleep 3
    done
    on "$1" "timeout 60 bash -c 'until test -e /run/systemd/shutdown/scheduled; do sleep 1; done'" ||
        die "$1 would not end by itself"
    COPYFILE_DISABLE=1 tar -C "${ROOT}" --exclude ./build --exclude ./.git -czf - . |
        on "$1" 'mkdir -p xdperon && tar -C xdperon -xzf -'
    if [[ -n "${ENA_DRIVER:-}" ]]; then
        on "$1" "sudo xdperon/ec2/host.sh driver ${ENA_DRIVER}"
        on "$1" -O exit 2>/dev/null || true # the swap breaks the shared connection
        sleep 8
        for attempt in $(seq 20); do
            on "$1" 'test ! -d /run/systemd/transient/ena-swap.service && ! systemctl -q is-active ena-swap' \
                2>/dev/null && break
            [[ "${attempt}" -lt 20 ]] || die "$1 does not answer after the driver swap"
            sleep 3
        done
        local release="${ENA_DRIVER%% *}"
        [[ "$(on "$1" 'cat /sys/module/ena/version')" == "${release#ena_linux_}"* ]] ||
            die "$1 still runs the kernel's ENA driver"
    fi
    on "$1" "sudo xdperon/ec2/host.sh setup"
    [[ -n "${AERON:-}" ]] || return 0
    [[ -z "${BASE:-}" ]] || git -C "${ROOT}" archive "${BASE}" |
        on "$1" 'mkdir -p xdperon/base && tar -C xdperon/base -xf -'
    on "$1" "sudo xdperon/ec2/host.sh aeron-setup ${AERON}"
    on "$1" "sudo xdperon/ec2/host.sh transport"
    [[ -n "${HARNESS:-}" ]] || return 0
    on "$1" 'cat >benchmarks.tar' <"${HARNESS}"
    on "$1" "sudo xdperon/ec2/host.sh harness-setup /home/ubuntu/benchmarks.tar"
}

# run_one <config> <rate> <file> [more options]: one measurement, appended to the file.
run_one() {
    local config="$1" rate="$2" file="$3" options="${4:-}"
    on "${PONG_HOST}" "sudo xdperon/ec2/host.sh pong ${config} ${options}"
    echo "== ${config} ${rate}" >>"${file}"
    local status=0
    on "${PING_HOST}" "sudo xdperon/ec2/host.sh ping ${config} --peer ${PONG_IP} --rate ${rate} \
        --seconds ${SECONDS_EACH} ${options}" >>"${file}" 2>&1 || status=$?
    on "${PONG_HOST}" "sudo xdperon/ec2/host.sh stop" >>"${file}.pong" 2>&1 || true
    return "${status}"
}

run() {
    load_state
    local file
    file="${WORK}/results-$(date -u +%Y%m%dT%H%M%SZ).txt"
    {
        echo "# ${TYPE} ${AZ}"
        on "${PING_HOST}" "sudo xdperon/ec2/host.sh describe"
    } >"${file}"

    if [[ "${CONFIGS}" == *xdp* && -z "${ALLOW_COPY:-}" ]]; then
        SECONDS_EACH=1 run_one xdp 1000 "${WORK}/zero-copy.txt" "--copy off" || {
            tail -5 "${WORK}/zero-copy.txt" "${WORK}/zero-copy.txt.pong"
            die "no zero-copy with this driver; ALLOW_COPY=1 runs in copy mode"
        }
        echo "zero-copy works"
    fi
    local repeat rate config
    for repeat in $(seq "${REPEATS}"); do
        for rate in ${RATES}; do
            for config in ${CONFIGS}; do
                run_one "${config}" "${rate}" "${file}" || die "${config} failed: see ${file}"
                echo "${repeat}/${REPEATS} ${rate}/s ${config}: $(tail -20 "${file}" | grep '^latency' | tail -1)"
            done
        done
    done
    on "${PING_HOST}" "sudo xdperon/ec2/host.sh describe" >"${file}.after"
    echo
    "${ROOT}/ec2/summary.py" "${file}"
    echo "results: ${file}"
}

both() { # both <host.sh command>: on the two hosts at once
    on "${PONG_HOST}" "sudo ${ALLOW_COPY:+XDPERON_COPY=auto} xdperon/ec2/host.sh $1" &
    local pong=$! status=0
    on "${PING_HOST}" "sudo ${ALLOW_COPY:+XDPERON_COPY=auto} xdperon/ec2/host.sh $1" || status=$?
    wait "${pong}" && return "${status}"
}

aeron_one() { # aeron_one <config> <rate, or "stream"> <file>
    local config="$1" rate="$2" file="$3" status=0
    both "aeron-driver ${config}" >>"${file}.drivers" 2>&1 || return
    echo "== ${config} ${rate}" | tee -a "${file}.drivers" >>"${file}"
    if [[ "${rate}" == stream ]]; then
        on "${PONG_HOST}" "sudo xdperon/ec2/host.sh aeron-subscribe ${PONG_IP}" &&
            on "${PING_HOST}" "sudo xdperon/ec2/host.sh aeron-publish ${PONG_IP} ${STREAM} 100" >>"${file}" 2>&1 ||
            status=1
    else
        on "${PONG_HOST}" "sudo xdperon/ec2/host.sh aeron-pong ${PONG_IP} ${PING_IP}" &&
            on "${PING_HOST}" "sudo xdperon/ec2/host.sh aeron-ping ${PONG_IP} ${PING_IP} ${rate} ${SECONDS_EACH} 100" \
                >>"${file}" 2>&1 || status=1
    fi
    both aeron-stop >>"${file}.drivers" 2>&1 || true
    return "${status}"
}

aeron() {
    load_state
    local file repeat rate config configs rates="${RATES}"
    file="${WORK}/aeron-$(date -u +%Y%m%dT%H%M%SZ).txt"
    echo "# ${TYPE} ${AZ} ${VERSIONS:-}" >"${file}"
    [[ "${STREAM}" == 0 ]] || rates="${rates} stream"
    for repeat in $(seq "${REPEATS}"); do
        configs="${AERON_CONFIGS}" # and every second time backwards, so that none always follows the same one
        ((repeat % 2)) || configs="$(tr ' ' '\n' <<<"${configs}" | sed '1!G;h;$!d')"
        for rate in ${rates}; do
            for config in ${configs}; do
                aeron_one "${config}" "${rate}" "${file}" || die "${config} failed: see ${file} and ${file}.drivers"
                echo "${repeat}/${REPEATS} ${rate} ${config}: $(grep -E '^(latency|Total)' "${file}" | tail -1)"
            done
        done
    done
    echo
    "${ROOT}/ec2/summary.py" "${file}"
    echo "results: ${file}"
}

# held: whether the last run in the file sent and got back everything, with a p99 below 1 ms. One that falls behind has
# a queue of many milliseconds.
held() { # held <file>
    awk '/^== / { sent = 0; quick = 0 }
        /^ping: sent/ { sub(",", "", $5); sub(",", "", $7); sent = $3 == $5 && $7 == 0 }
        /^latency us:/ { quick = $6 < 1000 }
        END { exit !(sent && quick) }' "$1"
}

limit() {
    load_state
    local file climb each config rate step best more steps
    file="${WORK}/limit-$(date -u +%Y%m%dT%H%M%SZ).txt"
    echo "# ${TYPE} ${AZ} ${VERSIONS:-}" >"${file}"
    for climb in $(seq "${CLIMBS}"); do
        for each in ${LIMITS}; do
            IFS=: read -r config rate step <<<"${each}"
            best=none
            more=', and maybe more: that was the last step'
            for ((steps = 0; steps < 20; ++steps)); do
                aeron_one "${config}" "${rate}" "${file}" || die "${config} failed: see ${file} and ${file}.drivers"
                echo "  ${config} ${rate}: $(grep '^latency' "${file}" | tail -1)"
                held "${file}" || {
                    more=
                    break
                }
                best="${rate}"
                rate=$((rate + step))
            done
            echo "${climb}/${CLIMBS} ${config} held ${best}${more}" | tee -a "${file}"
        done
    done
    echo "results: ${file}"
}

# content_one <from> <to> <to's address> <name> <first port> <first stream> <rounds> <messages> <most bytes>
content_one() {
    local from="$1" to="$2" name="$4" status=0
    local arguments="$3 $5 $6 $7 $8 $9"
    on "${to}" "sudo xdperon/ec2/host.sh aeron-content check ${arguments}" >"${WORK}/checker" 2>&1 &
    local checker=$!
    on "${from}" "sudo xdperon/ec2/host.sh aeron-content send ${arguments}" >"${WORK}/sender" 2>&1 || status=1
    wait "${checker}" || status=1
    cat "${WORK}/sender" "${WORK}/checker" >>"${file}"
    ((status == 0)) || {
        both aeron-stop >>"${file}" 2>&1 || true
        die "contents, ${name}: failed, see ${file}"
    }
    echo "contents, ${name}: $(tail -n 1 "${WORK}/checker")"
}

contents() {
    load_state
    local config
    for config in ${CONTENTS_CONFIGS}; do
        contents_of "${config}"
    done
}

contents_of() { # contents_of <config>
    local file host queue
    file="${WORK}/contents-$1-$(date -u +%Y%m%dT%H%M%SZ).txt"
    echo "$1:"
    echo "# ${TYPE} ${AZ} ${VERSIONS:-}" >"${file}"
    both "aeron-driver $1" >>"${file}" 2>&1 || die "no driver: see ${file}"
    #            from            to              its address  name            port stream rounds messages bytes
    content_one "${PING_HOST}" "${PONG_HOST}" "${PONG_IP}" "small there" 20130 3000 1 "${CONTENTS}" 100
    content_one "${PONG_HOST}" "${PING_HOST}" "${PING_IP}" "small back" 20130 3000 1 "${CONTENTS}" 100
    content_one "${PING_HOST}" "${PONG_HOST}" "${PONG_IP}" "large there" 20130 4000 1 "$((CONTENTS / 10))" 5000
    content_one "${PONG_HOST}" "${PING_HOST}" "${PING_IP}" "large back" 20130 4000 1 "$((CONTENTS / 10))" 5000
    content_one "${PING_HOST}" "${PONG_HOST}" "${PONG_IP}" "many channels" 20140 5000 100 200 5000
    local failed=
    for host in "${PING_HOST}" "${PONG_HOST}"; do
        echo "counters of ${host}:"
        on "${host}" "sudo xdperon/ec2/host.sh aeron-counters-check" 2>&1 | tee -a "${file}" || failed=1
    done
    both aeron-stop >>"${file}" 2>&1 || true
    [[ -z "${failed}" ]] || die "the counters are not as they should be: ${file}"
    grep '^xdp: .* arrived on queue' "${file}"
    # Each channel's flow goes to one of the queues, and there were many channels.
    [[ "$1" != *-2q ]] || for queue in 0 1; do
        grep -qE "^xdp: [1-9][0-9]* datagrams arrived on queue ${queue}$" "${file}" || die "nothing on queue ${queue}"
    done
    echo "results: ${file}"
}

recover() {
    load_state
    local file arguments round side host peer failed=
    file="${WORK}/recover-$(date -u +%Y%m%dT%H%M%SZ).txt"
    arguments="${PONG_IP} 20140 7000 1 0 1000"
    echo "# ${TYPE} ${AZ} ${VERSIONS:-}" >"${file}"
    for round in 1 2 3; do
        both "aeron-driver aeron-xdp" >>"${file}" 2>&1 || die "no driver: see ${file}"
        on "${PONG_HOST}" "sudo xdperon/ec2/host.sh aeron-content check ${arguments}" >"${WORK}/checker" 2>&1 &
        local checker=$!
        on "${PING_HOST}" "sudo xdperon/ec2/host.sh aeron-content send ${arguments}" >"${WORK}/sender" 2>&1 &
        local sender=$!
        sleep 3
        for side in receiver sender; do
            host="${PONG_HOST}" peer="${PONG_IP}"
            [[ "${side}" == receiver ]] || host="${PING_HOST}" peer="${PING_IP}"
            echo "== ${round} ${side}" >>"${file}"
            # From the other host, every 10 ms. ssh shares the interface, so it has an end of its own.
            on "$([[ "${side}" == receiver ]] && echo "${PING_HOST}" || echo "${PONG_HOST}")" \
                "sudo ping -n -D -i 0.01 -w 14 ${peer}" >"${WORK}/pings" 2>&1 &
            local pings=$!
            sleep 1
            on "${host}" "sudo ${ALLOW_COPY:+XDPERON_COPY=auto} xdperon/ec2/host.sh aeron-recover" \
                >"${WORK}/recovery" 2>&1 || failed=1
            wait "${pings}" || true
            cat "${WORK}/recovery" >>"${file}"
            echo "${round}/3 ${side}: $(grep '^recovery' "${WORK}/recovery" || tail -n 1 "${WORK}/recovery")," \
                "longest time without a ping $(awk '/bytes from/ {gsub(/[][]/, "", $1)
                    if (last && $1 - last > most) most = $1 - last; last = $1} END {printf "%d", most * 1000}' \
                    "${WORK}/pings") ms" | tee -a "${file}"
        done
        both aeron-content-stop >>"${file}" 2>&1 || failed=1
        wait "${checker}" || failed=1
        wait "${sender}" || failed=1
        cat "${WORK}/sender" "${WORK}/checker" >>"${file}"
        echo "${round}/3 stream: $(tail -n 1 "${WORK}/checker")"
        both aeron-stop >>"${file}" 2>&1 || true
    done
    [[ -z "${failed}" ]] || die "recovery failed: see ${file}"
    echo "results: ${file}"
}

harness() { # harness [<name of the results>]
    load_state
    [[ -n "${HARNESS_READY:-}" ]] || die "this session has not got the benchmarks: set HARNESS at up"
    local file repeat rate config configs sampled=
    [[ "${1:-}" != starts ]] || sampled=sampled # and not in `harness`, which is to be as Adaptive have it
    file="${WORK}/${1:-harness}-$(date -u +%Y%m%dT%H%M%SZ).txt"
    echo "# ${TYPE} ${AZ} ${VERSIONS:-}, ${HARNESS_BYTES} bytes" >"${file}"
    for repeat in $(seq "${REPEATS}"); do
        configs="${HARNESS_CONFIGS}" # and every second time backwards, as for `aeron`
        ((repeat % 2)) || configs="$(tr ' ' '\n' <<<"${configs}" | sed '1!G;h;$!d')"
        for rate in ${HARNESS_RATES}; do
            for config in ${configs}; do
                both "harness-prepare ${config} ${sampled}" >>"${file}.drivers" 2>&1 ||
                    die "${config} failed: ${file}.drivers"
                echo "== ${config} ${rate}" | tee -a "${file}.drivers" >>"${file}"
                on "${PING_HOST}" "sudo xdperon/ec2/host.sh harness ${config} ${rate} ${HARNESS_BYTES} ${WARMUP} \
                    ${SECONDS_EACH} ${PONG_IP} ${PING_IP}" >>"${file}" 2>&1 || die "${config} failed: see ${file}"
                both harness-log >>"${file}.drivers" 2>&1 || true
                [[ -z "${sampled}" ]] || samples "${config} ${rate}" >>"${file}.samples"
                # Their script goes on after a driver or client that failed.
                awk '/^== / {found = 0} /^#\[Max / {found = 1} END {exit !found}' "${file}" ||
                    die "${config} gave no result: see ${file} and ${file}.drivers"
                echo "${repeat}/${REPEATS} ${rate} ${config}"
            done
        done
    done
    # Their histograms, of which the text above is a print.
    on "${PING_HOST}" "sudo tar -C /opt/aeron-benchmarks -czf - results" >"${file%.txt}.tar.gz"
    echo
    "${ROOT}/ec2/summary.py" "${file}"
    [[ -z "${sampled}" ]] || "${ROOT}/ec2/summary.py" --each "${file}"
    [[ -z "${sampled}" ]] || "${ROOT}/ec2/samples.py" "${file}"
    echo "results: ${file}"
}

samples() { # samples <config and rate>: of the last run, from both hosts
    echo "== $1"
    echo "-- client"
    on "${PING_HOST}" "sudo xdperon/ec2/host.sh harness-samples" || true
    echo "-- echo"
    on "${PONG_HOST}" "sudo xdperon/ec2/host.sh harness-samples" || true
}

starts() {
    harness starts
}

# Starts over AF_XDP with a fixed source port each, and round trips from 20 other ports beside them, to see whether a
# slow start is slow for its ports or for all. ports.py says which port is next: new ones until some were slow, and then
# those again, in turn with usual ones. Ends after PORTS_MINUTES in any case.
ports() {
    load_state
    local file set end config=harness-xdp pong p50
    end=$(($(date +%s) + ${PORTS_MINUTES:-35} * 60))
    file="${WORK}/ports-$(date -u +%Y%m%dT%H%M%SZ).txt"
    echo "# ${TYPE} ${AZ} ${VERSIONS:-}, ${HARNESS_BYTES} bytes" >"${file}"
    : >"${file}.ports"
    while set="$("${ROOT}/ec2/ports.py" next "${file}.ports")" && [[ -n "${set}" && $(date +%s) -lt ${end} ]]; do
        on "${PONG_HOST}" "sudo xdperon/ec2/host.sh harness-prepare ${config} sampled $((41000 + set))" \
            >>"${file}.drivers" 2>&1 &
        pong=$!
        on "${PING_HOST}" "sudo xdperon/ec2/host.sh harness-prepare ${config} sampled $((41000 + set)) ${PONG_IP}" \
            >>"${file}.drivers" 2>&1 || die "${config} failed: ${file}.drivers"
        wait "${pong}" || die "${config} failed: ${file}.drivers"
        echo "== ${config} 1M" | tee -a "${file}.drivers" >>"${file}"
        on "${PING_HOST}" "sudo xdperon/ec2/host.sh harness ${config} 1M ${HARNESS_BYTES} 10 10 ${PONG_IP} ${PING_IP}" \
            >>"${file}" 2>&1 || die "${config} failed: see ${file}"
        both harness-log >>"${file}.drivers" 2>&1 || true
        samples "${config} 1M" >>"${file}.samples"
        p50="$("${ROOT}/ec2/summary.py" --each "${file}" | awk -v run="$(grep -c '^== ' "${file}")" \
            '$1 == "1M" && $3 == run {print $6}')"
        [[ -n "${p50}" ]] || die "no result: see ${file} and ${file}.drivers"
        echo "== ${set} ${p50}" >>"${file}.ports"
        on "${PING_HOST}" "sudo xdperon/ec2/host.sh harness-ports" >>"${file}.ports"
        echo "$(date -u +%H:%M:%S) port $((41000 + set)): p50 ${p50}"
    done
    echo "results: ${file}"
}

down() {
    load_state
    local ids="${PING_ID:-} ${PONG_ID:-}"
    if [[ -n "${ids// /}" ]]; then
        # shellcheck disable=SC2086
        aws ec2 terminate-instances --instance-ids ${ids} >/dev/null
        # shellcheck disable=SC2086
        aws ec2 wait instance-terminated --instance-ids ${ids}
    fi
    local left=
    remove() { # remove <its name in the state> <aws ec2 arguments>
        local name="$1"
        shift
        [[ -z "${!name:-}" ]] || aws ec2 "$@" >/dev/null || left="${left}${name}=${!name}"$'\n'
    }
    remove GROUP delete-security-group --group-id "${GROUP:-}"
    remove SUBNET delete-subnet --subnet-id "${SUBNET:-}"
    [[ -z "${GATEWAY:-}" ]] ||
        aws ec2 detach-internet-gateway --internet-gateway-id "${GATEWAY}" --vpc-id "${VPC}" || true
    remove GATEWAY delete-internet-gateway --internet-gateway-id "${GATEWAY:-}"
    remove VPC delete-vpc --vpc-id "${VPC:-}"
    remove KEY delete-key-pair --key-name "${KEY:-}"
    rm -f "${WORK}/key"
    if [[ -n "${left}" ]]; then
        printf '%s' "${left}" >"${STATE}" # only these, as what is gone cannot be removed again
        die "the instances are gone, but these could not be removed; run down again: ${left//$'\n'/ }"
    fi
    mv "${STATE}" "${STATE}.removed"
    echo "removed; instances left with this project's tag:"
    aws ec2 describe-instances --filters "Name=tag:project,Values=${NAME}" \
        Name=instance-state-name,Values=pending,running,stopping,stopped \
        --query 'Reservations[].Instances[].InstanceId' --output text
}

case "${1:-}" in
    plan | up | run | aeron | limit | contents | recover | harness | starts | ports | down) "$1" ;;
    *) sed -n '2,38s/^# \{0,1\}//p' "$0" && exit 2 ;;
esac
