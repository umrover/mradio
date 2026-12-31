#!/usr/bin/env python3
"""Plot throughput vs distance for all three bands from the 2026-12-12 runs, in the style of data/best_throughput_los.svg."""

# pyright: reportUnknownMemberType=false

from __future__ import annotations

import bisect
import itertools
import math
import statistics
from dataclasses import dataclass
from pathlib import Path

from matplotlib.axes import Axes
from matplotlib.figure import Figure

import logger
import plot_los_nlos as pl
import plot_wifi as pw
import range_report as rr

TESTING = Path(__file__).resolve().parent
BIN_M = 100.0
# polls starve under load, so a rate may span a long gap, but only if the rover stayed about this close to one spot
MAX_SMEAR_M = 100.0
MIN_BIN_SECONDS = 3
# neighbouring bins further apart than this are joined by a dotted line, since there is no usable data between them
MAX_JOIN_M = 1.5 * BIN_M
# the rover counts as parked while every fix stays this close to where it stopped, for at least this long
STOP_RADIUS_M = 8.0
MIN_STOP_S = 8.0
# cars following the rover degrade the link while driving, so driving bins only shape the curve where there is no stop
DRIVING_WEIGHT = 0.05
FOCUS_M = 750.0
# a stop this close to the focus distance is quoted instead of the curve
FOCUS_STOP_M = 25.0
LOG_TICKS = (0, 1, 2, 5, 10, 20, 50, 100)
CONFIGS = {"halow": "mid sub-band, 8 MHz", "wifi_2_4": "ch 6, 20 MHz", "wifi_5": "ch 149, 80 MHz"}


@dataclass
class Window:
    link: str
    run: str
    start_s: float
    end_s: float


# when iperf was loading each band, in seconds from the start of the run, leaving out rate-limited warmups
WINDOWS = [
    Window("halow", "20261212-102411", 2700, 2912),
    Window("halow", "20261212-111253", 0, 925),
    Window("halow", "20261212-111253", 3180, 3570),
    Window("wifi_5", "20261212-111253", 3640, 4290),
    Window("wifi_2_4", "20261212-111253", 4325, 4680),
]


@dataclass
class Counter:
    times: list[float]
    sent_bytes: list[float]


@dataclass
class Second:
    t: float
    distance: float
    mbps: float


@dataclass
class Stop:
    distance: float
    seconds: float
    megabits: float

    @property
    def mbps(self) -> float:
        return self.megabits / self.seconds


def find_run(name: str) -> Path:
    plain = TESTING / "runs" / f"{name}.jsonl"
    return plain if plain.exists() else plain.with_suffix(".jsonl.xz")


def counter(run: rr.Run, radio: str, link: str, key: str) -> Counter:
    readings = [(s.t, value) for s in run.radios[radio].samples if (value := rr.link_value(s, link, key)) is not None]
    return Counter([t for t, _ in readings], [value for _, value in readings])


def bracket(readings: Counter, t: float) -> tuple[float, float, float] | None:
    half = logger.RATE_WINDOW_S / 2
    before = bisect.bisect_right(readings.times, t - half) - 1
    after = bisect.bisect_left(readings.times, t + half)
    if before < 0 or after >= len(readings.times):
        return None
    moved = readings.sent_bytes[after] - readings.sent_bytes[before]
    if moved < 0:
        return None
    start, end = readings.times[before], readings.times[after]
    return start, end, moved * 8 / (end - start) / 1e6


def collect(run: rr.Run, window: Window) -> list[Second]:
    # both ends count the same traffic, so each second uses whichever radio answered closer around it
    ends = [counter(run, run.near, window.link, "tx_bytes"), counter(run, run.far, window.link, "rx_bytes")]
    seconds: list[Second] = []
    for offset in range(math.ceil(window.start_s), math.floor(window.end_s)):
        t = run.started + offset
        spans = [span for readings in ends if (span := bracket(readings, t)) is not None]
        if not spans:
            continue
        start, end, mbps = min(spans, key=lambda span: span[1] - span[0])
        here, first, last = run.distance_m(t), run.distance_m(start), run.distance_m(end)
        if here is None or first is None or last is None or max(here, first, last) - min(here, first, last) > MAX_SMEAR_M:
            continue
        seconds.append(Second(t, here, mbps))
    return seconds


