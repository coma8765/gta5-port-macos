"""Compare Metal output across independent generated guest and replay processes."""
import json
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


def diagnose(path, source="generated", **expected):
    result = subprocess.run([replay, path, "--diagnose"], capture_output=True, timeout=15)
    ok = "reason" not in expected
    expected.update(mode="offline_replay", presented=False, source=source, ok=ok)
    report = json.loads(result.stdout)
    if result.returncode != int(not ok) or not expected.items() <= report.items():
        raise RuntimeError(f"expected {expected}, got {report}, stderr={result.stderr!r}")


def checksum(data):
    return data + struct.pack("<I", zlib.crc32(data))


def check_headless(path):
    # Build an independent snapshot before any Metal or Unicorn availability checks.
    base = 0x100001000
    commands = [0xc0057600, 0, 0xff3c2814, 1, 0x2000, 1, 1, 0xc0012d00, 3, 2,
                0xc0064900, 7, 0, 0, 0, 0, 0, 0]
    vertex = [0x01030000, 0x01030100, 0x01030001]
    fragment = [0x7e0002ff, 0x3f800000, 0x020f0100]
    texture = bytes([220, 40, 60, 128, 20, 240, 60, 128, 20, 40, 220, 128, 255, 255, 255, 255])
    data = bytearray(struct.pack("<4s4IQI", b"PS5S", 1, 1, 1, 1, base + 64, 1))
    for start, words in [(256, commands), (340, vertex), (328, fragment)]:
        data += struct.pack(f"<QI{len(words)}I", base + start, len(words), *words)
    data += struct.pack("<QI", base + 4096, len(texture)) + texture
    path.write_bytes(checksum(data))
    diagnose(path, queue_id=1, sequence=1, submit_pc=base + 64, fence=7)

    # Retagging an otherwise identical fixture cannot grant live presentation credit.
    live = data.copy()
    struct.pack_into("<III", live, 8, 2, 19, 42)
    path.write_bytes(live + checksum(data)[-4:])
    diagnose(path, "unknown", reason="submission_crc_mismatch")
    path.write_bytes(checksum(live))
    diagnose(path, "live", queue_id=19, sequence=42, submit_pc=base + 64, fence=7)

    # Add failures in reverse order. Only the earliest is reported.
    for stage, payload, start, index, word, reason in [
        ("fragment", 152, 328, 2, 0xff0f0100, "unsupported_fragment_opcode"),
        ("vertex", 128, 340, 1, 0xff030100, "unsupported_vertex_opcode"),
        ("packet", 44, 256, 7, 0xc001ee00, "unsupported_operation"),
    ]:
        struct.pack_into("<I", live, payload + index * 4, word)
        path.write_bytes(checksum(live))
        diagnose(path, "live", stage=stage, reason=reason, operation=word,
                 sequence=42, queue_id=19, submit_pc=base + 64, word_offset=index,
                 word_address=base + start + index * 4,
                 **({"packet_opcode": 0xee} if stage == "packet" else {}))
        run(replay, path, reject=reason.encode())

    missing = data.copy()
    struct.pack_into("<Q", missing, 44 + 4 * 4, base + 4100)
    path.write_bytes(checksum(missing))
    diagnose(path, reason="missing_range", stage="packet", word_offset=0,
             packet_opcode=0x76, address=base + 4112, bytes=4)
    return checksum(data)


if len(sys.argv) == 2:
    replay = sys.argv[1]
    with tempfile.TemporaryDirectory() as temp:
        check_headless(Path(temp) / "headless")
    sys.exit(0)

record, replay, directory = sys.argv[1:]
with tempfile.TemporaryDirectory() as temp:
    snapshot = check_headless(Path(temp) / "headless")
    for variant, expected in (("A", [(120, 40, 60)]), ("B", [(35, 70, 45)]),
                              ("M", [(120, 40, 60), (40, 40, 140), (88, 48, 128)])):
        path = Path(temp) / variant
        original = run(record, directory, variant, path)
        image = (Path(directory) / f"draw{variant}.bin").read_bytes()
        check_records(path.read_bytes(), image, variant, len(expected))
        diagnose(path, sequence=len(expected), queue_id=1, fence=8 if variant == "B" else 6 + len(expected))
        raw = path.with_suffix(".ps5s")
        first = run(record, directory, variant, raw, "--submission")
        if first != original[:4096] or run(replay, raw) != first:
            raise RuntimeError(f"submission replay diverged for {variant}")
        if variant == "A" and raw.read_bytes() != snapshot:
            raise RuntimeError("submission snapshot differs from guest bytes")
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
    diagnose(path, sequence=3, reason="snapshot_conflict", offset=2)

    # A bad shader in the second draw must suppress the first draw's output too.
    shader = data[:-4]
    struct.pack_into("<I", shader, 16 + 192 + 40 + 72 + 8, 0xff0f0100)
    path.write_bytes(checksum(shader))
    diagnose(path, sequence=2, stage="fragment", reason="unsupported_fragment_opcode",
             word_offset=2, operation=0xff0f0100, word_address=0x100001000 + 352 + 72 + 8)
    run(replay, path, reject=b"unsupported_fragment_opcode offset=2")

    # Alter the final flip fence. First check the CRC, then exercise semantic validation.
    data[16 + 2 * 192 + 160 + 2 * 8 + 4] ^= 1
    path.write_bytes(data)
    run(replay, path, reject=b"capture_crc_mismatch")
    data[-4:] = struct.pack("<I", zlib.crc32(data[:-4]))
    path.write_bytes(data)
    run(replay, path, reject=b"sync_fence_mismatch offset=10")
