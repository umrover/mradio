#!/usr/bin/env python3
"""Range test logger: the GPS, both radios' status API and their consoles into one JSONL file, with a live view."""

from __future__ import annotations

import argparse
import collections
import http.client
import curses
import json
import math
import multiprocessing
import os
import re
import select
import socket
import struct
import sys
import termios
import threading
import time
import tty
import urllib.parse
import urllib.request
from collections.abc import Sequence
from dataclasses import dataclass, field
from datetime import datetime
from multiprocessing.sharedctypes import Synchronized
from multiprocessing.synchronize import Event as ProcessEvent
from pathlib import Path
from typing import TextIO, cast

DEFAULT_RADIOS = {"rover": "192.168.1.11", "base": "192.168.1.10"}
# wifi_2_4 is stored in config but never run, see docs/api.md
LINKS = ("halow", "wifi_5")
SERIAL_DIR = Path("/dev/serial/by-id")
RUNS_DIR = Path(__file__).resolve().parent / "runs"
POLL_TIMEOUT_S = 1.0
CONFIG_TIMEOUT_S = 2.0
# the firmware refreshes tx stats once a second, so a shorter window makes loss jump between 0 and double
RATE_WINDOW_S = 2.0
MIN_RATE_SPAN_S = 0.5
# the control port drops packets that did not come over a radio link, so nothing answers and takes airtime
CONTROL_PORT = 5002
PAYLOAD_BYTES = 1472
IP_PACKET_BYTES = PAYLOAD_BYTES + 28
EARTH_RADIUS_M = 6_371_000.0
UI_REFRESH_MS = 200
FIX_RATE_WINDOW_S = 5.0
MAX_GPS_HZ = 10.0
LINE_LIMIT_BYTES = 4096
NAME_PATTERN = re.compile(r"[A-Za-z0-9_-]+")
ROLE_KEYS = {"g": "gps", "r": "rover", "b": "base"}


def lookup(tree: object, *keys: str) -> object:
    node = tree
    for key in keys:
        if not isinstance(node, dict):
            return None
        node = cast(dict[str, object], node).get(key)
    return node


def number(value: object) -> float | None:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    return float(value)


@dataclass
class Fix:
    t: float
    quality: int
    satellites: int
    hdop: float | None
    lat: float | None
    lon: float | None


def nmea_checksum_ok(sentence: str) -> bool:
    if not sentence.startswith("$") or "*" not in sentence:
        return False
    body, _, checksum = sentence[1:].partition("*")
    expected = 0
    for character in body:
        expected ^= ord(character)
    try:
        return int(checksum[:2], 16) == expected
    except ValueError:
        return False


# NMEA writes ddmm.mmmm, or dddmm.mmmm for longitude
def nmea_degrees(value: str, hemisphere: str) -> float | None:
    if hemisphere not in ("N", "S", "E", "W") or "." not in value:
        return None
    point = value.index(".")
    try:
        degrees = float(value[: point - 2]) + float(value[point - 2 :]) / 60
    except ValueError:
        return None
    return -degrees if hemisphere in ("S", "W") else degrees


def parse_gga(t: float, sentence: str) -> Fix | None:
    if not nmea_checksum_ok(sentence):
        return None
    fields = sentence[1:].partition("*")[0].split(",")
    if len(fields) < 9 or not fields[0].endswith("GGA"):
        return None
    quality = int(fields[6]) if fields[6].isdigit() else 0
    try:
        hdop = float(fields[8]) if fields[8] else None
    except ValueError:
        hdop = None
    has_fix = quality > 0
    return Fix(
        t=t,
        quality=quality,
        satellites=int(fields[7]) if fields[7].isdigit() else 0,
        hdop=hdop,
        lat=nmea_degrees(fields[2], fields[3]) if has_fix else None,
        lon=nmea_degrees(fields[4], fields[5]) if has_fix else None,
    )


def haversine_m(lat1: float, lon1: float, lat2: float, lon2: float) -> float:
    phi1, phi2 = math.radians(lat1), math.radians(lat2)
    half_chord = (
        math.sin((phi2 - phi1) / 2) ** 2
        + math.cos(phi1) * math.cos(phi2) * math.sin(math.radians(lon2 - lon1) / 2) ** 2
    )
    return 2 * EARTH_RADIUS_M * math.asin(math.sqrt(min(half_chord, 1.0)))


