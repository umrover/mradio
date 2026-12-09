#!/usr/bin/env python3
"""Plot the 2026-12-03 HaLow runs into data/halow_aggregate*.png and data/halow_4mhz_vs_8mhz*.png."""

# matplotlib types every plotting call with untyped **kwargs, which strict mode flags at each call
# pyright: reportUnknownMemberType=false

from __future__ import annotations

import bisect
import statistics
from collections.abc import Callable
from pathlib import Path

import matplotlib
from matplotlib.axes import Axes
from matplotlib.backends.backend_agg import FigureCanvasAgg
from matplotlib.figure import Figure
from matplotlib.text import Text
from matplotlib.transforms import Bbox

import logger
import range_report as rr

TESTING = Path(__file__).resolve().parent
RUNS = TESTING / "runs"
DATA = TESTING / "data"
BIN_M = 100
LOAD_MBPS = 0.5
SHORT_DROP_S = 15.0
STOP_MIN_S = 30.0
DPI = 130
FORMATS = ("png", "svg")
INK, INK2, GRID, SURFACE = "#0b0b0b", "#52514e", "#e4e3df", "#fcfcfb"
RANGE_1, RANGE_2 = "Range run 1", "Range run 2"
THROUGHPUT_1, THROUGHPUT_2 = "Throughput run 1", "Throughput run 2 (4 MHz)"
SERIES = {
    RANGE_1: ("#2a78d6", "o"),
    RANGE_2: ("#eb6834", "s"),
    THROUGHPUT_1: ("#1baf7a", "^"),
    THROUGHPUT_2: ("#eda100", "D"),
}
STARVED_NOTE = "\n".join((
    "Most of these are not real outages. Under",
    "load the 1 s heartbeat pings queue behind",
    "the test traffic, and 3 missed replies (3 s)",
    'mark the link "associating" for a few',
    "seconds while data keeps flowing and the",
    "radios stay associated.",
))

matplotlib.rcParams.update({
    "font.size": 9, "axes.edgecolor": INK2, "axes.labelcolor": INK2, "xtick.color": INK2, "ytick.color": INK2,
    "axes.titlecolor": INK, "axes.titleweight": "bold", "axes.titlesize": 10, "axes.titlelocation": "left",
    "axes.grid": True, "grid.color": GRID, "grid.linewidth": 0.8, "axes.spines.top": False, "axes.spines.right": False,
    "legend.frameon": False, "legend.fontsize": 8, "figure.facecolor": SURFACE, "axes.facecolor": SURFACE,
})


class StopWindow:
    def __init__(self, start: float, distance: float, received: list[float]) -> None:
        self.start: float = start
        self.distance: float = distance
        self.received: list[float] = sorted(received)

    def percentile(self, fraction: float) -> float:
        return self.received[int(fraction * (len(self.received) - 1))]


def loaded(sample: rr.Sample) -> bool:
    rates = sample.rates["halow"]
    return max(rates.tx_mbps or 0.0, rates.rx_mbps or 0.0) > LOAD_MBPS


def median_of(values: list[float]) -> float:
    return statistics.median(values)


def mean_of(values: list[float]) -> float:
    return statistics.mean(values)


