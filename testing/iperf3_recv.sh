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

# one root shell sets up, serves and cleans up, so Ctrl-C after sudo's cached login expired asks for no password
serve_as_root() {
    set -euo pipefail
    trap 'exit 130' INT TERM
    ip netns add "$1"
    trap "ip link del $2 2>/dev/null || true; ip netns del $1" EXIT
    ip link set "$3" up
    ip link add "$2" link "$3" type macvlan mode bridge
    ip link set "$2" netns "$1"
    ip -n "$1" link set lo up
    ip -n "$1" addr add "$4" dev "$2"
    ip -n "$1" link set "$2" up
    echo "receiving on ${4%/*} through $3"
    ip netns exec "$1" iperf3 --server --format m
}

trap 'rm -f "$ADDRESS_FILE"' EXIT
trap 'exit 130' INT TERM
echo "${address%/*}" > "$ADDRESS_FILE"
if [[ ${address%/*} != "10.1.0.21" ]]; then
    echo "from another machine send with: ./iperf3_send.sh --to ${address%/*} (--tcp | --udp <Mbps>)"
fi
sudo bash -c "$(declare -f serve_as_root); serve_as_root \"\$@\"" serve_as_root "$NAMESPACE" "$RECEIVER_LINK" "$nic" "$address"
