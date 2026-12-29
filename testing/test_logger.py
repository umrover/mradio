#!/usr/bin/env python3
"""Checks for logger's parsing and rate math, run with python3 test_logger.py."""

from __future__ import annotations

import collections
import os
from pathlib import Path
from typing import cast

import logger


def nmea(body: str) -> str:
    checksum = 0
    for character in body:
        checksum ^= ord(character)
    return f"${body}*{checksum:02X}"


def status(uptime_ms: int, tx_bytes: int, rx_bytes: int, packets: int, failed: int) -> object:
    link = {"tx_bytes": tx_bytes, "rx_bytes": rx_bytes, "tx_packets": packets, "tx_failed": failed}
    return {"local": {"uptime_ms": uptime_ms, "links": {"halow": link}}}


def main() -> None:
    fix = logger.parse_gga(5.0, nmea("GPGGA,120000.00,4217.0000,N,08342.0000,W,1,08,0.9,250.0,M,-34.0,M,,"))
    assert fix is not None and fix.satellites == 8 and fix.hdop == 0.9
    assert fix.lat is not None and abs(fix.lat - 42.283333) < 1e-5
    assert fix.lon is not None and abs(fix.lon + 83.7) < 1e-9
    no_fix = logger.parse_gga(5.0, nmea("GPGGA,120000.00,,,,,0,00,99.99,,,,,,"))
    assert no_fix is not None and no_fix.lat is None
    assert logger.parse_gga(5.0, nmea("GPRMC,120000.00,A,4217.0000,N,08342.0000,W,0.0,0.0,011226,,,A")) is None
    corrupted = nmea("GPGGA,120000.00,4217.0000,N,08342.0000,W,1,08,0.9,250.0,M,-34.0,M,,").replace("4217", "4218")
    assert logger.parse_gga(5.0, corrupted) is None

    # 0.009 degrees of latitude is about 1000.8 m
    assert abs(logger.haversine_m(42.0, -83.0, 42.009, -83.0) - 1000.8) < 1.0

    # the widely published CFG-RATE for 200 ms
    assert logger.ubx_rate_message(5) == bytes.fromhex("b562 0608 0600 c800 0100 0100 de6a")

    history = [
        (0.0, status(9_000, 0, 0, 0, 0)),
        (1.0, status(10_000, 125_000, 0, 100, 5)),
        (2.0, status(11_000, 250_000, 62_500, 200, 10)),
    ]
    rates = logger.link_rates(history, "halow")
    assert rates.tx_mbps == 1.0 and rates.rx_mbps == 0.25 and rates.tx_loss_pct == 5.0, rates
    rebooted = [*history, (2.5, status(400, 1_000, 0, 1, 0))]
    assert logger.link_rates(rebooted, "halow").tx_mbps is None
    assert logger.link_rates(history[:1], "halow").tx_mbps is None
    assert logger.link_rates(history, "wifi_5").tx_mbps is None

    trimmed = collections.deque[tuple[float, object]]()
    for step in range(100):
        logger.push_history(trimmed, step * 0.05, status(step * 50, step * 6_250, 0, step, 0))
    assert trimmed[0][0] <= trimmed[-1][0] - logger.RATE_WINDOW_S < trimmed[1][0], [t for t, _ in trimmed]
    trimmed_rates = logger.link_rates(trimmed, "halow")
    assert trimmed_rates.tx_mbps is not None and abs(trimmed_rates.tx_mbps - 1.0) < 1e-9, trimmed_rates

    burst = logger.PROBE_PACKETS * logger.IP_PACKET_BYTES
    assert logger.near_from_probe({"rover": burst * 1.02, "base": 300.0}) == "base"
    assert logger.near_from_probe({"rover": 0.0, "base": burst}) == "rover"
    assert logger.near_from_probe({"rover": burst, "base": burst}) is None
    assert logger.near_from_probe({"rover": 0.0, "base": 0.0}) is None
    assert logger.near_from_probe({"rover": burst}) is None
    assert logger.total_rx_bytes({"local": {"links": {link: {"rx_bytes": 5} for link in logger.LINKS}}}) == 15
    assert logger.total_rx_bytes({"local": {"links": {"halow": {"rx_bytes": 5}}}}) is None

    older = status(10_000, 125_000, 0, 100, 5)
    newer = status(11_000, 250_000, 0, 100, 5)
    delta = logger.status_delta(older, newer)
    assert delta is not None and delta == {"local": {"uptime_ms": 11_000, "links": {"halow": {"tx_bytes": 250_000}}}}, delta
    assert logger.apply_status_delta(cast(dict[str, object], older), delta) == newer
    assert logger.status_delta(newer, newer) == {}
    assert logger.status_delta({"a": 1}, {"a": 1.0}) == {"a": 1.0}
    assert logger.status_delta({"a": None}, {"a": {"b": 1}}) is None
    assert logger.status_delta({"a": 1}, {"a": 1, "b": 2}) is None

    written: dict[str, dict[str, object]] = {}
    assert logger.record_status({"delta": {}}, "rover", written) is None
    assert logger.record_status({"status": older}, "rover", written) == older
    assert logger.record_status({"delta": delta}, "rover", written) == newer
    assert logger.record_status({"error": "timed out"}, "rover", written) is None
    assert logger.record_status({"delta": delta}, "rover", written) is None

    assert logger.restarted(history[-1][1], rebooted[-1][1])
    assert not logger.restarted(history[0][1], history[1][1])
    assert logger.any_link_up({"links": {"halow": {"state": "down"}, "wifi_5": {"state": "up"}}})
    assert not logger.any_link_up({"links": {"halow": {"state": "associating"}, "wifi_5": {"state": "down"}}})
    assert not logger.any_link_up({"error": "timed out"})

    state = logger.State(started=0.0, radios={}, near="rover")
    run_log = logger.RunLog(Path(os.devnull))
    logger.update_base(state, run_log, (42.0, -83.0))
    logger.update_base(state, run_log, (42.00005, -83.0))
    assert state.base == (42.0, -83.0), state.base
    logger.update_base(state, run_log, (42.001, -83.0))
    assert state.base == (42.001, -83.0), state.base

    base = logger.State(started=0.0, radios={}, near="base", shares_gps=True)
    port = logger.Port("gps", "")
    logger.handle_line(port, nmea("GPGGA,120000.00,4217.0000,N,08342.0000,W,1,08,0.9,250.0,M,-34.0,M,,"), base, run_log)
    assert base.base is not None and not base.fixes
    rover = logger.State(started=0.0, radios={}, near="rover")
    logger.handle_line(port, nmea("GPGGA,120000.00,4218.0000,N,08342.0000,W,1,08,0.9,250.0,M,-34.0,M,,"), rover, run_log)
    logger.save_mark(rover, run_log, "stopped")
    for _ in range(2):
        assert logger.apply_peer_message(base, run_log, logger.peer_message(rover))
        assert logger.apply_peer_message(rover, run_log, logger.peer_message(base))
    assert rover.base == base.base and base.distance_m() == rover.distance_m()
    assert [mark.note for mark in base.marks] == ["rover: stopped"], base.marks
    assert [mark.note for mark in rover.marks] == ["stopped"], rover.marks
    run_log.close()
    print("ok")


if __name__ == "__main__":
    main()