# UBX CFG-RATE, kept in the receiver's RAM only, so a power cycle goes back to 1 Hz
def ubx_rate_message(hz: float) -> bytes:
    payload = struct.pack("<HHH", round(1000 / hz), 1, 1)
    body = bytes([0x06, 0x08]) + struct.pack("<H", len(payload)) + payload
    check_a = check_b = 0
    for byte in body:
        check_a = (check_a + byte) & 0xFF
        check_b = (check_b + check_a) & 0xFF
    return b"\xb5\x62" + body + bytes([check_a, check_b])


@dataclass
class LinkRates:
    tx_mbps: float | None
    rx_mbps: float | None
    tx_loss_pct: float | None


def any_link_up(status: object) -> bool:
    return any(lookup(status, "links", link, "state") == "up" for link in LINKS)


def restarted(older: object, newer: object) -> bool:
    older_uptime = number(lookup(older, "local", "uptime_ms"))
    newer_uptime = number(lookup(newer, "local", "uptime_ms"))
    return older_uptime is None or newer_uptime is None or newer_uptime < older_uptime


def counter_delta(oldest: object, newest: object, link: str, key: str) -> float | None:
    before = number(lookup(oldest, "local", "links", link, key))
    after = number(lookup(newest, "local", "links", link, key))
    if before is None or after is None or after < before:
        return None
    return after - before


def link_rates(history: Sequence[tuple[float, object]], link: str) -> LinkRates:
    if len(history) < 2:
        return LinkRates(None, None, None)
    newest_t, newest = history[-1]
    oldest_t, oldest = history[0]
    for sample_t, sample in history:
        if sample_t > newest_t - RATE_WINDOW_S:
            break
        oldest_t, oldest = sample_t, sample
    span_s = newest_t - oldest_t
    if span_s < MIN_RATE_SPAN_S or restarted(oldest, newest):
        return LinkRates(None, None, None)
    tx_bytes = counter_delta(oldest, newest, link, "tx_bytes")
    rx_bytes = counter_delta(oldest, newest, link, "rx_bytes")
    packets = counter_delta(oldest, newest, link, "tx_packets")
    failed = counter_delta(oldest, newest, link, "tx_failed")
    loss = None
    if packets is not None and failed is not None and packets > 0:
        loss = min(failed, packets) * 100 / packets
    return LinkRates(
        tx_mbps=None if tx_bytes is None else tx_bytes * 8 / span_s / 1e6,
        rx_mbps=None if rx_bytes is None else rx_bytes * 8 / span_s / 1e6,
        tx_loss_pct=loss,
    )


class RunLog:
    def __init__(self, path: Path) -> None:
        self.path: Path = path
        self.file: TextIO = path.open("a", encoding="utf-8")
        self.lock: threading.Lock = threading.Lock()

    def write(self, source: str, **fields: object) -> None:
        line = json.dumps({"t": round(time.time(), 3), "src": source, **fields}, separators=(",", ":"))
        with self.lock:
            _ = self.file.write(line + "\n")
            self.file.flush()

    def close(self) -> None:
        with self.lock:
            self.file.close()


@dataclass
class Port:
    role: str
    path: str


@dataclass
class RadioState:
    address: str
    history: collections.deque[tuple[float, object]] = field(
        default_factory=lambda: collections.deque[tuple[float, object]](maxlen=64)
    )
    poll_ms: float | None = None
    last_ok: float | None = None
    # the last answer before the current run of failures, or the start of the run
    down_since: float | None = None
    outages: list[float] = field(default_factory=lambda: list[float]())
    last_error: str = ""


@dataclass
class State:
    started: float
    radios: dict[str, RadioState]
    lock: threading.Lock = field(default_factory=threading.Lock)
    fixes: collections.deque[Fix] = field(default_factory=lambda: collections.deque[Fix](maxlen=64))
    base: tuple[float, float] | None = None
    console_lines: dict[str, str] = field(default_factory=lambda: dict[str, str]())
    port_errors: dict[str, str] = field(default_factory=lambda: dict[str, str]())
    last_mark: str = ""

    def located_fix(self) -> Fix | None:
        for fix in reversed(self.fixes):
            if fix.lat is not None:
                return fix
        return None

    def distance_m(self) -> float | None:
        fix = self.located_fix()
        if fix is None or fix.lat is None or fix.lon is None or self.base is None:
            return None
        return haversine_m(self.base[0], self.base[1], fix.lat, fix.lon)


