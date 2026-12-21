"""Reads a "lightwatch" recording or a player's problem report: light_watch.py <file.bin|report.zip> [--at <seconds> ...] [--clock]

Lists the lighting passes, then each short dropout: a pass that is drawn fewer (or more) times for 1 to 120 frames and
then as often as before, and constants that were overwritten between recording and submission. --at prints what differs
between the frames around a time and the frames before it. Times count from the first frame; --clock prints that
frame's performance counter in seconds, the clock flash_watch prints as its start.

A report (docs/support.md) has a 64x36 brightness picture of each frame: its flashes (light that changes and returns) and
flips (light that changes and stays while the camera moves little) are listed with the passes that changed at that moment.
--sheet <file.png> (needs Pillow) shows the frames around the strongest ones.
"""
import argparse
import struct
import zipfile
from collections import Counter, defaultdict
from pathlib import Path

import numpy as np

MOST = 120  # frames


def load(path):
    return read(path)[:2]


def read(path):
    """Names, frames, pipelines made: (name, clock when done, ms compiling, ms of ours), and pictures by frame number.

    Compiling is below 0 for a pipeline the game loaded ready-made from its pipeline library: ReShade reports those
    without the event that starts the clock.
    """
    if zipfile.is_zipfile(path):
        with zipfile.ZipFile(path) as z:
            data = z.read("lighting.bin")
    else:
        data = Path(path).read_bytes()
    version = data[:4]
    if version not in (b"LWT1", b"LWT2", b"LWT3", b"LWT4"):
        raise SystemExit(f"{path}: not a lightwatch file")
    names, frames, draws, made, pictures, at = {}, [], [], [], {}, 4
    try:
        while at < len(data):
            kind = data[at:at + 1]
            at += 1
            if kind == b"N":
                i, n = struct.unpack_from("<2I", data, at)
                names[i] = data[at + 8:at + 8 + n].decode("ascii", "replace")
                at += 8 + n
            elif kind == b"D":
                i, late, count, instances = struct.unpack_from("<4I", data, at)
                at += 16
                textures = struct.unpack_from("<8Q", data, at) if version != b"LWT1" else ()
                at += 8 * len(textures)
                buffers = data[at]
                at += 1
                constants = {}
                for _ in range(buffers):
                    reg, state, size = struct.unpack_from("<2BH", data, at)
                    at += 4
                    first = data[at:at + size]
                    at += size
                    second = first
                    if state == 1:
                        second = data[at:at + size]
                        at += size
                    constants[reg] = (state, first, second)
                draws.append((i, late, count, instances, constants, textures))
            elif kind == b"C":  # a pass kept only as a count
                i, count, instances = struct.unpack_from("<3I", data, at)
                at += 12
                draws.append((i, 0, count, instances, {}, ()))
            elif kind == b"V":  # tenths of a stop above 2^-14
                frame, width, height = struct.unpack_from("<Q2H", data, at)
                at += 12
                pictures[frame] = np.frombuffer(data, np.uint8, width * height, at).reshape(height, width)
                at += width * height
            elif kind == b"P":
                made.append(struct.unpack_from("<Id2f", data, at))
                at += 20
            elif kind == b"F":
                frame, time, *values = struct.unpack_from("<Qd5f", data, at)
                at += 36
                frames.append((frame, time, values, draws))
                draws = []
            elif kind != b"S":
                raise SystemExit(f"{path}: unknown record {kind} at {at}")
    except struct.error:
        pass  # the last frame was cut off
    return names, frames, [(names.get(i, "?"), *rest) for i, *rest in made], pictures


