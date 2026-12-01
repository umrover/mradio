#!/usr/bin/env python3
import json
import queue
import tempfile
from dataclasses import asdict
from datetime import datetime
from pathlib import Path
from typing import cast

import harness

T0 = 1_000_000.0


def nmea(body: str) -> str:
    checksum = 0
    for character in body:
        checksum ^= ord(character)
    return f"${body}*{checksum:02X}"


# 42 deg 17.0000 min N, 83 deg 42.0000 min W
GGA_AT_BASE = nmea("GPGGA,120000.00,4217.0000,N,08342.0000,W,1,08,0.9,250.0,M,-34.0,M,,")
# 0.009 deg of latitude north of the base, about 1000.8 m
GGA_1KM_NORTH = nmea("GPGGA,120010.00,4217.5400,N,08342.0000,W,1,07,1.1,250.0,M,-34.0,M,,")
GGA_NO_FIX = nmea("GPGGA,120000.00,,,,,0,00,99.99,,,,,,")


def window_line(
    role: str, tx: int, rx: int, pkts: int, lost: int, ping: str, rtt: int, rssi: str, rate: str, link: str = "halow",
    cpu: int | None = None,
) -> str:
    return (
        f"link test {link} {role}: t=1s tx {tx} kbps rx {rx} kbps pkts {pkts} lost {lost} ooo 0 ping {ping} avg {rtt} ms "
        + f"rssi {rssi} rate {rate} att 10 ok 9 stall 0 err 0"
        + ("" if cpu is None else f" cpu {cpu}%")
    )