def parked_spans(run: rr.Run) -> list[tuple[float, float]]:
    located = [(fix.t, fix.lat, fix.lon) for fix in run.fixes if fix.lat is not None and fix.lon is not None]
    spans: list[tuple[float, float]] = []
    first = 0
    while first < len(located):
        start, lat, lon = located[first]
        last = first
        while (
            last + 1 < len(located)
            and located[last + 1][0] - located[last][0] <= rr.GAP_S
            and logger.haversine_m(lat, lon, located[last + 1][1], located[last + 1][2]) <= STOP_RADIUS_M
        ):
            last += 1
        if located[last][0] - start >= MIN_STOP_S:
            spans.append((start, located[last][0]))
            first = last + 1
        else:
            first += 1
    return spans


# bytes moved over the longest stretch either radio's counter covers inside the stop, so poll gaps cannot bias it
def measure_stop(run: rr.Run, window: Window, span: tuple[float, float]) -> Stop | None:
    start, end = max(span[0], run.started + window.start_s), min(span[1], run.started + window.end_s)
    distance = run.distance_m((start + end) / 2)
    if end - start < MIN_STOP_S or distance is None:
        return None
    best: Stop | None = None
    for radio, key in ((run.near, "tx_bytes"), (run.far, "rx_bytes")):
        readings = counter(run, radio, window.link, key)
        inside = range(bisect.bisect_left(readings.times, start), bisect.bisect_right(readings.times, end))
        if len(inside) < 2:
            continue
        seconds = readings.times[inside[-1]] - readings.times[inside[0]]
        moved = readings.sent_bytes[inside[-1]] - readings.sent_bytes[inside[0]]
        if seconds >= MIN_STOP_S / 2 and moved >= 0 and (best is None or seconds > best.seconds):
            best = Stop(distance, seconds, moved * 8 / 1e6)
    return best


def merge_stops(stops: list[Stop]) -> list[Stop]:
    by_place: dict[int, list[Stop]] = {}
    for stop in stops:
        by_place.setdefault(round(stop.distance / BIN_M), []).append(stop)
    merged: list[Stop] = []
    for _, group in sorted(by_place.items()):
        total = sum(stop.seconds for stop in group)
        distance = sum(stop.distance * stop.seconds for stop in group) / total
        merged.append(Stop(distance, total, sum(stop.megabits for stop in group)))
    return merged


@dataclass
class Bin:
    distance: float
    median: float
    low: float
    high: float
    seconds: int


# centred on multiples of BIN_M so the 600 m stop does not straddle two bins
def binned(seconds: list[Second]) -> list[Bin]:
    by_center: dict[int, list[Second]] = {}
    for second in seconds:
        by_center.setdefault(round(second.distance / BIN_M), []).append(second)
    bins: list[Bin] = []
    for _, members in sorted(by_center.items()):
        if len(members) >= MIN_BIN_SECONDS:
            low, median, high = statistics.quantiles([second.mbps for second in members], n=4, method="inclusive")
            bins.append(Bin(statistics.median(second.distance for second in members), median, low, high, len(members)))
    return bins


@dataclass
class Fit:
    # Mbps lost per tenfold increase in distance
    slope: float
    zero_m: float
    cap: float

    def at(self, distance: float) -> float:
        return min(self.cap, max(0.0, self.slope * math.log10(self.zero_m / distance)))


def fit(stops: list[Stop], driving: list[Bin], driving_weight: float = DRIVING_WEIGHT) -> Fit:
    targets = [(stop.distance, stop.mbps, 1.0) for stop in stops] + [(each.distance, each.high, driving_weight) for each in driving]
    cap = max(stop.mbps for stop in stops)
    candidates = (Fit(slope / 2, zero_m, cap) for slope in range(2, 1000) for zero_m in range(500, 5000, 20))
    return min(candidates, key=lambda candidate: sum(weight * (candidate.at(x) - mbps) ** 2 for x, mbps, weight in targets))