def fetch_json(url: str, timeout_s: float) -> object:
    # radios sit on a local subnet, so any proxy in the environment would only get in the way
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    with cast(http.client.HTTPResponse, opener.open(url, timeout=timeout_s)) as response:
        body = response.read()
    return cast(object, json.loads(body))


def poll_radio(name: str, state: State, run_log: RunLog, interval_s: float, stop: threading.Event) -> None:
    with state.lock:
        radio = state.radios[name]
        radio.down_since = state.started
    url = f"http://{radio.address}/api/status"
    next_poll = time.monotonic()
    while not stop.is_set():
        requested = time.monotonic()
        try:
            status = fetch_json(url, POLL_TIMEOUT_S)
        except (OSError, ValueError) as error:
            elapsed_ms = round((time.monotonic() - requested) * 1000, 1)
            run_log.write(f"status:{name}", ms=elapsed_ms, error=str(error))
            with state.lock:
                radio.poll_ms = None
                radio.last_error = str(error)
                if radio.down_since is None:
                    radio.down_since = radio.last_ok
                    run_log.write("event", text=f"{name} unreachable", distance_m=state.distance_m())
        else:
            elapsed_ms = round((time.monotonic() - requested) * 1000, 1)
            now = time.time()
            run_log.write(f"status:{name}", ms=elapsed_ms, status=status)
            with state.lock:
                if radio.down_since is not None and radio.last_ok is not None:
                    outage_s = now - radio.down_since
                    radio.outages.append(outage_s)
                    run_log.write(
                        "event", text=f"{name} back after {outage_s:.1f} s", distance_m=state.distance_m()
                    )
                radio.down_since = None
                radio.last_ok = now
                radio.poll_ms = elapsed_ms
                radio.history.append((now, status))
        next_poll += interval_s
        wait_s = next_poll - time.monotonic()
        # a slow answer pushes the schedule on instead of firing a burst to catch up
        if wait_s < 0:
            next_poll = time.monotonic()
            wait_s = 0
        _ = stop.wait(wait_s)


def open_port(path: str, writable: bool) -> int:
    mode = os.O_RDWR if writable else os.O_RDONLY
    fd = os.open(path, mode | os.O_NOCTTY | os.O_NONBLOCK)
    try:
        _ = tty.setraw(fd)
        attributes = termios.tcgetattr(fd)
        attributes[4] = termios.B115200
        attributes[5] = termios.B115200
        termios.tcsetattr(fd, termios.TCSANOW, attributes)
    except termios.error:
        os.close(fd)
        raise
    return fd


def handle_line(port: Port, text: str, state: State, run_log: RunLog) -> None:
    if port.role == "gps":
        run_log.write("gps", line=text)
        fix = parse_gga(time.time(), text)
        if fix is not None:
            with state.lock:
                state.fixes.append(fix)
    else:
        run_log.write(f"console:{port.role}", line=text)
        with state.lock:
            state.console_lines[port.role] = text


def read_port(port: Port, gps_hz: float | None, state: State, run_log: RunLog, stop: threading.Event) -> None:
    set_rate = port.role == "gps" and gps_hz is not None
    while not stop.is_set():
        try:
            fd = open_port(port.path, writable=set_rate)
        except (OSError, termios.error) as error:
            with state.lock:
                state.port_errors[port.role] = str(error)
            run_log.write("event", text=f"{port.role} port open failed: {error}")
            _ = stop.wait(1.0)
            continue
        with state.lock:
            _ = state.port_errors.pop(port.role, None)
        try:
            if set_rate and gps_hz is not None:
                _ = os.write(fd, ubx_rate_message(gps_hz))
                run_log.write("event", text=f"asked the GPS for {gps_hz:g} Hz")
            pending = b""
            while not stop.is_set():
                readable, _, _ = select.select([fd], [], [], 0.5)
                if not readable:
                    continue
                try:
                    chunk = os.read(fd, 4096)
                except BlockingIOError:
                    continue
                # a USB serial device that went away reads as end of file
                if not chunk:
                    raise OSError("port closed")
                pending += chunk
                *lines, pending = pending.split(b"\n")
                if len(pending) > LINE_LIMIT_BYTES:
                    lines.append(pending)
                    pending = b""
                for line in lines:
                    text = line.decode(errors="replace").strip("\r\x00")
                    if text:
                        handle_line(port, text, state, run_log)
        except OSError as error:
            with state.lock:
                state.port_errors[port.role] = str(error)
            run_log.write("event", text=f"{port.role} port lost: {error}")
        finally:
            os.close(fd)
        _ = stop.wait(1.0)


