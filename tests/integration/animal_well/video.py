"""Export saved PS5 live captures to a silent timestamped VFR MP4.

The footer reports elapsed monotonic milliseconds at retirement, relative to
the first RT_FRAME, even in a timelapse. Missing captures hold the preceding
image and its timestamp. A logged transition to zero nonblack pixels starts
a black interval. Original RGBA and compressed observations are read-only.
"""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import zlib


WIDTH, HEIGHT = 1280, 720
RAW_BYTES = 3840 * 2160 * 4
# Five-bit rows, enlarged 3x in a separate footer outside the captured image.
FONT = {
    "0": (14,17,19,21,25,17,14), "1": (4,12,4,4,4,4,14),
    "2": (14,17,1,2,4,8,31), "3": (30,1,1,14,1,1,30),
    "4": (2,6,10,18,31,2,2), "5": (31,16,16,30,1,1,30),
    "6": (6,8,16,30,17,17,14), "7": (31,1,2,4,8,8,8),
    "8": (14,17,17,14,17,17,14), "9": (14,17,17,15,1,2,12),
    "F": (31,16,16,30,16,16,16), "R": (30,17,17,30,20,18,17),
    "A": (14,17,17,31,17,17,17), "M": (17,27,21,21,17,17,17),
    "E": (31,16,16,30,16,16,31), "S": (15,16,16,14,1,1,30),
    "X": (17,17,10,4,10,17,17), ".": (0,0,0,0,0,6,6), " ": (0,)*7,
}


def footer(sequence, elapsed_ms, speed):
    background = bytes((14, 20, 30))
    data = bytearray(background * WIDTH * 40)
    for text, left, color in [(f"FRAME {sequence}", 24, bytes((141, 225, 228))),
                              (f"{speed:g}X".upper(), 570, bytes((178, 190, 203))),
                              (f"{elapsed_ms} MS", -1, bytes((246, 248, 251)))]:
        if left < 0:
            left = WIDTH - 24 - len(text) * 18
        for i, char in enumerate(text):
            for y, bits in enumerate(FONT[char]):
                for x in range(5):
                    if bits & (16 >> x):
                        for dy in range(3):
                            p = 3 * ((9 + y * 3 + dy) * WIDTH + left + 18 * i + 3 * x)
                            data[p:p + 9] = color * 3
    return data


def pixels(run, sequence):
    folder = run / "observations" / str(sequence)
    compact = folder / "pixels.z"
    raw = folder / "selected-flip.rgba"
    checksum = folder / "hash"
    expected = None
    if compact.is_file():
        if not checksum.is_file() or compact.stat().st_size > RAW_BYTES + 65536:
            raise ValueError(f"invalid compact capture {folder}")
        decoder = zlib.decompressobj()
        data = decoder.decompress(compact.read_bytes(), RAW_BYTES + 1)
        if not decoder.eof or decoder.unused_data:
            raise ValueError(f"incomplete or trailing compressed data in {folder}")
        expected = checksum.read_text().strip()
    else:
        if raw.is_file():
            expected = json.loads((folder / "flip-lifecycle.json").read_bytes())["rgba_sha256"]
        else:
            raw = run / "samples" / f"{sequence}.rgba"
        if not raw.is_file():
            return None
        if raw.stat().st_size != RAW_BYTES:
            raise ValueError(f"invalid frame size {raw}")
        data = raw.read_bytes()
    if len(data) != RAW_BYTES:
        raise ValueError(f"invalid decompressed size for {folder}")
    if expected is not None and hashlib.sha256(data).hexdigest() != expected:
        raise ValueError(f"SHA-256 mismatch for {folder}")
    # Sample the centre pixel of each 3x3 block without interpolating pixel art.
    rows = memoryview(data)
    strip = b"".join(rows[y*15360:(y+1)*15360] for y in range(1, 2160, 3))
    rgb = bytearray(WIDTH * HEIGHT * 3)
    for channel in range(3):
        rgb[channel::3] = strip[4+channel::12]
    return rgb


def chunk(tag, data):
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data))


