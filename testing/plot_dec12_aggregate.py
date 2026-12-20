#!/usr/bin/env python3
"""Build one figure of signal, noise, loss and link state vs distance for all three bands from the 2026-12-12 runs."""

# pyright: reportUnknownMemberType=false

from __future__ import annotations

import statistics
from dataclasses import dataclass

from matplotlib.axes import Axes
from matplotlib.figure import Figure

import plot_dec12 as dec12
import plot_los_nlos as pl
import plot_wifi as pw
import range_report as rr

# the near radio is polled at 20 Hz and the far one at 4 Hz, so both are thinned to the same rate
SAMPLE_STEP_S = 0.25
FOCUS_HALF_WIDTH_M = 50.0
MIN_SAMPLES = 3
# start, turnaround and end of the two drives with no test traffic, in seconds from the start of the run
IDLE_RUN = "20261212-111253"
IDLE_DRIVES = ((1141.0, 1321.0, 1509.0), (2795.0, 2969.0, 3126.0))
OUT, BACK = "driving out", "driving back"
SIGNALS = {"rssi_dbm": ("RSSI", "dBm"), "noise_dbm": ("Noise floor", "dBm"), "snr_db": ("SNR", "dB")}
MCS_LINKS = ("halow",)


@dataclass
class Reading:
    distance: float
    up: bool
    carrying: bool
    idle_leg: str | None
    loss: float | None
    values: dict[str, float | None]


def idle_leg(name: str, offset: float) -> str | None:
    if name != IDLE_RUN:
        return None
    for start, turnaround, end in IDLE_DRIVES:
        if start <= offset <= end:
            return OUT if offset <= turnaround else BACK
    return None


def read_link(run: rr.Run, name: str, radio: str, link: str) -> list[Reading]:
    readings: list[Reading] = []
    last_t = float("-inf")
    for sample in run.radios[radio].samples:
        if sample.t - last_t < SAMPLE_STEP_S:
            continue
        last_t = sample.t
        distance = run.distance_m(sample.t)
        if distance is None:
            continue
        rates = sample.rates[link]
        readings.append(Reading(
            distance=distance,
            up=rr.link_up(sample, link),
            carrying=max(rates.tx_mbps or 0.0, rates.rx_mbps or 0.0) > pw.LOAD_MBPS,
            idle_leg=idle_leg(name, sample.t - run.started),
            loss=rates.tx_loss_pct,
            values={key: rr.link_value(sample, link, key) for key in (*SIGNALS, "mcs")},
        ))
    return readings


def medians(points: list[tuple[float, float]]) -> list[tuple[float, float]]:
    by_center: dict[int, list[tuple[float, float]]] = {}
    for point in points:
        by_center.setdefault(round(point[0] / dec12.BIN_M), []).append(point)
    return [
        (statistics.median(x for x, _ in members), statistics.median(y for _, y in members))
        for _, members in sorted(by_center.items()) if len(members) >= MIN_SAMPLES
    ]


def at_focus(points: list[tuple[float, float]]) -> float | None:
    nearby = [y for x, y in points if abs(x - dec12.FOCUS_M) <= FOCUS_HALF_WIDTH_M]
    return statistics.median(nearby) if len(nearby) >= MIN_SAMPLES else None


def draw_line(axis: Axes, points: list[tuple[float, float]], color: str, label: str, dashed: bool) -> None:
    line = medians(points)
    if not line:
        return
    value = at_focus(points)
    quoted = "no data" if value is None else f"{value:.0f}"
    if not dashed:
        _ = axis.scatter([x for x, _ in points], [y for _, y in points], s=3, color=color, alpha=0.2, linewidths=0, rasterized=True)
    _ = axis.plot(*rr.broken_line(line, dec12.MAX_JOIN_M), color=color, linewidth=1.5 if dashed else 2, linestyle="--" if dashed else "-",
                  marker="o", markersize=3, label=f"{label} [{quoted}]")


def finish(axis: Axes, title: str, ylabel: str, x_max: float) -> None:
    pw.style(axis, title, ylabel)
    _ = axis.axvline(dec12.FOCUS_M, color="#333333", linewidth=1.2, linestyle=":")
    _ = axis.set_xlim(0, x_max)
    _ = axis.legend(frameon=False, fontsize=8, loc="best", title=f"[median within {FOCUS_HALF_WIDTH_M:.0f} m of {dec12.FOCUS_M:.0f} m]", title_fontsize=8)


