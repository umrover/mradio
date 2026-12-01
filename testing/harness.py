#!/usr/bin/env python3
"""Link test harness: flash a board with the HaLow and Wi-Fi link test, then capture the consoles behind a live dashboard."""

from __future__ import annotations

import argparse
import bisect
import csv
import glob
import html
import json
import math
import os
import queue
import re
import select
import subprocess
import sys
import termios
import threading
import time
import tty
import webbrowser
from collections import deque
from dataclasses import asdict, dataclass, field
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import TextIO, cast, override

ROOT = Path(__file__).resolve().parent
REPO = ROOT.parent
PROJECT = REPO / "fw" / "mradio"
REPORT_TEMPLATE_PATH = ROOT / "report_template.html"
DASHBOARD_PATH = ROOT / "dashboard.html"
RESULTS_DIR = ROOT / "results"
ROLES = ("ap", "sta")
LINKS = ("halow", "wifi_5", "wifi_2_4")
SUB_BANDS = ("low", "mid", "high")
WIDTHS_MHZ = (1, 2, 4, 8)
CONFIG_SECTOR = 15
CONSOLE_GLOB = "/dev/serial/by-id/usb-STMicroelectronics_STLINK*"
GPS_GLOB = "/dev/serial/by-id/usb-u-blox*"
CONSOLE_LOST_MARKER = "#harness: console lost"
MARK_SOURCE = "mark"
GPS_SOURCE = "gps"
BASE_SOURCE = "base"
# the base relays its windows over the radios, so the rover's console carries both ends
RELAY_PREFIX = "peer "
FLASH_RECORD_NAME = "link_test.json"
# morselib's src/driver at -Os puts the receiver in a slow mode of about 4 Mbps on most boots
MORSELIB_OPT = "-O2"
STALE_DRAIN_S = 1.0
DEFAULT_MINUTES = 1.0
COMMANDS = ("flash", "capture", "report")
DASHBOARD_PORT = 8765
# a page that opens late replays this much, about 15 minutes at 1 s windows on two radios
DASHBOARD_HISTORY = 8000
DASHBOARD_KEEPALIVE_S = 10.0
EARTH_RADIUS_M = 6_371_000.0
# a window takes its distance from a fix this close in time, GPS reports once a second
FIX_MATCH_S = 1.5

WINDOW_PATTERN = re.compile(
    r"link test (?:(halow|wifi_5|wifi_2_4) )?(ap|sta): t=(\d+)s tx (\d+) kbps rx (\d+) kbps pkts (\d+) lost (\d+) ooo (\d+) "
    + r"ping (\d+)/(\d+) avg (\d+) ms rssi (na|-?\d+) rate (?:na|mcs(\d+) (\d+)MHz (sgi|lgi)) "
    + r"att (\d+) ok (\d+) stall (\d+) err (\d+)(?: cpu (\d+)%)?"
)
# older images printed "mradio halow demo", which past runs still contain
BANNER_PATTERN = re.compile(r"mradio(?: halow demo)?, role (ap|sta)")


class HarnessError(Exception):
    pass


@dataclass
class FlashSettings:
    role: str
    sub_band: str
    bw_mhz: int
    tx_power_dbm: int
    flood: bool
    rate_kbps: int
    flashed: str
    wifi_rate_kbps: int = 0


@dataclass
class RunMeta:
    started: str
    started_epoch: float
    captured_s: float
    name: str
    consoles: list[str]
    reset: bool
    flashes: list[FlashSettings]


@dataclass
class Window:
    t: float
    epoch: float
    link: str
    role: str
    segment: str
    uptime_s: int
    tx_kbps: int
    rx_kbps: int
    pkts: int
    lost: int
    ooo: int
    ping_recv: int
    ping_total: int
    rtt_ms: int | None
    rssi_dbm: int | None
    mcs: int | None
    rate_bw_mhz: int | None
    attempts: int
    acked: int
    stalls: int
    errors: int
    loss_pct: float | None
    cpu_pct: int | None
    relayed: bool = False
    distance_m: float | None = None


@dataclass
class GpsFix:
    t: float
    epoch: float
    quality: int
    satellites: int
    hdop: float | None
    lat: float | None
    lon: float | None


@dataclass
class BasePoint:
    t: float
    lat: float
    lon: float


@dataclass
class Event:
    t: float
    board: str
    kind: str
    text: str


@dataclass
class Segment:
    label: str
    start_t: float
    end_t: float
    link: str
    role: str
    windows: int
    tx_mbps: float | None
    rx_mbps: float | None
    loss_pct: float | None
    ping_recv: int
    ping_total: int
    rtt_ms: float | None
    rssi_dbm: float | None
    top_mcs: int | None
    cpu_pct: float | None
    distance_m: float | None = None


@dataclass
class ParsedRun:
    windows: list[Window] = field(default_factory=lambda: list[Window]())
    events: list[Event] = field(default_factory=lambda: list[Event]())
    marks: list[Event] = field(default_factory=lambda: list[Event]())
    fixes: list[GpsFix] = field(default_factory=lambda: list[GpsFix]())
    bases: list[BasePoint] = field(default_factory=lambda: list[BasePoint]())


@dataclass
class Console:
    source: str
    path: str
    fd: int
    is_board: bool = True
    pending: bytes = b""
    lost: bool = False


