#!/usr/bin/env python3
"""Reset the board over the ST-Link again and again, and stop at the first boot whose Wi-Fi does not come up."""

from __future__ import annotations

import argparse
import os
import select
import subprocess
import sys
import time
from datetime import datetime
from typing import cast

from logger import RUNS_DIR, SERIAL_DIR, open_port, positive

BANNER = "mradio, role"
WIFI_UP = ("wifi: ap ", "wifi: sta ")
WIFI_FAILED = ("wifi: init failed", "wifi: not initialized")
# whd prints these even on a boot that recovers, so they are counted, not treated as failures
SDIO_ERROR_MARKS = ("whd_bus_sdio", "SDIO_BLOCK_MODE failed", "SDIO_BYTE_MODE failed", "Failed to")
# -hardRst pulses NRST, which did not reset pcb1, so this asks the core for a system reset instead
RESET_COMMAND = ["STM32_Programmer_CLI", "-c", "port=SWD", "mode=HOTPLUG", "-rst"]


def default_console() -> str | None:
    if not SERIAL_DIR.is_dir():
        return None
    stlinks = sorted(path for path in SERIAL_DIR.iterdir() if "STLINK" in path.name)
    return str(stlinks[0]) if len(stlinks) == 1 else None


def reset_board() -> None:
    result = subprocess.run(RESET_COMMAND, capture_output=True, text=True, timeout=30, check=False)
    if result.returncode != 0:
        sys.exit(f"reset failed, exit {result.returncode}:\n{result.stdout[-2000:]}{result.stderr[-2000:]}")


def watch_boot(fd: int, timeout_s: float, boot_log: list[str]) -> tuple[str, int]:
    """Return the outcome, up, failed or timeout, and the number of SDIO error lines seen."""
    deadline = time.monotonic() + timeout_s
    pending = b""
    booted = False
    sdio_errors = 0
    while True:
        remaining_s = deadline - time.monotonic()
        if remaining_s <= 0:
            return ("timeout" if booted else "no reboot"), sdio_errors
        readable, _, _ = select.select([fd], [], [], remaining_s)
        if not readable:
            continue
        try:
            chunk = os.read(fd, 4096)
        except BlockingIOError:
            continue
        if not chunk:
            sys.exit("console closed, is the ST-Link still plugged in?")
        pending += chunk
        *lines, pending = pending.split(b"\n")
        for raw in lines:
            line = raw.decode(errors="replace").strip("\r\x00")
            if not line:
                continue
            boot_log.append(line)
            # anything before the banner is from the boot being reset away
            if line.startswith(BANNER):
                booted = True
                sdio_errors = 0
                continue
            if not booted:
                continue
            if any(mark in line for mark in SDIO_ERROR_MARKS):
                sdio_errors += 1
            if line.startswith(WIFI_FAILED):
                return "failed", sdio_errors
            if line.startswith(WIFI_UP):
                return "up", sdio_errors


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    _ = parser.add_argument("--cycles", type=int, default=100, help="boots to try")
    _ = parser.add_argument("--console", default=default_console(), help="the board's serial console, the ST-Link's by default")
    _ = parser.add_argument("--timeout", type=positive, default=20.0, help="seconds a boot gets to bring Wi-Fi up")
    _ = parser.add_argument("--settle", type=float, default=1.0, help="seconds to wait after Wi-Fi comes up before the next reset")
    _ = parser.add_argument("--keep-going", action="store_true", help="count failed boots and carry on instead of stopping at the first")
    args = parser.parse_args()
    cycles = cast(int, args.cycles)
    console = cast(str | None, args.console)
    timeout_s = cast(float, args.timeout)
    settle_s = cast(float, args.settle)
    keep_going = cast(bool, args.keep_going)
    if cycles < 1:
        sys.exit("--cycles must be at least 1")
    if console is None:
        sys.exit(f"pass --console, there is not exactly one ST-Link under {SERIAL_DIR}")

    RUNS_DIR.mkdir(exist_ok=True)
    log_path = RUNS_DIR / f"{datetime.now():%Y%m%d-%H%M%S}-boot-cycle.log"
    fd = open_port(console, writable=False)
    failed_cycles: list[int] = []
    completed = 0
    with log_path.open("w", encoding="utf-8") as log_file:
        try:
            for cycle in range(1, cycles + 1):
                boot_log: list[str] = []
                started = time.monotonic()
                reset_board()
                outcome, sdio_errors = watch_boot(fd, timeout_s, boot_log)
                elapsed_s = time.monotonic() - started
                _ = log_file.write(f"==== cycle {cycle} {outcome} sdio_errors={sdio_errors}\n" + "\n".join(boot_log) + "\n")
                log_file.flush()
                note = f", {sdio_errors} SDIO error lines" if sdio_errors else ""
                print(f"{cycle:>4}/{cycles}  {outcome:<9} {elapsed_s:5.1f} s{note}", flush=True)
                completed = cycle
                if outcome != "up":
                    failed_cycles.append(cycle)
                    if not keep_going:
                        print("\n".join(boot_log[-40:]))
                        sys.exit(f"boot {cycle} failed, full console in {log_path}")
                time.sleep(settle_s)
        except KeyboardInterrupt:
            print("stopped")
        finally:
            os.close(fd)
    if failed_cycles:
        sys.exit(f"{len(failed_cycles)} of {completed} boots failed, cycles {failed_cycles}, console in {log_path}")
    print(f"all {completed} boots brought Wi-Fi up, console in {log_path}")


if __name__ == "__main__":
    main()