def send_load(target: str, rate_mbps: Synchronized[float], sent: Synchronized[int], stop: ProcessEvent) -> None:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    payload = bytes(PAYLOAD_BYTES)
    count = 0
    next_send = time.monotonic()
    while not stop.is_set():
        rate = rate_mbps.value
        now = time.monotonic()
        if rate <= 0:
            time.sleep(0.05)
            next_send = time.monotonic()
            continue
        if now < next_send:
            if next_send - now > 0.002:
                time.sleep(next_send - now - 0.001)
            continue
        try:
            _ = sock.sendto(payload, (target, CONTROL_PORT))
            count += 1
            sent.value = count
        except OSError:
            pass
        next_send += IP_PACKET_BYTES * 8 / (rate * 1e6)
        # after a stall from the OS, pace on from now instead of bursting
        if now - next_send > 0.1:
            next_send = now
    sock.close()


def choose_ports() -> list[Port]:
    candidates = sorted(SERIAL_DIR.iterdir()) if SERIAL_DIR.is_dir() else []
    if not candidates:
        print(f"no serial ports under {SERIAL_DIR}, logging the radios only")
        return []
    print("serial ports:")
    for index, path in enumerate(candidates, 1):
        device = Path(os.path.realpath(path))
        access = "" if os.access(device, os.R_OK) else "   (no permission)"
        print(f"  {index}  {path.name}  {device.name}{access}")
    print("for each: g = GPS, r = rover console, b = base console, enter = skip")
    ports: list[Port] = []
    for index, path in enumerate(candidates, 1):
        lowered = path.name.lower()
        default = "g" if "gps" in lowered or "u-blox" in lowered else ""
        while True:
            answer = input(f"  {index} [{default or 'skip'}]: ").strip().lower() or default
            role = ROLE_KEYS.get(answer)
            if answer == "":
                break
            if role is None:
                print("    answer g, r, b, or enter to skip")
                continue
            if any(port.role == role for port in ports):
                print(f"    {role} is already chosen")
                continue
            ports.append(Port(role, str(path)))
            break
    flags = [f"--gps {port.path}" if port.role == "gps" else f"--console {port.role}={port.path}" for port in ports]
    print("same ports next time: " + (" ".join(flags) if flags else "--no-ports"))
    return ports


def ports_from_args(gps: str | None, consoles: list[str]) -> list[Port]:
    ports = [Port("gps", gps)] if gps is not None else []
    for spec in consoles:
        role, separator, path = spec.partition("=")
        if not separator or role not in ("rover", "base") or not path:
            sys.exit(f"--console takes rover=PATH or base=PATH, not {spec!r}")
        if any(port.role == role for port in ports):
            sys.exit(f"--console {role} is given twice")
        ports.append(Port(role, path))
    return ports


def check_access(ports: list[Port]) -> None:
    blocked = [port.path for port in ports if not os.access(os.path.realpath(port.path), os.R_OK)]
    if blocked:
        sys.exit(
            "no permission to read " + ", ".join(blocked) + "\n"
            + "run: sudo usermod -aG dialout $USER, then log out and back in"
        )


def parse_base(text: str) -> tuple[float, float]:
    lat_text, separator, lon_text = text.partition(",")
    try:
        lat, lon = float(lat_text), float(lon_text)
    except ValueError:
        raise argparse.ArgumentTypeError("the base is LAT,LON in decimal degrees") from None
    if not separator or not (-90 <= lat <= 90 and -180 <= lon <= 180):
        raise argparse.ArgumentTypeError("the base is LAT,LON in decimal degrees")
    return lat, lon


def positive(text: str) -> float:
    value = float(text)
    if not math.isfinite(value) or value <= 0:
        raise argparse.ArgumentTypeError("must be above 0")
    return value


def text_or_dash(value: float | None, spec: str, suffix: str = "") -> str:
    return "-" if value is None else f"{value:{spec}}{suffix}"


def put(screen: curses.window, row: int, text: str, attribute: int = 0) -> None:
    height, width = screen.getmaxyx()
    if row >= height - 1:
        return
    try:
        screen.addnstr(row, 0, text, width - 1, attribute)
    except curses.error:
        pass