def run(command: list[str], description: str) -> None:
    if subprocess.run(command, check=False).returncode != 0:
        raise HarnessError(f"{description} failed, see its output above")


def build_dir(role: str) -> Path:
    return PROJECT / "build" / f"link_test_{role}"


CM4_BUILD_DIR = PROJECT / "build" / "cm4"


def flash(settings: FlashSettings, probe_index: int) -> None:
    directory = build_dir(settings.role)
    run(
        [
            "cmake", "-S", str(PROJECT / "CM7"), "-B", str(directory), "-G", "Ninja",
            f"-DCMAKE_TOOLCHAIN_FILE={PROJECT / 'gcc-arm-none-eabi.cmake'}",
            "-DCMAKE_BUILD_TYPE=Release",
            f"-DHALOW_DEFAULT_ROLE={settings.role}",
            f"-DHALOW_SUB_BAND={settings.sub_band}",
            f"-DHALOW_BW_MHZ={settings.bw_mhz}",
            f"-DHALOW_TX_POWER_DBM={settings.tx_power_dbm}",
            "-DLINK_TEST=ON",
            f"-DMORSELIB_OPT={MORSELIB_OPT}",
            f"-DLINK_TEST_FLOOD={'ON' if settings.flood else 'OFF'}",
            f"-DLINK_TEST_RATE_KBPS={settings.rate_kbps}",
            f"-DLINK_TEST_WIFI_RATE_KBPS={settings.wifi_rate_kbps}",
        ],
        "cmake configure",
    )
    run(["cmake", "--build", str(directory)], "build")
    # CM4 runs the Ethernet port, which does not depend on the role or the link test
    run(
        [
            "cmake", "-S", str(PROJECT / "CM4"), "-B", str(CM4_BUILD_DIR), "-G", "Ninja",
            f"-DCMAKE_TOOLCHAIN_FILE={PROJECT / 'gcc-arm-none-eabi.cmake'}",
            "-DCMAKE_BUILD_TYPE=Release",
        ],
        "cm4 cmake configure",
    )
    run(["cmake", "--build", str(CM4_BUILD_DIR)], "cm4 build")
    probe = ["STM32_Programmer_CLI", "-c", "port=SWD", f"index={probe_index}", "mode=UR"]
    run(
        [
            *probe,
            # a saved config overrides the build's defaults, so drop it, bank 2 sector 7
            "-e", str(CONFIG_SECTOR),
            "-w", str(directory / "mradio_CM7.elf"), "-v",
            "-w", str(CM4_BUILD_DIR / "mradio_CM4.elf"), "-v",
        ],
        "flash",
    )
    # a reset in the same session leaves the cores in the flash loader, so it gets its own
    run([*probe, "reset=HWrst", "-hardRst"], "reset")
    _ = (directory / FLASH_RECORD_NAME).write_text(json.dumps(asdict(settings), indent=2) + "\n")


def flash_settings_from(raw: object) -> FlashSettings | None:
    if not isinstance(raw, dict):
        return None
    fields = cast(dict[str, object], raw)
    role, sub_band, flashed = fields.get("role"), fields.get("sub_band"), fields.get("flashed")
    bw_mhz, tx_power_dbm, rate_kbps = fields.get("bw_mhz"), fields.get("tx_power_dbm"), fields.get("rate_kbps")
    flood = fields.get("flood")
    # records from before the separate wifi rate have none
    wifi_rate_kbps = fields.get("wifi_rate_kbps", 0)
    if not (isinstance(role, str) and isinstance(sub_band, str) and isinstance(flashed, str)):
        return None
    numbers = (bw_mhz, tx_power_dbm, rate_kbps, wifi_rate_kbps)
    if any(isinstance(value, bool) or not isinstance(value, int) for value in numbers) or not isinstance(flood, bool):
        return None
    return FlashSettings(
        role=role,
        sub_band=sub_band,
        bw_mhz=cast(int, bw_mhz),
        tx_power_dbm=cast(int, tx_power_dbm),
        flood=flood,
        rate_kbps=cast(int, rate_kbps),
        flashed=flashed,
        wifi_rate_kbps=cast(int, wifi_rate_kbps),
    )


def load_flash_settings(role: str) -> FlashSettings | None:
    try:
        raw = cast(object, json.loads((build_dir(role) / FLASH_RECORD_NAME).read_text()))
    except (OSError, json.JSONDecodeError):
        return None
    return flash_settings_from(raw)


def open_console(path: str) -> int:
    fd = os.open(path, os.O_RDONLY | os.O_NOCTTY | os.O_NONBLOCK)
    _ = tty.setraw(fd)
    attributes = termios.tcgetattr(fd)
    attributes[4] = termios.B115200
    attributes[5] = termios.B115200
    termios.tcsetattr(fd, termios.TCSANOW, attributes)
    return fd


def reset_probes(count: int, failures: list[str]) -> None:
    for index in range(count):
        result = subprocess.run(
            ["STM32_Programmer_CLI", "-c", "port=SWD", f"index={index}", "mode=UR", "reset=HWrst", "-rst"],
            capture_output=True, text=True, check=False,
        )
        if result.returncode != 0:
            failures.append(f"reset of probe {index} failed:\n{result.stdout.strip()[-400:]}")


