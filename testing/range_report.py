#!/usr/bin/env python3
"""Turn a logger run into plots against time and distance, a GeoJSON track and a summary."""

# matplotlib types every plotting call with untyped **kwargs, which strict mode flags at each call
# pyright: reportUnknownMemberType=false

from __future__ import annotations

import argparse
import bisect
import collections
import json
import lzma
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import cast

from matplotlib.axes import Axes
from matplotlib.backends.backend_agg import FigureCanvasAgg
from matplotlib.figure import Figure

import logger

# GPS reports at a few Hz, so a sample further than this from any fix has no trustworthy position
FIX_MATCH_S = 1.5
TRACK_STEP_S = 1.0
# a longer silence than this is an outage or a missing fix, so the line breaks instead of bridging it
GAP_S = 2.0
COLORS = {"wifi": "#2e9e44", "halow": "#e0a100", "down": "#d62728", "starved": "#7f7f7f"}
LINK_COLORS = {"halow": COLORS["halow"], "wifi_2_4": "#1f77b4", "wifi_5": COLORS["wifi"]}


@dataclass
class Sample:
    t: float
    status: object
    rates: dict[str, logger.LinkRates]


@dataclass
class Radio:
    samples: list[Sample] = field(default_factory=lambda: list[Sample]())
    # (start, end) of each run of failed polls, from the last answer before it
    outages: list[tuple[float, float]] = field(default_factory=lambda: list[tuple[float, float]]())
    # (time, reset_reason) of each answer whose uptime went backwards
    restarts: list[tuple[float, str]] = field(default_factory=lambda: list[tuple[float, str]]())


@dataclass
class Run:
    started: float
    ended: float
    fixes: list[logger.Fix]
    # a base with no position marks where the base location stopped being known
    bases: list[tuple[float, tuple[float, float] | None]]
    marks: list[tuple[float, str]]
    radios: dict[str, Radio]
    # the radio cabled to the logger, which answers every poll whatever the links do
    near: str

    @property
    def far(self) -> str:
        return logger.far_radio(self.near)

    def position(self, t: float) -> tuple[float, float] | None:
        times = [fix.t for fix in self.fixes]
        index = bisect.bisect_left(times, t)
        nearby = [fix for fix in self.fixes[max(index - 1, 0) : index + 1] if abs(fix.t - t) <= FIX_MATCH_S]
        if not nearby:
            return None
        fix = min(nearby, key=lambda item: abs(item.t - t))
        if fix.lat is None or fix.lon is None:
            return None
        return fix.lat, fix.lon

    # a base set partway through a run still measures what came before it
    def distance_m(self, t: float) -> float | None:
        position = self.position(t)
        if position is None or not self.bases:
            return None
        earlier = [base for base in self.bases if base[0] <= t]
        _, base = earlier[-1] if earlier else self.bases[0]
        if base is None:
            return None
        return logger.haversine_m(base[0], base[1], position[0], position[1])


# finished runs are kept xz-compressed so they fit in git, while the logger still writes plain .jsonl
def read_run_text(path: Path) -> str:
    if path.suffix == ".xz":
        with lzma.open(path, "rt", encoding="utf-8") as compressed:
            return compressed.read()
    return path.read_text(encoding="utf-8")


def run_name(path: Path) -> str:
    return path.name.removesuffix(".xz").removesuffix(".jsonl")