def main() -> None:
    entries = [
        (T0 + 1, "0", "mradio, role ap, built Nov 21 2026 10:00:00"),
        (T0 + 2, "1", "halow: link up, ip 192.168.2.2"),
        (T0 + 5, "0", window_line("ap", 0, 8000, 690, 10, "5/5", 7, "na", "na")),
        (T0 + 5, "1", window_line("sta", 8100, 0, 0, 0, "5/5", 6, "-60", "mcs7 8MHz sgi")),
        (T0 + 6, "mark", "stop 1"),
        (T0 + 10, "0", window_line("ap", 0, 4000, 300, 0, "4/5", 20, "na", "na")),
        (T0 + 10, "1", window_line("sta", 4100, 0, 0, 0, "4/5", 19, "0", "mcs3 8MHz lgi")),
        (T0 + 11, "1", "halow: link down, ip 192.168.2.2"),
        (T0 + 12, "mark", "drive"),
        (T0 + 15, "1", window_line("sta", 0, 0, 0, 0, "0/5", 0, "na", "na")),
        (T0 + 16, "1", harness.CONSOLE_LOST_MARKER),
    ]
    parsed = harness.parse_capture(entries, T0)
    assert len(parsed.windows) == 5
    assert all(window.link == "halow" for window in parsed.windows)
    first_sta = parsed.windows[1]
    assert first_sta.role == "sta" and first_sta.rssi_dbm == -60 and first_sta.mcs == 7 and first_sta.rate_bw_mhz == 8
    assert parsed.windows[0].rssi_dbm is None and parsed.windows[0].mcs is None
    assert parsed.windows[0].loss_pct is not None and abs(parsed.windows[0].loss_pct - 100 * 10 / 700) < 1e-9
    # a saturated receiver reports rssi 0, which must not count as a reading
    assert parsed.windows[3].rssi_dbm is None
    assert parsed.windows[4].rtt_ms is None and parsed.windows[4].segment == "drive"
    assert [mark.text for mark in parsed.marks] == ["stop 1", "drive"]
    kinds = [(event.board, event.kind) for event in parsed.events]
    assert kinds == [("ap", "boot"), ("console 1", "link up"), ("sta", "link down"), ("sta", "console lost")], kinds

    rows = harness.segments(parsed, captured_s=20)
    labels = [(row.label, row.role) for row in rows]
    assert labels == [("start", "ap"), ("start", "sta"), ("stop 1", "ap"), ("stop 1", "sta"), ("drive", "sta")], labels
    stop_ap = rows[2]
    assert stop_ap.rx_mbps == 4.0 and stop_ap.loss_pct == 0 and (stop_ap.ping_recv, stop_ap.ping_total) == (4, 5)
    assert rows[3].top_mcs == 3 and rows[3].rssi_dbm is None
    assert rows[4].tx_mbps == 0 and rows[4].rtt_ms is None

    # both radios at once, plus a line from an image that printed no link name
    both = [
        (T0 + 1, "mark", "stop 1"),
        (T0 + 5, "0", window_line("ap", 0, 12000, 1000, 0, "5/5", 9, "na", "na", cpu=40)),
        (T0 + 5, "0", window_line("ap", 0, 30000, 2500, 100, "5/5", 3, "na", "na", link="wifi_5", cpu=41)),
        (T0 + 5, "1", window_line("sta", 30500, 0, 0, 0, "4/5", 4, "-40", "na", link="wifi_5")),
        (T0 + 6, "1", "wifi: peer down"),
        (T0 + 10, "0", window_line("ap", 0, 11000, 900, 0, "5/5", 9, "na", "na").replace("link test halow ap", "link test ap")),
    ]
    both_parsed = harness.parse_capture(both, T0)
    assert [(window.link, window.role) for window in both_parsed.windows] == [
        ("halow", "ap"), ("wifi_5", "ap"), ("wifi_5", "sta"), ("halow", "ap")
    ]
    assert both_parsed.windows[2].rssi_dbm == -40 and both_parsed.windows[2].mcs is None
    assert [event.kind for event in both_parsed.events] == ["wifi down"]
    both_rows = harness.segments(both_parsed, captured_s=10)
    assert [(row.link, row.role) for row in both_rows] == [("halow", "ap"), ("wifi_5", "ap"), ("wifi_5", "sta")]
    assert both_rows[0].rx_mbps == 11.5 and both_rows[1].rx_mbps == 30.0
    assert both_parsed.windows[0].cpu_pct == 40 and both_parsed.windows[3].cpu_pct is None
    assert both_rows[0].cpu_pct == 40 and both_rows[2].cpu_pct is None

    empty = harness.segments(harness.parse_capture([], T0), captured_s=0)
    assert empty == []

    started = datetime(2026, 11, 21, 9, 5, 7)
    assert harness.run_dir_name(started, "Field 2, car / mast") == "2026-11-21_090507_field_2_car_mast"
    assert harness.run_dir_name(started, "") == "2026-11-21_090507"

    settings = harness.FlashSettings("sta", "low", 8, 0, True, 0, "2026-11-21T09:00:00-05:00")
    assert harness.flash_settings_from(asdict(settings)) == settings
    assert harness.flash_settings_from({**asdict(settings), "bw_mhz": True}) is None
    assert harness.flash_settings_from({**asdict(settings), "flood": "yes"}) is None
    assert harness.flash_settings_from([]) is None
    legacy = asdict(settings)
    del legacy["wifi_rate_kbps"]
    assert harness.flash_settings_from(legacy) == settings
    assert harness.flash_settings_from({**asdict(settings), "wifi_rate_kbps": "fast"}) is None

    with tempfile.TemporaryDirectory() as temp:
        run_dir = Path(temp)
        meta = harness.RunMeta("2026-11-21T09:05:07-05:00", T0, 20, "</script>", ["/dev/null"], False, [settings])
        _ = (run_dir / "meta.json").write_text(json.dumps(asdict(meta)))
        _ = (run_dir / "capture.log").write_text("".join(f"{epoch:.3f} {source} {text}\n" for epoch, source, text in entries))
        report_path, report_rows = harness.write_report(run_dir)
        page = report_path.read_text()
        assert "__TITLE__" not in page and "__RUN_DATA__" not in page
        assert not (run_dir / "report.html.partial").exists()
        assert report_rows == rows
        assert page.count("</script>") == 2, "the name must not close the data script early"
        csv_lines = (run_dir / "windows.csv").read_text().splitlines()
        assert len(csv_lines) == 6 and csv_lines[0].startswith("utc,t,link,role,segment")
        assert csv_lines[0].endswith(",relayed,distance_m")

    check_gps()
    check_relay_and_distance()
    check_dashboard()
    print("ok")


def check_gps() -> None:
    fix = harness.parse_gga(T0, 0, GGA_AT_BASE)
    assert fix is not None and fix.quality == 1 and fix.satellites == 8 and fix.hdop == 0.9
    assert fix.lat is not None and abs(fix.lat - (42 + 17 / 60)) < 1e-9
    assert fix.lon is not None and abs(fix.lon + (83 + 42 / 60)) < 1e-9
    searching = harness.parse_gga(T0, 0, GGA_NO_FIX)
    assert searching is not None and searching.quality == 0 and searching.lat is None
    assert harness.parse_gga(T0, 0, GGA_AT_BASE[:-2] + "00") is None, "a bad checksum must be dropped"
    assert harness.parse_gga(T0, 0, nmea("GPRMC,120000.00,A,4217.0000,N,08342.0000,W,0.0,0.0,011226,,,A")) is None
    north = harness.parse_gga(T0, 0, GGA_1KM_NORTH)
    base = harness.parse_base(0, "42.2833333 -83.7000000")
    assert base is not None and harness.parse_base(0, "91 0") is None and harness.parse_base(0, "x y") is None
    distance = harness.distance_from_base(north, base)
    assert distance is not None and abs(distance - 1000.8) < 1.0, distance
    assert harness.distance_from_base(searching, base) is None


