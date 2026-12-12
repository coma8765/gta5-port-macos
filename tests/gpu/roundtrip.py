"""Compare Metal output across independent generated guest and replay processes."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib


def run(*args, reject=None):
    result = subprocess.run(args, capture_output=True, timeout=15)
    if result.returncode == 77:
        sys.exit(77)
    if reject:
        if result.returncode != 1 or result.stdout or reject not in result.stderr:
            raise RuntimeError(f"expected {reject!r} without output, got {result.stderr!r}")
    elif result.returncode:
        raise RuntimeError(result.stderr.decode())
    return result.stdout


def check_records(data, image, variant, count):
    # Cross-check the binary format against the assembled fixture, independently
    # of the C++ reader. All three guest programs place records at offset 256.
    base = 0x200001000 if variant == "B" else 0x100001000
    if len(data) != 20 + count * 192 or data[:16] != struct.pack("<4sIII", b"PS5G", 1, 1, count):
        raise RuntimeError("unexpected capture header")
    if struct.unpack("<I", data[-4:])[0] != zlib.crc32(data[:-4]):
        raise RuntimeError("invalid checksum")
    for i in range(count):
        start = 256 + 96 * i
        texture = 4096 + (16 if i == 2 else 0)
        fence = 8 if variant == "B" else 7 + i
        record = struct.pack("<5Q", base + 64, base + 96, base + start, base + start + 72,
                             base + texture)
        record += image[start:start + 96] + image[texture:texture + 16]
        record += struct.pack("<Q", 2 if i == 2 else 1)
        record += b"".join(struct.pack("<II", kind, fence) for kind in range(1, 5))
        if data[16 + 192 * i:16 + 192 * (i + 1)] != record:
            raise RuntimeError(f"incorrect {variant} capture record {i}")


record, replay, directory = sys.argv[1:]
with tempfile.TemporaryDirectory() as temp:
    for variant, expected in (("A", [(120, 40, 60)]), ("B", [(35, 70, 45)]),
                              ("M", [(120, 40, 60), (40, 40, 140), (88, 48, 128)])):
        path = Path(temp) / variant
        original = run(record, directory, variant, path)
        image = (Path(directory) / f"draw{variant}.bin").read_bytes()
        check_records(path.read_bytes(), image, variant, len(expected))
        if len(original) != len(expected) * 4096:
            raise RuntimeError("wrong readback length")
        for i, rgb in enumerate(expected):
            pixel = original[i * 4096:i * 4096 + 4]
            if any(abs(a - b) > 1 for a, b in zip(pixel, (*rgb, 255))):
                raise RuntimeError(f"unexpected {variant} frame {i} sample {pixel!r}")
        for _ in range(2):
            if run(replay, path) != original:
                raise RuntimeError(f"replay diverged for {variant}")

    # The last capture is M. Check canonical encoding across fresh sessions.
    duplicate = Path(temp) / "second"
    if run(record, directory, "M", duplicate) != original or duplicate.read_bytes() != path.read_bytes():
        raise RuntimeError("non-deterministic capture")
    data = bytearray(path.read_bytes())
    run(record, directory, "A", path, reject=b"capture_create_failed")
    if path.read_bytes() != data:
        raise RuntimeError("existing capture overwritten")

    # Give the final shader the same address as the differing command bytes.
    alias = data.copy()
    last = 16 + 2 * 192
    alias[last + 24:last + 32] = alias[last + 16:last + 24]
    alias[-4:] = struct.pack("<I", zlib.crc32(alias[:-4]))
    path.write_bytes(alias)
    run(replay, path, reject=b"snapshot_conflict offset=2")

    # Alter the final flip fence. First check the CRC, then exercise semantic validation.
    data[16 + 2 * 192 + 160 + 2 * 8 + 4] ^= 1
    path.write_bytes(data)
    run(replay, path, reject=b"capture_crc_mismatch")
    data[-4:] = struct.pack("<I", zlib.crc32(data[:-4]))
    path.write_bytes(data)
    run(replay, path, reject=b"sync_fence_mismatch offset=10")
