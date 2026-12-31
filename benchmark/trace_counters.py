#!/usr/bin/env python3
"""Summarize a single-view Metal trace without assuming fixed encoder slots."""

import argparse
import math
import re
import statistics
from pathlib import Path


def _samples(log: str, frames: int, warmup: int) -> list:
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
    if len({row[0] for row in rows}) != len(rows):
        raise ValueError("ambiguous encoder start time")
    if any(row[3] <= 0 for row in rows):
        raise ValueError("invalid encoder duration")
    return rows


def _stats(durations) -> tuple:
    ms = sorted(ns / 1_000_000 for ns in durations)
    return len(ms), statistics.median(ms), ms[math.ceil(0.95 * len(ms)) - 1]


def summarize(log: str, frames: int, warmup: int, guides: bool) -> dict:
    rows = _samples(log, frames, warmup)
    stride = 2 if guides else 1
    if len(rows) != frames * stride:
        raise ValueError(f"expected {frames * stride} encoder samples, found {len(rows)}")
    if len({row[2] for row in rows}) != 1:
        raise ValueError("ambiguous sample size or start time")
    if guides and any(b[1] != a[1] + 2 for a, b in zip(rows[::2], rows[1::2])):
        raise ValueError("expected adjacent trace and guide encoder slots")
    return {
        name: _stats(row[3] for row in rows[warmup * stride + offset :: stride])
        for offset, name in enumerate(("trace", "guides")[:stride])
    }


def summarize_wavefront(log: str, frames: int, warmup: int, guides: bool, bounces: int, height: int) -> dict:
    """Sum all strips within a draw before calculating per-stage statistics."""
    rows = _samples(log, frames, warmup)
    if "METAL_RT_WAVEFRONT=active" not in log or bounces < 0 or height <= 0:
        raise ValueError("expected active wavefront tracing, bounce count and positive image height")
    # One dependent encoder per dispatch, in render_forward_clustered_pt.cpp order.
    # Slots restart with each command buffer, including between trace and shade.
    stride = 2 * (1 + bounces) + int(guides)
    if not rows or len(rows) % (frames * stride):
        raise ValueError("incomplete wavefront draw or strip")
    stages = ["trace_0"]
    if guides:
        stages.append("guides")
    stages.append("shade_0")
    for bounce in range(1, bounces + 1):
        stages.extend((f"trace_{bounce}", f"shade_{bounce}"))

    per_draw = len(rows) // frames
    sizes = [row[2] for row in rows[:per_draw:stride]]
    widths, heights = zip(*(map(int, size.split("x")) for size in sizes))
    if len(set(widths)) != 1 or not widths[0] or min(heights) <= 0 or sum(heights) != height:
        raise ValueError("wavefront strips do not cover the expected image")
    expected = [size for size in sizes for _ in stages]
    samples = {name: [] for name in stages}
    for frame in range(frames):
        draw = rows[frame * per_draw : (frame + 1) * per_draw]
        if [row[2] for row in draw] != expected:
            raise ValueError(f"wavefront strip dimensions changed at draw {frame}")
        if frame >= warmup:
            for index, name in enumerate(stages):
                samples[name].append(sum(row[3] for row in draw[index::stride]))
    return {name: _stats(values) for name, values in samples.items()}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--frames", type=int, required=True, help="total draws including warm-up")
    parser.add_argument("--warmup", type=int, required=True)
    parser.add_argument("--guides", action="store_true", help="include the denoiser guide pass")
    parser.add_argument("--wavefront-bounces", type=int, help="continuation bounces per path on the split schedule")
    parser.add_argument("--height", type=int, help="full internal image height for the split schedule")
    args = parser.parse_args()
    if (args.wavefront_bounces is None) != (args.height is None):
        parser.error("supply --wavefront-bounces and --height together")
    try:
        inputs = (args.log.read_text(), args.frames, args.warmup, args.guides)
        if args.wavefront_bounces is None:
            report = summarize(*inputs)
        else:
            report = summarize_wavefront(*inputs, args.wavefront_bounces, args.height)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    for name, (count, median, p95) in report.items():
        print(f"{name} samples={count} median_ms={median:.3f} p95_ms={p95:.3f}")