class CaptureLog:
    def __init__(self, log: TextIO, dashboard: Dashboard | None = None) -> None:
        self.log: TextIO = log
        self.dashboard: Dashboard | None = dashboard
        self.stops: int = 0
        # the dashboard's buttons write from the server's threads
        self.lock: threading.Lock = threading.Lock()

    def write(self, source: str, text: str, echo: bool = True) -> None:
        with self.lock:
            now = time.time()
            _ = self.log.write(f"{now:.3f} {source} {text}\n")
            self.log.flush()
            if echo:
                print(f"[{datetime.fromtimestamp(now):%H:%M:%S} {source}] {text}", flush=True)
            if self.dashboard is not None:
                self.dashboard.handle(now, source, text)

    def mark(self, typed: str) -> str:
        label = typed.strip()
        if not label:
            with self.lock:
                self.stops += 1
                label = f"stop {self.stops}"
        self.write(MARK_SOURCE, label)
        return label


def feed(console: Console, chunk: bytes, capture_log: CaptureLog) -> None:
    console.pending += chunk
    *complete, console.pending = console.pending.split(b"\n")
    for raw_line in complete:
        text = raw_line.decode("utf-8", errors="replace").strip("\r\x00 ")
        if not text:
            continue
        if console.is_board:
            capture_log.write(console.source, text)
        elif text[3:6] == "GGA":
            # GGA alone carries the fix, and the receiver's other sentences would bury the log
            capture_log.write(console.source, text, echo=False)


def pump(consoles: list[Console], capture_log: CaptureLog, until: float | None) -> None:
    stdin_fd = sys.stdin.fileno()
    watch_stdin = True
    while True:
        active = [console for console in consoles if not console.lost]
        if not any(console.is_board for console in active):
            print("every board console is gone, stopping", file=sys.stderr)
            return
        timeout = 0.5 if until is None else min(until - time.monotonic(), 0.5)
        if timeout <= 0:
            return
        watched = [console.fd for console in active] + ([stdin_fd] if watch_stdin else [])
        ready, _, _ = select.select(watched, [], [], timeout)
        if watch_stdin and stdin_fd in ready:
            typed = sys.stdin.readline()
            if typed:
                _ = capture_log.mark(typed)
            else:
                # stdin closed, e.g. run from a script, so marks can no longer come in
                watch_stdin = False
        for console in active:
            if console.fd not in ready:
                continue
            try:
                chunk = os.read(console.fd, 4096)
            except BlockingIOError:
                continue
            except OSError:
                chunk = b""
            if chunk:
                feed(console, chunk, capture_log)
            else:
                # a USB serial device dropping off ends its tty
                console.lost = True
                capture_log.write(console.source, CONSOLE_LOST_MARKER)


def drain(consoles: list[Console], seconds: float) -> None:
    deadline = time.monotonic() + seconds
    while (remaining := deadline - time.monotonic()) > 0:
        ready, _, _ = select.select([console.fd for console in consoles], [], [], remaining)
        for console in consoles:
            if console.fd in ready:
                try:
                    _ = os.read(console.fd, 4096)
                except OSError:
                    continue


def run_dir_name(started: datetime, name: str) -> str:
    slug = re.sub(r"[^a-z0-9]+", "_", name.lower()).strip("_")[:40]
    return f"{started:%Y-%m-%d_%H%M%S}" + (f"_{slug}" if slug else "")


class Dashboard:
    """Turns captured lines into JSON messages for every open dashboard page."""

    def __init__(self, name: str, started_epoch: float) -> None:
        self.started_epoch: float = started_epoch
        self.lock: threading.Lock = threading.Lock()
        # a page that opens late replays this to catch up
        self.history: deque[str] = deque(maxlen=DASHBOARD_HISTORY)
        self.subscribers: list[queue.Queue[str | None]] = []
        self.direct_roles: set[str] = set()
        self.roles: dict[str, str] = {}
        self.segment: str = "start"
        self.fix: GpsFix | None = None
        self.base: BasePoint | None = None
        # sent ahead of the history on every connect, so a reconnecting page knows to start over
        self.meta: str = json.dumps({"kind": "meta", "name": name, "started_epoch": started_epoch})

    def publish(self, message: dict[str, object]) -> None:
        text = json.dumps(message)
        with self.lock:
            self.history.append(text)
            for subscriber in self.subscribers:
                try:
                    subscriber.put_nowait(text)
                except queue.Full:
                    continue

    def subscribe(self) -> queue.Queue[str | None]:
        subscriber: queue.Queue[str | None] = queue.Queue(maxsize=2 * DASHBOARD_HISTORY)
        with self.lock:
            subscriber.put_nowait(self.meta)
            for text in self.history:
                subscriber.put_nowait(text)
            self.subscribers.append(subscriber)
        return subscriber

    def unsubscribe(self, subscriber: queue.Queue[str | None]) -> None:
        with self.lock:
            if subscriber in self.subscribers:
                self.subscribers.remove(subscriber)

    def close(self) -> None:
        self.publish({"kind": "end"})
        with self.lock:
            for subscriber in self.subscribers:
                try:
                    subscriber.put_nowait(None)
                except queue.Full:
                    continue

    def latest_fix(self) -> GpsFix | None:
        with self.lock:
            return self.fix

    def handle(self, epoch: float, source: str, text: str) -> None:
        t = epoch - self.started_epoch
        if source == MARK_SOURCE:
            with self.lock:
                self.segment = text
            self.publish({"kind": "mark", "t": t, "text": text})
            return
        if source == BASE_SOURCE:
            base = parse_base(t, text)
            if base is not None:
                with self.lock:
                    self.base = base
                self.publish({"kind": "base", **asdict(base)})
            return
        if source == GPS_SOURCE and (fix := parse_gga(epoch, t, text)) is not None:
            with self.lock:
                self.fix = fix
                distance = distance_from_base(fix, self.base)
            self.publish({"kind": "gps", **asdict(fix), "distance_m": distance})
            return
        with self.lock:
            segment = self.segment
        window = parse_window(epoch, t, text, segment)
        if window is not None:
            self.handle_window(source, window)
            return
        banner = BANNER_PATTERN.search(text)
        with self.lock:
            if banner is not None:
                self.roles[source] = banner.group(1)
            board = self.roles.get(source, f"console {source}")
        kind = classify_event(text)
        if kind is not None:
            self.publish({"kind": "event", "t": t, "board": board, "event": kind, "text": text})

    def handle_window(self, source: str, window: Window) -> None:
        with self.lock:
            if window.relayed and window.role in self.direct_roles:
                return
            if not window.relayed:
                self.direct_roles.add(window.role)
                self.roles[source] = window.role
            if self.fix is not None and abs(self.fix.epoch - window.epoch) <= FIX_MATCH_S:
                window.distance_m = distance_from_base(self.fix, self.base)
        self.publish({"kind": "window", **asdict(window)})


