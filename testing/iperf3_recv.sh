#!/usr/bin/env bash
# usage: iperf3_recv.sh [nic cabled to the far radio] [address/prefix], asks for the nic when not given, Ctrl-C removes the receiver
set -euo pipefail
# a macvlan in its own namespace stops loopback shortcuts on one PC while the nic keeps its address for the web pages
NAMESPACE=mradio_far
RECEIVER_LINK=mradio_far0
# iperf3_send.sh reads the address from here, since only root can look inside the namespace
ADDRESS_FILE=${XDG_RUNTIME_DIR:-/tmp}/mradio_far_address
command -v iperf3 >/dev/null || { echo "iperf3 is not installed, run: sudo dnf install iperf3" >&2; exit 1; }

pick_nic() {
    local path
    local nics=()
    for path in /sys/class/net/*; do
        if [[ -e $path/device && ! -e $path/wireless ]]; then
            nics+=("${path##*/}")
        fi
    done
    if [[ ${#nics[@]} -eq 0 ]]; then
        echo "found no wired interfaces" >&2
        exit 1
    fi
    local labels=()
    local name
    for name in "${nics[@]}"; do
        labels+=("$(ip -br addr show dev "$name" | tr -s ' ')")
    done
    echo "Which interface is cabled to the far radio? It keeps its own address." >&2
    local PS3="number: "
    local label
    select label in "${labels[@]}"; do
        if [[ -n $label ]]; then
            nic=${nics[REPLY - 1]}
            return
        fi
    done
    exit 1
}

nic=${1:-}
if [[ -z $nic ]]; then
    pick_nic
fi
address=${2:-10.1.0.21/24}
if ! ip link show "$nic" >/dev/null 2>&1; then
    echo "no interface named $nic" >&2
    ip -br link >&2
    exit 2
fi
if ip netns list | grep -qw "^$NAMESPACE"; then
    echo "namespace $NAMESPACE already exists, remove it with: sudo ip netns del $NAMESPACE" >&2
    exit 1
fi
if ip -br addr show dev "$nic" | grep -qF " ${address%/*}/"; then
    echo "$nic already has ${address%/*}, give it another address such as 10.1.0.22 so the receiver can take ${address%/*}" >&2
    exit 1
fi

sudo ip netns add "$NAMESPACE"
trap 'rm -f "$ADDRESS_FILE"; sudo ip link del "$RECEIVER_LINK" 2>/dev/null || true; sudo ip netns del "$NAMESPACE"' EXIT
trap 'exit 130' INT TERM
sudo ip link set "$nic" up
sudo ip link add "$RECEIVER_LINK" link "$nic" type macvlan mode bridge
sudo ip link set "$RECEIVER_LINK" netns "$NAMESPACE"
sudo ip -n "$NAMESPACE" link set lo up
sudo ip -n "$NAMESPACE" addr add "$address" dev "$RECEIVER_LINK"
sudo ip -n "$NAMESPACE" link set "$RECEIVER_LINK" up
echo "${address%/*}" > "$ADDRESS_FILE"
echo "receiving on ${address%/*} through $nic"
if [[ ${address%/*} != "10.1.0.21" ]]; then
    echo "from another machine send with: ./iperf3_send.sh --to ${address%/*} (--tcp | --udp <Mbps>)"
fi
sudo ip netns exec "$NAMESPACE" iperf3 --server --format m