def load_run(path: Path) -> Run:
    records: list[dict[str, object]] = []
    for number, line in enumerate(read_run_text(path).splitlines(), 1):
        try:
            record = cast(object, json.loads(line))
        except json.JSONDecodeError:
            print(f"warning: skipping line {number}, not JSON, likely cut off by a crash", file=sys.stderr)
            continue
        if isinstance(record, dict):
            records.append(cast(dict[str, object], record))
    if not records:
        sys.exit(f"{path} has no records")

    fixes: list[logger.Fix] = []
    bases: list[tuple[float, tuple[float, float] | None]] = []
    marks: list[tuple[float, str]] = []
    radios: dict[str, Radio] = collections.defaultdict(Radio)
    histories: dict[str, collections.deque[tuple[float, object]]] = collections.defaultdict(
        lambda: collections.deque[tuple[float, object]]()
    )
    last_ok: dict[str, float] = {}
    written: dict[str, dict[str, object]] = {}
    down_since: dict[str, float] = {}
    times = [t for record in records if (t := logger.number(record.get("t"))) is not None]
    near: str | None = None
    for record in records:
        t = logger.number(record.get("t"))
        source = record.get("src")
        if t is None or not isinstance(source, str):
            continue
        line = record.get("line")
        if source == "meta" and record.get("near") in logger.ROLES:
            near = cast(str, record["near"])
        elif source == "gps" and isinstance(line, str):
            fix = logger.parse_gga(t, line)
            if fix is not None:
                fixes.append(fix)
        elif source == "base":
            lat, lon = logger.number(record.get("lat")), logger.number(record.get("lon"))
            bases.append((t, None if lat is None or lon is None else (lat, lon)))
        elif source == "mark":
            note = record.get("note")
            marks.append((t, note if isinstance(note, str) else ""))
        elif source.startswith("status:"):
            name = source.removeprefix("status:")
            radio = radios[name]
            status = logger.record_status(record, name, written)
            if status is not None:
                if name in down_since and name in last_ok:
                    radio.outages.append((down_since.pop(name), t))
                _ = down_since.pop(name, None)
                last_ok[name] = t
                if radio.samples and logger.restarted(radio.samples[-1].status, status):
                    reason = logger.lookup(status, "local", "system", "reset_reason")
                    radio.restarts.append((t, reason if isinstance(reason, str) else "unknown"))
                history = histories[name]
                logger.push_history(history, t, status)
                rates = {link: logger.link_rates(history, link) for link in logger.LINKS}
                radio.samples.append(Sample(t, status, rates))
            elif "error" in record and name not in down_since:
                down_since[name] = last_ok.get(name, t)
    ended = max(times)
    for name, since in down_since.items():
        if name in last_ok:
            radios[name].outages.append((since, ended))
    fixes.sort(key=lambda fix: fix.t)
    bases.sort(key=lambda base: base[0])
    if near is None:
        # runs from before --near existed, where the cabled radio is the one that answered more polls
        near = max(logger.ROLES, key=lambda role: len(radios[role].samples) if role in radios else -1)
    return Run(started=min(times), ended=ended, fixes=fixes, bases=bases, marks=marks, radios=dict(radios), near=near)


def stacked_axes(figure: Figure, count: int) -> list[Axes]:
    first = figure.add_subplot(count, 1, 1)
    return [first, *(figure.add_subplot(count, 1, index, sharex=first) for index in range(2, count + 1))]


def save(figure: Figure, path: Path) -> None:
    figure.tight_layout()
    FigureCanvasAgg(figure).print_png(str(path))


def broken_line(points: list[tuple[float, float]], gap: float) -> tuple[list[float], list[float]]:
    xs: list[float] = []
    ys: list[float] = []
    for x, y in points:
        if xs and x - xs[-1] > gap:
            xs.append(float("nan"))
            ys.append(float("nan"))
        xs.append(x)
        ys.append(y)
    return xs, ys


def link_value(sample: Sample, link: str, key: str) -> float | None:
    return logger.number(logger.lookup(sample.status, "local", "links", link, key))


def link_up(sample: Sample, link: str) -> bool:
    return logger.lookup(sample.status, "links", link, "state") == "up"


# the near radio answers over its own cable, so a span where it reports no link up is a real outage, while a
# far radio that stops answering with a link up only lost its polls in the tunnel
def link_down_spans(run: Run) -> list[tuple[float, float]]:
    spans: list[tuple[float, float]] = []
    start: float | None = None
    for sample in run.radios.get(run.near, Radio()).samples:
        if not logger.any_link_up(sample.status):
            if start is None:
                start = sample.t
        elif start is not None:
            spans.append((start, sample.t))
            start = None
    if start is not None:
        spans.append((start, run.ended))
    return spans


# each direction maps to its sending radio, the other radio's rx counter is what arrived
SENDERS = {"to_base": "rover", "to_rover": "base"}


def throughput(sample: Sample, name: str, link: str, sender: str) -> float | None:
    rates = sample.rates[link]
    return rates.tx_mbps if name == sender else rates.rx_mbps


def throughput_label(name: str, link: str, sender: str) -> str:
    return f"{link} {name} {'sent' if name == sender else 'received'}"


