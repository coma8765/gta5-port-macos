"""Exercise offline PNG export using generated submissions only."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib

script, binaries, fixture = map(Path, sys.argv[1:])


def export(source, output, directory=binaries):
    return subprocess.run([sys.executable, script, "--bin-dir", directory, source, output],
                          capture_output=True, timeout=30)


def decode_png(data):
    """Decode the exporter's unfiltered RGBA8 subset and check every CRC."""
    assert data[:8] == b"\x89PNG\r\n\x1a\n"
    offset = 8
    compressed = bytearray()
    while offset < len(data):
        size, tag = struct.unpack_from(">I4s", data, offset)
        end = offset + 8 + size
        payload = data[offset + 8:end]
        assert zlib.crc32(tag + payload) == struct.unpack_from(">I", data, end)[0]
        if offset == 8:
            assert tag == b"IHDR"
            width, height, *format_fields = struct.unpack(">IIBBBBB", payload)
            assert format_fields == [8, 6, 0, 0, 0]
        elif tag == b"IDAT":
            compressed.extend(payload)
        else:
            assert tag == b"IEND" and not size and end + 4 == len(data)
            break
        offset = end + 4
    else:
        raise AssertionError("missing IEND")
    raw = zlib.decompress(compressed)
    stride = 1 + 4 * width
    assert len(raw) == stride * height and not any(raw[::stride])
    return width, height, b"".join(raw[i+1:i+stride] for i in range(0, len(raw), stride))


def generate(mode):
    return subprocess.check_output([fixture, mode], timeout=5)


with tempfile.TemporaryDirectory() as tmp:
    source, output = Path(tmp) / "capture.ps5s", Path(tmp) / "frame.png"
    for data in (b"PS5S", generate("color_short")):
        source.write_bytes(data)
        result = export(source, output)
        assert result.returncode == 1 and not output.exists(), result.stderr
        assert source.read_bytes() == data
    # The auditor itself exits successfully for this missing resource.
    audit = subprocess.check_output([binaries / "gpu_draw_audit", "--submission", source])
    assert b"status=incomplete" in audit and b"reason=incomplete" in result.stderr, result.stderr

    source.write_bytes(generate("replay"))
    assert export(source, output, tmp).returncode == 1 and not output.exists()
    # Keep the real audit and substitute a renderer with inconsistent output.
    (Path(tmp) / "gpu_draw_audit").symlink_to((binaries / "gpu_draw_audit").resolve())
    fake = Path(tmp) / "gpu_observed_metal"
    summary = ("offscreen draws=3 images=4 width=1 height=1 bytes=4 presented=false "
               "origin=generated queue=17 sequence=93 passes=2 verified=true")
    for report, pixels in ((summary, b"abc"), (summary.replace("width=1", "width=2"), b"abcd"),
                           (summary.replace("verified=true", "verified=false"), b"abcd"),
                           (summary.replace("sequence=93", "sequence=94"), b"abcd")):
        fake.write_text(f"#!/usr/bin/env python3\nimport sys\nprint({report!r}, file=sys.stderr)\n"
                        f"sys.stdout.buffer.write({pixels!r})\n")
        fake.chmod(0o700)
        result = export(source, output, tmp)
        assert result.returncode == 1 and b"stage=replay" in result.stderr and not output.exists()

    red = bytes((255, 0, 0, 255))
    blue = bytes((0, 0, 255, 127))
    rectangle = (red * 137 + blue * 183) * 71 + blue * (320 * 109)
    for mode, expected, evidence in (
        ("replay", red * (320 * 180), b"generated_control"),
        ("frame", rectangle, b"generated_control"),
        ("frame_tagged", rectangle, b"offline_replay"),
    ):
        data = generate(mode)
        source.write_bytes(data)
        result = export(source, output)
        if result.returncode == 77 and mode == "replay":
            assert not output.exists() and b"metal_unavailable" in result.stderr
            sys.exit(77)
        assert result.returncode == 0, result.stderr
        assert b"evidence=" + evidence in result.stdout.split() and b"presented=false" in result.stdout
        raw = subprocess.check_output([binaries / "gpu_observed_metal", "--submission", source,
                                       "--verify"], timeout=30)
        assert raw == expected, (mode, raw[:4], raw[-4:])
        assert decode_png(output.read_bytes()) == (320, 180, raw)
        assert source.read_bytes() == data
        output.unlink()

    output.write_bytes(b"keep")
    assert export(source, output).returncode == 1 and output.read_bytes() == b"keep"
    assert export(source, source).returncode == 1 and source.read_bytes() == data
