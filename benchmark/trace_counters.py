#!/usr/bin/env python3
"""Summarize a single-view Metal orbit run without assuming fixed encoder slots."""

import argparse
import math
import re
import statistics
from pathlib import Path


def summarize(log: str, frames: int, warmup: int, guides: bool) -> dict:
    if not 0 <= warmup < frames:
        raise ValueError("expected total frames greater than warm-up")
    if re.search(r"ERROR:|timeout waiting|sample capacity exceeded|Dumped failed shader", log):
        raise ValueError("renderer or counter failure")
    rows = sorted(
        (int(start), int(slot), size, int(duration))
        for size, slot, start, duration in re.findall(
            r"^METAL_RT_ENCODER size=(\d+x\d+) slot=(\d+) start=(\d+) duration=(\d+)$", log, re.M
        )
    )
    stride = 2 if guides else 1
    if len(rows) != frames * stride:
        raise ValueError(f"expected {frames * stride} encoder samples, found {len(rows)}")
    if len({row[2] for row in rows}) != 1 or len({row[0] for row in rows}) != len(rows):
        raise ValueError("ambiguous sample size or start time")
    if guides and any(b[1] != a[1] + 2 for a, b in zip(rows[::2], rows[1::2])):
        raise ValueError("expected adjacent trace and guide encoder slots")
    if any(row[3] <= 0 for row in rows):
        raise ValueError("invalid encoder duration")
    report = {}
    for offset, name in enumerate(("trace", "guides")[:stride]):
        ms = sorted(row[3] / 1_000_000 for row in rows[warmup * stride + offset :: stride])
        report[name] = (len(ms), statistics.median(ms), ms[math.ceil(0.95 * len(ms)) - 1])
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--frames", type=int, required=True, help="total draws including warm-up")
    parser.add_argument("--warmup", type=int, required=True)
    parser.add_argument("--guides", action="store_true", help="expect a second encoder per draw")
    args = parser.parse_args()
    try:
        report = summarize(args.log.read_text(), args.frames, args.warmup, args.guides)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    for name, (count, median, p95) in report.items():
        print(f"{name} samples={count} median_ms={median:.3f} p95_ms={p95:.3f}")
