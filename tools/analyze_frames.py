"""Frame-trace report for AmnesiaTDD.FPSFix (plan Phase 0).

Usage: analyze_frames.py <frames.csv> [--all] [--windows] [--ticks A:B]
                         [--compare <other frames.csv>]

--ticks A:B keeps the frames shown during session ticks A..B (a segment of a
route). Frames whose content lag is more than 50 ms off the median (loads,
stalls) are left out of the judder figures and counted separately.

Reads the plugin's frames.csv (one row per rendered frame). By default only frames
inside a test session (session_tick > 0) are used; --all uses every frame.

Reports
  present intervals   time between consecutive presents (swap end), split into
                      frames whose present was delayed by a tick (deferred swap) and
                      frames without one
  content lag         present time minus the wall time the frame's interpolated
                      state represents; its spread is the judder: with perfectly
                      timed frames it is constant
  frame parts         tick, OnDraw, render, post-render and swap times
"""
from __future__ import annotations

import csv
import math
import statistics
import sys


TICK_RANGE = None


def load(path: str, everything: bool):
    with open(path, newline="") as handle:
        rows = list(csv.DictReader(handle))
    frames = []
    for row in rows:
        try:
            frame = {key: float(value) for key, value in row.items() if value not in ("", None)}
        except ValueError:
            continue
        if not everything and frame.get("session_tick", 0) <= 0:
            continue
        if TICK_RANGE and not (TICK_RANGE[0] <= frame.get("session_tick", -1) <= TICK_RANGE[1]):
            continue
        if frame.get("swap_end", 0) <= 0:
            continue
        frames.append(frame)
    return frames


def pct(values, q):
    if not values:
        return math.nan
    ordered = sorted(values)
    index = min(len(ordered) - 1, max(0, int(round(q / 100 * (len(ordered) - 1)))))
    return ordered[index]


def describe(values):
    if not values:
        return "n=0"
    return (f"n={len(values):6d} mean={statistics.fmean(values):7.3f} "
            f"p50={pct(values, 50):7.3f} p95={pct(values, 95):7.3f} "
            f"p99={pct(values, 99):7.3f} max={max(values):7.3f}")


def analyze(frames, label=""):
    out = {}
    intervals_tick, intervals_free, lags, render_lags = [], [], [], []
    previous = None
    for frame in frames:
        if previous is not None:
            interval = frame["swap_end"] - previous["swap_end"]
            if 0 < interval < 250:
                # Deferred swap: a tick between this frame's render and its swap delays
                # it. Early present: a tick before this frame's render delays it.
                if frame.get("early_swap", 0) == 1:
                    delayed = frame.get("ticks_before", 0) > 0
                else:
                    delayed = frame.get("ticks_before_swap", 0) > 0
                (intervals_tick if delayed else intervals_free).append(interval)
        if frame.get("clock_valid", 0) == 1 and frame.get("content_ms", 0) > 0:
            lags.append(frame["swap_end"] - frame["content_ms"])
            render_lags.append(frame["render_begin"] - frame["content_ms"])
        previous = frame
    intervals = intervals_tick + intervals_free
    if lags:
        median = pct(lags, 50)
        kept = [lag for lag in lags if abs(lag - median) <= 50]
        outliers = len(lags) - len(kept)
        lags = kept
    else:
        outliers = 0
    seconds = (frames[-1]["swap_end"] - frames[0]["swap_end"]) / 1000 if len(frames) > 1 else 0
    out["fps"] = (len(frames) - 1) / seconds if seconds > 0 else math.nan
    out["intervals"] = intervals
    out["jitter"] = statistics.pstdev(lags) if len(lags) > 1 else math.nan
    out["jitter_range"] = pct(lags, 99) - pct(lags, 1) if lags else math.nan

    print(f"== {label}{len(frames)} frames over {seconds:.1f} s, {out['fps']:.1f} FPS")
    print(f"present interval ms, all          {describe(intervals)}")
    print(f"present interval ms, tick in pass {describe(intervals_tick)}")
    print(f"present interval ms, no tick      {describe(intervals_free)}")
    if intervals_tick and intervals_free:
        print(f"tick frames take {statistics.fmean(intervals_tick) / statistics.fmean(intervals_free):.2f}x "
              f"as long as frames without a tick")
    if intervals:
        median = pct(intervals, 50)
        long_share = sum(1 for i in intervals if i > 1.2 * median) / len(intervals)
        cv = statistics.pstdev(intervals) / statistics.fmean(intervals)
        out["long_share"] = long_share
        print(f"evenness: {100 * long_share:.1f}% of frames last over 1.2x the median "
              f"({median:.3f} ms); interval variation {100 * cv:.1f}%")
    print(f"content lag ms (present - shown)  {describe(lags)}")
    print(f"judder: content-lag std {out['jitter']:.3f} ms, p1-p99 range {out['jitter_range']:.3f} ms"
          + (f" ({outliers} stalled frames left out)" if outliers else ""))
    print(f"content lag at render start ms    {describe(render_lags)}")

    def part(name, begin, end):
        values = [f[end] - f[begin] for f in frames if f.get(begin, 0) > 0 and f.get(end, 0) > 0]
        print(f"{name:<33} {describe(values)}")

    tick_ms = [f["tick_ms"] / f["ticks_before"] for f in frames if f.get("ticks_before", 0) > 0]
    print(f"{'tick (L) ms per tick':<33} {describe(tick_ms)}")
    part("OnDraw ms", "ondraw_begin", "ondraw_end")
    part("scene render ms", "render_begin", "render_end")
    part("post-render ms", "render_end", "postrender_end")
    part("swap ms", "swap_begin", "swap_end")
    early = sum(1 for f in frames if f.get("early_swap", 0) == 1)
    print(f"early presents: {early} of {len(frames)}")
    return out


def windows(frames, seconds=5.0):
    if not frames:
        return
    start = frames[0]["swap_end"]
    bucket, index = [], 0
    print("\nwindow  frames   fps   p99 interval  judder std")
    for frame in frames:
        if frame["swap_end"] - start >= seconds * 1000 * (index + 1):
            report_window(index, bucket, seconds)
            bucket, index = [], int((frame["swap_end"] - start) // (seconds * 1000))
        bucket.append(frame)
    report_window(index, bucket, seconds)


def report_window(index, bucket, seconds):
    if len(bucket) < 2:
        return
    intervals = [b["swap_end"] - a["swap_end"] for a, b in zip(bucket, bucket[1:])]
    lags = [f["swap_end"] - f["content_ms"] for f in bucket
            if f.get("clock_valid", 0) == 1 and f.get("content_ms", 0) > 0]
    jitter = statistics.pstdev(lags) if len(lags) > 1 else math.nan
    fps = len(bucket) / seconds
    print(f"{index:6d}  {len(bucket):6d}  {fps:5.0f}  {pct(intervals, 99):12.3f}  {jitter:10.3f}")


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    global TICK_RANGE
    everything = "--all" in argv
    if "--ticks" in argv:
        first, last = argv[argv.index("--ticks") + 1].split(":")
        TICK_RANGE = (int(first), int(last))
    frames = load(argv[1], everything)
    if not frames and not everything:
        print("no frames inside a session; using every frame")
        frames = load(argv[1], True)
    if not frames:
        print("no frames with a present in", argv[1])
        return 1
    analyze(frames, "")
    if "--windows" in argv:
        windows(frames)
    if "--compare" in argv:
        other = argv[argv.index("--compare") + 1]
        other_frames = load(other, everything) or load(other, True)
        print()
        analyze(other_frames, "compare: ")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