class DashboardServer(ThreadingHTTPServer):
    daemon_threads: bool = True

    def __init__(self, address: tuple[str, int], dashboard: Dashboard, capture_log: CaptureLog) -> None:
        super().__init__(address, DashboardHandler)
        self.dashboard: Dashboard = dashboard
        self.capture_log: CaptureLog = capture_log


class DashboardHandler(BaseHTTPRequestHandler):
    def owner(self) -> DashboardServer:
        return cast(DashboardServer, self.server)

    @override
    def log_message(self, format: str, *args: object) -> None:
        # the terminal is for the consoles, and the page polls nothing worth logging
        return

    def send_json(self, status: int, body: dict[str, object]) -> None:
        payload = json.dumps(body).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(payload)))
        self.end_headers()
        _ = self.wfile.write(payload)

    def do_GET(self) -> None:
        if self.path == "/":
            try:
                page = DASHBOARD_PATH.read_bytes()
            except OSError:
                self.send_json(500, {"error": f"dashboard page not found at {DASHBOARD_PATH}"})
                return
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(page)))
            self.end_headers()
            _ = self.wfile.write(page)
        elif self.path == "/events":
            self.stream_events()
        else:
            self.send_json(404, {"error": "not found"})

    def stream_events(self) -> None:
        dashboard = self.owner().dashboard
        subscriber = dashboard.subscribe()
        try:
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-cache")
            self.end_headers()
            while True:
                try:
                    message = subscriber.get(timeout=DASHBOARD_KEEPALIVE_S)
                except queue.Empty:
                    # a comment line, so a dead connection surfaces as a write error
                    _ = self.wfile.write(b": keepalive\n\n")
                    self.wfile.flush()
                    continue
                if message is None:
                    return
                _ = self.wfile.write(f"data: {message}\n\n".encode())
                self.wfile.flush()
        except (BrokenPipeError, ConnectionResetError):
            return
        finally:
            dashboard.unsubscribe(subscriber)

    def do_POST(self) -> None:
        # a JSON content type forces a preflight, so another site in the browser cannot post marks
        if self.headers.get("Content-Type") != "application/json":
            self.send_json(415, {"error": "send Content-Type: application/json"})
            return
        try:
            length = int(self.headers.get("Content-Length") or "0")
        except ValueError:
            length = -1
        if not 0 <= length <= 1024:
            self.send_json(413, {"error": "body must be at most 1024 bytes"})
            return
        try:
            body = cast(object, json.loads(self.rfile.read(length) or b"{}"))
        except json.JSONDecodeError:
            self.send_json(400, {"error": "body is not JSON"})
            return
        owner = self.owner()
        if self.path == "/api/mark":
            kind = cast(dict[str, object], body).get("kind") if isinstance(body, dict) else None
            if kind not in ("stop", "drive"):
                self.send_json(400, {"error": "kind must be stop or drive"})
                return
            label = owner.capture_log.mark("" if kind == "stop" else "drive")
            self.send_json(200, {"label": label})
        elif self.path == "/api/base":
            fix = owner.dashboard.latest_fix()
            if fix is None or fix.lat is None or fix.lon is None:
                self.send_json(409, {"error": "no GPS fix yet"})
                return
            owner.capture_log.write(BASE_SOURCE, f"{fix.lat:.7f} {fix.lon:.7f}")
            self.send_json(200, {"lat": fix.lat, "lon": fix.lon, "satellites": fix.satellites})
        else:
            self.send_json(404, {"error": "not found"})


def start_dashboard_server(dashboard: Dashboard, capture_log: CaptureLog) -> DashboardServer:
    # localhost only, since the buttons write into the run
    try:
        server = DashboardServer(("127.0.0.1", DASHBOARD_PORT), dashboard, capture_log)
    except OSError:
        server = DashboardServer(("127.0.0.1", 0), dashboard, capture_log)
    threading.Thread(target=server.serve_forever, name="dashboard", daemon=True).start()
    return server


