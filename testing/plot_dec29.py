#!/usr/bin/env python3
"""Plot the 2026-12-29 2.4 GHz throughput vs distance, alone and with the 2026-12-12 900 MHz and 5 GHz runs."""

# pyright: reportUnknownMemberType=false

from __future__ import annotations

import bisect
import math

from matplotlib.figure import Figure

import plot_dec12 as dec12
import plot_los_nlos as pl
import plot_wifi as pw
import range_report as rr

LINK = "wifi_2_4"
RUN = "20261229-202605"
# start and end of each iperf test at a stop, leaving out the first one since it was rate-limited to 50 Mbps
# the 782 m test sits somewhere inside a gap between polls, so its span is the longest it can have been
TESTS = ((494.0, 554.4), (636.1, 657.1), (731.5, 741.8), (818.0, 828.6), (927.9, 938.3), (1053.1, 1068.2))
# parked here with the link down, so no test could run
NO_LINK_M = 1015.0
CONFIGS = {
    "halow": f"{dec12.CONFIGS['halow']} (Dec 12)",
    "wifi_2_4": f"{dec12.CONFIGS['wifi_2_4']} (Dec 29)",
    "wifi_5": f"{dec12.CONFIGS['wifi_5']} (Dec 12)",
}
Y_MAX = 110.0
CAP_NOTE = "Throughput tops out near 95 to 99 Mbps because the radio's Ethernet port is 100 Mbit."


# all bytes the base received over the whole test, since polls starve under load and per-second rates blur into idle time
def measure(run: rr.Run, start_s: float, end_s: float) -> dec12.Bin:
    readings = dec12.counter(run, "base", LINK, "rx_bytes")
    start, end = run.started + start_s, run.started + end_s
    before, after = bisect.bisect_right(readings.times, start) - 1, bisect.bisect_left(readings.times, end)
    distance = run.distance_m((start + end) / 2)
    if before < 0 or after >= len(readings.times) or distance is None:
        raise SystemExit(f"the 2.4 GHz test at {start_s:.0f} s has too little data")
    mbps = (readings.sent_bytes[after] - readings.sent_bytes[before]) * 8 / 1e6 / (end - start)
    return dec12.Bin(distance, mbps, mbps, mbps, round(end - start))


def save(figure: Figure, caption: str, name: str) -> None:
    _ = figure.text(0.01, 0.01, caption, fontsize=8, color="#555555")
    figure.tight_layout(rect=(0, 0.075, 1, 1))
    pw.save(figure, dec12.TESTING / "data" / name)


def plot_combined(by_link: dict[str, list[dec12.Bin]]) -> None:
    figure = Figure(figsize=(11, 6.2), facecolor=pw.BACKGROUND)
    axis = figure.add_subplot(1, 1, 1)
    dec12.draw(axis, by_link, CONFIGS)
    dec12.frame(axis, "Throughput per band vs distance", max(each.distance for bins in by_link.values() for each in bins) + dec12.BIN_M, False)
    _ = axis.set_ylim(0, Y_MAX)
    save(
        figure,
        "900 MHz and 5 GHz: Dec 12, medians over 100 m bins, driving and parked, shading is p25 to p75. 2.4 GHz: Dec 29, average of each parked test.\n"
        + "Different days and sites, so compare bands with care. Dotted spans have no usable data. Time with the link down during a test counts as 0 Mbps.\n"
        + CAP_NOTE,
        "throughput_combined.svg",
    )


def plot_alone(stops: list[dec12.Bin], line: dec12.Fit | None) -> None:
    color = pl.BANDS[LINK][1]
    figure = Figure(figsize=(11, 6.2), facecolor=pw.BACKGROUND)
    axis = figure.add_subplot(1, 1, 1)
    _ = axis.plot([each.distance for each in stops], [each.median for each in stops], color=color, linewidth=2 if line is None else 0, marker="o",
                  markersize=7, label="average of each parked test")
    if line is not None:
        first, last = stops[0].distance, stops[-1].distance
        xs = [first * math.pow(last / first, step / 400) for step in range(401)]
        _ = axis.plot(xs, [line.at(x) for x in xs], color=color, linewidth=2.5, label="best fit")
    for each in stops:
        _ = axis.annotate(f"{each.median:.0f}" if each.median >= 10 else f"{each.median:.1f}", (each.distance, each.median), textcoords="offset points", xytext=(9, 7), fontsize=11, fontweight="bold", color=color)
    _ = axis.plot([NO_LINK_M], [0], color=rr.COLORS["down"], linewidth=0, marker="x", markersize=10, markeredgewidth=2.5, clip_on=False, zorder=5, label="no link")
    dec12.frame(axis, f"Dec 29: 2.4 GHz throughput vs distance, {dec12.CONFIGS[LINK]}", 1100, False)
    _ = axis.set_ylim(0, Y_MAX)
    figure.tight_layout()
    pw.save(figure, dec12.TESTING / "data" / f"wifi_2_4ghz_dec29_throughput{'' if line is None else '_fit'}.svg")


def main() -> None:
    old_windows = [window for window in dec12.WINDOWS if window.link != LINK]
    runs = {name: rr.load_run(dec12.find_run(name)) for name in {window.run for window in old_windows}}
    run = rr.load_run(dec12.find_run(RUN))
    by_link = {LINK: [measure(run, start, end) for start, end in TESTS]}
    for link in ("halow", "wifi_5"):
        by_link[link] = dec12.binned([each for window in old_windows if window.link == link for each in dec12.collect(runs[window.run], window)])
    for each in by_link[LINK]:
        print(f"{LINK} {each.distance:5.0f} m  average {each.median:5.1f} Mbps over {each.seconds} s")
    plot_combined(by_link)
    line = dec12.fit([dec12.Stop(each.distance, each.seconds, each.median * each.seconds) for each in by_link[LINK]], [])
    for each in by_link[LINK]:
        print(f"{LINK} {each.distance:5.0f} m  measured {each.median:5.1f}  fit {line.at(each.distance):5.1f}")
    print(f"{LINK} fit: {line.slope:.1f} Mbps lost per tenfold distance, 0 Mbps at {line.zero_m:.0f} m, capped at {line.cap:.1f}")
    plot_alone(by_link[LINK], None)
    plot_alone(by_link[LINK], line)


if __name__ == "__main__":
    main()