def plot_time(run: Run, out: Path) -> None:
    def to_minutes(t: float) -> float:
        return (t - run.started) / 60

    panels = [
        ("distance (m)", None),
        ("RSSI (dBm)", "rssi_dbm"),
        ("SNR (dB)", "snr_db"),
        ("MCS", "mcs"),
        ("Mbps rover to base", "to_base"),
        ("Mbps base to rover", "to_rover"),
        ("tx loss %", "loss"),
    ]
    figure = Figure(figsize=(14, 2.2 * len(panels)))
    axes = stacked_axes(figure, len(panels))
    for axis, (label, key) in zip(axes, panels, strict=True):
        _ = axis.set_ylabel(label)
        axis.grid(alpha=0.3)
        if key is None:
            located = [(fix.t, run.distance_m(fix.t)) for fix in run.fixes]
            points = [(to_minutes(t), d) for t, d in located if d is not None]
            if points:
                _ = axis.plot(*broken_line(points, GAP_S / 60), color="black", linewidth=1)
        else:
            for name, radio in run.radios.items():
                for link in logger.LINKS:
                    # a radio keeps reporting its last signal after a link drops, so only rates show while down
                    if key in SENDERS:
                        values = [throughput(s, name, link, SENDERS[key]) for s in radio.samples]
                    elif key == "loss":
                        values = [s.rates[link].tx_loss_pct if link_up(s, link) else None for s in radio.samples]
                    else:
                        values = [link_value(s, link, key) if link_up(s, link) else None for s in radio.samples]
                    points = [(to_minutes(s.t), v) for s, v in zip(radio.samples, values, strict=True) if v is not None]
                    if points:
                        label = throughput_label(name, link, SENDERS[key]) if key in SENDERS else f"{link} {name}"
                        _ = axis.plot(*broken_line(points, GAP_S / 60), linewidth=1, color=LINK_COLORS[link],
                                      linestyle="-" if name == "rover" else "--", label=label)
        for start, end in run.radios.get(run.far, Radio()).outages:
            _ = axis.axvspan(to_minutes(start), to_minutes(end), color=COLORS["starved"], alpha=0.15, linewidth=0)
        for start, end in link_down_spans(run):
            _ = axis.axvspan(to_minutes(start), to_minutes(end), color=COLORS["down"], alpha=0.25, linewidth=0)
        for t, _note in run.marks:
            _ = axis.axvline(to_minutes(t), color="gray", linestyle=":", linewidth=1)
        for radio in run.radios.values():
            for t, _reason in radio.restarts:
                _ = axis.axvline(to_minutes(t), color="black", linestyle="--", linewidth=1)
    for t, note in run.marks:
        _ = axes[0].annotate(note, (to_minutes(t), 1), xycoords=("data", "axes fraction"), fontsize=8, rotation=90, va="top")
    _ = axes[1].legend(loc="upper right", fontsize=8, ncols=4)
    _ = axes[4].legend(loc="upper right", fontsize=8, ncols=4)
    _ = axes[5].legend(loc="upper right", fontsize=8, ncols=4)
    _ = axes[-1].set_xlabel(f"minutes, red = no link up, gray = {run.far} polls unanswered, dashed = a radio restarted")
    save(figure, out / "time.png")


def plot_distance(run: Run, out: Path) -> None:
    figure = Figure(figsize=(12, 9))
    axes = stacked_axes(figure, 4)
    for name, radio in run.radios.items():
        for link in logger.LINKS:
            rows = [(run.distance_m(s.t), s) for s in radio.samples if link_up(s, link)]
            rows = [(d, s) for d, s in rows if d is not None]
            marker = "o" if name == "rover" else "x"
            rssi = [(d, v) for d, s in rows if (v := link_value(s, link, "rssi_dbm")) is not None]
            to_base = [(d, v) for d, s in rows if (v := throughput(s, name, link, "rover")) is not None]
            to_rover = [(d, v) for d, s in rows if (v := throughput(s, name, link, "base")) is not None]
            mcs = [(d, v) for d, s in rows if (v := link_value(s, link, "mcs")) is not None]
            for axis, points, sender in zip(axes, (rssi, to_base, to_rover, mcs), (None, "rover", "base", None), strict=True):
                if points:
                    label = f"{link} {name}" if sender is None else throughput_label(name, link, sender)
                    _ = axis.scatter([p[0] for p in points], [p[1] for p in points], s=4, marker=marker, color=LINK_COLORS[link],
                                      label=label)
    labels = ("RSSI (dBm), link up", "Mbps rover to base, link up", "Mbps base to rover, link up", "MCS, link up")
    for axis, label in zip(axes, labels, strict=True):
        _ = axis.set_ylabel(label)
        axis.grid(alpha=0.3)
    _ = axes[0].legend(fontsize=8, ncols=4)
    _ = axes[1].legend(fontsize=8, ncols=4)
    _ = axes[2].legend(fontsize=8, ncols=4)
    _ = axes[-1].set_xlabel("distance from base (m)")
    save(figure, out / "distance.png")


def base_reachable(run: Run, t: float) -> bool:
    return not any(start <= t <= end for start, end in run.radios.get(run.far, Radio()).outages)