def capture(minutes: float, name: str, reset: bool, open_dashboard: bool) -> Path:
    paths = sorted(glob.glob(CONSOLE_GLOB))
    if not paths:
        raise HarnessError(f"no ST-LINK console under {CONSOLE_GLOB}, plug in a board")
    gps_paths = sorted(glob.glob(GPS_GLOB))
    started = datetime.now().astimezone()
    run_dir = RESULTS_DIR / run_dir_name(started, name)
    run_dir.mkdir(parents=True, exist_ok=False)
    consoles = [Console(str(index), path, open_console(path)) for index, path in enumerate(paths)]
    if gps_paths:
        consoles.append(Console(GPS_SOURCE, gps_paths[0], open_console(gps_paths[0]), is_board=False))
    else:
        print(f"warning: no GPS under {GPS_GLOB}, distance stays blank", file=sys.stderr)
    # the ST-LINK replays what the board printed while the port was closed, so drop it
    drain(consoles, STALE_DRAIN_S)
    t0 = time.monotonic()
    flashes = [settings for role in ROLES if (settings := load_flash_settings(role)) is not None]

    def save_meta() -> None:
        meta = RunMeta(
            started=started.isoformat(timespec="seconds"),
            started_epoch=started.timestamp(),
            captured_s=round(time.monotonic() - t0, 1),
            name=name,
            consoles=[console.path for console in consoles],
            reset=reset,
            flashes=flashes,
        )
        _ = (run_dir / "meta.json").write_text(json.dumps(asdict(meta), indent=2) + "\n")

    save_meta()
    dashboard = Dashboard(name, started.timestamp())
    with (run_dir / "capture.log").open("w") as log:
        capture_log = CaptureLog(log, dashboard)
        server = start_dashboard_server(dashboard, capture_log)
        dashboard_url = f"http://127.0.0.1:{server.server_address[1]}/"
        print(f"capturing {len(paths)} board console(s){' and the GPS' if gps_paths else ''} "
              + f"for {minutes:g} min into {run_dir}")
        print(f"dashboard: {dashboard_url}")
        if open_dashboard and not webbrowser.open(dashboard_url):
            print("warning: no browser opened, open the link above by hand", file=sys.stderr)
        print("mark stops with the dashboard buttons, or Enter here, Ctrl-C ends")
        for console in consoles:
            capture_log.write(console.source, f"#harness: console {console.path}")
        reset_failures: list[str] = []
        # each reset takes seconds, so it runs beside the reader to keep the boot lines on time
        board_count = len(paths)
        resetter = threading.Thread(target=reset_probes, args=(board_count, reset_failures), daemon=True)
        try:
            if reset:
                resetter.start()
            pump(consoles, capture_log, t0 + minutes * 60)
        except KeyboardInterrupt:
            print("\nstopped, writing the report", file=sys.stderr)
        finally:
            if resetter.is_alive():
                resetter.join()
            dashboard.close()
            server.shutdown()
            server.server_close()
            for console in consoles:
                os.close(console.fd)
        for failure in reset_failures:
            print(f"warning: {failure}", file=sys.stderr)
    save_meta()
    return run_dir


def read_capture(path: Path) -> list[tuple[float, str, str]]:
    entries: list[tuple[float, str, str]] = []
    if not path.exists():
        return entries
    for raw_line in path.read_text(errors="replace").splitlines():
        parts = raw_line.split(" ", 2)
        if len(parts) < 3:
            continue
        try:
            entries.append((float(parts[0]), parts[1], parts[2]))
        except ValueError:
            continue
    return entries


def optional_int(text: str | None) -> int | None:
    return None if text is None or text == "na" else int(text)


def parse_window(epoch: float, t: float, text: str, segment: str) -> Window | None:
    match = WINDOW_PATTERN.search(text)
    if match is None:
        return None
    groups = match.groups()
    link = groups[0] or "halow"
    role = cast(str, groups[1])
    uptime, tx, rx, pkts, lost, ooo, ping_recv, ping_total, rtt = (int(cast(str, value)) for value in groups[2:11])
    rssi = optional_int(groups[11])
    attempts, acked, stalls, errors = (int(cast(str, value)) for value in groups[15:19])
    return Window(
        t=t,
        epoch=epoch,
        link=link,
        role=role,
        segment=segment,
        uptime_s=uptime,
        tx_kbps=tx,
        rx_kbps=rx,
        pkts=pkts,
        lost=lost,
        ooo=ooo,
        ping_recv=ping_recv,
        ping_total=ping_total,
        rtt_ms=rtt if ping_recv > 0 else None,
        # a saturated receiver reports 0, which is not a reading
        rssi_dbm=rssi if rssi is not None and rssi < 0 else None,
        mcs=optional_int(groups[12]),
        rate_bw_mhz=optional_int(groups[13]),
        attempts=attempts,
        acked=acked,
        stalls=stalls,
        errors=errors,
        loss_pct=100 * lost / (pkts + lost) if pkts + lost > 0 else None,
        cpu_pct=optional_int(groups[19]),
        relayed=text.startswith(RELAY_PREFIX),
    )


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


