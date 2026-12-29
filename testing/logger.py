#!/usr/bin/env python3
"""Range test logger: the GPS, both radios' status API and their consoles into one JSONL file, with a live view."""

from __future__ import annotations

import argparse
import collections
import http.client
import http.server
import curses
import json
import math
import multiprocessing
import os
import re
import select
import signal
import socket
import socketserver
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
from typing import ClassVar, TextIO, cast, override

DEFAULT_RADIOS = {"rover": "10.1.0.6", "base": "10.1.0.7"}
ROLES = ("rover", "base")
LINKS = ("halow", "wifi_2_4", "wifi_5")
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
BASE_FIX_MAX_AGE_S = 3.0
PEER_PORT = 8090
PEER_INTERVAL_S = 1.0
PEER_TIMEOUT_S = 2.0
PEER_MAX_BYTES = 65536
PEER_MARKS = 10
# a parked GPS wanders by a few metres, which should not count as the base moving
BASE_MOVE_M = 10.0
WEB_PAGE = Path(__file__).resolve().parent / "logger_web.html"
DEFAULT_TILES = Path(__file__).resolve().parent / "tiles"
TILE_PATH = re.compile(r"/tiles/(\d{1,2})/(\d{1,8})/(\d{1,8})\.png")
MAX_POST_BYTES = 4096
MAX_NOTE_CHARS = 200
SERIES_STEP_S = 1.0
TRACK_FIX_MAX_AGE_S = 2.0
SERIES_KEYS = ("rssi_dbm", "snr_db", "mcs", "tx_loss_pct", "tx_mbps", "rx_mbps")
PROBE_PACKETS = 40
# paced well under HaLow's rate, so the burst neither overflows the cabled radio's ring nor queues long
PROBE_RATE_MBPS = 2.0
PROBE_SETTLE_S = 0.5
# a status is written whole this often, so a log cut short or partly lost decodes again from there
FULL_STATUS_S = 10.0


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
    if not math.isfinite(value):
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


# None when the two differ in shape, since then only the whole status describes the newer one
def status_delta(older: object, newer: object) -> dict[str, object] | None:
    if not isinstance(older, dict) or not isinstance(newer, dict):
        return None
    older_tree = cast(dict[str, object], older)
    newer_tree = cast(dict[str, object], newer)
    if older_tree.keys() != newer_tree.keys():
        return None
    delta: dict[str, object] = {}
    for key, value in newer_tree.items():
        before = older_tree[key]
        if isinstance(value, dict) or isinstance(before, dict):
            nested = status_delta(cast(object, before), cast(object, value))
            if nested is None:
                return None
            if nested:
                delta[key] = nested
        # 1, 1.0 and True compare equal, but JSON writes them differently
        elif value != before or value.__class__ is not before.__class__:
            delta[key] = value
    return delta


def apply_status_delta(older: dict[str, object], delta: dict[str, object]) -> dict[str, object]:
    newer = dict(older)
    for key, value in delta.items():
        before = older.get(key)
        if isinstance(value, dict) and isinstance(before, dict):
            newer[key] = apply_status_delta(cast(dict[str, object], before), cast(dict[str, object], value))
        else:
            newer[key] = value
    return newer


# written holds each radio's last decoded status, which the next record's delta builds on
def record_status(record: dict[str, object], name: str, written: dict[str, dict[str, object]]) -> dict[str, object] | None:
    status = record.get("status")
    delta = record.get("delta")
    if isinstance(delta, dict) and name in written:
        status = apply_status_delta(written[name], cast(dict[str, object], delta))
    if not isinstance(status, dict):
        _ = written.pop(name, None)
        return None
    written[name] = cast(dict[str, object], status)
    return written[name]


def push_history(history: collections.deque[tuple[float, object]], t: float, status: object) -> None:
    history.append((t, status))
    # link_rates measures from the newest sample at or before the window start, so keep exactly one of those
    while len(history) > 1 and history[1][0] <= t - RATE_WINDOW_S:
        _ = history.popleft()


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
        default_factory=lambda: collections.deque[tuple[float, object]]()
    )
    poll_ms: float | None = None
    last_ok: float | None = None
    # the last answer before the current run of failures, or the start of the run
    down_since: float | None = None
    outages: list[float] = field(default_factory=lambda: list[float]())
    last_error: str = ""


@dataclass
class Mark:
    t: float
    note: str
    lat: float | None
    lon: float | None