def prompt(screen: curses.window, label: str) -> str:
    height, width = screen.getmaxyx()
    screen.timeout(-1)
    curses.echo()
    try:
        screen.move(height - 1, 0)
        screen.clrtoeol()
        screen.addnstr(height - 1, 0, label, width - 1)
        raw = screen.getstr(height - 1, min(len(label), width - 1), 200)
    except curses.error:
        raw = b""
    finally:
        curses.noecho()
        screen.timeout(UI_REFRESH_MS)
    return raw.decode(errors="replace").strip()


@dataclass
class Load:
    rate_mbps: float
    shared_rate: Synchronized[float]
    sent: Synchronized[int]
    last_count: int = 0
    last_t: float = 0.0
    sent_mbps: float | None = None


def draw(screen: curses.window, state: State, load: Load | None, run_log: RunLog) -> None:
    screen.erase()
    now = time.time()
    bold = curses.A_BOLD
    warn = curses.A_REVERSE
    with state.lock:
        elapsed_s = now - state.started
        put(screen, 0, f"range_log  {run_log.path.name}  {int(elapsed_s // 60)}:{int(elapsed_s % 60):02d}", bold)

        fix = state.fixes[-1] if state.fixes else None
        recent = [item for item in state.fixes if item.t > now - FIX_RATE_WINDOW_S]
        fix_hz = len(recent) / FIX_RATE_WINDOW_S
        if "gps" in state.port_errors:
            put(screen, 2, f"GPS       {state.port_errors['gps']}", warn)
        elif fix is None:
            put(screen, 2, "GPS       no data", warn)
        elif fix.lat is None or fix.lon is None:
            put(screen, 2, f"GPS       no fix, {fix.satellites} sats, age {now - fix.t:.1f} s", warn)
        else:
            stale = now - fix.t > 2.0
            put(
                screen, 2,
                f"GPS       {fix.lat:.6f} {fix.lon:.6f}  {fix.satellites} sats  hdop {text_or_dash(fix.hdop, '.1f')}"
                + f"  {fix_hz:.1f} Hz  age {now - fix.t:.1f} s",
                warn if stale else 0,
            )
        if state.base is None:
            put(screen, 3, "BASE      not set, press b at the base or pass --base", warn)
        else:
            distance = state.distance_m()
            put(screen, 3, f"BASE      {state.base[0]:.6f} {state.base[1]:.6f}   distance {text_or_dash(distance, '.0f', ' m')}", bold)
        if load is None:
            put(screen, 4, "LOAD      none, pass --load MBPS")
        else:
            on = load.shared_rate.value > 0
            put(screen, 4, f"LOAD      {'on' if on else 'off'} at {load.rate_mbps:g} Mbps, sent {text_or_dash(load.sent_mbps, '.1f', ' Mbps')}")

        rover = state.radios.get("rover")
        rover_link_up = (
            rover is not None and rover.down_since is None and bool(rover.history) and any_link_up(rover.history[-1][1])
        )
        row = 6
        for name, radio in state.radios.items():
            if radio.down_since is None:
                line = f"{name.upper():<9} {radio.address} up, poll {text_or_dash(radio.poll_ms, '.0f', ' ms')}"
                attribute = 0
            elif name != "rover" and rover_link_up:
                # polls of the base queue behind the load in the tunnel, so a full link stops them answering
                line = f"{name.upper():<9} {radio.address} no answer {now - radio.down_since:.1f} s, rover link up so the load is likely saturating it"
                attribute = 0
            else:
                line = f"{name.upper():<9} {radio.address} UNREACHABLE {now - radio.down_since:.1f} s  {radio.last_error[:60]}"
                attribute = warn
            outages = radio.outages
            if outages:
                line += f"   outages {len(outages)}, last {outages[-1]:.1f} s, longest {max(outages):.1f} s"
            put(screen, row, line, attribute)
            row += 1

        row += 1
        put(screen, row, f"{'link':<8}{'radio':<7}{'state':<15}{'rssi':>6}{'snr':>5}{'mcs':>5}{'rtt':>8}{'loss':>8}{'tx Mbps':>9}{'rx Mbps':>9}", bold)
        row += 1
        for link in LINKS:
            for name, radio in state.radios.items():
                if not radio.history or radio.down_since is not None:
                    put(screen, row, f"{link:<8}{name:<7}no answer", curses.A_DIM)
                    row += 1
                    continue
                status = radio.history[-1][1]
                link_state = lookup(status, "links", link, "state")
                state_s = number(lookup(status, "links", link, "state_s"))
                local = lookup(status, "local", "links", link)
                rates = link_rates(radio.history, link)
                state_text = f"{link_state if isinstance(link_state, str) else '-'} {text_or_dash(state_s, '.0f', 's')}"
                put(
                    screen, row,
                    f"{link:<8}{name:<7}{state_text:<15}"
                    + f"{text_or_dash(number(lookup(local, 'rssi_dbm')), '.0f'):>6}"
                    + f"{text_or_dash(number(lookup(local, 'snr_db')), '.0f'):>5}"
                    + f"{text_or_dash(number(lookup(local, 'mcs')), '.0f'):>5}"
                    + f"{text_or_dash(number(lookup(status, 'links', link, 'rtt_ms')), '.0f', 'ms'):>8}"
                    + f"{text_or_dash(rates.tx_loss_pct, '.1f', '%'):>8}"
                    + f"{text_or_dash(rates.tx_mbps, '.2f'):>9}"
                    + f"{text_or_dash(rates.rx_mbps, '.2f'):>9}",
                    0 if link_state == "up" else curses.A_DIM,
                )
                row += 1

        row += 1
        for role in ("rover", "base"):
            if role in state.port_errors:
                put(screen, row, f"{role} console: {state.port_errors[role]}", warn)
                row += 1
            elif role in state.console_lines:
                put(screen, row, f"{role} console: {state.console_lines[role]}")
                row += 1
        if state.last_mark:
            put(screen, row, f"last mark: {state.last_mark}")
    height, width = screen.getmaxyx()
    try:
        screen.addnstr(height - 1, 0, "b set base here   m mark   l load on/off   q quit", width - 1, curses.A_DIM)
    except curses.error:
        pass
    screen.refresh()