def parse_gga(epoch: float, t: float, sentence: str) -> GpsFix | None:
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
    return GpsFix(
        t=t,
        epoch=epoch,
        quality=quality,
        satellites=int(fields[7]) if fields[7].isdigit() else 0,
        hdop=hdop,
        lat=nmea_degrees(fields[2], fields[3]) if has_fix else None,
        lon=nmea_degrees(fields[4], fields[5]) if has_fix else None,
    )


def parse_base(t: float, text: str) -> BasePoint | None:
    parts = text.split()
    if len(parts) != 2:
        return None
    try:
        lat, lon = float(parts[0]), float(parts[1])
    except ValueError:
        return None
    if not (-90 <= lat <= 90 and -180 <= lon <= 180):
        return None
    return BasePoint(t=t, lat=lat, lon=lon)


def haversine_m(lat1: float, lon1: float, lat2: float, lon2: float) -> float:
    phi1, phi2 = math.radians(lat1), math.radians(lat2)
    half_chord = (
        math.sin((phi2 - phi1) / 2) ** 2
        + math.cos(phi1) * math.cos(phi2) * math.sin(math.radians(lon2 - lon1) / 2) ** 2
    )
    return 2 * EARTH_RADIUS_M * math.asin(math.sqrt(min(half_chord, 1.0)))


def distance_from_base(fix: GpsFix | None, base: BasePoint | None) -> float | None:
    if fix is None or base is None or fix.lat is None or fix.lon is None:
        return None
    return haversine_m(base.lat, base.lon, fix.lat, fix.lon)


# a base set partway through a run still measures the windows before it
def base_at(bases: list[BasePoint], t: float) -> BasePoint | None:
    earlier = [base for base in bases if base.t <= t]
    if earlier:
        return earlier[-1]
    return bases[0] if bases else None


def attach_distances(parsed: ParsedRun) -> None:
    located = sorted((fix for fix in parsed.fixes if fix.lat is not None), key=lambda fix: fix.epoch)
    if not located or not parsed.bases:
        return
    epochs = [fix.epoch for fix in located]
    for window in parsed.windows:
        index = bisect.bisect_left(epochs, window.epoch)
        candidates = located[max(index - 1, 0) : index + 1]
        fix = min(candidates, key=lambda candidate: abs(candidate.epoch - window.epoch))
        if abs(fix.epoch - window.epoch) <= FIX_MATCH_S:
            window.distance_m = distance_from_base(fix, base_at(parsed.bases, fix.t))


# a board plugged in here reports itself, so its relayed copy is only used when it is not
def drop_relayed_duplicates(windows: list[Window]) -> list[Window]:
    direct_roles = {window.role for window in windows if not window.relayed}
    return [window for window in windows if not (window.relayed and window.role in direct_roles)]


def classify_event(text: str) -> str | None:
    if text == CONSOLE_LOST_MARKER:
        return "console lost"
    if text.startswith("eth: link down"):
        return "eth down"
    if BANNER_PATTERN.search(text):
        return "boot"
    if text.startswith("halow: link down"):
        return "link down"
    if text.startswith("halow: link up"):
        return "link up"
    if text.startswith("halow: station") and "not authorized" in text:
        return "station left"
    if text.startswith("halow: station") and "authorized" in text:
        return "station joined"
    if text.startswith("wifi: peer down"):
        return "wifi down"
    if text.startswith("wifi: peer up"):
        return "wifi up"
    if "failed" in text and text.startswith(("halow:", "wifi:", "link test")):
        return "error"
    return None


def parse_capture(entries: list[tuple[float, str, str]], started_epoch: float) -> ParsedRun:
    parsed = ParsedRun()
    roles: dict[str, str] = {}
    segment = "start"
    for epoch, source, text in entries:
        t = epoch - started_epoch
        if source == MARK_SOURCE:
            segment = text
            parsed.marks.append(Event(t=t, board="mark", kind="mark", text=text))
            continue
        if source == BASE_SOURCE:
            base = parse_base(t, text)
            if base is not None:
                parsed.bases.append(base)
                parsed.events.append(Event(t=t, board="gps", kind="base set", text=text))
            continue
        if source == GPS_SOURCE and (fix := parse_gga(epoch, t, text)) is not None:
            parsed.fixes.append(fix)
            continue
        window = parse_window(epoch, t, text, segment)
        if window is not None:
            if not window.relayed:
                roles[source] = window.role
            parsed.windows.append(window)
            continue
        banner = BANNER_PATTERN.search(text)
        if banner is not None:
            roles[source] = banner.group(1)
        kind = classify_event(text)
        if kind is not None:
            parsed.events.append(Event(t=t, board=roles.get(source, f"console {source}"), kind=kind, text=text))
    parsed.windows = drop_relayed_duplicates(parsed.windows)
    attach_distances(parsed)
    return parsed


def mean(values: list[float]) -> float | None:
    return sum(values) / len(values) if values else None