def draw(axis: Axes, by_link: dict[str, list[Bin]], configs: dict[str, str] = CONFIGS) -> None:
    for link, (band, color) in pl.BANDS.items():
        bins = by_link[link]
        xs = [each.distance for each in bins]
        medians = [each.median for each in bins]
        _ = axis.plot([], [], color=color, linewidth=2, marker="o", markersize=4, label=f"{band}, {configs[link]}")
        _ = axis.plot(xs, medians, color=color, linewidth=0, marker="o", markersize=4)
        for left, right in itertools.pairwise(bins):
            gap = right.distance - left.distance > MAX_JOIN_M
            ends = [left.distance, right.distance]
            _ = axis.plot(ends, [left.median, right.median], color=color, linewidth=1.2 if gap else 2, linestyle=":" if gap else "-")
            if not gap:
                _ = axis.fill_between(ends, [left.low, right.low], [left.high, right.high], color=color, alpha=0.18, linewidth=0)
        for x, median in zip(xs, medians, strict=True):
            text = f"{median:.0f}" if median >= 10 or median < 0.05 else f"{median:.1f}"
            _ = axis.annotate(text, (x, median), textcoords="offset points", xytext=(4, 5), fontsize=8, color=color)


def draw_fit(axis: Axes, stops: dict[str, list[Stop]], driving: dict[str, list[Bin]], fits: dict[str, Fit]) -> None:
    for link, (band, color) in pl.BANDS.items():
        _ = axis.plot([each.distance for each in driving[link]], [each.high for each in driving[link]],
                      color=color, linewidth=0, marker="o", markersize=3.5, alpha=0.35)
        first, last = stops[link][0].distance, stops[link][-1].distance
        xs = [first * math.pow(last / first, step / 400) for step in range(401)]
        _ = axis.plot(xs, [fits[link].at(x) for x in xs], color=color, linewidth=2.5, label=f"{band}, {CONFIGS[link]}")
        for stop in stops[link]:
            _ = axis.plot([stop.distance], [stop.mbps], color=color, marker="D", markersize=8, markeredgecolor="white", zorder=5, clip_on=False)
            text = f"{stop.mbps:.0f}" if stop.mbps >= 10 or stop.mbps < 0.05 else f"{stop.mbps:.1f}"
            _ = axis.annotate(text, (stop.distance, stop.mbps), textcoords="offset points", xytext=(7, 6), fontsize=9, fontweight="bold", color=color)


def draw_focus(axis: Axes, stops: dict[str, list[Stop]], fits: dict[str, Fit]) -> None:
    _ = axis.axvline(FOCUS_M, color="#333333", linewidth=1.5, linestyle="--", zorder=1)
    _ = axis.text(0.38, 0.78, f"At {FOCUS_M:.0f} m", transform=axis.transAxes, fontsize=15, fontweight="bold", color="#333333")
    quotes: list[tuple[float, str, str]] = []
    for link, (band, color) in pl.BANDS.items():
        nearest = min(stops[link], key=lambda stop: abs(stop.distance - FOCUS_M))
        if abs(nearest.distance - FOCUS_M) <= FOCUS_STOP_M:
            mbps, source = nearest.mbps, f"measured, parked at {nearest.distance:.0f} m"
        else:
            mbps, source = fits[link].at(FOCUS_M), "from the curve, no stop here"
            _ = axis.plot([FOCUS_M], [mbps], color=color, marker="o", markersize=8, markerfacecolor="white", markeredgewidth=2, zorder=6)
        number = f"{mbps:.0f}" if mbps >= 10 else f"{mbps:.1f}"
        quotes.append((mbps, f"{band}: {number} Mbps ({source})", color))
    for row, (mbps, text, color) in enumerate(sorted(quotes, reverse=True)):
        print(f"at {FOCUS_M:.0f} m, {text}")
        _ = axis.text(0.38, 0.71 - 0.06 * row, text, transform=axis.transAxes, fontsize=12, fontweight="bold", color=color)