def light_changes(pictures, numbers):
    """(score, first frame, last frame or None for a flip, share of the picture, stops) of light that changed in place."""
    known = [n for n in numbers if n in pictures]
    if len(known) < 40:
        return []
    p = np.stack([pictures[n] for n in known]).astype(np.float32) / 10
    p = p.reshape(len(p), p.shape[1] // 2, 2, p.shape[2] // 2, 2).mean((2, 4)).reshape(len(p), -1)
    found = []
    for gap in (1, 2, 4, 8, 12):  # shown frames the light stays changed
        before, inside, after = p[:-gap - 1], p[1:-gap], p[gap + 1:]
        there, back = inside - before, inside - after
        hit = (np.minimum(np.abs(there), np.abs(back)) > 0.2) & (there * back > 0) & (np.abs(after - before) < 0.1)
        for i in np.flatnonzero(hit.mean(1) > 0.05):
            found.append((float(np.abs(there[i][hit[i]]).sum()), known[i + 1], known[i + gap], float(hit[i].mean()),
                          float(np.median(there[i][hit[i]]))))
    calm = np.abs(np.diff(p, axis=0)).mean(1)
    for i in range(12, len(p) - 13):
        step = p[i + 1] - p[i]
        lasting = np.median(p[i + 1:i + 13], 0) - np.median(p[i - 11:i + 1], 0)
        hit = (np.abs(step) > 0.2) & (np.abs(lasting) > 0.2) & (step * lasting > 0)
        # a camera cut also changes everything at once, and moving pictures keep changing after it
        if hit.mean() > 0.08 and calm[i] > 4 * np.median(calm[i - 10:i + 11]):
            found.append((float(np.abs(step[hit]).sum()), known[i + 1], None, float(hit.mean()), float(np.median(step[hit]))))
    kept = []
    for f in sorted(found, key=lambda f: -f[0]):
        if all(abs(f[1] - k[1]) > 12 for k in kept):
            kept.append(f)
    return kept[:12]


def sheet(path, pictures, changes):
    from PIL import Image
    rows = []
    for _, first, last, _, _ in changes[:8]:
        around = [n for n in range(first - 3, (last or first) + 5) if n in pictures]
        around = around[:5] + around[-5:] if len(around) > 10 else around
        row = [np.kron(pictures[n], np.ones((3, 3), np.uint8)) for n in around]
        row += [np.zeros((108, 192), np.uint8)] * (10 - len(row))
        rows.append(np.hstack([np.pad(r, 2) for r in row]))
    if rows:
        Image.fromarray(np.vstack(rows)).save(path)


def dropouts(series):
    """(first, last + 1, usual, seen) of each run of 1 to MOST frames that differs from equal values on both sides."""
    edges = np.flatnonzero(np.diff(series)) + 1
    starts = np.r_[0, edges, len(series)]
    found = []
    for k in range(1, len(starts) - 2):
        a, b = starts[k], starts[k + 1]
        if b - a <= MOST and series[a - 1] == series[b]:
            found.append((a, b, int(series[b]), int(series[a])))
    return found


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("file")
    parser.add_argument("--at", type=float, nargs="*", default=[])
    parser.add_argument("--clock", action="store_true")
    parser.add_argument("--sheet")
    args = parser.parse_args()
    names, frames, made, pictures = read(args.file)
    if len(frames) < 3:
        raise SystemExit("fewer than 3 frames")
    clock = np.array([f[1] for f in frames])
    time = clock - clock[0]
    print(f"{len(frames)} frames, {time[-1]:.1f} s, {(len(frames) - 1) / time[-1]:.0f}/s"
          + (f", first frame at {clock[0]:.6f}" if args.clock else ""))
    step = np.diff(time) * 1000
    print("longest frames: " + ", ".join(f"{step[i]:.0f} ms at {time[i + 1]:.2f} s" for i in np.argsort(-step)[:8]))
    fresh = [m for m in made if m[2] >= 0]
    print(f"pipelines: {len(fresh)} compiled ({sum(m[2] for m in fresh):.0f} ms), {len(made) - len(fresh)} loaded ready-made; "
          f"ours {sum(m[3] for m in made):.0f} ms")
    for name, at, compiled, ours in sorted(fresh, key=lambda m: -m[2])[:12]:
        print(f"   {at - clock[0]:.3f} s: {name} compiled in {compiled:.1f} ms, ours {ours:.1f} ms")
    counts = np.zeros((len(names), len(frames)), np.int32)
    changed = defaultdict(list)
    for f, (_, _, _, draws) in enumerate(frames):
        for i, _, _, instances, constants, _ in draws:
            counts[i, f] += max(instances, 1)
            for reg, (state, first, second) in constants.items():
                if state == 1:
                    where = [k // 4 for k in range(0, len(first), 4) if first[k:k + 4] != second[k:k + 4]]
                    changed[names[i], reg, tuple(where)].append(f)
    light = [i for i, n in names.items() if "Light" in n]
    print("lighting passes (draws per frame: least, median, most):")
    for i in sorted(light, key=lambda i: names[i]):
        print(f"   {names[i]}: {counts[i].min()}, {np.median(counts[i]):.0f}, {counts[i].max()}")
    print("short dropouts:")
    events = [(a, b, names[i], usual, seen) for i in range(len(names)) for a, b, usual, seen in dropouts(counts[i])]
    noisy = Counter(e[2] for e in events)
    for a, b, name, usual, seen in sorted(events):
        if noisy[name] <= 12 or ("Light" in name and noisy[name] <= 40):
            print(f"   {time[a]:.3f} s, {b - a} frames ({1000 * (time[b] - time[a]):.0f} ms): {name} {usual} -> {seen}")
    if any(n > 12 for n in noisy.values()):
        print("   changing all the time: " + ", ".join(f"{n} ({c})" for n, c in noisy.most_common(12) if c > 12))
    if pictures:
        order = {f[0]: k for k, f in enumerate(frames)}
        changes = light_changes(pictures, [f[0] for f in frames])
        print(f"light in the {len(pictures)} pictures:" + ("" if changes else " no sudden changes"))
        for _, first, last, share, stops in sorted(changes, key=lambda c: c[1]):
            k = order[first]
            moved = np.linalg.norm(np.subtract(frames[k][2][:3], frames[max(k - 1, 0)][2][:3]))
            kind = f"flash, {last - first + 1} frames" if last is not None else "flip"
            print(f"   {time[k]:.3f} s: {kind}, {100 * share:.0f}% of the picture by {stops:+.1f} stops, camera moved {moved:.2f}")
            for f in range(max(1, k - 3), min(len(frames), k + 2)):
                turned = np.flatnonzero(counts[:, f] != counts[:, f - 1])
                parts = [f"{names[i]} {counts[i, f - 1]}->{counts[i, f]}" for i in turned if "Light" in names[i] or "EnvMap" in names[i]
                         or "ToneMap" in names[i]]
                if parts:
                    print(f"      frame {f - k:+d}: " + ", ".join(parts[:8]))
        if args.sheet:
            sheet(args.sheet, pictures, changes)
    print("constants overwritten before submission:" + ("" if changed else " none"))
    for (name, reg, where), at in sorted(changed.items(), key=lambda e: -len(e[1]))[:20]:
        print(f"   {name} b{reg}, floats {list(where)[:12]}: {len(at)} times, first at {time[at[0]]:.3f} s")
    for moment in args.at:
        f = int(np.argmin(np.abs(time - moment)))
        before = counts[:, max(0, f - 30):max(1, f - 5)]
        print(f"frame at {time[f]:.3f} s, camera {[round(v, 2) for v in frames[f][2][:3]]}, exposure {frames[f][2][3]:.3f}, "
              f"against the half second before:")
        usual = np.median(before, 1)
        for i in np.flatnonzero(counts[:, f] != usual):
            print(f"   {names[i]}: {usual[i]:.0f} -> {counts[i, f]}")


if __name__ == "__main__":
    main()