def summarize_windows(label: str, link: str, role: str, windows: list[Window], start_t: float, end_t: float) -> Segment:
    pkts = sum(window.pkts for window in windows)
    lost = sum(window.lost for window in windows)
    mcs_counts: dict[int, int] = {}
    for window in windows:
        if window.mcs is not None:
            mcs_counts[window.mcs] = mcs_counts.get(window.mcs, 0) + window.attempts
    return Segment(
        label=label,
        start_t=start_t,
        end_t=end_t,
        link=link,
        role=role,
        windows=len(windows),
        tx_mbps=mean([window.tx_kbps / 1000 for window in windows]),
        rx_mbps=mean([window.rx_kbps / 1000 for window in windows]),
        loss_pct=100 * lost / (pkts + lost) if pkts + lost > 0 else None,
        ping_recv=sum(window.ping_recv for window in windows),
        ping_total=sum(window.ping_total for window in windows),
        rtt_ms=mean([float(window.rtt_ms) for window in windows if window.rtt_ms is not None]),
        rssi_dbm=mean([float(window.rssi_dbm) for window in windows if window.rssi_dbm is not None]),
        top_mcs=max(mcs_counts, key=lambda mcs: mcs_counts[mcs]) if mcs_counts else None,
        cpu_pct=mean([float(window.cpu_pct) for window in windows if window.cpu_pct is not None]),
        distance_m=mean([window.distance_m for window in windows if window.distance_m is not None]),
    )


def segments(parsed: ParsedRun, captured_s: float) -> list[Segment]:
    bounds = [("start", 0.0)] + [(mark.text, mark.t) for mark in parsed.marks]
    result: list[Segment] = []
    for index, (label, start_t) in enumerate(bounds):
        end_t = bounds[index + 1][1] if index + 1 < len(bounds) else max(captured_s, start_t)
        for link in LINKS:
            for role in ROLES:
                # a window only belongs to a segment when it ended inside it
                inside = [
                    window for window in parsed.windows
                    if window.link == link and window.role == role and start_t < window.t <= end_t
                ]
                if inside:
                    result.append(summarize_windows(label, link, role, inside, start_t, end_t))
    return result


def load_meta(run_dir: Path) -> RunMeta:
    meta_path = run_dir / "meta.json"
    try:
        raw = cast(object, json.loads(meta_path.read_text()))
    except (OSError, json.JSONDecodeError) as error:
        raise HarnessError(f"{meta_path} is missing or not valid JSON: {error}") from error
    if not isinstance(raw, dict):
        raise HarnessError(f"{meta_path} is not a JSON object")
    fields = cast(dict[str, object], raw)
    flashes_raw = fields.get("flashes", [])
    flashes: list[FlashSettings] = []
    if isinstance(flashes_raw, list):
        for item in cast(list[object], flashes_raw):
            settings = flash_settings_from(item)
            if settings is not None:
                flashes.append(settings)
    consoles_raw = fields.get("consoles", [])
    try:
        return RunMeta(
            started=str(fields["started"]),
            started_epoch=float(cast(float, fields["started_epoch"])),
            captured_s=float(cast(float, fields["captured_s"])),
            name=str(fields.get("name", "")),
            consoles=[str(item) for item in cast(list[object], consoles_raw)] if isinstance(consoles_raw, list) else [],
            reset=bool(fields.get("reset", False)),
            flashes=flashes,
        )
    except (KeyError, TypeError, ValueError) as error:
        raise HarnessError(f"{meta_path} is missing a field: {error}") from error


def write_csv(path: Path, windows: list[Window]) -> None:
    names = [name for name in Window.__dataclass_fields__ if name != "epoch"]
    with path.open("w", newline="") as file:
        writer = csv.writer(file)
        writer.writerow(["utc", *names])
        for window in windows:
            values = asdict(window)
            utc = datetime.fromtimestamp(window.epoch).astimezone().isoformat(timespec="seconds")
            writer.writerow([utc, *("" if values[name] is None else values[name] for name in names)])


def write_report(run_dir: Path) -> tuple[Path, list[Segment]]:
    meta = load_meta(run_dir)
    parsed = parse_capture(read_capture(run_dir / "capture.log"), meta.started_epoch)
    segment_rows = segments(parsed, meta.captured_s)
    write_csv(run_dir / "windows.csv", parsed.windows)
    payload = {
        "meta": asdict(meta),
        "windows": [asdict(window) for window in parsed.windows],
        "events": [asdict(event) for event in parsed.events],
        "marks": [asdict(mark) for mark in parsed.marks],
        "segments": [asdict(segment) for segment in segment_rows],
        "bases": [asdict(base) for base in parsed.bases],
    }
    if not REPORT_TEMPLATE_PATH.exists():
        raise HarnessError(f"report template not found at {REPORT_TEMPLATE_PATH}")
    title = f"Link test {meta.started[:16].replace('T', ' ')}" + (f", {meta.name}" if meta.name else "")
    embedded = json.dumps(payload).replace("</", "<\\/")
    page = (
        REPORT_TEMPLATE_PATH.read_text()
        .replace("__TITLE__", html.escape(title))
        .replace("__RUN_DATA__", embedded)
    )
    report_path = run_dir / "report.html"
    # a browser reloading mid-write would show a half page, so swap the file in whole
    partial_path = run_dir / "report.html.partial"
    _ = partial_path.write_text(page)
    _ = partial_path.replace(report_path)
    return report_path, segment_rows


def format_optional(value: float | None, digits: int, unit: str) -> str:
    return "n/a" if value is None else f"{value:.{digits}f}{unit}"


