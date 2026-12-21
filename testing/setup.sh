#!/usr/bin/env bash
# installs what the test tools need, on Linux or macOS

set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# logger.py needs typing.override
MIN_PYTHON_MINOR=12

as_root() {
    if [[ $EUID -eq 0 ]]; then
        "$@"
    else
        sudo "$@"
    fi
}

serial_group=
case $(uname -s) in
Linux)
    if command -v apt-get >/dev/null; then
        as_root apt-get update
        # stops iperf3's install prompt
        as_root env DEBIAN_FRONTEND=noninteractive apt-get install -y python3 python3-matplotlib iperf3 iproute2
        serial_group="dialout"
    elif command -v dnf >/dev/null; then
        as_root dnf install -y python3 python3-matplotlib iperf3 iproute
        serial_group="dialout"
    elif command -v pacman >/dev/null; then
        as_root pacman -Syu --needed --noconfirm python python-matplotlib iperf3 iproute2
        serial_group="uucp"
    else
        echo "found none of apt-get, dnf or pacman, install python 3.$MIN_PYTHON_MINOR+, matplotlib and iperf3 by hand" >&2
        exit 1
    fi
    ;;
Darwin)
    if ! command -v brew >/dev/null; then
        echo "Homebrew is not on PATH, install it from https://brew.sh or run: eval \"\$(/opt/homebrew/bin/brew shellenv)\"" >&2
        exit 1
    fi
    brew install python python-matplotlib iperf3
    ;;
*)
    echo "unsupported system $(uname -s), only Linux and macOS are" >&2
    exit 1
    ;;
esac

user=${SUDO_USER:-${USER:-}}
if [[ -n $serial_group && -n $user && $user != root ]] && getent group "$serial_group" >/dev/null; then
    if id -nG "$user" | tr ' ' '\n' | grep -qx "$serial_group"; then
        echo "$user can already read serial ports through $serial_group"
    else
        as_root usermod -aG "$serial_group" "$user"
        echo "added $user to $serial_group for the GPS and consoles, log out and back in for it to apply"
    fi
fi

if ! command -v python3 >/dev/null; then
    echo "python3 is not on PATH after installing" >&2
    exit 1
fi
if ! python3 -c "import sys; sys.exit(sys.version_info < (3, $MIN_PYTHON_MINOR))"; then
    echo "$(command -v python3) is $(python3 -V 2>&1), and the tools need 3.$MIN_PYTHON_MINOR or newer" >&2
    if [[ $(uname -s) == Darwin ]]; then
        echo "put Homebrew first on PATH with: eval \"\$(brew shellenv)\"" >&2
    else
        echo "this distro's python is too old, Ubuntu 24.04, Debian 13 and current Fedora and Arch have one new enough" >&2
    fi
    exit 1
fi
if ! python3 -c "import matplotlib" 2>/dev/null; then
    echo "$(command -v python3) cannot import matplotlib, so it is not the python the package manager installed it for" >&2
    exit 1
fi
python3 "$HERE/test_logger.py"
if ! command -v STM32_Programmer_CLI >/dev/null; then
    echo "STM32_Programmer_CLI is not on PATH, boot_cycle.py needs it, get it from st.com as STM32CubeProgrammer"
fi
echo "ready, $(python3 -V) at $(command -v python3)"