@dataclass
class State:
    started: float
    radios: dict[str, RadioState]
    # the radio cabled to this PC, the other one answers only through the tunnel over a radio link
    near: str
    lock: threading.Lock = field(default_factory=threading.Lock)
    fixes: collections.deque[Fix] = field(default_factory=lambda: collections.deque[Fix](maxlen=64))
    base: tuple[float, float] | None = None
    console_lines: dict[str, str] = field(default_factory=lambda: dict[str, str]())
    port_errors: dict[str, str] = field(default_factory=lambda: dict[str, str]())
    marks: list[Mark] = field(default_factory=lambda: list[Mark]())
    # with --share-gps this PC's GPS is the base's position, and fixes holds what the rover's logger sends
    shares_gps: bool = False
    base_followed: bool = False
    own_gga: tuple[float, str] | None = None
    own_marks: list[dict[str, object]] = field(default_factory=lambda: list[dict[str, object]]())
    peer_mark_t: float = 0.0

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

    # call with the lock held
    def near_link_up(self) -> bool:
        near = self.radios.get(self.near)
        return near is not None and near.down_since is None and bool(near.history) and any_link_up(near.history[-1][1])

    # call with the lock held
    def tunnel_silent(self, name: str) -> bool:
        radio = self.radios[name]
        return radio.down_since is not None and name != self.near and self.near_link_up()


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
    written: object = None
    written_whole_at = 0.0
    next_poll = time.monotonic()
    while not stop.is_set():
        requested = time.monotonic()
        try:
            status = fetch_json(url, POLL_TIMEOUT_S)
        except (OSError, ValueError) as error:
            elapsed_ms = round((time.monotonic() - requested) * 1000, 1)
            run_log.write(f"status:{name}", ms=elapsed_ms, error=str(error))
            written = None
            with state.lock:
                radio.poll_ms = None
                radio.last_error = str(error)
                if radio.down_since is None:
                    radio.down_since = radio.last_ok
                    run_log.write("event", text=f"{name} unreachable", distance_m=state.distance_m())
        else:
            elapsed_ms = round((time.monotonic() - requested) * 1000, 1)
            now = time.time()
            delta = None
            if written is not None and now - written_whole_at < FULL_STATUS_S and not restarted(written, status):
                delta = status_delta(written, status)
            if delta is None:
                run_log.write(f"status:{name}", ms=elapsed_ms, status=status)
                written_whole_at = now
            else:
                run_log.write(f"status:{name}", ms=elapsed_ms, delta=delta)
            written = status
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
                push_history(radio.history, now, status)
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
        fix = parse_gga(time.time(), text)
        # GGA is all the report reads, and the other sentences were most of the GPS log
        if fix is None:
            return
        if fix.lat is not None and fix.lon is not None:
            with state.lock:
                state.own_gga = (fix.t, text)
            if state.shares_gps:
                update_base(state, run_log, (fix.lat, fix.lon))
        if not state.shares_gps:
            run_log.write("gps", line=text)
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
    # Ctrl-C reaches this process too, but the parent ends it through stop
    _ = signal.signal(signal.SIGINT, signal.SIG_IGN)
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


# macOS has no /dev/serial/by-id
def serial_candidates() -> list[Path]:
    if SERIAL_DIR.is_dir():
        return sorted(SERIAL_DIR.iterdir())
    return sorted(Path("/dev").glob("cu.usb*"))


def choose_ports() -> list[Port]:
    candidates = serial_candidates()
    if not candidates:
        print("no USB serial ports found, logging the radios only")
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
            + "run ./setup.sh, which adds you to the serial group, then log out and back in"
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


def sample_load(load: Load, run_log: RunLog) -> None:
    now = time.monotonic()
    count = load.sent.value
    if load.last_t > 0:
        load.sent_mbps = (count - load.last_count) * IP_PACKET_BYTES * 8 / (now - load.last_t) / 1e6
    load.last_count, load.last_t = count, now
    run_log.write("load", rate_mbps=load.shared_rate.value, sent_packets=count)


def toggle_load(load: Load, run_log: RunLog) -> bool:
    with load.shared_rate.get_lock():
        turning_on = load.shared_rate.value <= 0
        load.shared_rate.value = load.rate_mbps if turning_on else 0.0
    run_log.write("event", text=f"load {'on' if turning_on else 'off'} at {load.rate_mbps:g} Mbps")
    return turning_on


