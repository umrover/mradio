#!/usr/bin/env python3
"""Build one aggregate figure per WiFi band from the 2026-12-08 runs, in the style of data/halow_aggregate.png."""

# pyright: reportUnknownMemberType=false

from __future__ import annotations

import statistics
import sys
from collections.abc import Callable
from dataclasses import dataclass, field
from pathlib import Path

from matplotlib.axes import Axes
from matplotlib.backends.backend_agg import FigureCanvasAgg
from matplotlib.figure import Figure

import logger
import range_report as rr

TESTING = Path(__file__).resolve().parent
RUNS = {"run 1": TESTING / "runs/20261208-165628.jsonl.xz", "run 2": TESTING / "runs/20261208-174007.jsonl.xz"}
# the laptop and GPS were cabled to 10.1.0.6, which the logger always labels "base"
NEAR = "base"
BIN_M = 50.0
FORMATS = ("png", "svg")
MIN_BIN_SAMPLES = 10
MIN_SERIES_UP = 30
LOAD_MBPS = 1.0
# the rate is averaged over a 2 s window, so a sample needs this much load behind it to not straddle an iperf start or stop
STEADY_S = logger.RATE_WINDOW_S + 0.5
BACKGROUND = "#fbfbf8"
PALETTE = ["#2f7fd8", "#e8693a", "#1fae7a", "#9b59b6", "#c0392b", "#7f8c8d"]
BANDS = {
    "wifi_2_4": ("2.4 GHz", "wifi_2_4ghz.png"),
    "wifi_5": ("5 GHz", "wifi_5ghz.png"),
}


@dataclass
class Point:
    t: float
    distance: float
    up: bool
    carrying: bool
    steady: bool
    rssi: float | None
    snr: float | None
    tx_mbps: float | None
    loss: float | None


@dataclass
class Series:
    label: str
    points: list[Point] = field(default_factory=lambda: list[Point]())


def active(sample: rr.Sample, link: str) -> bool:
    state = logger.lookup(sample.status, "links", link, "state")
    return isinstance(state, str) and state != "down"


def mark_steady(points: list[Point]) -> None:
    load_since: float | None = None
    previous_t: float | None = None
    for point in points:
        contiguous = previous_t is not None and point.t - previous_t < rr.GAP_S
        if not point.carrying:
            load_since = None
        elif load_since is None or not contiguous:
            load_since = point.t
        point.steady = load_since is not None and point.t - load_since >= STEADY_S
        previous_t = point.t


def collect(link: str) -> list[Series]:
    grouped: dict[str, Series] = {}
    for run_name, path in RUNS.items():
        run = rr.load_run(path)
        for sample in run.radios[NEAR].samples:
            if not active(sample, link):
                continue
            distance = run.distance_m(sample.t)
            if distance is None:
                continue
            channel = logger.lookup(sample.status, "links", link, "channel")
            bandwidth = logger.lookup(sample.status, "links", link, "bw_mhz")
            label = f"{run_name}, ch {channel}, {bandwidth} MHz"
            series = grouped.setdefault(label, Series(label))
            up = rr.link_up(sample, link)
            rate = sample.rates[link]
            series.points.append(
                Point(
                    t=sample.t,
                    distance=distance,
                    up=up,
                    carrying=up and (rate.tx_mbps or 0.0) > LOAD_MBPS,
                    steady=False,
                    rssi=rr.link_value(sample, link, "rssi_dbm") if up else None,
                    snr=rr.link_value(sample, link, "snr_db") if up else None,
                    tx_mbps=rate.tx_mbps if up else None,
                    loss=rate.tx_loss_pct if up else None,
                )
            )
    kept = [series for series in grouped.values() if sum(point.up for point in series.points) >= MIN_SERIES_UP]
    for series in kept:
        mark_steady(series.points)
    return sorted(kept, key=lambda series: series.label)