def binned(
    points: list[tuple[float, float]],
    reducer: Callable[[list[float]], float] = median_of,
    size: int = BIN_M,
    minimum: int = 3,
) -> tuple[list[float], list[float]]:
    bins: dict[int, list[float]] = {}
    for distance, value in points:
        bins.setdefault(int(distance // size), []).append(value)
    keys = sorted(key for key, values in bins.items() if len(values) >= minimum)
    return [key * size + size / 2 for key in keys], [reducer(bins[key]) for key in keys]


def up_points(run: rr.Run, who: str, key: str) -> list[tuple[float, float]]:
    points: list[tuple[float, float]] = []
    for sample in run.radios.get(who, rr.Radio()).samples:
        value = rr.link_value(sample, "halow", key)
        distance = run.distance_m(sample.t)
        if rr.link_up(sample, "halow") and value is not None and distance is not None:
            points.append((distance, value))
    return points


def time_slice(run: rr.Run, start: float, end: float) -> rr.Run:
    radios = {
        name: rr.Radio(
            samples=[sample for sample in radio.samples if start <= sample.t < end],
            outages=[outage for outage in radio.outages if start <= outage[0] < end],
            restarts=[restart for restart in radio.restarts if start <= restart[0] < end],
        )
        for name, radio in run.radios.items()
    }
    return rr.Run(max(run.started, start), min(run.ended, end), run.fixes, run.bases, run.marks, radios, run.near)


# a stop is a stretch of load with no gap over 15 s, lasting at least 30 s
def stop_windows(run: rr.Run) -> list[StopWindow]:
    loaded_times = sorted(sample.t for who in ("rover", "base") for sample in run.radios[who].samples if loaded(sample))
    groups: list[list[float]] = []
    for t in loaded_times:
        if groups and t - groups[-1][-1] < SHORT_DROP_S:
            groups[-1].append(t)
        else:
            groups.append([t])
    windows: list[StopWindow] = []
    for times in groups:
        start, end = times[0], times[-1]
        if end - start < STOP_MIN_S:
            continue
        received = [
            rate
            for sample in run.radios["base"].samples
            if start <= sample.t <= end and (rate := sample.rates["halow"].rx_mbps) is not None and rate > LOAD_MBPS
        ]
        distances = [d for t in times if (d := run.distance_m(t)) is not None]
        if received and distances:
            windows.append(StopWindow(start, statistics.median(distances), received))
    return windows


def window_end(run: rr.Run, window: StopWindow) -> float:
    return max(sample.t for sample in run.radios["rover"].samples if window.start <= sample.t <= window.start + 70)


def drop_spans(run: rr.Run) -> list[tuple[float, float, float | None]]:
    spans: list[tuple[float, float, float | None]] = []
    start: float | None = None
    for sample in run.radios["rover"].samples:
        if not rr.link_up(sample, "halow"):
            start = start or sample.t
        elif start is not None:
            spans.append((start, sample.t, run.distance_m(sample.t)))
            start = None
    return spans


# a drop that starts within 10 s of load counts as under load
def short_drop_rates(run: rr.Run, windows: list[StopWindow]) -> tuple[float, float | None]:
    load_times = sorted(sample.t for sample in run.radios["rover"].samples if loaded(sample))
    under_load = idle = 0
    for start, end, _ in drop_spans(run):
        if end - start >= SHORT_DROP_S:
            continue
        index = bisect.bisect_left(load_times, start - 10)
        if index < len(load_times) and load_times[index] <= start + 1:
            under_load += 1
        else:
            idle += 1
    load_minutes = sum(window_end(run, window) - window.start for window in windows) / 60
    idle_minutes = (run.ended - run.started) / 60 - load_minutes
    return idle / idle_minutes, under_load / load_minutes if load_minutes else None


def note_starved_pings(axis: Axes, top: float) -> None:
    _ = axis.text(0.02, top, STARVED_NOTE, transform=axis.transAxes, color=INK, fontsize=8.5, va="top")


def grid(figure: Figure, rows: int, columns: int) -> list[Axes]:
    return [figure.add_subplot(rows, columns, index) for index in range(1, rows * columns + 1)]


def save_panels(figure: Figure, suptitle: Text, panels: dict[str, Axes], folder: Path) -> None:
    folder.mkdir(parents=True, exist_ok=True)
    canvas = FigureCanvasAgg(figure)
    canvas.draw()
    renderer = canvas.get_renderer()
    boxes: dict[str, Bbox] = {}
    for name, axis in panels.items():
        box = axis.get_tightbbox(renderer)
        if box is None:
            raise SystemExit(f"panel {name} has nothing drawn, so it has no extent to save")
        boxes[name] = box.transformed(figure.dpi_scale_trans.inverted()).padded(0.15)
    hidden = [*figure.axes, *figure.texts, suptitle]
    for name, axis in panels.items():
        for artist in hidden:
            artist.set_visible(artist is axis)
        for suffix in FORMATS:
            figure.savefig(folder / f"{name}.{suffix}", dpi=DPI, bbox_inches=boxes[name])
            print(f"wrote {folder / name}.{suffix}")
    for artist in hidden:
        artist.set_visible(True)


def save(figure: Figure, path: Path) -> None:
    _ = FigureCanvasAgg(figure)
    for suffix in FORMATS:
        target = path.with_suffix(f".{suffix}")
        figure.savefig(target, dpi=DPI)
        print(f"wrote {target}")


def plot_aggregate(runs: dict[str, rr.Run], windows: list[StopWindow]) -> None:
    shown = {label: SERIES[label] for label in (RANGE_1, RANGE_2, THROUGHPUT_1)}
    figure = Figure(figsize=(14, 17))
    ax_rssi, ax_snr, ax_mcs, ax_up, ax_loss, ax_tput, ax_flaps, ax_rejoin = grid(figure, 4, 2)

    for label, (color, _) in shown.items():
        run = runs[label]
        for axis, key in ((ax_rssi, "rssi_dbm"), (ax_snr, "snr_db")):
            rover = up_points(run, "rover", key)
            _ = axis.scatter([d for d, _ in rover], [v for _, v in rover], s=4, color=color, alpha=0.12, linewidths=0,
                                 rasterized=True)
            xs, ys = binned(rover)
            _ = axis.plot(xs, ys, color=color, lw=2, label=f"{label}, rover received")
            base = up_points(run, "base", key)
            if base:
                xs, ys = binned(base)
                _ = axis.plot(xs, ys, color=color, lw=1.5, ls="--", label=f"{label}, base received")
        xs, ys = binned(up_points(run, "rover", "mcs"))
        _ = ax_mcs.step(xs, ys, where="mid", color=color, lw=2, label=label)

    for label in (RANGE_1, RANGE_2):
        run, (color, marker) = runs[label], SERIES[label]
        states = [
            (d, 100.0 if rr.link_up(sample, "halow") else 0.0)
            for sample in run.radios["rover"].samples
            if (d := run.distance_m(sample.t)) is not None
        ]
        xs, ys = binned(states, reducer=mean_of)
        _ = ax_up.step(xs, ys, where="mid", color=color, lw=2, label=label)
        loss = [
            (d, rate)
            for sample in run.radios["rover"].samples
            if rr.link_up(sample, "halow")
            and (rate := sample.rates["halow"].tx_loss_pct) is not None
            and (d := run.distance_m(sample.t)) is not None
        ]
        xs, ys = binned(loss, size=250)
        _ = ax_loss.plot(xs, ys, color=color, lw=2, marker=marker, ms=5, label=f"{label}, idle, 250 m medians")

    run, (color, marker) = runs[THROUGHPUT_1], SERIES[THROUGHPUT_1]
    losses: list[tuple[float, float]] = []
    for window in windows:
        rover_loss = [
            rate
            for sample in run.radios["rover"].samples
            if window.start <= sample.t <= window.start + 70
            and loaded(sample)
            and (rate := sample.rates["halow"].tx_loss_pct) is not None
        ]
        if rover_loss:
            losses.append((window.distance, statistics.median(rover_loss)))
    _ = ax_loss.scatter([x for x, _ in losses], [y for _, y in losses], s=60, color=color, marker=marker,
                        edgecolors=SURFACE, linewidths=1.5, zorder=3, label=f"{THROUGHPUT_1}, under load at each stop")
    medians = [statistics.median(window.received) for window in windows]
    _ = ax_tput.errorbar(
        [window.distance for window in windows], medians,
        yerr=[[m - w.percentile(0.1) for m, w in zip(medians, windows, strict=True)],
              [w.percentile(0.9) - m for m, w in zip(medians, windows, strict=True)]],
        color=color, lw=2, marker=marker, ms=8, mec=SURFACE, mew=1.5, capsize=4,
        label=f"{THROUGHPUT_1}, median with p10 to p90",
    )
    for window, median in zip(windows, medians, strict=True):
        _ = ax_tput.annotate(f"{median:.1f}", (window.distance, median), textcoords="offset points", xytext=(8, 6),
                             color=INK, fontsize=8)

    bars: list[tuple[str, float, str]] = []
    for label, (color, _) in shown.items():
        idle_rate, load_rate = short_drop_rates(runs[label], windows if label == THROUGHPUT_1 else [])
        short_name = label.replace("Throughput", "Thru.")
        bars.append((f"{short_name}\nno load", idle_rate, color))
        if load_rate is not None:
            bars.append((f"{short_name}\nunder load", load_rate, color))
    positions = list(range(len(bars)))
    _ = ax_flaps.bar(positions, [bar[1] for bar in bars], color=[bar[2] for bar in bars], width=0.6)
    for position, (_, value, _) in zip(positions, bars, strict=True):
        _ = ax_flaps.annotate(f"{value:.1f}", (position, value), textcoords="offset points", xytext=(0, 3),
                              ha="center", color=INK, fontsize=9)
    _ = ax_flaps.set_xticks(positions, [bar[0] for bar in bars], fontsize=8)
    _ = ax_flaps.set_ylabel("drops under 15 s per minute")
    _ = ax_flaps.set_title('Short HaLow drops ("associating" blips), load vs no load')
    ax_flaps.grid(axis="x", visible=False)
    note_starved_pings(ax_flaps, 0.85)

    for label, (color, marker) in shown.items():
        points = [
            (d, end - start) for start, end, d in drop_spans(runs[label]) if end - start >= SHORT_DROP_S and d is not None
        ]
        _ = ax_rejoin.scatter([p[0] for p in points], [p[1] for p in points], s=70, color=color, marker=marker,
                              edgecolors=SURFACE, linewidths=1.5, zorder=3, label=label)
        for distance, seconds in points:
            _ = ax_rejoin.annotate(f"{seconds:.0f} s", (distance, seconds), textcoords="offset points", xytext=(7, 4),
                                   color=INK2, fontsize=8)
    ax_rejoin.set_yscale("log")
    _ = ax_rejoin.set_yticks([15, 30, 60, 120, 240, 480], ["15", "30", "60", "120", "240", "480"])
    ax_rejoin.minorticks_off()
    _ = ax_rejoin.annotate("base AP hung after the first load test,\nback only after a power cycle", (33, 463),
                           textcoords="offset points", xytext=(60, -12), color=INK2, fontsize=8)
    _ = ax_rejoin.set_xlabel("distance when HaLow came back up (m)")
    _ = ax_rejoin.set_ylabel("seconds down (log)")
    _ = ax_rejoin.set_title("HaLow outages of 15 s or more: how long until back up")
    _ = ax_rejoin.set_xlim(0, 2700)
    _ = ax_rejoin.legend(loc="best")

    for axis, ylabel, title in (
        (ax_rssi, "RSSI (dBm)", "RSSI vs distance, link up, 100 m medians"),
        (ax_snr, "SNR (dB)", "SNR vs distance, link up, 100 m medians"),
        (ax_mcs, "MCS", "Rover transmit MCS vs distance, 100 m medians"),
        (ax_up, "% of rover polls with HaLow up", "HaLow up vs distance, range runs, no load"),
        (ax_loss, "tx loss %", "Rover HaLow tx loss vs distance"),
        (ax_tput, "Mbps received at base", "Throughput rover to base at each stop"),
    ):
        _ = axis.set_ylabel(ylabel)
        _ = axis.set_xlabel("distance from base (m)")
        _ = axis.set_title(title)
        _ = axis.legend(loc="best")
        _ = axis.set_xlim(0, 2700)
    _ = ax_mcs.set_yticks(range(8))
    _ = ax_up.set_ylim(-5, 105)
    _ = ax_tput.set_ylim(0, None)
    _ = ax_up.text(150, 55, "Both drops near 2.4 km came from losing\nline of sight to the base, not from range.",
                   color=INK, fontsize=9)
    for distance, y, text in ((2367, 30, "range run 1 lost 2367 m"), (2456, 12, "range run 2 lost 2456 m")):
        _ = ax_up.axvline(distance, color=INK2, lw=0.8, ls=":")
        _ = ax_up.annotate(text, (distance, y), xytext=(1450, y), va="center", color=INK2, fontsize=8,
                           arrowprops={"arrowstyle": "->", "color": INK2, "lw": 0.8})

    suptitle = figure.suptitle("HaLow 900 MHz link at 8 MHz, 2026-12-03: low sub-band, 30 dBm both ends",
                               x=0.01, ha="left", fontsize=13, fontweight="bold", color=INK)
    _ = figure.text(
        0.01, 0.950,
        "Base = AP, rover = STA. HaLow dropped near 2.4 km on both range runs because line of sight to the base was lost.\n"
        + "Distances are from each run's own base point, which sat up to 87 m apart between runs. "
        + "4 MHz is in halow_4mhz_vs_8mhz.png.",
        color=INK2, fontsize=9,
    )
    figure.tight_layout(rect=(0, 0, 1, 0.955))
    save(figure, DATA / "halow_aggregate.png")
    save_panels(figure, suptitle, {
        "rssi": ax_rssi, "snr": ax_snr, "mcs": ax_mcs, "link_up": ax_up, "tx_loss": ax_loss,
        "throughput": ax_tput, "short_drops": ax_flaps, "outages": ax_rejoin,
    }, DATA / "halow_aggregate")


def plot_bandwidths(runs: dict[str, rr.Run], windows: dict[str, list[StopWindow]]) -> None:
    compared = {"8 MHz, throughput run 1": THROUGHPUT_1, "4 MHz, throughput run 2": THROUGHPUT_2}
    stats: dict[str, list[dict[str, float]]] = {}
    for name, label in compared.items():
        run = runs[label]
        rows: list[dict[str, float]] = []
        for window in windows[label]:
            rover = [
                sample for sample in run.radios["rover"].samples
                if window.start <= sample.t <= window.start + 70 and rr.link_up(sample, "halow")
            ]
            rows.append({
                "distance": window.distance,
                "mbps": statistics.median(window.received),
                "p10": window.percentile(0.1),
                "p90": window.percentile(0.9),
                "rssi": statistics.median(v for s in rover if (v := rr.link_value(s, "halow", "rssi_dbm")) is not None),
                "snr": statistics.median(v for s in rover if (v := rr.link_value(s, "halow", "snr_db")) is not None),
                "mcs": statistics.median(
                    v for s in rover if loaded(s) and (v := rr.link_value(s, "halow", "mcs")) is not None
                ),
                "loss": statistics.median(
                    v for s in rover if loaded(s) and (v := s.rates["halow"].tx_loss_pct) is not None
                ),
            })
        stats[name] = rows
    eight, four = (stats[name] for name in compared)
    if [round(row["distance"], -2) for row in eight] != [round(row["distance"], -2) for row in four]:
        raise SystemExit("the two throughput runs stopped at different places, so the bars cannot pair up")

    figure = Figure(figsize=(14, 13))
    ax_tput, ax_mcs, ax_snr, ax_rssi, ax_loss, ax_flaps = grid(figure, 3, 2)
    stops_m = [round(row["distance"]) for row in eight]
    positions = list(range(len(stops_m)))
    width = 0.38
    for index, (name, label) in enumerate(compared.items()):
        color = SERIES[label][0]
        rows = stats[name]
        xs = [p + (index - 0.5) * (width + 0.02) for p in positions]
        for axis, key, spec in ((ax_tput, "mbps", "{:.1f}"), (ax_mcs, "mcs", "{:.0f}"), (ax_snr, "snr", "{:.0f}"),
                                (ax_rssi, "rssi", "{:.0f}"), (ax_loss, "loss", "{:.0f}")):
            values = [row[key] for row in rows]
            if key == "rssi":
                _ = axis.bar(xs, [v + 100 for v in values], bottom=-100, width=width, color=color, label=name)
            else:
                _ = axis.bar(xs, values, width=width, color=color, label=name)
            if key == "mbps":
                _ = axis.errorbar(xs, values, yerr=[[r["mbps"] - r["p10"] for r in rows], [r["p90"] - r["mbps"] for r in rows]],
                                  fmt="none", ecolor=INK2, lw=1, capsize=3)
            for x, value in zip(xs, values, strict=True):
                _ = axis.annotate(spec.format(value), (x, value), textcoords="offset points",
                                  xytext=(9, 3) if key == "mbps" else (0, 3), ha="left" if key == "mbps" else "center",
                                  color=INK, fontsize=8)
    for index, (name, label) in enumerate(compared.items()):
        idle_rate, load_rate = short_drop_rates(runs[label], windows[label])
        values = [idle_rate, load_rate or 0.0]
        xs = [p + (index - 0.5) * (width + 0.02) for p in (0, 1)]
        _ = ax_flaps.bar(xs, values, width=width, color=SERIES[label][0], label=name)
        for x, value in zip(xs, values, strict=True):
            _ = ax_flaps.annotate(f"{value:.1f}", (x, value), textcoords="offset points", xytext=(0, 3), ha="center",
                                  color=INK, fontsize=8)
    _ = ax_flaps.set_xticks([0, 1], ["no load", "under load"])
    note_starved_pings(ax_flaps, 0.78)
    for axis, ylabel, title in (
        (ax_tput, "Mbps received at base", "Throughput rover to base, median with p10 to p90"),
        (ax_mcs, "MCS", "Rover transmit MCS under load"),
        (ax_snr, "SNR (dB)", "SNR at the rover, link up"),
        (ax_rssi, "RSSI (dBm)", "RSSI at the rover, link up"),
        (ax_loss, "tx loss %", "Rover HaLow tx loss under load"),
        (ax_flaps, "drops under 15 s per minute", 'Short HaLow drops ("associating" blips)'),
    ):
        _ = axis.set_ylabel(ylabel)
        _ = axis.set_title(title)
        _ = axis.legend(loc="best")
        axis.grid(axis="x", visible=False)
        if axis is not ax_flaps:
            _ = axis.set_xticks(positions, [f"{m} m" for m in stops_m])
            _ = axis.set_xlabel("stop, distance from base")
    _ = ax_mcs.set_ylim(0, 7.8)
    _ = ax_rssi.set_ylim(-100, -20)
    suptitle = figure.suptitle("HaLow 4 MHz vs 8 MHz at the same five stops, 2026-12-03: low sub-band, 30 dBm both ends",
                               x=0.01, ha="left", fontsize=13, fontweight="bold", color=INK)
    _ = figure.text(
        0.01, 0.955,
        "Both runs are one log split at 28.7 min, where the bandwidth changed. "
        + "Each stop is about 60 s of load from rover to base.",
        color=INK2, fontsize=9,
    )
    figure.tight_layout(rect=(0, 0, 1, 0.945))
    save(figure, DATA / "halow_4mhz_vs_8mhz.png")
    save_panels(figure, suptitle, {
        "throughput": ax_tput, "mcs": ax_mcs, "snr": ax_snr, "rssi": ax_rssi, "tx_loss": ax_loss, "short_drops": ax_flaps,
    }, DATA / "halow_4mhz_vs_8mhz")


def main() -> None:
    stops = rr.load_run(RUNS / "20261203-154444.jsonl.xz")
    # the HaLow bandwidth went from 8 to 4 MHz between the two sets of stops, so the log splits there
    split = next(
        (s.t for s in stops.radios["rover"].samples if logger.lookup(s.status, "links", "halow", "bw_mhz") == 4), None
    )
    if split is None:
        raise SystemExit("20261203-154444 never switched to 4 MHz, so the throughput runs cannot be split")
    runs = {
        RANGE_1: rr.load_run(RUNS / "20261203-144015.jsonl.xz"),
        RANGE_2: rr.load_run(RUNS / "20261203-145415.jsonl.xz"),
        THROUGHPUT_1: time_slice(stops, stops.started, split),
        THROUGHPUT_2: time_slice(stops, split, stops.ended + 1),
    }
    windows = {label: stop_windows(runs[label]) for label in (THROUGHPUT_1, THROUGHPUT_2)}
    plot_aggregate(runs, windows[THROUGHPUT_1])
    plot_bandwidths(runs, windows)


if __name__ == "__main__":
    main()