def set_base_here(state: State, run_log: RunLog) -> bool:
    if state.base_followed:
        return False
    with state.lock:
        fix = state.located_fix()
        if fix is None or fix.lat is None or fix.lon is None or time.time() - fix.t >= BASE_FIX_MAX_AGE_S:
            return False
        state.base = (fix.lat, fix.lon)
    run_log.write("base", lat=fix.lat, lon=fix.lon, origin="gps")
    return True


def update_base(state: State, run_log: RunLog, position: tuple[float, float]) -> None:
    with state.lock:
        if state.base is not None and haversine_m(*state.base, *position) < BASE_MOVE_M:
            return
        state.base = position
    run_log.write("base", lat=position[0], lon=position[1], origin="base gps")


def peer_message(state: State) -> bytes:
    with state.lock:
        own_gga = state.own_gga
        marks = state.own_marks[-PEER_MARKS:]
    fresh = own_gga is not None and time.time() - own_gga[0] < BASE_FIX_MAX_AGE_S
    message = {"gga": own_gga[1] if own_gga is not None and fresh else None, "marks": marks}
    return json.dumps(message).encode() + b"\n"


def apply_peer_message(state: State, run_log: RunLog, raw: bytes) -> bool:
    message = cast(object, json.loads(raw))
    gga = lookup(message, "gga")
    fix = parse_gga(time.time(), gga) if isinstance(gga, str) else None
    located = fix is not None and fix.lat is not None and fix.lon is not None
    if fix is not None and fix.lat is not None and fix.lon is not None:
        if state.shares_gps:
            run_log.write("gps", line=gga)
            with state.lock:
                state.fixes.append(fix)
        else:
            update_base(state, run_log, (fix.lat, fix.lon))
    marks = lookup(message, "marks")
    for entry in cast(list[object], marks) if isinstance(marks, list) else []:
        sent_at, note = number(lookup(entry, "t")), lookup(entry, "note")
        if sent_at is None or not isinstance(note, str):
            continue
        with state.lock:
            # the last few marks come with every message, so ones made during an outage still arrive
            is_new = sent_at > state.peer_mark_t
            state.peer_mark_t = max(state.peer_mark_t, sent_at)
        if is_new:
            add_mark(state, run_log, f"{far_radio(state.near)}: {note[:MAX_NOTE_CHARS]}")
    return located


def follow_peer(host: str, state: State, run_log: RunLog, stop: threading.Event) -> None:
    last_problem: str | None = None
    while not stop.is_set():
        try:
            with socket.create_connection((host, PEER_PORT), timeout=PEER_TIMEOUT_S) as connection:
                connection.sendall(peer_message(state))
                with connection.makefile("rb") as stream:
                    raw = stream.readline(PEER_MAX_BYTES)
            problem = "" if apply_peer_message(state, run_log, raw) else "no fix"
        except (OSError, ValueError) as error:
            problem = str(error)
        if problem != last_problem:
            run_log.write("event", text=f"base gps {problem or 'ok'}")
            last_problem = problem
        _ = stop.wait(PEER_INTERVAL_S)


class PeerServer(socketserver.ThreadingTCPServer):
    allow_reuse_address: bool = True
    daemon_threads: bool = True

    def __init__(self, address: str, state: State, run_log: RunLog) -> None:
        self.state: State = state
        self.run_log: RunLog = run_log
        super().__init__((address, PEER_PORT), PeerHandler)


class PeerHandler(socketserver.StreamRequestHandler):
    timeout: ClassVar[float | None] = PEER_TIMEOUT_S

    @override
    def handle(self) -> None:
        if not isinstance(self.server, PeerServer):
            return
        try:
            raw = self.rfile.readline(PEER_MAX_BYTES)
            _ = self.wfile.write(peer_message(self.server.state))
            _ = apply_peer_message(self.server.state, self.server.run_log, raw)
        except (OSError, ValueError):
            pass


# binding to this address alone keeps the position off any other network this PC is on
def address_towards(host: str) -> str:
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.connect((host, CONTROL_PORT))
        return cast(tuple[str, int], sock.getsockname())[0]


def save_mark(state: State, run_log: RunLog, note: str) -> None:
    with state.lock:
        state.own_marks.append({"t": time.time(), "note": note[:MAX_NOTE_CHARS]})
    add_mark(state, run_log, note)


