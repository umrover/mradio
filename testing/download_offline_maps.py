#!/usr/bin/env python3

import argparse
import logging
import math
import shutil
import sys
import time
from collections.abc import Iterator
from concurrent.futures import FIRST_COMPLETED, Future, ThreadPoolExecutor, wait
from http.client import HTTPResponse
from pathlib import Path
from typing import Literal, NamedTuple, cast
from urllib.error import URLError
from urllib.request import Request, urlopen

logging.basicConfig(level=logging.WARNING, format="%(levelname)s: %(message)s")
log = logging.getLogger(__name__)

# undocumented Google endpoint, lyrs=s is satellite, mt0-mt3 spread the load to avoid rate limits
TILE_URL = "https://mt{s}.google.com/vt/lyrs=s&x={x}&y={y}&z={z}"
CONCURRENCY = 64
MAX_RETRIES = 2
LARGE_HIGH_ZOOM_RADIUS_DEG = 0.02
OUTPUT = Path(__file__).resolve().parent / "tiles"

TARGET_LAT = 42.212960017433886
TARGET_LON = -83.75832819000921

Outcome = Literal["downloaded", "cached", "failed"]


class Tier(NamedTuple):
    z_min: int
    z_max: int
    radius_deg: float


TIERS = [
    Tier(0, 12, 0.8),
    Tier(13, 16, 0.05),
    Tier(17, 19, 0.015),
    Tier(20, 22, 0.005),
]


def to_tile(lat: float, lon: float, z: int) -> tuple[int, int]:
    n = 1 << z
    x = int((lon + 180) / 360 * n)
    y = int((1 - math.log(math.tan(math.radians(lat)) + 1 / math.cos(math.radians(lat))) / math.pi) / 2 * n)
    return x, y


def tile_range(lat: float, lon: float, r: float, z: int) -> tuple[int, int, int, int]:
    x0, y1 = to_tile(lat - r, lon - r, z)
    x1, y0 = to_tile(lat + r, lon + r, z)
    m = (1 << z) - 1
    return max(0, x0), max(0, y0), min(m, x1), min(m, y1)


def zoom_ranges(
    lat: float, lon: float, high_zoom_radius: float | None
) -> Iterator[tuple[int, tuple[int, int, int, int]]]:
    for tier in TIERS:
        r = high_zoom_radius if high_zoom_radius is not None and tier.z_min >= 17 else tier.radius_deg
        for z in range(tier.z_min, tier.z_max + 1):
            yield z, tile_range(lat, lon, r, z)


def tiles(lat: float, lon: float, high_zoom_radius: float | None) -> Iterator[tuple[int, int, int]]:
    for z, (x0, y0, x1, y1) in zoom_ranges(lat, lon, high_zoom_radius):
        for x in range(x0, x1 + 1):
            for y in range(y0, y1 + 1):
                yield z, x, y


def count(lat: float, lon: float, high_zoom_radius: float | None) -> int:
    return sum((x1 - x0 + 1) * (y1 - y0 + 1) for _, (x0, y0, x1, y1) in zoom_ranges(lat, lon, high_zoom_radius))


class Progress:
    def __init__(self, total: int) -> None:
        self.downloaded: int = 0
        self.cached: int = 0
        self.failed: int = 0
        self.total: int = total
        self.t0: float = time.monotonic()

    @property
    def done(self) -> int:
        return self.downloaded + self.cached + self.failed

    def record(self, outcome: Outcome) -> None:
        if outcome == "downloaded":
            self.downloaded += 1
        elif outcome == "cached":
            self.cached += 1
        else:
            self.failed += 1

    def display(self) -> None:
        cols = shutil.get_terminal_size().columns
        done = self.done
        pct = done / self.total if self.total else 0
        elapsed = time.monotonic() - self.t0
        rate = done / elapsed if elapsed else 0
        rem = (self.total - done) / rate if rate else 0
        m, s = divmod(int(rem), 60)
        h, m = divmod(m, 60)
        eta = f"{h}h{m:02d}m" if h else f"{m}m{s:02d}s"
        stats = (
            f" {done:,}/{self.total:,} | {pct:.1%} | {rate:.0f}/s | ETA {eta}"
            f" | new:{self.downloaded:,} cached:{self.cached:,} err:{self.failed}"
        )
        w = max(10, cols - len(stats) - 3)
        filled = int(w * pct)
        _ = sys.stderr.write(f"\r[{'#' * filled}{'-' * (w - filled)}]{stats}")
        _ = sys.stderr.flush()


