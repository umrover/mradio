#!/usr/bin/env python3
"""Ethernet tunnel throughput: send paced UDP into this radio's port and read the far radio's received count."""

from __future__ import annotations

import argparse
import glob
import multiprocessing
import os
import re
import select
import socket
import sys
import termios
import threading
import time
import tty
from typing import cast

# the control port drops packets that did not come over a radio link, so nothing answers and takes airtime
CONTROL_PORT = 5002
PAYLOAD_BYTES = 1472
IP_PACKET_BYTES = PAYLOAD_BYTES + 28
# the far radio prints its counter every 5 s, so a window needs at least two prints after the first second
DEFAULT_SECONDS = 13.0
SETTLE_S = 1.0
PAUSE_S = 3.0
COUNTER = re.compile(rb"eth: tunnel sent (\d+) received (\d+)")
CONSOLE_GLOB = "/dev/serial/by-id/usb-STMicroelectronics_STLINK*"


def open_console(path: str) -> int:
    fd = os.open(path, os.O_RDONLY | os.O_NOCTTY | os.O_NONBLOCK)
    _ = tty.setraw(fd)
    attributes = termios.tcgetattr(fd)
    attributes[4] = termios.B115200
    attributes[5] = termios.B115200
    termios.tcsetattr(fd, termios.TCSANOW, attributes)
    return fd


def read_received(console_fd: int, samples: list[tuple[float, int]], lock: threading.Lock) -> None:
    pending = b""
    while True:
        readable, _, _ = select.select([console_fd], [], [], 1.0)
        if not readable:
            continue
        try:
            chunk = os.read(console_fd, 4096)
        except BlockingIOError:
            continue
        pending += chunk
        *lines, pending = pending.split(b"\n")
        for line in lines:
            match = COUNTER.search(line)
            if match:
                with lock:
                    samples.append((time.monotonic(), int(match.group(2))))


def send_paced(target: str, rate_mbps: float, seconds: float, sent_count: multiprocessing.Queue[int]) -> None:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    payload = bytes(PAYLOAD_BYTES)
    interval_s = IP_PACKET_BYTES * 8 / (rate_mbps * 1e6)
    sent = 0
    started = time.monotonic()
    next_send = started
    while time.monotonic() - started < seconds:
        if time.monotonic() >= next_send:
            try:
                _ = sock.sendto(payload, (target, CONTROL_PORT))
                sent += 1
            except OSError:
                pass
            next_send += interval_s
    sock.close()
    sent_count.put(sent)


def pick_console(requested: str | None) -> str:
    if requested is not None:
        return requested
    consoles = sorted(glob.glob(CONSOLE_GLOB))
    if len(consoles) != 1:
        sys.exit(f"found {len(consoles)} ST-LINK consoles, pass the far radio's with --console:\n" + "\n".join(consoles))
    return consoles[0]


def positive_mbps(text: str) -> float:
    value = float(text)
    if value <= 0:
        raise argparse.ArgumentTypeError("a rate must be above 0 Mbps")
    return value


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    _ = parser.add_argument("rates", nargs="+", type=positive_mbps, help="rates to offer in Mbps, one window each")
    _ = parser.add_argument("--target", default="192.168.1.11", help="the far radio's address, the rover by default")
    _ = parser.add_argument("--console", help="the far radio's ST-LINK console, needed when more than one is plugged in")
    _ = parser.add_argument("--seconds", type=float, default=DEFAULT_SECONDS, help="length of each window")
    args = parser.parse_args()
    rates = cast(list[float], args.rates)
    target = cast(str, args.target)
    seconds = cast(float, args.seconds)
    if seconds < DEFAULT_SECONDS:
        sys.exit(f"--seconds must be at least {DEFAULT_SECONDS:g} to catch two counter prints")

    samples: list[tuple[float, int]] = []
    lock = threading.Lock()
    console_fd = open_console(pick_console(cast(str | None, args.console)))
    threading.Thread(target=read_received, args=(console_fd, samples, lock), daemon=True).start()

    for rate in rates:
        sent_count: multiprocessing.Queue[int] = multiprocessing.Queue()
        sender = multiprocessing.Process(target=send_paced, args=(target, rate, seconds, sent_count))
        started = time.monotonic()
        sender.start()
        sender.join()
        ended = time.monotonic()
        sent_mbps = sent_count.get() * IP_PACKET_BYTES * 8 / seconds / 1e6
        with lock:
            inside = [sample for sample in samples if started + SETTLE_S <= sample[0] <= ended]
        if len(inside) < 2:
            print(f"offered {rate:6.1f} Mbps, sent {sent_mbps:6.1f}: fewer than two counter prints, is --console the far radio?")
        else:
            (first_time, first_count), (last_time, last_count) = inside[0], inside[-1]
            received_mbps = (last_count - first_count) * IP_PACKET_BYTES * 8 / (last_time - first_time) / 1e6
            print(f"offered {rate:6.1f} Mbps, sent {sent_mbps:6.1f}, received {received_mbps:6.1f}")
        _ = sys.stdout.flush()
        time.sleep(PAUSE_S)


if __name__ == "__main__":
    main()
