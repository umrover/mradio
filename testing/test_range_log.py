#!/usr/bin/env python3
"""Checks for range_log's parsing and rate math, run with python3 test_range_log.py."""

from __future__ import annotations

import range_log


def nmea(body: str) -> str:
    checksum = 0
    for character in body:
        checksum ^= ord(character)
    return f"${body}*{checksum:02X}"


def status(uptime_ms: int, tx_bytes: int, rx_bytes: int, packets: int, failed: int) -> object:
    link = {"tx_bytes": tx_bytes, "rx_bytes": rx_bytes, "tx_packets": packets, "tx_failed": failed}
    return {"local": {"uptime_ms": uptime_ms, "links": {"halow": link}}}


def main() -> None:
    fix = range_log.parse_gga(5.0, nmea("GPGGA,120000.00,4217.0000,N,08342.0000,W,1,08,0.9,250.0,M,-34.0,M,,"))
    assert fix is not None and fix.satellites == 8 and fix.hdop == 0.9
    assert fix.lat is not None and abs(fix.lat - 42.283333) < 1e-5
    assert fix.lon is not None and abs(fix.lon + 83.7) < 1e-9
    no_fix = range_log.parse_gga(5.0, nmea("GPGGA,120000.00,,,,,0,00,99.99,,,,,,"))
    assert no_fix is not None and no_fix.lat is None
    assert range_log.parse_gga(5.0, nmea("GPRMC,120000.00,A,4217.0000,N,08342.0000,W,0.0,0.0,011226,,,A")) is None
    corrupted = nmea("GPGGA,120000.00,4217.0000,N,08342.0000,W,1,08,0.9,250.0,M,-34.0,M,,").replace("4217", "4218")
    assert range_log.parse_gga(5.0, corrupted) is None

    # 0.009 degrees of latitude is about 1000.8 m
    assert abs(range_log.haversine_m(42.0, -83.0, 42.009, -83.0) - 1000.8) < 1.0

    # the widely published CFG-RATE for 200 ms
    assert range_log.ubx_rate_message(5) == bytes.fromhex("b562 0608 0600 c800 0100 0100 de6a")

    history = [
        (0.0, status(9_000, 0, 0, 0, 0)),
        (1.0, status(10_000, 125_000, 0, 100, 5)),
        (2.0, status(11_000, 250_000, 62_500, 200, 10)),
    ]
    rates = range_log.link_rates(history, "halow")
    assert rates.tx_mbps == 1.0 and rates.rx_mbps == 0.25 and rates.tx_loss_pct == 5.0, rates
    rebooted = [*history, (2.5, status(400, 1_000, 0, 1, 0))]
    assert range_log.link_rates(rebooted, "halow").tx_mbps is None
    assert range_log.link_rates(history[:1], "halow").tx_mbps is None
    assert range_log.link_rates(history, "wifi_5").tx_mbps is None

    assert range_log.restarted(history[-1][1], rebooted[-1][1])
    assert not range_log.restarted(history[0][1], history[1][1])
    assert range_log.any_link_up({"links": {"halow": {"state": "down"}, "wifi_5": {"state": "up"}}})
    assert not range_log.any_link_up({"links": {"halow": {"state": "associating"}, "wifi_5": {"state": "down"}}})
    assert not range_log.any_link_up({"error": "timed out"})
    print("ok")


if __name__ == "__main__":
    main()