def main() -> None:
    readings: dict[tuple[str, str], list[Reading]] = {}
    for name in sorted({window.run for window in dec12.WINDOWS}):
        run = rr.load_run(dec12.find_run(name))
        for end, radio in (("rover", run.near), ("base", run.far)):
            for link in pl.BANDS:
                readings.setdefault((end, link), []).extend(read_link(run, name, radio, link))
    # under load a link reads "associating" while data still flows, so traffic also counts as up
    active = {key: [each for each in members if each.up or each.carrying] for key, members in readings.items()}
    x_max = max(each.distance for members in active.values() for each in members) + dec12.BIN_M

    figure = Figure(figsize=(18.2, 19.5), facecolor=pw.BACKGROUND)
    _ = figure.suptitle("All bands vs distance, 2026-12-12: signal, noise, loss and link state", x=0.01, y=0.995, ha="left", fontsize=16, fontweight="bold")
    _ = figure.text(
        0.01, 0.98,
        "HaLow mid sub-band 8 MHz at 30 dBm, 2.4 GHz ch 6 20 MHz at 20 dBm, 5 GHz ch 149 80 MHz at 20 dBm. Lines are medians over 100 m bins from both runs, driving and parked, idle and loaded.\n"
        + "Signal panels only use time when the link was up or carrying traffic. Solid is measured at the rover, dashed at the base. Faint dots are single rover readings. The 5 GHz dip at 200 m is from turning around north of the base, not the road south.",
        ha="left", va="top", fontsize=10, color="#555555",
    )
    axes = [figure.add_subplot(3, 2, index) for index in range(1, 7)]
    for axis, (key, (title, unit)) in zip(axes, SIGNALS.items(), strict=False):
        for link, (band, color) in pl.BANDS.items():
            for end in ("rover", "base"):
                points = [(each.distance, value) for each in active[end, link] if (value := each.values[key]) is not None]
                draw_line(axis, points, color, f"{band}, {end}", end == "base")
        finish(axis, f"{title} vs distance", f"{title} ({unit})", x_max)

    for link, (band, color) in pl.BANDS.items():
        loaded = [(each.distance, each.loss) for each in active["rover", link] if each.carrying and each.loss is not None]
        draw_line(axes[3], loaded, color, band, False)
    finish(axes[3], "Rover transmit loss while carrying test traffic", "tx loss % (2 s window)", x_max)

    for link in MCS_LINKS:
        band, color = pl.BANDS[link]
        for end in ("rover", "base"):
            points = [(each.distance, value) for each in active[end, link] if (value := each.values["mcs"]) is not None]
            draw_line(axes[4], points, color, f"{band}, {end}", end == "base")
    finish(axes[4], "Transmit MCS, HaLow only (the WiFi radios do not report it)", "MCS", x_max)

    for link, (band, color) in pl.BANDS.items():
        for leg in (OUT, BACK):
            by_center: dict[int, list[Reading]] = {}
            for each in readings["rover", link]:
                if each.idle_leg == leg:
                    by_center.setdefault(round(each.distance / dec12.BIN_M), []).append(each)
            shares = [(center * dec12.BIN_M, 100 * statistics.mean(each.up for each in members)) for center, members in sorted(by_center.items())]
            if any(share > 0 for _, share in shares):
                _ = axes[5].plot([x for x, _ in shares], [y for _, y in shares], color=color, linewidth=2 if leg == OUT else 1.5,
                                 linestyle="-" if leg == OUT else "--", marker="o", markersize=3, label=f"{band}, {leg}")
    pw.style(axes[5], "Link up on the two drives with no test traffic (2.4 GHz was off)", "% of rover polls with the link up")
    _ = axes[5].axvline(dec12.FOCUS_M, color="#333333", linewidth=1.2, linestyle=":")
    _ = axes[5].set_xlim(0, x_max)
    _ = axes[5].set_ylim(-3, 103)
    _ = axes[5].legend(frameon=False, fontsize=8, loc="center left", bbox_to_anchor=(0.3, 0.25))

    figure.tight_layout(rect=(0, 0, 1, 0.965))
    pw.save(figure, dec12.TESTING / "data" / "dec12_aggregate.svg")


if __name__ == "__main__":
    main()