def check_relay_and_distance() -> None:
    relayed_ap = harness.RELAY_PREFIX + window_line("ap", 0, 9000, 800, 8, "1/1", 5, "na", "na")
    car_only = [
        (T0 + 1, "gps", GGA_AT_BASE),
        (T0 + 1.2, "base", "42.2833333 -83.7000000"),
        (T0 + 10, "gps", GGA_1KM_NORTH),
        (T0 + 10.4, "0", window_line("sta", 9100, 0, 0, 0, "1/1", 5, "-70", "mcs5 8MHz lgi")),
        (T0 + 10.5, "0", relayed_ap),
        (T0 + 30, "0", window_line("sta", 0, 0, 0, 0, "0/1", 0, "na", "na")),
    ]
    parsed = harness.parse_capture(car_only, T0)
    assert [(window.role, window.relayed) for window in parsed.windows] == [("sta", False), ("ap", True), ("sta", False)]
    assert len(parsed.bases) == 1 and abs(parsed.bases[0].t - 1.2) < 1e-6 and len(parsed.fixes) == 2
    assert [event.kind for event in parsed.events] == ["base set"]
    near = parsed.windows[0].distance_m
    assert near is not None and abs(near - 1000.8) < 1.0
    # 20 s after the last fix is too far from any reading to claim a distance
    assert parsed.windows[2].distance_m is None
    rows = harness.segments(parsed, captured_s=30)
    assert rows[0].distance_m is not None and abs(rows[0].distance_m - 1000.8) < 1.0

    # at the bench both consoles are plugged in, so the base's own lines win over its relayed copies
    bench = [
        (T0 + 1, "0", window_line("ap", 0, 9000, 800, 8, "1/1", 5, "na", "na")),
        (T0 + 1.1, "1", relayed_ap),
        (T0 + 1.2, "1", window_line("sta", 9100, 0, 0, 0, "1/1", 5, "-70", "na")),
    ]
    assert [(window.role, window.relayed) for window in harness.parse_capture(bench, T0).windows] == [
        ("ap", False), ("sta", False)
    ]


def drain(subscriber: queue.Queue[str | None]) -> list[dict[str, object]]:
    messages: list[dict[str, object]] = []
    while True:
        try:
            text = subscriber.get_nowait()
        except queue.Empty:
            return messages
        if text is None:
            messages.append({"kind": "closed"})
        else:
            messages.append(cast(dict[str, object], json.loads(text)))


def check_dashboard() -> None:
    dashboard = harness.Dashboard("drive 1", T0)
    dashboard.handle(T0 + 1, "0", "mradio, role sta, built Dec  1 2026 01:44:41")
    dashboard.handle(T0 + 2, "gps", GGA_AT_BASE)
    dashboard.handle(T0 + 2.1, "base", "42.2833333 -83.7000000")
    dashboard.handle(T0 + 3, "0", window_line("sta", 9100, 0, 0, 0, "1/1", 5, "-70", "mcs5 8MHz lgi"))
    dashboard.handle(T0 + 3.1, "0", harness.RELAY_PREFIX + window_line("ap", 0, 9000, 800, 8, "1/1", 5, "na", "na"))
    dashboard.handle(T0 + 4, "0", "halow: link down, ip 192.168.2.2")
    dashboard.handle(T0 + 5, "mark", "stop 1")
    # a page that opens now gets the run's metadata first, then everything so far
    late = drain(dashboard.subscribe())
    kinds = [message["kind"] for message in late]
    assert kinds == ["meta", "event", "gps", "base", "window", "window", "event", "mark"], kinds
    assert late[0]["name"] == "drive 1" and late[1]["event"] == "boot"
    assert late[4]["distance_m"] is not None and late[5]["relayed"] is True
    assert late[6]["board"] == "sta" and late[6]["event"] == "link down"

    # once the base's own console reports, its relayed copies are dropped
    bench = harness.Dashboard("bench", T0)
    subscriber = bench.subscribe()
    bench.handle(T0 + 1, "1", window_line("ap", 0, 9000, 800, 8, "1/1", 5, "na", "na"))
    bench.handle(T0 + 1.1, "0", harness.RELAY_PREFIX + window_line("ap", 0, 9000, 800, 8, "1/1", 5, "na", "na"))
    bench.close()
    assert [message["kind"] for message in drain(subscriber)] == ["meta", "window", "end", "closed"]



if __name__ == "__main__":
    main()