def write_track(run: Run, out: Path) -> None:
    near = run.radios.get(run.near, Radio()).samples
    near_times = [s.t for s in near]
    features: list[object] = []
    last_t = float("-inf")
    for fix in run.fixes:
        if fix.lat is None or fix.lon is None or fix.t - last_t < TRACK_STEP_S:
            continue
        last_t = fix.t
        index = bisect.bisect_right(near_times, fix.t) - 1
        sample = near[index] if index >= 0 and fix.t - near[index].t <= FIX_MATCH_S else None
        wifi_up = sample is not None and (link_up(sample, "wifi_5") or link_up(sample, "wifi_2_4"))
        halow_up = sample is not None and link_up(sample, "halow")
        reachable = base_reachable(run, fix.t)
        color = COLORS["wifi"] if wifi_up else COLORS["halow"] if halow_up else COLORS["down"]
        properties: dict[str, object] = {
            "time_s": round(fix.t - run.started, 1),
            "distance_m": run.distance_m(fix.t),
            "far_answered": reachable,
            "wifi_up": wifi_up,
            "halow_up": halow_up,
            "marker-color": color,
            "marker-size": "small",
        }
        if sample is not None:
            for link in logger.LINKS:
                properties[f"{link}_rssi_dbm"] = link_value(sample, link, "rssi_dbm")
                properties[f"{link}_rx_mbps"] = sample.rates[link].rx_mbps
        features.append({"type": "Feature", "geometry": {"type": "Point", "coordinates": [fix.lon, fix.lat]}, "properties": properties})
    for t, note in run.marks:
        position = run.position(t)
        if position is not None:
            features.append({
                "type": "Feature",
                "geometry": {"type": "Point", "coordinates": [position[1], position[0]]},
                "properties": {"mark": note, "time_s": round(t - run.started, 1), "marker-symbol": "star"},
            })
    for t, base in run.bases:
        if base is None:
            continue
        features.append({
            "type": "Feature",
            "geometry": {"type": "Point", "coordinates": [base[1], base[0]]},
            "properties": {"base": True, "time_s": round(t - run.started, 1), "marker-symbol": "building"},
        })
    _ = (out / "track.geojson").write_text(json.dumps({"type": "FeatureCollection", "features": features}), encoding="utf-8")


def furthest_up(run: Run, name: str, link: str) -> float | None:
    distances = [d for s in run.radios.get(name, Radio()).samples if link_up(s, link) and (d := run.distance_m(s.t)) is not None]
    return max(distances) if distances else None


def summarize(run: Run) -> list[str]:
    distances = [d for fix in run.fixes if (d := run.distance_m(fix.t)) is not None]
    lines = [
        f"duration {(run.ended - run.started) / 60:.1f} min",
        f"max distance {max(distances):.0f} m" if distances else "max distance unknown, no base point or no GPS fix",
    ]
    for link in logger.LINKS:
        furthest = furthest_up(run, run.near, link)
        lines.append(f"{link} furthest up {'unknown' if furthest is None else f'{furthest:.0f} m'}")
    def describe(label: str, spans: list[tuple[float, float]]) -> str:
        if not spans:
            return f"{label} never"
        lengths = [end - start for start, end in spans]
        first = run.distance_m(spans[0][0])
        return (
            f"{label} {len(spans)} times, {sum(lengths):.1f} s total, longest {max(lengths):.1f} s, "
            + f"first at {'unknown distance' if first is None else f'{first:.0f} m'}"
        )

    lines.append(describe(f"no link up at the {run.near}", link_down_spans(run)))
    for name, radio in run.radios.items():
        label = f"{name} polls unanswered, including tunnel polls lost while a link was up" if name != run.near else f"{name} polls unanswered"
        lines.append(describe(label, radio.outages))
        for t, reason in radio.restarts:
            distance = run.distance_m(t)
            lines.append(
                f"{name} restarted at {(t - run.started) / 60:.1f} min, "
                + f"{'unknown distance' if distance is None else f'{distance:.0f} m'}, reset_reason {reason}"
            )
    return lines


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    _ = parser.add_argument("run", type=Path, nargs="?", help="a runs/*.jsonl or runs/*.jsonl.xz file, the newest by default")
    args = parser.parse_args()
    path = cast(Path | None, args.run)
    if path is None:
        candidates = sorted([*logger.RUNS_DIR.glob("*.jsonl"), *logger.RUNS_DIR.glob("*.jsonl.xz")], key=run_name)
        if not candidates:
            sys.exit(f"no runs in {logger.RUNS_DIR}")
        path = candidates[-1]
    if not path.is_file():
        sys.exit(f"{path} is not a file")
    run = load_run(path)
    out = path.parent / run_name(path)
    out.mkdir(exist_ok=True)
    plot_time(run, out)
    plot_distance(run, out)
    write_track(run, out)
    summary = summarize(run)
    _ = (out / "summary.txt").write_text("\n".join(summary) + "\n", encoding="utf-8")
    print("\n".join(summary))
    print(f"wrote {out}/time.png, distance.png, track.geojson, summary.txt")


if __name__ == "__main__":
    main()