def save_frame(path, rgb, label):
    header = struct.pack(">IIBBBBB", WIDTH, HEIGHT + 40, 8, 2, 0, 0, 0)
    data = memoryview(rgb + label)
    stride = WIDTH * 3
    scan = b"".join(b"\0" + data[i:i+stride] for i in range(0, len(data), stride))
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
                     + chunk(b"IDAT", zlib.compress(scan, 1)) + chunk(b"IEND", b""))


def timeline(run, work, speed):
    origin = previous = last_sequence = None
    black = False
    frames = []
    with (run / "live.log").open(errors="replace") as log:
        for line in log:
            if not line.startswith("RT_FRAME "):
                continue
            row = json.loads(line[9:])
            seq, ns = row["sequence"], row["retire_ns"]
            if (row["clock"] != "monotonic" or row["status"] != "gpu_completed"
                    or type(seq) is not int or type(ns) is not int or seq < 1
                    or (previous is not None and (ns <= previous or seq <= last_sequence))):
                raise ValueError(f"invalid frame timing at sequence {seq}")
            if origin is None:
                origin = ns
            previous, last_sequence = ns, seq
            rgb = pixels(run, seq)
            if rgb is None:
                if row["nonblack_pixels"] != 0 or black:
                    continue
                rgb = bytearray(WIDTH * HEIGHT * 3)
            black = row["nonblack_pixels"] == 0
            elapsed_ms = (ns - origin + 500000) // 1000000
            pts = round((ns - origin) / (1000000 * speed))
            if frames and pts <= frames[-1][0]:
                raise ValueError("speed exceeds millisecond timestamp resolution")
            if not frames and pts:
                raise ValueError("first visible frame has no capture or black predecessor")
            filename = f"{seq}.png"
            save_frame(work / filename, rgb, footer(seq, elapsed_ms, speed))
            frames.append((pts, filename))
    if not frames:
        raise ValueError("no captured RT_FRAME records")
    end = round((previous - origin) / (1000000 * speed))
    if end > frames[-1][0]:
        frames.append((end, frames[-1][1]))
    with (work / "frames.txt").open("w") as manifest:
        manifest.write("ffconcat version 1.0\n")
        for i, (pts, name) in enumerate(frames):
            manifest.write(f"file {name}\noption framerate 1000\n")
            if i + 1 < len(frames):
                manifest.write(f"duration {(frames[i+1][0]-pts)/1000:.3f}\n")
    return [pts for pts, _ in frames]


def export(run, output, speed=1):
    """Write a new MP4, refusing overwrite. Return the verified frame count."""
    run, output = Path(run).resolve(strict=True), Path(output).absolute()
    if not math.isfinite(speed) or not 0.01 <= speed <= 1000 or output.suffix.lower() != ".mp4":
        raise ValueError("expected 0.01–1000x speed and an .mp4 output")
    if output.exists() or output.is_symlink():
        raise FileExistsError(output)
    with tempfile.TemporaryDirectory(prefix="capture-video-", dir=output.parent) as tmp:
        work = Path(tmp)
        times = timeline(run, work, speed)
        subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-xerror", "-f", "concat",
                        "-safe", "0", "-i", "frames.txt", "-an", "-fps_mode", "vfr",
                        "-c:v", "libx264", "-threads", "3", "-preset", "veryfast", "-crf", "16",
                        "-bf", "0", "-pix_fmt", "yuv420p", "-video_track_timescale", "1000",
                        "-movflags", "+faststart", "output.mp4"], cwd=work, check=True)
        probe = subprocess.check_output(["ffprobe", "-v", "error", "-select_streams", "v:0",
                                         "-show_entries", "packet=pts", "-of", "csv=p=0",
                                         "output.mp4"], cwd=work, text=True)
        if [int(value) for value in probe.splitlines()] != times:
            raise ValueError("encoded timestamps diverged from capture timing")
        os.link(work / "output.mp4", output)
        return len(times)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--run", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--speed", type=float, default=1)
    args = parser.parse_args()
    print(f"Verified {export(args.run, args.output, args.speed)} timestamped frames in {args.output}")