def add_mark(state: State, run_log: RunLog, note: str) -> None:
    with state.lock:
        fix = state.located_fix()
        distance = state.distance_m()
        lat = None if fix is None else fix.lat
        lon = None if fix is None else fix.lon
        state.marks.append(Mark(time.time(), note, lat, lon))
    run_log.write("mark", note=note, distance_m=distance)


def draw(screen: curses.window, state: State, load: Load | None, run_log: RunLog) -> None:
    screen.erase()
    now = time.time()
    bold = curses.A_BOLD
    warn = curses.A_REVERSE
    with state.lock:
        elapsed_s = now - state.started
        put(screen, 0, f"logger  {run_log.path.name}  {int(elapsed_s // 60)}:{int(elapsed_s % 60):02d}", bold)

        fix = state.fixes[-1] if state.fixes else None
        recent = [item for item in state.fixes if item.t > now - FIX_RATE_WINDOW_S]
        fix_hz = len(recent) / FIX_RATE_WINDOW_S
        if "gps" in state.port_errors:
            put(screen, 2, f"GPS       {state.port_errors['gps']}", warn)
        elif fix is None:
            put(screen, 2, "GPS       nothing from the rover yet" if state.shares_gps else "GPS       no data", warn)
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
            hint = "waiting for the base GPS" if state.base_followed else "not set, press b at the base or pass --base-point"
            put(screen, 3, f"BASE      {hint}", warn)
        else:
            distance = state.distance_m()
            put(screen, 3, f"BASE      {state.base[0]:.6f} {state.base[1]:.6f}   distance {text_or_dash(distance, '.0f', ' m')}", bold)
        if load is None:
            put(screen, 4, "LOAD      none, pass --load MBPS")
        else:
            on = load.shared_rate.value > 0
            put(screen, 4, f"LOAD      {'on' if on else 'off'} at {load.rate_mbps:g} Mbps, sent {text_or_dash(load.sent_mbps, '.1f', ' Mbps')}")

        row = 6
        for name, radio in state.radios.items():
            if radio.down_since is None:
                line = f"{name.upper():<9} {radio.address} up, poll {text_or_dash(radio.poll_ms, '.0f', ' ms')}"
                attribute = 0
            elif state.tunnel_silent(name):
                line = f"{name.upper():<9} {radio.address} no answer {now - radio.down_since:.1f} s, {state.near} has a link up, so tunnel polls are lost or queued"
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
        if state.marks:
            mark = state.marks[-1]
            put(screen, row, f"last mark: {datetime.fromtimestamp(mark.t):%H:%M:%S} {mark.note}".rstrip())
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
            sample_load(load, run_log)
            last_load_log = now
        draw(screen, state, load, run_log)
        key = screen.getch()
        if key in (ord("q"), ord("Q")):
            return
        if key == ord("b"):
            if not set_base_here(state, run_log):
                curses.beep()
        elif key == ord("m"):
            save_mark(state, run_log, prompt(screen, "mark note, enter to save: "))
        elif key == ord("l") and load is not None:
            _ = toggle_load(load, run_log)


@dataclass
class WebContext:
    state: State
    load: Load | None
    run_log: RunLog
    page: bytes
    tiles: Path | None
    online_tiles: bool
    # one point a second for the page's charts and track, kept whole so a reloaded page gets the run back
    series: list[dict[str, object]] = field(default_factory=lambda: list[dict[str, object]]())


# call with the lock held
def link_view(radio: RadioState, link: str) -> dict[str, object] | None:
    if not radio.history or radio.down_since is not None:
        return None
    status = radio.history[-1][1]
    link_state = lookup(status, "links", link, "state")
    local = lookup(status, "local", "links", link)
    rates = link_rates(radio.history, link)
    return {
        "state": link_state if isinstance(link_state, str) else None,
        "state_s": number(lookup(status, "links", link, "state_s")),
        "rssi_dbm": number(lookup(local, "rssi_dbm")),
        "snr_db": number(lookup(local, "snr_db")),
        "mcs": number(lookup(local, "mcs")),
        "rtt_ms": number(lookup(status, "links", link, "rtt_ms")),
        "tx_loss_pct": rates.tx_loss_pct,
        "tx_mbps": rates.tx_mbps,
        "rx_mbps": rates.rx_mbps,
    }


