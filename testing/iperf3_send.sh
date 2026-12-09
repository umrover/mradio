#!/usr/bin/env bash
# usage: iperf3_send.sh [--to <receiver ip>] (--tcp | --udp <Mbps>) [seconds] [iperf3 options, e.g. -R for the reverse direction]
set -euo pipefail
ADDRESS_FILE=${XDG_RUNTIME_DIR:-/tmp}/mradio_far_address
# iperf3_recv.sh serves here unless given another address
DEFAULT_RECEIVER=10.1.0.21
# iperf3 waits forever for the receiver's report when the link dies mid-test
REPORT_WAIT_S=15
command -v iperf3 >/dev/null || { echo "iperf3 is not installed, run: sudo dnf install iperf3" >&2; exit 1; }
usage() {
    echo "usage: $0 [--to <receiver ip>] (--tcp | --udp <Mbps>) [seconds, default 10] [iperf3 options]" >&2
    echo "without --to it sends to iperf3_recv.sh on this PC, or to $DEFAULT_RECEIVER" >&2
    exit 2
}

receiver=
protocol=
rate=
while [[ $# -gt 0 ]]; do
    case $1 in
        --to)
            [[ $# -ge 2 ]] || usage
            receiver=$2
            shift 2
            ;;
        --tcp | --udp)
            [[ -z $protocol ]] || { echo "give only one of --tcp and --udp" >&2; exit 2; }
            protocol=${1#--}
            shift
            if [[ $protocol == udp ]]; then
                [[ $# -ge 1 ]] || usage
                rate=$1
                shift
            fi
            ;;
        *) break ;;
    esac
done
[[ -n $protocol ]] || usage
if [[ $protocol == udp ]] && { ! [[ $rate =~ ^[0-9]+(\.[0-9]+)?$ ]] || [[ $rate =~ ^0+(\.0+)?$ ]]; }; then
    echo "--udp takes Mbps above 0" >&2
    exit 2
fi
if [[ -z $receiver ]]; then
    if [[ -r $ADDRESS_FILE ]]; then
        receiver=$(<"$ADDRESS_FILE")
    else
        receiver=$DEFAULT_RECEIVER
    fi
fi
seconds=${1:-10}
shift $(( $# < 1 ? $# : 1 ))
if ! [[ $seconds =~ ^[1-9][0-9]*$ ]]; then
    echo "seconds must be a whole number above 0" >&2
    exit 2
fi
if ip route get "$receiver" 2>/dev/null | grep -q "^local "; then
    echo "$receiver is this PC's own address, so traffic would skip the radios" >&2
    exit 1
fi
echo "sending to $receiver"
run_iperf3() {
    local status=0
    timeout --foreground --signal=INT --kill-after=5 $((seconds + REPORT_WAIT_S)) iperf3 "$@" || status=$?
    if [[ $status -eq 124 ]]; then
        echo "no report from $receiver within ${REPORT_WAIT_S} s of the end, the link or the receiver dropped" >&2
    fi
    return "$status"
}
if [[ $protocol == tcp ]]; then
    run_iperf3 --client "$receiver" --time "$seconds" --format m --timestamps "$@"
    exit
fi
# 1472-byte datagrams fill a 1500-byte packet, the hosts' default MTU
run_iperf3 --client "$receiver" --udp --bitrate "${rate}M" --length 1472 --time "$seconds" --format m --timestamps "$@"
