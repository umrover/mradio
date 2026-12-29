#!/usr/bin/env python3
"""Serve this computer's GPS position to logger.py --base-gps on the laptop at the other radio."""

from __future__ import annotations

import argparse
import json
import os
import socket
import socketserver
import sys
import threading
import time
from pathlib import Path
from typing import cast, override

import logger


class PositionServer(socketserver.ThreadingTCPServer):
    allow_reuse_address: bool = True
    daemon_threads: bool = True

    def __init__(self, address: tuple[str, int], state: logger.State) -> None:
        self.state: logger.State = state
        super().__init__(address, PositionHandler)

    def position(self) -> dict[str, float] | None:
        with self.state.lock:
            fix = self.state.located_fix()
        if fix is None or fix.lat is None or fix.lon is None or time.time() - fix.t >= logger.BASE_FIX_MAX_AGE_S:
            return None
        return {"lat": fix.lat, "lon": fix.lon}


class PositionHandler(socketserver.BaseRequestHandler):
    @override
    def handle(self) -> None:
        if not isinstance(self.server, PositionServer):
            return
        try:
            cast(socket.socket, self.request).sendall(json.dumps(self.server.position()).encode())
        except OSError:
            pass


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    _ = parser.add_argument("--gps", help="the GPS serial port, not needed when it is the only USB one")
    _ = parser.add_argument("--address", default="10.1.0.21", help="this computer's address on the radio network")
    args = parser.parse_args()
    gps_path = cast(str | None, args.gps)
    address = cast(str, args.address)
    if gps_path is None:
        candidates = logger.serial_candidates()
        if len(candidates) != 1:
            names = ", ".join(str(path) for path in candidates) or "none"
            sys.exit(f"pass --gps PORT, USB serial ports found: {names}")
        gps_path = str(candidates[0])
    port = logger.Port("gps", gps_path)
    logger.check_access([port])

    state = logger.State(started=time.time(), radios={}, near="base")
    try:
        server = PositionServer((address, logger.BASE_GPS_PORT), state)
    except OSError as error:
        sys.exit(f"cannot serve on {address}, is the Ethernet address set? {error}")
    threading.Thread(target=server.serve_forever, daemon=True).start()
    run_log = logger.RunLog(Path(os.devnull))
    threading.Thread(target=logger.read_port, args=(port, None, state, run_log, threading.Event()), daemon=True).start()
    print(f"sharing {gps_path} on {address}, Ctrl-C stops it")
    try:
        while True:
            with state.lock:
                port_error = state.port_errors.get("gps")
            position = server.position()
            text = port_error or ("no fix yet" if position is None else f"{position['lat']:.6f} {position['lon']:.6f}")
            print(f"\r\033[K{text}", end="", flush=True)
            time.sleep(1.0)
    except KeyboardInterrupt:
        print()


if __name__ == "__main__":
    main()