def series_point(state: State) -> dict[str, object]:
    now = time.time()
    with state.lock:
        lat: float | None = None
        lon: float | None = None
        distance: float | None = None
        fix = state.located_fix()
        if fix is not None and now - fix.t <= TRACK_FIX_MAX_AGE_S:
            lat, lon, distance = fix.lat, fix.lon, state.distance_m()
        radios: dict[str, object] = {}
        for name, radio in state.radios.items():
            links: dict[str, object] = {}
            for link in LINKS:
                view = link_view(radio, link)
                if view is None:
                    links[link] = None
                else:
                    links[link] = {"up": view["state"] == "up", **{key: view[key] for key in SERIES_KEYS}}
            radios[name] = links
    return {"t": round(now, 2), "lat": lat, "lon": lon, "distance_m": distance, "radios": radios}


def snapshot(context: WebContext) -> dict[str, object]:
    state = context.state
    load = context.load
    now = time.time()
    load_view: dict[str, object] | None = None
    if load is not None:
        load_view = {"on": load.shared_rate.value > 0, "rate_mbps": load.rate_mbps, "sent_mbps": load.sent_mbps}
    with state.lock:
        fix = state.fixes[-1] if state.fixes else None
        recent_fixes = sum(1 for item in state.fixes if item.t > now - FIX_RATE_WINDOW_S)
        gps: dict[str, object] = {
            "error": state.port_errors.get("gps"),
            "has_data": fix is not None,
            "lat": None if fix is None else fix.lat,
            "lon": None if fix is None else fix.lon,
            "satellites": None if fix is None else fix.satellites,
            "hdop": None if fix is None else fix.hdop,
            "age_s": None if fix is None else now - fix.t,
            "hz": recent_fixes / FIX_RATE_WINDOW_S,
        }
        radios: dict[str, object] = {}
        for name, radio in state.radios.items():
            silent = radio.down_since is not None
            radios[name] = {
                "address": radio.address,
                "answering": not silent,
                "poll_ms": radio.poll_ms,
                "silent_s": None if radio.down_since is None else now - radio.down_since,
                "tunnel_silent": state.tunnel_silent(name),
                "error": radio.last_error,
                "outages": len(radio.outages),
                "last_outage_s": radio.outages[-1] if radio.outages else None,
                "longest_outage_s": max(radio.outages) if radio.outages else None,
                "links": {link: link_view(radio, link) for link in LINKS},
            }
        consoles = {
            role: {"line": state.console_lines.get(role), "error": state.port_errors.get(role)}
            for role in ("rover", "base")
        }
        marks = [{"t": mark.t, "note": mark.note, "lat": mark.lat, "lon": mark.lon} for mark in state.marks]
        return {
            "file": context.run_log.path.name,
            "now": now,
            "started": state.started,
            "links": list(LINKS),
            "near": state.near,
            "far": far_radio(state.near),
            "tiles": context.tiles is not None or context.online_tiles,
            "online_tiles": context.online_tiles,
            "gps": gps,
            "base": None if state.base is None else list(state.base),
            "base_followed": state.base_followed,
            "shares_gps": state.shares_gps,
            "distance_m": state.distance_m(),
            "load": load_view,
            "radios": radios,
            "consoles": consoles,
            "marks": marks,
        }


class WebServer(http.server.ThreadingHTTPServer):
    daemon_threads: bool = True

    def __init__(self, port: int) -> None:
        super().__init__(("127.0.0.1", port), WebHandler)
        self.port: int = port
        # served only once run_web sets it, after the run has started
        self.context: WebContext | None = None
        # a page on another site can reach 127.0.0.1 by DNS rebinding, but it cannot forge the Host header
        self.allowed_hosts: frozenset[str] = frozenset({f"127.0.0.1:{port}", f"localhost:{port}"})

    # the browser drops tile requests it no longer needs when the map moves, so a closed connection is routine
    @override
    def handle_error(self, request: socket.socket | tuple[bytes, socket.socket], client_address: object) -> None:
        if isinstance(sys.exception(), ConnectionError):
            return
        super().handle_error(request, client_address)


