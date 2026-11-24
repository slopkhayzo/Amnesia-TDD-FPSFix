"""What moves between frames, and whether it moves smoothly (plan Phase 0).

Usage: compare_frames.py <captures folder> [--threshold 6] [--out motion.png]

Reads captures.csv and the BMPs a session's burst capture wrote. For every pair
of neighbouring frames it notes whether a new tick completed in between
(tick_serial changed) and which pixels changed by more than the threshold.

  stepping  pixels that change only across a new tick: drawn from the
            simulation without interpolation, they move at 60 Hz
  smooth    pixels that also change between frames without a new tick:
            interpolated, or animated per frame (particles, fades)

Writes a motion map (dimmed first frame; red = stepping, green = smooth) and
prints the stepping regions' bounding boxes and a per-pair table.
"""
from __future__ import annotations

import csv
import os
import sys

import numpy as np
from PIL import Image


def load(folder):
    with open(os.path.join(folder, "captures.csv"), newline="") as handle:
        rows = list(csv.DictReader(handle))
    frames = []
    for row in rows:
        path = os.path.join(folder, row["file"])
        if os.path.exists(path):
            image = np.asarray(Image.open(path).convert("RGB"), dtype=np.int16)
            frames.append((row, image))
    return frames


def regions(mask, minimum=40):
    """Bounding boxes of connected areas (coarse: 16-pixel cells)."""
    cell = 16
    h, w = mask.shape
    grid = mask[: h - h % cell, : w - w % cell].reshape(h // cell, cell, w // cell, cell).sum(axis=(1, 3))
    active = grid >= 4
    seen = np.zeros_like(active)
    boxes = []
    for y, x in zip(*np.nonzero(active)):
        if seen[y, x]:
            continue
        stack, cells = [(y, x)], []
        seen[y, x] = True
        while stack:
            cy, cx = stack.pop()
            cells.append((cy, cx))
            for ny, nx in ((cy + 1, cx), (cy - 1, cx), (cy, cx + 1), (cy, cx - 1)):
                if 0 <= ny < active.shape[0] and 0 <= nx < active.shape[1] and active[ny, nx] and not seen[ny, nx]:
                    seen[ny, nx] = True
                    stack.append((ny, nx))
        ys = [c[0] for c in cells]
        xs = [c[1] for c in cells]
        pixels = int(sum(grid[c] for c in cells))
        if pixels >= minimum:
            boxes.append((pixels, min(xs) * cell, min(ys) * cell, (max(xs) + 1) * cell, (max(ys) + 1) * cell))
    return sorted(boxes, reverse=True)


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    folder = argv[1]
    threshold = int(argv[argv.index("--threshold") + 1]) if "--threshold" in argv else 6
    out = argv[argv.index("--out") + 1] if "--out" in argv else os.path.join(folder, "motion.png")
    frames = load(folder)
    if len(frames) < 3:
        print("not enough captures")
        return 1

    shape = frames[0][1].shape[:2]
    smooth = np.zeros(shape, dtype=bool)
    with_tick = np.zeros(shape, dtype=bool)
    with_tick_count = np.zeros(shape, dtype=np.int32)
    pairs_tick = pairs_free = 0
    print("pair  ticks  alpha_a  alpha_b  changed_px  mean_diff")
    for (row_a, a), (row_b, b) in zip(frames, frames[1:]):
        diff = np.abs(b - a).max(axis=2)
        changed = diff > threshold
        new_tick = int(row_b["tick_serial"]) - int(row_a["tick_serial"])
        if new_tick > 0:
            with_tick |= changed
            with_tick_count += changed
            pairs_tick += 1
        else:
            smooth |= changed
            pairs_free += 1
        print(f"{row_a['index']:>4}  {new_tick:5d}  {float(row_a['alpha']):7.3f}  {float(row_b['alpha']):7.3f}  "
              f"{int(changed.sum()):10d}  {diff.mean():9.3f}")

    stepping = with_tick & ~smooth
    # Only call it stepping when it changes on most tick pairs, not noise once.
    stepping &= with_tick_count >= max(2, pairs_tick // 3)
    print(f"\n{pairs_tick} pairs across a new tick, {pairs_free} pairs without one")
    print(f"pixels changing between frames without a tick (smooth): {int(smooth.sum())}")
    print(f"pixels changing only across ticks (stepping at 60 Hz):  {int(stepping.sum())}")
    for pixels, x0, y0, x1, y1 in regions(stepping)[:10]:
        # Image rows are top-down after PIL's BMP decode.
        print(f"  stepping region {x0}-{x1} x {y0}-{y1} ({pixels} px)")

    base = frames[0][1].mean(axis=2) * 0.45
    image = np.stack([base, base, base], axis=2)
    image[smooth] = [40, 200, 40]
    image[stepping] = [255, 40, 40]
    Image.fromarray(image.clip(0, 255).astype(np.uint8)).save(out)
    print(f"motion map: {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