def frame(axis: Axes, title: str, x_max: float, log: bool) -> None:
    pw.style(axis, title + (" (log scale)" if log else ""), "Mbps, rover to base")
    _ = axis.set_title(axis.get_title(loc="left"), loc="left", fontweight="bold", fontsize=pl.TITLE_SIZE)
    _ = axis.set_xlim(0, x_max)
    if log:
        # symlog keeps the 0 Mbps points that a pure log axis cannot draw
        axis.set_yscale("symlog", linthresh=1)
        _ = axis.set_yticks(LOG_TICKS, [f"{tick}" for tick in LOG_TICKS])
        axis.minorticks_off()
    _ = axis.set_ylim(0, 150 if log else 100)
    _ = axis.legend(frameon=False, fontsize=9, loc="upper right")


def main() -> None:
    runs = {name: rr.load_run(find_run(name)) for name in {window.run for window in WINDOWS}}
    parked = {name: parked_spans(run) for name, run in runs.items()}
    seconds: dict[str, list[Second]] = {link: [] for link in pl.BANDS}
    driving_seconds: dict[str, list[Second]] = {link: [] for link in pl.BANDS}
    found: dict[str, list[Stop]] = {link: [] for link in pl.BANDS}
    for window in WINDOWS:
        run, spans = runs[window.run], parked[window.run]
        collected = collect(run, window)
        seconds[window.link].extend(collected)
        driving_seconds[window.link].extend(each for each in collected if not any(start <= each.t <= end for start, end in spans))
        found[window.link].extend(stop for span in spans if (stop := measure_stop(run, window, span)) is not None)
    by_link = {link: binned(members) for link, members in seconds.items()}
    driving = {link: binned(members) for link, members in driving_seconds.items()}
    stops = {link: merge_stops(members) for link, members in found.items()}
    for link, bins in by_link.items():
        if not bins or not stops[link]:
            raise SystemExit(f"no {link} throughput in its test windows")
        for each in bins:
            print(f"{link:8} {each.distance:6.0f} m  median {each.median:5.1f}  p25 {each.low:5.1f}  p75 {each.high:5.1f}  {each.seconds} s")
    fits = {link: fit(stops[link], driving[link]) for link in pl.BANDS}
    for link, line in fits.items():
        for stop in stops[link]:
            print(f"{link:8} stop at {stop.distance:.0f} m for {stop.seconds:.0f} s: {stop.mbps:.1f} Mbps, fit {line.at(stop.distance):.1f}")
        print(f"{link:8} fit: {line.slope:.1f} Mbps lost per tenfold distance, 0 Mbps at {line.zero_m:.0f} m, capped at {line.cap:.1f}")
    x_max = max(each.distance for bins in by_link.values() for each in bins) + BIN_M
    for fitted, log in itertools.product((False, True), (False, True)):
        figure = Figure(figsize=(11, 6.2), facecolor=pw.BACKGROUND)
        axis = figure.add_subplot(1, 1, 1)
        if fitted:
            draw_fit(axis, stops, driving, fits)
            draw_focus(axis, stops, fits)
            frame(axis, "Dec 12: best fit throughput per band vs distance", x_max, log)
            caption = (
                "Diamonds are averages while the rover was parked. Faint dots are the upper quartile of each 100 m bin while driving.\n"
                + "Curves are fitted to the stops, with driving data at 1/20 weight to fill in where there was no stop. "
            )
        else:
            draw(axis, by_link)
            frame(axis, "Dec 12: throughput per band vs distance", x_max, log)
            caption = (
                "Lines are medians over 100 m bins, shading is p25 to p75, dotted spans have no usable data. "
                + "Time with the link down during a test counts as 0 Mbps,\nunlike the best_throughput graphs. "
            )
        caption += "5 GHz tops out near 94 Mbps because the radio's Ethernet port is 100 Mbit."
        _ = figure.text(0.01, 0.01, caption, fontsize=8, color="#555555")
        figure.tight_layout(rect=(0, 0.06, 1, 1))
        pw.save(figure, TESTING / "data" / f"throughput_dec12{'_fit' if fitted else ''}{'_log' if log else ''}.svg")


if __name__ == "__main__":
    main()