class WebHandler(http.server.BaseHTTPRequestHandler):
    @override
    def log_message(self, format: str, *args: object) -> None:
        del format, args

    def web_server(self) -> WebServer | None:
        server = self.server
        return server if isinstance(server, WebServer) else None

    def send_body(self, code: int, content_type: str, body: bytes, cache: str = "no-store") -> None:
        self.send_response(code)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", cache)
        self.end_headers()
        _ = self.wfile.write(body)

    def send_json(self, code: int, value: object) -> None:
        self.send_body(code, "application/json", json.dumps(value, separators=(",", ":"), allow_nan=False).encode())

    def checked_context(self) -> WebContext | None:
        server = self.web_server()
        if server is None or server.context is None:
            self.send_error(503)
            return None
        if self.headers.get("Host", "") not in server.allowed_hosts:
            self.send_error(403)
            return None
        return server.context

    def do_GET(self) -> None:
        context = self.checked_context()
        if context is None:
            return
        url = urllib.parse.urlsplit(self.path)
        tile = TILE_PATH.fullmatch(url.path)
        if url.path == "/":
            self.send_body(200, "text/html; charset=utf-8", context.page)
        elif url.path == "/state":
            since_text = urllib.parse.parse_qs(url.query).get("since", ["0"])[0]
            since = int(since_text) if since_text.isdigit() else 0
            view = snapshot(context)
            with context.state.lock:
                # a page left open across a restart asks past the end, so it gets the new run from the start
                series_from = since if since <= len(context.series) else 0
                view["series_from"] = series_from
                view["series"] = context.series[series_from:]
            self.send_json(200, view)
        elif tile is not None and context.tiles is not None:
            path = context.tiles / tile.group(1) / tile.group(2) / f"{tile.group(3)}.png"
            try:
                body = path.read_bytes()
            except OSError:
                self.send_error(404)
                return
            self.send_body(200, "image/png", body, cache="max-age=86400")
        else:
            self.send_error(404)

    def do_POST(self) -> None:
        context = self.checked_context()
        if context is None:
            return
        if self.path != "/action":
            self.send_json(404, {"ok": False, "message": "unknown path"})
            return
        # a JSON body forces a CORS preflight, which this server never answers, so other sites cannot post here
        if self.headers.get("Content-Type", "").split(";")[0].strip() != "application/json":
            self.send_json(415, {"ok": False, "message": "send application/json"})
            return
        length_text = self.headers.get("Content-Length", "")
        if not length_text.isdigit() or int(length_text) > MAX_POST_BYTES:
            self.send_json(400, {"ok": False, "message": "bad Content-Length"})
            return
        try:
            request = cast(object, json.loads(self.rfile.read(int(length_text))))
        except ValueError:
            self.send_json(400, {"ok": False, "message": "body is not JSON"})
            return
        action = lookup(request, "action")
        if action == "base":
            if set_base_here(context.state, context.run_log):
                self.send_json(200, {"ok": True, "message": "base set here"})
            else:
                self.send_json(200, {"ok": False, "message": f"no GPS fix in the last {BASE_FIX_MAX_AGE_S:g} s"})
        elif action == "mark":
            note = lookup(request, "note")
            if not isinstance(note, str):
                self.send_json(400, {"ok": False, "message": "note must be text"})
                return
            note = note.strip()[:MAX_NOTE_CHARS]
            save_mark(context.state, context.run_log, note)
            self.send_json(200, {"ok": True, "message": f"mark saved: {note}" if note else "mark saved"})
        elif action == "load":
            if context.load is None:
                self.send_json(200, {"ok": False, "message": "started without --load"})
                return
            turned_on = toggle_load(context.load, context.run_log)
            self.send_json(200, {"ok": True, "message": f"load {'on' if turned_on else 'off'}"})
        else:
            self.send_json(400, {"ok": False, "message": "unknown action"})


def run_web(server: WebServer, context: WebContext) -> None:
    server.context = context
    threading.Thread(target=server.serve_forever, daemon=True).start()
    url = f"http://127.0.0.1:{server.port}/"
    print(f"live view at {url}, Ctrl-C here stops the run", flush=True)
    try:
        while True:
            if context.load is not None:
                sample_load(context.load, context.run_log)
            point = series_point(context.state)
            with context.state.lock:
                context.series.append(point)
            time.sleep(SERIES_STEP_S)
    finally:
        server.shutdown()
        server.server_close()


def far_radio(near: str) -> str:
    return "base" if near == "rover" else "rover"


def host_of(address: str) -> str:
    return urllib.parse.urlsplit(f"http://{address}").hostname or address


def total_rx_bytes(status: object) -> float | None:
    counts = [number(lookup(status, "local", "links", link, "rx_bytes")) for link in LINKS]
    return None if any(count is None for count in counts) else sum(count for count in counts if count is not None)


