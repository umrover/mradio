#!/usr/bin/env python3
"""Plot the best throughput per band (900 MHz, 2.4 GHz, 5 GHz) vs distance, one graph for LOS and one for NLOS."""

# pyright: reportUnknownMemberType=false

from __future__ import annotations

import math
import statistics
from dataclasses import dataclass
from pathlib import Path

from matplotlib.axes import Axes
from matplotlib.backends.backend_agg import FigureCanvasAgg
from matplotlib.figure import Figure

import logger
import plot_wifi as pw
import range_report as rr

TESTING = Path(__file__).resolve().parent
DATA = TESTING / "data"
LOS, NLOS = "LOS", "NLOS"
# inside this radius the radios see each other regardless of which leg the rover is on
NEAR_BASE_M = 30.0
TITLE_SIZE = 15
LOG_TICKS = (0.5, 1, 2, 5, 10, 20, 50, 100, 200)
DISTANCE_LOG_TICKS = (20, 50, 100, 200, 500, 1000, 2000)
# the nearest 50 m bin is centred at 25 m, so a log distance axis starts just below it
DISTANCE_LOG_MIN_M = 20.0
# file suffix and title suffix for each axis scaling
SCALES = {"linear": ("", ""), "log": ("_log", " (log scale)"), "loglog": ("_loglog", " (log-log scale)")}
BANDS = {
    "halow": ("900 MHz HaLow", "#e8693a"),
    "wifi_2_4": ("2.4 GHz WiFi", "#2f7fd8"),
    "wifi_5": ("5 GHz WiFi", "#1fae7a"),
}


@dataclass
class RunSource:
    name: str
    path: Path
    # the radio cabled to the logger, which answers every poll and sent the test traffic
    near: str
    # Dec 8 drive-outs went north (line of sight) and south (obstructed); Dec 3 had line of sight until the drop at 2.4 km
    split_by_bearing: bool


SOURCES = [
    RunSource("Dec 3", TESTING / "runs/20261203-144015.jsonl.xz", "rover", False),
    RunSource("Dec 3", TESTING / "runs/20261203-145204.jsonl.xz", "rover", False),
    RunSource("Dec 3", TESTING / "runs/20261203-145415.jsonl.xz", "rover", False),
    RunSource("Dec 3", TESTING / "runs/20261203-154444.jsonl.xz", "rover", False),
    RunSource("Dec 8", TESTING / "runs/20261208-174007.jsonl.xz", "base", True),
]


@dataclass
class Choice:
    series: pw.Series
    reach_m: float
    mean_mbps: float


def base_at(run: rr.Run, t: float) -> tuple[float, float] | None:
    if not run.bases:
        return None
    earlier = [base for base in run.bases if base[0] <= t]
    return (earlier[-1] if earlier else run.bases[0])[1]


def condition(run: rr.Run, source: RunSource, t: float, distance: float) -> str | None:
    if not source.split_by_bearing or distance < NEAR_BASE_M:
        return LOS
    base, position = base_at(run, t), run.position(t)
    if base is None or position is None:
        return None
    north = position[0] - base[0]
    east = (position[1] - base[1]) * math.cos(math.radians(base[0]))
    bearing = math.degrees(math.atan2(east, north)) % 360
    return NLOS if 90 <= bearing <= 270 else LOS


def config_label(source: RunSource, sample: rr.Sample, link: str) -> str:
    bandwidth = logger.lookup(sample.status, "links", link, "bw_mhz")
    if link == "halow":
        sub_band = logger.lookup(sample.status, "links", link, "sub_band")
        return f"{source.name}, {sub_band} sub-band, {bandwidth} MHz"
    channel = logger.lookup(sample.status, "links", link, "channel")
    return f"{source.name}, ch {channel}, {bandwidth} MHz"


def collect() -> dict[tuple[str, str], list[pw.Series]]:
    grouped: dict[tuple[str, str], dict[str, pw.Series]] = {}
    for source in SOURCES:
        run = rr.load_run(source.path)
        for sample in run.radios.get(source.near, rr.Radio()).samples:
            distance = run.distance_m(sample.t)
            if distance is None:
                continue
            view = condition(run, source, sample.t, distance)
            if view is None:
                continue
            for link in BANDS:
                if not pw.active(sample, link):
                    continue
                label = f"{config_label(source, sample, link)}, {source.path.stem}"
                series = grouped.setdefault((view, link), {}).setdefault(label, pw.Series(label))
                # under load HaLow flips to "associating" on starved heartbeats while data keeps flowing, so traffic is the proof
                rate = sample.rates[link].tx_mbps
                series.points.append(pw.Point(
                    t=sample.t, distance=distance, up=rr.link_up(sample, link), carrying=(rate or 0.0) > pw.LOAD_MBPS,
                    steady=False, rssi=None, snr=None, tx_mbps=rate, loss=None,
                ))
    result: dict[tuple[str, str], list[pw.Series]] = {}
    for key, by_label in grouped.items():
        for series in by_label.values():
            pw.mark_steady(series.points)
        result[key] = list(by_label.values())
    return result


def binned_throughput(series: pw.Series) -> list[tuple[float, float, float, float]]:
    rows: list[tuple[float, float, float, float]] = []
    for center, members in pw.bins(series.points).items():
        values = [p.tx_mbps for p in members if p.steady and p.tx_mbps is not None]
        if len(values) < pw.MIN_BIN_SAMPLES:
            continue
        quartiles = statistics.quantiles(values, n=4)
        rows.append((center, statistics.median(values), quartiles[0], quartiles[2]))
    return rows