def download(z: int, x: int, y: int) -> Outcome:
    path = OUTPUT / str(z) / str(x) / f"{y}.png"
    if path.exists():
        return "cached"
    url = TILE_URL.format(s=(x + y) % 4, x=x, y=y, z=z)
    req = Request(url, headers={"User-Agent": "Mozilla/5.0"})
    for attempt in range(1, MAX_RETRIES + 1):
        try:
            with cast(HTTPResponse, urlopen(req, timeout=15)) as resp:
                if resp.status == 200:
                    body = resp.read()
                    path.parent.mkdir(parents=True, exist_ok=True)
                    # rename so an interrupted run never leaves a truncated tile that later counts as cached
                    partial = path.with_suffix(".part")
                    _ = partial.write_bytes(body)
                    _ = partial.replace(path)
                    return "downloaded"
        except (URLError, TimeoutError, OSError) as exc:
            if attempt < MAX_RETRIES:
                time.sleep(0.5 * attempt)
            else:
                log.warning("Failed tile z=%d x=%d y=%d after %d attempts: %s", z, x, y, MAX_RETRIES, exc)
    return "failed"


def run(lat: float, lon: float, dry_run: bool, high_zoom_radius: float | None) -> None:
    total = count(lat, lon, high_zoom_radius)
    print(f"Tiles: {total:,} -> {OUTPUT}")
    if dry_run:
        return

    print(f"\nThis will download {total:,} tiles from Google Maps into:\n  {OUTPUT}\nExisting cached tiles will be reused.\n")
    if input("Continue? [Y/n] ").strip().lower() not in ("y", ""):
        print("Aborted.")
        return

    OUTPUT.mkdir(parents=True, exist_ok=True)
    progress = Progress(total)
    pending_limit = CONCURRENCY * 4
    tile_iter = tiles(lat, lon, high_zoom_radius)

    with ThreadPoolExecutor(max_workers=CONCURRENCY) as pool:
        pending: set[Future[Outcome]] = set()
        exhausted = False
        while True:
            while not exhausted and len(pending) < pending_limit:
                tile = next(tile_iter, None)
                if tile is None:
                    exhausted = True
                else:
                    pending.add(pool.submit(download, *tile))
            if not pending:
                break
            finished, pending = wait(pending, timeout=0.2, return_when=FIRST_COMPLETED)
            for future in finished:
                progress.record(future.result())
            progress.display()

    _ = sys.stderr.write("\n")
    m, s = divmod(int(time.monotonic() - progress.t0), 60)
    print(f"Done in {m}m{s:02d}s: {progress.downloaded:,} new, {progress.cached:,} cached, {progress.failed} errors")


def main() -> None:
    parser = argparse.ArgumentParser(description=f"download satellite tiles as z/x/y.png into {OUTPUT}")
    _ = parser.add_argument("--dry-run", action="store_true", help="only print how many tiles it would fetch")
    _ = parser.add_argument(
        "--large",
        action="store_true",
        help=f"use a {LARGE_HIGH_ZOOM_RADIUS_DEG} degree radius for zoom 17+ instead of 0.015/0.005",
    )
    args = parser.parse_args()
    dry_run = cast(bool, args.dry_run)
    large = cast(bool, args.large)
    run(TARGET_LAT, TARGET_LON, dry_run, LARGE_HIGH_ZOOM_RADIUS_DEG if large else None)


if __name__ == "__main__":
    main()
