#!/usr/bin/env python3
"""Plot the STA's link test against distance, for runs named by their stop like 10m or 0.5mi."""

# matplotlib's stubs leave **kwargs unannotated on every plotting method
# pyright: reportUnknownMemberType=false

from __future__ import annotations

import re
import sys
from collections.abc import Callable
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt

from harness import RESULTS_DIR, HarnessError, Window, load_meta, mean, parse_capture, read_capture

METERS_PER_MILE = 1609.344
# a trailing _2 is a repeat at the same stop, and names with other words were drives
STOP_NAME = re.compile(r"^(\d+(?:\.\d+)?)(mi|m)(?:_\d+)?$")

Metric = Callable[[Window], float | None]
PANELS: list[tuple[str, Metric]] = [
    ("Link up (%)", lambda window: 100.0 if window.pkts > 0 else 0.0),
    ("Received (Mbps)", lambda window: window.rx_kbps / 1000),
    # rssi repeats its last reading while the link is down
    ("RSSI (dBm)", lambda window: window.rssi_dbm if window.pkts > 0 else None),
    ("Ping RTT (ms)", lambda window: window.rtt_ms),
    ("Flood loss (%)", lambda window: window.loss_pct),
]


def stop_windows(results: Path) -> dict[float, list[Window]]:
    by_miles: dict[float, list[Window]] = {}
    for run_dir in sorted(path.parent for path in results.glob("*/meta.json")):
        meta = load_meta(run_dir)
        match = STOP_NAME.match(meta.name)
        if match is None:
            continue
        distance = float(match[1])
        miles = distance if match[2] == "mi" else distance / METERS_PER_MILE
        parsed = parse_capture(read_capture(run_dir / "capture.log"), meta.started_epoch)
        sta_windows = [window for window in parsed.windows if window.role == "sta"]
        by_miles.setdefault(miles, []).extend(sta_windows)
    return dict(sorted(by_miles.items()))


def main() -> int:
    results = Path(sys.argv[1]) if len(sys.argv) > 1 else RESULTS_DIR
    try:
        stops = stop_windows(results)
    except HarnessError as error:
        print(error, file=sys.stderr)
        return 1
    if not stops:
        print(f"no runs named by distance, like 10m or 0.5mi, in {results}", file=sys.stderr)
        return 1

    labels = [label for label, _ in PANELS]
    _, axes = plt.subplot_mosaic(
        [[label] for label in labels], sharex=True, figsize=(8, 2.2 * len(PANELS))
    )
    for label, metric in PANELS:
        axis = axes[label]
        mean_miles: list[float] = []
        mean_values: list[float] = []
        for miles, windows in stops.items():
            values = [value for value in map(metric, windows) if value is not None]
            _ = axis.scatter([miles] * len(values), values, s=8, color="0.7")
            average = mean(values)
            if average is not None:
                mean_miles.append(miles)
                mean_values.append(average)
        _ = axis.plot(mean_miles, mean_values, marker="o")
        _ = axis.set_ylabel(label)
        axis.grid(alpha=0.3)
    _ = axes[labels[-1]].set_xlabel(
        "Distance from the AP (mi), dots are 5 s windows, line is the mean"
    )

    output = results / "range.png"
    plt.savefig(output, dpi=150, bbox_inches="tight")
    print(output)
    return 0


if __name__ == "__main__":
    sys.exit(main())