# a radio's rx_bytes counts only frames off its radio links, so a burst to its control port shows up there only if it is far
def near_from_probe(rx_gain: dict[str, float]) -> str | None:
    threshold = PROBE_PACKETS * IP_PACKET_BYTES / 2
    crossed = [name for name, gain in rx_gain.items() if gain >= threshold]
    if len(rx_gain) != len(ROLES) or len(crossed) != 1:
        return None
    return far_radio(crossed[0])


def detect_near(radios: dict[str, str]) -> str | None:
    answering: list[str] = []
    for name, address in radios.items():
        try:
            _ = fetch_json(f"http://{address}/api/status", POLL_TIMEOUT_S)
        except (OSError, ValueError):
            continue
        answering.append(name)
    # the far radio answers only through the cabled one, so a lone answer settles it
    if len(answering) != len(ROLES):
        return answering[0] if len(answering) == 1 else None
    rx_gain: dict[str, float] = {}
    payload = bytes(PAYLOAD_BYTES)
    interval_s = IP_PACKET_BYTES * 8 / (PROBE_RATE_MBPS * 1e6)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        for name, address in radios.items():
            try:
                before = total_rx_bytes(fetch_json(f"http://{address}/api/status", POLL_TIMEOUT_S))
                for _ in range(PROBE_PACKETS):
                    _ = sock.sendto(payload, (host_of(address), CONTROL_PORT))
                    time.sleep(interval_s)
                time.sleep(PROBE_SETTLE_S)
                after = total_rx_bytes(fetch_json(f"http://{address}/api/status", POLL_TIMEOUT_S))
            except (OSError, ValueError):
                return None
            # a restart during the probe resets the counters, so the gain means nothing
            if before is None or after is None or after < before:
                return None
            rx_gain[name] = after - before
    return near_from_probe(rx_gain)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    _ = parser.add_argument("--name", help="added to the log file name, letters, digits, - and _")
    _ = parser.add_argument("--gps", help="the GPS serial port, skips the port questions")
    _ = parser.add_argument("--console", action="append", default=[], help="rover=PATH or base=PATH, skips the port questions")
    _ = parser.add_argument("--no-ports", action="store_true", help="log the radios only, without asking about ports")
    _ = parser.add_argument("--rover", default=DEFAULT_RADIOS["rover"], help="the rover radio's address")
    _ = parser.add_argument("--base", default=DEFAULT_RADIOS["base"], help="the base radio's address")
    base_position = parser.add_mutually_exclusive_group()
    _ = base_position.add_argument("--base-gps", metavar="HOST", help="take the base's position from the --share-gps logger at this address")
    _ = base_position.add_argument("--share-gps", action="store_true", help="on the PC parked at the base, swap positions and marks with the rover's --base-gps logger")
    _ = base_position.add_argument("--base-point", type=parse_base, help="the base's position as LAT,LON, instead of pressing b there")
    _ = parser.add_argument("--near", choices=ROLES, help="the radio cabled to this PC, probed for when not given")
    _ = parser.add_argument("--poll-hz", type=positive, default=20.0, help="status polls per second of the cabled radio")
    # each poll of the far radio is a TCP exchange over the radio link, so it takes airtime from the link under test
    _ = parser.add_argument("--far-poll-hz", type=positive, default=4.0, help="status polls per second of the far radio")
    _ = parser.add_argument("--gps-hz", type=positive, default=5.0, help=f"GPS fix rate to ask for, up to {MAX_GPS_HZ:g}")
    _ = parser.add_argument("--load", type=positive, help="UDP Mbps to send to the far radio, starts on, l toggles it")
    _ = parser.add_argument(
        "--web", nargs="?", const=8080, type=int, metavar="PORT",
        help="show the live view in a browser instead of the terminal, on port 8080 unless given",
    )
    _ = parser.add_argument("--tiles", type=Path, help=f"map tiles as z/x/y.png for --web, {DEFAULT_TILES} when it exists")
    _ = parser.add_argument("--online-tiles", action="store_true", help="with --web, fetch map tiles missing from the folder from Google")
    args = parser.parse_args()
    name = cast(str | None, args.name)
    gps_hz = cast(float, args.gps_hz)
    poll_hz = cast(float, args.poll_hz)
    far_poll_hz = cast(float, args.far_poll_hz)
    near_argument = cast(str | None, args.near)
    load_mbps = cast(float | None, args.load)
    if name is not None and not NAME_PATTERN.fullmatch(name):
        sys.exit("--name takes letters, digits, - and _ only")
    if gps_hz > MAX_GPS_HZ:
        sys.exit(f"--gps-hz is at most {MAX_GPS_HZ:g}, the u-blox 7's limit")

    web_port = cast(int | None, args.web)
    tiles = cast(Path | None, args.tiles)
    online_tiles = cast(bool, args.online_tiles)
    if (tiles is not None or online_tiles) and web_port is None:
        sys.exit("--tiles and --online-tiles only apply with --web")
    if tiles is not None and not tiles.is_dir():
        sys.exit(f"--tiles {tiles} is not a folder")
    if tiles is None and DEFAULT_TILES.is_dir():
        tiles = DEFAULT_TILES
    server: WebServer | None = None
    page = b""
    if web_port is not None:
        if not 1 <= web_port <= 65535:
            sys.exit("--web takes a port from 1 to 65535")
        try:
            page = WEB_PAGE.read_bytes()
        except OSError as error:
            sys.exit(f"cannot read the page: {error}")
        try:
            server = WebServer(web_port)
        except OSError as error:
            sys.exit(f"cannot serve on port {web_port}: {error}")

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
    base_gps = cast(str | None, args.base_gps)
    shares_gps = cast(bool, args.share_gps)
    if shares_gps and near_argument == "rover":
        sys.exit("--share-gps runs at the base, so it cannot go with --near rover")
    if shares_gps and not any(port.role == "gps" for port in ports):
        sys.exit("--share-gps needs a GPS port")
    if shares_gps:
        near_argument = "base"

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
    if near_argument is not None:
        near, near_source = near_argument, "argument"
    else:
        detected = detect_near(radios)
        if detected is None:
            near, near_source = "rover", "default"
            print("warning: could not tell which radio is cabled to this PC, assuming the rover, pass --near to set it", file=sys.stderr)
        else:
            near, near_source = detected, "probe"
            print(f"the {near} at {radios[near]} is cabled to this PC")
    run_log.write(
        "meta", argv=sys.argv, radios=radios, ports=[port.__dict__ for port in ports],
        near=near, near_source=near_source, poll_hz=poll_hz, far_poll_hz=far_poll_hz, gps_hz=gps_hz, load_mbps=load_mbps, configs=configs,
    )

    state = State(started=time.time(), radios={key: RadioState(address) for key, address in radios.items()}, near=near)
    state.shares_gps = shares_gps
    state.base_followed = shares_gps or base_gps is not None
    if shares_gps:
        try:
            share_address = address_towards(host_of(radios["base"]))
            peer_server = PeerServer(share_address, state, run_log)
        except OSError as error:
            sys.exit(f"cannot share the GPS, is the Ethernet address set? {error}")
        threading.Thread(target=peer_server.serve_forever, daemon=True).start()
        print(f"sharing the GPS, start the rover's logger with --base-gps {share_address}")
    base_point = cast(tuple[float, float] | None, args.base_point)
    if base_point is not None:
        state.base = base_point
        run_log.write("base", lat=base_point[0], lon=base_point[1], origin="argument")

    stop = threading.Event()
    threads = [
        threading.Thread(
            target=poll_radio,
            args=(radio_name, state, run_log, 1 / (poll_hz if radio_name == near else far_poll_hz), stop),
            daemon=True,
        )
        for radio_name in radios
    ]
    threads += [
        threading.Thread(target=read_port, args=(port, gps_hz, state, run_log, stop), daemon=True) for port in ports
    ]
    if base_gps is not None:
        threads.append(threading.Thread(target=follow_peer, args=(base_gps, state, run_log, stop), daemon=True))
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
        # the near radio drops control port packets that came in on its cable, so only the far one makes them cross the link
        load_target = host_of(radios[far_radio(near)])
        load_process = multiprocessing.Process(target=send_load, args=(load_target, shared_rate, sent, load_stop), daemon=True)
        load_process.start()
        run_log.write("event", text=f"load on at {load_mbps:g} Mbps")

    try:
        if server is None:
            curses.wrapper(run_ui, state, load, run_log)
        else:
            run_web(server, WebContext(state, load, run_log, page, tiles, online_tiles))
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
