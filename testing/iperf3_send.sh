#!/usr/bin/env bash
# usage: iperf3_send.sh [--to <receiver ip>] <Mbps|tcp> [seconds] [iperf3 options, e.g. -R for the reverse direction]
set -euo pipefail
ADDRESS_FILE=${XDG_RUNTIME_DIR:-/tmp}/mradio_far_address
# iperf3_recv.sh serves here unless given another address
DEFAULT_RECEIVER=192.168.1.21
command -v iperf3 >/dev/null || { echo "iperf3 is not installed, run: sudo dnf install iperf3" >&2; exit 1; }
usage() {
    echo "usage: $0 [--to <receiver ip>] <Mbps|tcp> [seconds, default 10] [iperf3 options]" >&2
    echo "without --to it sends to iperf3_recv.sh on this PC, or to $DEFAULT_RECEIVER" >&2
    exit 2
}

receiver=
if [[ ${1:-} == --to ]]; then
    [[ $# -ge 2 ]] || usage
    receiver=$2
    shift 2
elif [[ -r $ADDRESS_FILE ]]; then
    receiver=$(<"$ADDRESS_FILE")
else
    receiver=$DEFAULT_RECEIVER
fi
[[ $# -ge 1 ]] || usage
rate=$1
seconds=${2:-10}
shift $(( $# < 2 ? $# : 2 ))
if ! [[ $seconds =~ ^[1-9][0-9]*$ ]]; then
    echo "seconds must be a whole number above 0" >&2
    exit 2
fi
if ip route get "$receiver" 2>/dev/null | grep -q "^local "; then
    echo "$receiver is this PC's own address, so traffic would skip the radios" >&2
    exit 1
fi
echo "sending to $receiver"
if [[ $rate == tcp ]]; then
    exec iperf3 --client "$receiver" --time "$seconds" --format m "$@"
fi
if ! [[ $rate =~ ^[0-9]+(\.[0-9]+)?$ ]] || [[ $rate =~ ^0+(\.0+)?$ ]]; then
    echo "rate must be Mbps above 0, or tcp" >&2
    exit 2
fi
# 1472-byte datagrams fill a 1500-byte packet, the hosts' default MTU
exec iperf3 --client "$receiver" --udp --bitrate "${rate}M" --length 1472 --time "$seconds" --format m "$@"
