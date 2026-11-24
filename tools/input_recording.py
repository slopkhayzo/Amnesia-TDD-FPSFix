"""Recordings and tracks of AmnesiaTDD.FPSFix test sessions.

Usage:
  input_recording.py info <file.atddrec>
  input_recording.py synth <out.atddrec> "<script>"
  input_recording.py compare <trackA.csv> <trackB.csv> [--threshold 0.25]
  input_recording.py stamp <file.atddrec> <track.csv>   use a playback's camera as reference

synth script: segments separated by ';', each '<verb> <ticks> [args]':
  idle 120                    no input
  key 180 w                   hold keys (w a s d shift space ctrl) for the ticks
  key 120 w+shift             several keys at once
  look 90 6 -2                mouse counts per tick (x y) for the ticks
  walklook 120 w 4 0          hold keys and move the mouse together
The format matches src/session_recording.cpp (version 1).
"""
from __future__ import annotations

import csv
import math
import struct
import sys

MAGIC = b"ATDDREC1"
EVENT_SIZE = 56
TICK_FIXED = 44

# SDL2 keycodes and scancodes (stable across 2.x).
KEYS = {
    "w": (0x77, 26), "a": (0x61, 4), "s": (0x73, 22), "d": (0x64, 7),
    "space": (0x20, 44), "shift": (0x400000E1, 225), "ctrl": (0x400000E0, 224),
    "f": (0x66, 9), "q": (0x71, 20), "e": (0x65, 8),
}
KMOD = {"shift": 0x0001, "ctrl": 0x0040}


def key_event(down: bool, key: str, mod: int) -> bytes:
    sym, scancode = KEYS[key]
    event = struct.pack("<IIIBBxxiiHxxI", 0x300 if down else 0x301, 0, 1,
                        1 if down else 0, 0, scancode, sym, mod, 0)
    return event.ljust(EVENT_SIZE, b"\0")


def tick_bytes(mouse_x=0, mouse_y=0, mod=0, markers=0, camera=None, events=()):
    valid = 1 if camera else 0
    cam = camera or (0.0, 0.0, 0.0, 0.0, 0.0)
    out = struct.pack("<iiIIB3x5fH2x", mouse_x, mouse_y, mod, markers, valid, *cam, len(events))
    assert len(out) == TICK_FIXED
    return out + b"".join(events)


def read(path):
    data = open(path, "rb").read()
    if data[:8] != MAGIC:
        raise SystemExit(f"{path}: not a recording")
    version, rate, event_size, _flags = struct.unpack_from("<4I", data, 8)
    offset, ticks = 24, []
    while offset + TICK_FIXED <= len(data):
        mx, my, mod, markers, valid = struct.unpack_from("<iiIIB", data, offset)
        cam = struct.unpack_from("<5f", data, offset + 20)
        (count,) = struct.unpack_from("<H", data, offset + 40)
        end = offset + TICK_FIXED + count * event_size
        if end > len(data):
            break
        events = [data[offset + TICK_FIXED + i * event_size: offset + TICK_FIXED + (i + 1) * event_size]
                  for i in range(count)]
        ticks.append({"mx": mx, "my": my, "mod": mod, "markers": markers,
                      "camera": cam if valid else None, "events": events})
        offset = end
    return {"version": version, "rate": rate, "ticks": ticks, "tail": len(data) - offset}


def cmd_info(path):
    rec = read(path)
    ticks = rec["ticks"]
    events = sum(len(t["events"]) for t in ticks)
    moving = sum(1 for t in ticks if t["mx"] or t["my"])
    markers = ticks[-1]["markers"] if ticks else 0
    cams = [t["camera"] for t in ticks if t["camera"]]
    print(f"{path}: version {rec['version']}, {rec['rate']} Hz, {len(ticks)} ticks "
          f"({len(ticks) / max(rec['rate'], 1):.1f} s), {events} events, "
          f"{moving} ticks with mouse motion, {markers} markers, {len(cams)} camera samples"
          + (f", {rec['tail']} trailing bytes ignored" if rec["tail"] else ""))
    if len(cams) > 1:
        path_length = sum(math.dist(a[:3], b[:3]) for a, b in zip(cams, cams[1:]))
        print(f"camera path {path_length:.2f} m, from {cams[0][:3]} to {cams[-1][:3]}")


