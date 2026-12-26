"""Shortlist private --capture-varied-flip P6 files for human review."""

import argparse
import hashlib
import json
from pathlib import Path
import re


def read_frame(path):
    data = path.read_bytes()
    header = re.match(rb"P6\n([1-9][0-9]{0,9}) ([1-9][0-9]{0,9})\n255\n", data)
    if not header:
        raise ValueError(f"{path}: expected indexed_varied_ppm P6 header")
    width, height = map(int, header.groups())
    if len(data) - header.end() != width * height * 3:
        raise ValueError(f"{path}: wrong RGB payload size")
    return width, height, hashlib.sha256(data).hexdigest(), data[header.end():]


def thumbnail(rgb, width, height):
    # Include every pixel, including partial edge tiles on odd-sized surfaces.
    cols, rows = min(width, 16), min(height, 9)
    result = []
    for y in range(rows):
        top, bottom = y * height // rows, (y + 1) * height // rows
        for x in range(cols):
            left, right = x * width // cols, (x + 1) * width // cols
            count = (bottom - top) * (right - left)
            for channel in range(3):
                total = 0
                for row in range(top, bottom):
                    start = (row * width + left) * 3 + channel
                    total += sum(rgb[start:start + (right - left) * 3:3])
                result.append(total / count)
    return result


def compare(paths, threshold):
    frames, candidates = [], []
    first, representatives = {}, {}
    for index, path in enumerate(paths, 1):
        width, height, digest, rgb = read_frame(path)
        solid = rgb.count(rgb[:3]) == width * height
        frame = dict(index=index, path=str(path), width=width, height=height,
                     sha256=digest, solid_rgb=list(rgb[:3]) if solid else None,
                     duplicate_of=first.get(digest))
        frames.append(frame)
        if digest in first:
            frame["status"] = "duplicate"
            continue
        first[digest] = index
        if solid:
            frame["status"] = "solid"
            continue
        view = thumbnail(rgb, width, height)
        group = representatives.setdefault((width, height), [])
        if group:
            distance, nearest = min(
                (sum(abs(a - b) for a, b in zip(view, other)) / len(view), number)
                for number, other in group)
            frame.update(nearest_candidate=nearest, mean_abs_delta=distance)
            if distance <= threshold:
                frame["status"] = "similar"
                continue
        frame["status"] = "candidate"
        candidates.append(index)
        group.append((index, view))
    return dict(threshold=threshold, candidates=candidates, frames=frames)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("frames", nargs="+", type=Path, help="P6 files in review order")
    parser.add_argument("--threshold", type=float, default=2.0,
                        help="maximum mean tile RGB difference for similar frames (default 2)")
    args = parser.parse_args()
    if not 0 <= args.threshold <= 255:
        parser.error("threshold must be between 0 and 255")
    try:
        report = compare(args.frames, args.threshold)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