def segment_line(segment: Segment) -> str:
    return (
        f"{segment.label:<12} {segment.link:<8} {segment.role:<3} {segment.windows:>3} windows  "
        f"tx {format_optional(segment.tx_mbps, 2, ' Mbps'):>10}  rx {format_optional(segment.rx_mbps, 2, ' Mbps'):>10}  "
        f"loss {format_optional(segment.loss_pct, 1, '%'):>6}  ping {segment.ping_recv}/{segment.ping_total}  "
        f"rtt {format_optional(segment.rtt_ms, 0, ' ms'):>7}  rssi {format_optional(segment.rssi_dbm, 0, ' dBm'):>8}  "
        f"mcs {'n/a' if segment.top_mcs is None else segment.top_mcs:<3}  "
        f"cpu {format_optional(segment.cpu_pct, 0, '%'):>4}  dist {format_optional(segment.distance_m, 0, ' m'):>7}"
    )


def ask(prompt: str) -> str:
    try:
        return input(prompt).strip()
    except EOFError as error:
        raise HarnessError("input closed before the run was configured") from error


def ask_name() -> str:
    while True:
        name = ask("Test name, e.g. site 1 car mast: ")
        if name:
            return name
        print("  the name labels the run folder and the report, so it cannot be empty")


def ask_minutes() -> float:
    while True:
        answer = ask(f"Minutes to capture [{DEFAULT_MINUTES:g}]: ")
        try:
            minutes = float(answer) if answer else DEFAULT_MINUTES
        except ValueError:
            minutes = 0.0
        if minutes > 0:
            return minutes
        print("  enter a positive number of minutes, e.g. 0.5 or 30")


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)

    flash_parser = commands.add_parser("flash", help="build the link test for one role and flash it")
    _ = flash_parser.add_argument("role", choices=ROLES)
    _ = flash_parser.add_argument("--index", type=int, default=0, help="ST-LINK probe index, default the first one")
    _ = flash_parser.add_argument("--sub-band", choices=SUB_BANDS, default="mid")
    _ = flash_parser.add_argument("--bw", type=int, choices=WIDTHS_MHZ, default=8, help="channel width in MHz")
    _ = flash_parser.add_argument("--tx-power", type=int, default=0, help="max TX power in dBm, 0 for the limit")
    _ = flash_parser.add_argument("--flood", action=argparse.BooleanOptionalAction, default=None,
                                  help="flood UDP at the peer, default on for the sta and off for the ap")
    _ = flash_parser.add_argument("--rate", type=int, default=0, help="HaLow flood rate in kbps, 0 for unpaced")
    _ = flash_parser.add_argument("--wifi-rate", type=int, default=0, help="Wi-Fi flood rate in kbps, 0 for unpaced")

    capture_parser = commands.add_parser("capture", help="log every plugged-in console, the default command")
    _ = capture_parser.add_argument("--name", default=None, help="test name, asked for when not given")
    _ = capture_parser.add_argument("--minutes", type=float, default=None,
                                    help=f"capture length, asked for when not given, default {DEFAULT_MINUTES:g}")
    _ = capture_parser.add_argument("--reset", action="store_true", help="reset the local boards when capture starts")
    _ = capture_parser.add_argument("--no-open", action="store_true", help="print the dashboard link without opening it")

    report_parser = commands.add_parser("report", help="rebuild the report of a past run")
    _ = report_parser.add_argument("run_dir", type=Path)

    # a bare run or one with only options is a capture
    if not argv or (argv[0] not in COMMANDS and argv[0] not in ("-h", "--help")):
        argv = ["capture", *argv]
    arguments = parser.parse_args(argv)
    command = cast(str, arguments.command)
    try:
        if command == "flash":
            role = cast(str, arguments.role)
            tx_power = cast(int, arguments.tx_power)
            rate = cast(int, arguments.rate)
            wifi_rate = cast(int, arguments.wifi_rate)
            if not 0 <= tx_power <= 30:
                raise HarnessError("--tx-power must be 0 to 30 dBm")
            if rate < 0 or wifi_rate < 0:
                raise HarnessError("--rate and --wifi-rate must not be negative")
            flood_choice = cast(bool | None, arguments.flood)
            settings = FlashSettings(
                role=role,
                sub_band=cast(str, arguments.sub_band),
                bw_mhz=cast(int, arguments.bw),
                tx_power_dbm=tx_power,
                flood=role == "sta" if flood_choice is None else flood_choice,
                rate_kbps=rate,
                flashed=datetime.now().astimezone().isoformat(timespec="seconds"),
                wifi_rate_kbps=wifi_rate,
            )
            flash(settings, cast(int, arguments.index))
            print(f"flashed {role}: {settings}")
            return 0
        if command == "capture":
            given_name = cast(str | None, arguments.name)
            name = given_name.strip() if given_name is not None and given_name.strip() else ask_name()
            given_minutes = cast(float | None, arguments.minutes)
            if given_minutes is not None and given_minutes <= 0:
                raise HarnessError("--minutes must be positive")
            minutes = given_minutes if given_minutes is not None else ask_minutes()
            run_dir = capture(minutes, name, cast(bool, arguments.reset), not cast(bool, arguments.no_open))
        else:
            run_dir = cast(Path, arguments.run_dir).resolve()
        report_path, segment_rows = write_report(run_dir)
    except HarnessError as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        print("\ncancelled", file=sys.stderr)
        return 130
    for segment in segment_rows:
        print(segment_line(segment))
    print(f"report: {report_path.as_uri()}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