# best means the furthest distance with steady throughput, then the higher mean throughput across its bins
def best(candidates: list[pw.Series]) -> Choice | None:
    choices: list[Choice] = []
    for series in candidates:
        rows = binned_throughput(series)
        if not rows:
            continue
        kept_bins = {row[0] for row in rows}
        reach = max(
            p.distance for center, members in pw.bins(series.points).items() if center in kept_bins for p in members if p.steady
        )
        choices.append(Choice(series, reach, statistics.mean(row[1] for row in rows)))
    if not choices:
        return None
    return max(choices, key=lambda choice: (choice.reach_m, choice.mean_mbps))


def config_name(label: str) -> str:
    return label.rsplit(", ", 1)[0]


def draw(axis: Axes, view: str, picks: dict[str, Choice | None], x_max: float, y_range: tuple[float, float], scale: str) -> None:
    missing: list[str] = []
    for link, (band, color) in BANDS.items():
        choice = picks[link]
        if choice is None:
            missing.append(band)
            continue
        rows = binned_throughput(choice.series)
        xs = [row[0] for row in rows]
        medians = [row[1] for row in rows]
        label = f"{band}: {config_name(choice.series.label)}, reach {choice.reach_m:.0f} m"
        if len(rows) == 1:
            _ = axis.errorbar(xs, medians, yerr=[[rows[0][1] - rows[0][2]], [rows[0][3] - rows[0][1]]],
                              color=color, marker="o", capsize=5, linewidth=2, label=label)
        else:
            _ = axis.fill_between(xs, [row[2] for row in rows], [row[3] for row in rows], color=color, alpha=0.18, linewidth=0)
            _ = axis.plot(xs, medians, color=color, linewidth=2, marker="o", markersize=4, label=label)
        for x, median in zip(xs, medians, strict=True):
            text = f"{median:.0f}" if median >= 10 else f"{median:.1f}"
            _ = axis.annotate(text, (x, median), textcoords="offset points", xytext=(4, 5), fontsize=8, color=color)
    title = f"{view}: best throughput per band vs distance"
    pw.style(axis, title + SCALES[scale][1], "Mbps sent by the radio cabled to the logger")
    _ = axis.set_title(axis.get_title(loc="left"), loc="left", fontweight="bold", fontsize=TITLE_SIZE)
    if scale == "loglog":
        axis.set_xscale("log")
        distance_ticks = [tick for tick in DISTANCE_LOG_TICKS if DISTANCE_LOG_MIN_M <= tick <= x_max]
        _ = axis.set_xticks(distance_ticks, [f"{tick:g}" for tick in distance_ticks])
        _ = axis.set_xlim(DISTANCE_LOG_MIN_M, x_max)
    else:
        _ = axis.set_xlim(0, x_max)
    if scale in ("log", "loglog"):
        axis.set_yscale("log")
        ticks = [tick for tick in LOG_TICKS if y_range[0] <= tick <= y_range[1]]
        _ = axis.set_yticks(ticks, [f"{tick:g}" for tick in ticks])
        axis.minorticks_off()
        _ = axis.set_ylim(*y_range)
    else:
        _ = axis.set_ylim(0, y_range[1])
    if missing:
        note = " and ".join(missing) + " never carried the test traffic here, so there is no throughput to plot"
        _ = axis.text(0.99, 0.62, note, transform=axis.transAxes, ha="right", fontsize=9, color="#555555")
    _ = axis.legend(frameon=False, fontsize=9, loc="upper right")


def main() -> None:
    collected = collect()
    picks = {view: {link: best(collected.get((view, link), [])) for link in BANDS} for view in (LOS, NLOS)}
    reach = [choice.reach_m for by_link in picks.values() for choice in by_link.values() if choice is not None]
    rows = [row for by_link in picks.values() for choice in by_link.values() if choice is not None
            for row in binned_throughput(choice.series)]
    if not reach:
        raise SystemExit("no band carried steady test traffic in any run")
    x_max = (max(reach) // 100 + 2) * 100
    y_range = (min(row[2] for row in rows) * 0.8, max(row[3] for row in rows) * 1.25)
    for view in (LOS, NLOS):
        for link, choice in picks[view].items():
            print(f"{view:4} {link:8} " + ("none" if choice is None else f"{choice.series.label}, reach {choice.reach_m:.0f} m, mean {choice.mean_mbps:.1f} Mbps"))
    for view, scale in ((view, scale) for view in (LOS, NLOS) for scale in SCALES):
        figure = Figure(figsize=(11, 6.2), facecolor=pw.BACKGROUND)
        draw(figure.add_subplot(1, 1, 1), view, picks[view], x_max, y_range, scale)
        _ = figure.text(
            0.01, 0.01,
            "Lines are medians, shading is p25 to p75. Best = the configuration with steady throughput furthest out, ties broken by mean throughput.\n"
            + f"LOS = Dec 3 runs and Dec 8 north legs, NLOS = Dec 8 south legs. Within {NEAR_BASE_M:.0f} m of the base counts as LOS. A sample counts once the band has carried the load "
            + "for 2.5 s.\nSent and received at the far end agree within ~1 Mbps on Dec 3.",
            fontsize=8, color="#555555",
        )
        figure.tight_layout(rect=(0, 0.07, 1, 1))
        path = DATA / f"best_throughput_{view.lower()}{SCALES[scale][0]}.svg"
        _ = FigureCanvasAgg(figure)
        figure.savefig(path)
        print(f"wrote {path}")


if __name__ == "__main__":
    main()