def run_ui(screen: curses.window, state: State, load: Load | None, run_log: RunLog) -> None:
    try:
        _ = curses.curs_set(0)
    except curses.error:
        pass
    screen.timeout(UI_REFRESH_MS)
    last_load_log = 0.0
    while True:
        now = time.monotonic()
        if load is not None and now - last_load_log >= 1.0:
            count = load.sent.value
            if load.last_t > 0:
                load.sent_mbps = (count - load.last_count) * IP_PACKET_BYTES * 8 / (now - load.last_t) / 1e6
            load.last_count, load.last_t = count, now
            run_log.write("load", rate_mbps=load.shared_rate.value, sent_packets=count)
            last_load_log = now
        draw(screen, state, load, run_log)
        key = screen.getch()
        if key in (ord("q"), ord("Q")):
            return
        if key == ord("b"):
            new_base: tuple[float, float] | None = None
            with state.lock:
                fix = state.located_fix()
                if fix is not None and fix.lat is not None and fix.lon is not None and time.time() - fix.t < 3.0:
                    new_base = (fix.lat, fix.lon)
                    state.base = new_base
            if new_base is None:
                curses.beep()
            else:
                run_log.write("base", lat=new_base[0], lon=new_base[1], origin="gps")
        elif key == ord("m"):
            note = prompt(screen, "mark note, enter to save: ")
            with state.lock:
                state.last_mark = f"{datetime.now():%H:%M:%S} {note}".strip()
                distance = state.distance_m()
            run_log.write("mark", note=note, distance_m=distance)
        elif key == ord("l") and load is not None:
            turning_on = load.shared_rate.value <= 0
            load.shared_rate.value = load.rate_mbps if turning_on else 0.0
            run_log.write("event", text=f"load {'on' if turning_on else 'off'} at {load.rate_mbps:g} Mbps")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    _ = parser.add_argument("--name", help="added to the log file name, letters, digits, - and _")
    _ = parser.add_argument("--gps", help="the GPS serial port, skips the port questions")
    _ = parser.add_argument("--console", action="append", default=[], help="rover=PATH or base=PATH, skips the port questions")
    _ = parser.add_argument("--no-ports", action="store_true", help="log the radios only, without asking about ports")
    _ = parser.add_argument("--rover", default=DEFAULT_RADIOS["rover"], help="the rover radio's address")
    _ = parser.add_argument("--base", default=DEFAULT_RADIOS["base"], help="the base radio's address")
    _ = parser.add_argument("--base-point", type=parse_base, help="the base's position as LAT,LON, instead of pressing b there")
    _ = parser.add_argument("--poll-hz", type=positive, default=4.0, help="status polls per second for each radio")
    _ = parser.add_argument("--gps-hz", type=positive, default=5.0, help=f"GPS fix rate to ask for, up to {MAX_GPS_HZ:g}")
    _ = parser.add_argument("--load", type=positive, help="UDP Mbps to send to the base radio, starts on, l toggles it")
    args = parser.parse_args()
    name = cast(str | None, args.name)
    gps_hz = cast(float, args.gps_hz)
    poll_hz = cast(float, args.poll_hz)
    load_mbps = cast(float | None, args.load)
    if name is not None and not NAME_PATTERN.fullmatch(name):
        sys.exit("--name takes letters, digits, - and _ only")
    if gps_hz > MAX_GPS_HZ:
        sys.exit(f"--gps-hz is at most {MAX_GPS_HZ:g}, the u-blox 7's limit")

    gps_path = cast(str | None, args.gps)
    console_specs = cast(list[str], args.console)
    if cast(bool, args.no_ports):
        ports: list[Port] = []
    elif gps_path is not None or console_specs:
        ports = ports_from_args(gps_path, console_specs)
    else:
        if not sys.stdin.isatty():
            sys.exit("pass --gps and --console, or --no-ports, when not run from a terminal")
        ports = choose_ports()
    check_access(ports)

    radios = {"rover": cast(str, args.rover), "base": cast(str, args.base)}
    RUNS_DIR.mkdir(exist_ok=True)
    path = RUNS_DIR / f"{datetime.now():%Y%m%d-%H%M%S}{'-' + name if name else ''}.jsonl"
    run_log = RunLog(path)
    configs: dict[str, object] = {}
    for radio_name, address in radios.items():
        try:
            configs[radio_name] = fetch_json(f"http://{address}/api/config", CONFIG_TIMEOUT_S)
        except (OSError, ValueError) as error:
            configs[radio_name] = {"error": str(error)}
            print(f"warning: no config from the {radio_name} at {address}: {error}", file=sys.stderr)
    run_log.write(
        "meta", argv=sys.argv, radios=radios, ports=[port.__dict__ for port in ports],
        poll_hz=poll_hz, gps_hz=gps_hz, load_mbps=load_mbps, configs=configs,
    )

    state = State(started=time.time(), radios={key: RadioState(address) for key, address in radios.items()})
    base_point = cast(tuple[float, float] | None, args.base_point)
    if base_point is not None:
        state.base = base_point
        run_log.write("base", lat=base_point[0], lon=base_point[1], origin="argument")

    stop = threading.Event()
    threads = [
        threading.Thread(target=poll_radio, args=(radio_name, state, run_log, 1 / poll_hz, stop), daemon=True)
        for radio_name in radios
    ]
    threads += [
        threading.Thread(target=read_port, args=(port, gps_hz, state, run_log, stop), daemon=True) for port in ports
    ]
    for thread in threads:
        thread.start()

    load: Load | None = None
    load_stop = multiprocessing.Event()
    load_process: multiprocessing.Process | None = None
    if load_mbps is not None:
        shared_rate: Synchronized[float] = multiprocessing.Value("d", load_mbps)
        sent: Synchronized[int] = multiprocessing.Value("Q", 0)
        load = Load(rate_mbps=load_mbps, shared_rate=shared_rate, sent=sent)
        # a separate process, so pacing thousands of packets a second never fights the GIL with the readers
        load_target = urllib.parse.urlsplit(f"http://{radios['base']}").hostname or radios["base"]
        load_process = multiprocessing.Process(target=send_load, args=(load_target, shared_rate, sent, load_stop), daemon=True)
        load_process.start()
        run_log.write("event", text=f"load on at {load_mbps:g} Mbps")

    try:
        curses.wrapper(run_ui, state, load, run_log)
    except KeyboardInterrupt:
        pass
    finally:
        stop.set()
        load_stop.set()
        if load_process is not None:
            load_process.join(timeout=2.0)
        for thread in threads:
            thread.join(timeout=2.0)
        run_log.write("event", text="stop")
        run_log.close()
    print(f"saved {path}")


if __name__ == "__main__":
    main()