def bins(points: list[Point]) -> dict[float, list[Point]]:
    binned: dict[float, list[Point]] = {}
    for point in points:
        binned.setdefault((point.distance // BIN_M) * BIN_M + BIN_M / 2, []).append(point)
    return dict(sorted(binned.items()))


def style(axis: Axes, title: str, ylabel: str) -> None:
    axis.set_facecolor(BACKGROUND)
    _ = axis.set_title(title, loc="left", fontweight="bold", fontsize=11)
    _ = axis.set_ylabel(ylabel)
    _ = axis.set_xlabel("distance from base (m)")
    axis.grid(True, color="#e3e3e3", linewidth=0.8)
    axis.set_axisbelow(True)
    for side in ("top", "right"):
        axis.spines[side].set_visible(False)


def median_line(axis: Axes, series: Series, color: str, measure: Callable[[Point], float | None]) -> None:
    scatter = [(p.distance, value) for p in series.points if (value := measure(p)) is not None]
    if scatter:
        _ = axis.scatter([x for x, _ in scatter], [y for _, y in scatter], s=2, color=color, alpha=0.12, linewidths=0, rasterized=True)
    xs: list[float] = []
    ys: list[float] = []
    for center, members in bins(series.points).items():
        values = [value for p in members if (value := measure(p)) is not None]
        if len(values) >= MIN_BIN_SAMPLES:
            xs.append(center)
            ys.append(statistics.median(values))
    _ = axis.plot(xs, ys, color=color, linewidth=2, marker="o" if len(xs) < 3 else None, label=series.label)


def throughput(axis: Axes, series: Series, color: str) -> None:
    xs: list[float] = []
    medians: list[float] = []
    lows: list[float] = []
    highs: list[float] = []
    for center, members in bins(series.points).items():
        values = [p.tx_mbps for p in members if p.steady and p.tx_mbps is not None]
        if len(values) < MIN_BIN_SAMPLES:
            continue
        quartiles = statistics.quantiles(values, n=4)
        xs.append(center)
        medians.append(statistics.median(values))
        lows.append(quartiles[0])
        highs.append(quartiles[2])
    if not xs:
        return
    if len(xs) == 1:
        _ = axis.errorbar(xs, medians, yerr=[[medians[0] - lows[0]], [highs[0] - medians[0]]], color=color, marker="o", capsize=5, linewidth=2, label=series.label)
    else:
        _ = axis.fill_between(xs, lows, highs, color=color, alpha=0.18, linewidth=0)
        _ = axis.plot(xs, medians, color=color, linewidth=2, marker="o", markersize=4, label=series.label)
    for x, median in zip(xs, medians, strict=True):
        _ = axis.annotate(f"{median:.0f}", (x, median), textcoords="offset points", xytext=(4, 5), fontsize=8, color=color)


PANELS = ("rssi", "snr", "throughput", "tx_loss")


def draw(axis: Axes, panel: str, band: str, all_series: list[Series], x_max: float) -> None:
    for index, series in enumerate(all_series):
        color = PALETTE[index % len(PALETTE)]
        if panel == "rssi":
            median_line(axis, series, color, lambda p: p.rssi)
        elif panel == "snr":
            median_line(axis, series, color, lambda p: p.snr)
        elif panel == "throughput":
            throughput(axis, series, color)
        else:
            median_line(axis, series, color, lambda p: p.loss)
    if panel == "rssi":
        style(axis, "RSSI vs distance, link up, 50 m medians", "RSSI (dBm)")
    elif panel == "snr":
        style(axis, "SNR vs distance, link up, 50 m medians", "SNR (dB)")
    elif panel == "throughput":
        style(axis, f"Throughput while {band} carried the load, median with p25 to p75 shaded", "Mbps sent by 10.1.0.6")
        _ = axis.set_ylim(bottom=0)
    else:
        style(axis, "Transmit loss vs distance, link up, 50 m medians", "tx loss % (2 s window)")
        _ = axis.set_ylim(-3, 103)
    _ = axis.set_xlim(0, x_max)
    handles, _ = axis.get_legend_handles_labels()
    if handles:
        _ = axis.legend(frameon=False, fontsize=9, loc="best")


def save(figure: Figure, path: Path) -> None:
    _ = FigureCanvasAgg(figure)
    for suffix in FORMATS:
        target = path.with_suffix(f".{suffix}")
        figure.savefig(target)
        print(f"wrote {target}")


def build(link: str, band: str, filename: str) -> None:
    all_series = collect(link)
    if not all_series:
        sys.exit(f"no {band} data")
    furthest = max(p.distance for series in all_series for p in series.points if p.up)
    x_max = (furthest // 100 + 2) * 100

    figure = Figure(figsize=(18.2, 14.6), facecolor=BACKGROUND)
    _ = figure.suptitle(
        f"{band} WiFi link vs distance, 2026-12-08: 20 dBm both ends, every channel and bandwidth tried",
        x=0.01, y=0.985, ha="left", fontsize=16, fontweight="bold",
    )
    _ = figure.text(
        0.01, 0.955,
        "Measured at the moving radio, 10.1.0.6, which was cabled to the logger. The far radio's polls starve under load, so it is left out.\n"
        + "Run 1 is a ~50 m bench, run 2 is drive-outs north to ~540 m and south to ~1400 m. "
        + "Throughput counts only samples with this band carrying the load for at least 2.5 s, and depends on the rate iperf offered.",
        ha="left", va="top", fontsize=10, color="#555555",
    )
    for index, panel in enumerate(PANELS, 1):
        draw(figure.add_subplot(2, 2, index), panel, band, all_series, x_max)
    figure.tight_layout(rect=(0, 0, 1, 0.935))
    save(figure, TESTING / "data" / filename)

    single_dir = TESTING / "data" / Path(filename).stem
    single_dir.mkdir(exist_ok=True)
    for panel in PANELS:
        single = Figure(figsize=(9.0, 5.3), facecolor=BACKGROUND)
        draw(single.add_subplot(1, 1, 1), panel, band, all_series, x_max)
        single.tight_layout()
        save(single, single_dir / f"{panel}.png")


def main() -> None:
    for link, (band, filename) in BANDS.items():
        build(link, band, filename)


if __name__ == "__main__":
    main()