def cmd_synth(out_path, script):
    out = bytearray(MAGIC + struct.pack("<4I", 1, 60, EVENT_SIZE, 0))
    held: set[str] = set()

    def mod_of(keys):
        mod = 0
        for key in keys:
            mod |= KMOD.get(key, 0)
        return mod

    total = 0
    for segment in [s.strip() for s in script.split(";") if s.strip()]:
        parts = segment.split()
        verb, count = parts[0], int(parts[1])
        keys, mx, my = set(), 0, 0
        if verb == "key":
            keys = set(parts[2].split("+"))
        elif verb == "look":
            mx, my = int(parts[2]), int(parts[3])
        elif verb == "walklook":
            keys = set(parts[2].split("+"))
            mx, my = int(parts[3]), int(parts[4])
        elif verb != "idle":
            raise SystemExit(f"unknown verb {verb}")
        for key in keys:
            if key not in KEYS:
                raise SystemExit(f"unknown key {key}")
        for index in range(count):
            events = []
            if index == 0:
                for key in sorted(held - keys):
                    events.append(key_event(False, key, mod_of(keys)))
                for key in sorted(keys - held):
                    events.append(key_event(True, key, mod_of(keys)))
                held = set(keys)
            out += tick_bytes(mx, my, mod_of(held), 0, None, events)
            total += 1
    if held:
        out += tick_bytes(0, 0, 0, 0, None, [key_event(False, k, 0) for k in sorted(held)])
        total += 1
    open(out_path, "wb").write(out)
    print(f"{out_path}: {total} ticks ({total / 60:.1f} s)")


def read_track(path):
    rows = {}
    with open(path, newline="") as handle:
        for row in csv.DictReader(handle):
            if row["valid"] == "1":
                rows[int(row["session_tick"])] = tuple(float(row[k]) for k in ("x", "y", "z", "yaw", "pitch"))
    return rows


def cmd_compare(a_path, b_path, threshold):
    a, b = read_track(a_path), read_track(b_path)
    common = sorted(set(a) & set(b))
    if not common:
        print("no common ticks with a camera sample")
        return 1
    distances = [math.dist(a[t][:3], b[t][:3]) for t in common]
    angles = [max(abs(a[t][3] - b[t][3]), abs(a[t][4] - b[t][4])) for t in common]
    exact = sum(1 for t in common if a[t] == b[t])
    first = next((t for t, d in zip(common, distances) if d > threshold), None)
    print(f"{len(common)} common ticks: {exact} identical; position mean {sum(distances) / len(distances):.4f} m, "
          f"max {max(distances):.4f} m; angle max {max(angles):.5f} rad; "
          f"first tick beyond {threshold} m: {first}")
    path_a = sum(math.dist(a[s][:3], a[t][:3]) for s, t in zip(common, common[1:]))
    print(f"camera path in A: {path_a:.2f} m")
    return 0


def cmd_stamp(rec_path, track_path):
    """Writes a playback's camera track into a recording as its reference."""
    rec = read(rec_path)
    track = read_track(track_path)
    out = bytearray(MAGIC + struct.pack("<4I", rec["version"], rec["rate"], EVENT_SIZE, 0))
    stamped = 0
    for index, tick in enumerate(rec["ticks"]):
        camera = track.get(index, tick["camera"])
        stamped += index in track
        out += tick_bytes(tick["mx"], tick["my"], tick["mod"], tick["markers"], camera, tick["events"])
    open(rec_path, "wb").write(out)
    print(f"{rec_path}: camera reference from {track_path} on {stamped} of {len(rec['ticks'])} ticks")


def main(argv):
    if len(argv) < 3:
        print(__doc__)
        return 2
    if argv[1] == "stamp" and len(argv) >= 4:
        cmd_stamp(argv[2], argv[3])
    elif argv[1] == "info":
        cmd_info(argv[2])
    elif argv[1] == "synth" and len(argv) >= 4:
        cmd_synth(argv[2], argv[3])
    elif argv[1] == "compare" and len(argv) >= 4:
        threshold = float(argv[argv.index("--threshold") + 1]) if "--threshold" in argv else 0.25
        return cmd_compare(argv[2], argv[3], threshold)
    else:
        print(__doc__)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
