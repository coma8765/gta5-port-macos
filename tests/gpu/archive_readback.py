"""Compare named exports and attachments from private, validated archive modules."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def probe(*args):
    result = subprocess.run([sys.argv[1], *args], stdout=subprocess.PIPE, timeout=30)
    if result.returncode == 77:
        sys.exit(77)
    result.check_returncode()
    return result.stdout


def vertex(root, inputs):
    (inputs / "vertex.texture.0").write_bytes(bytes((0, 255, 0, 0)) * 64)
    for width in (4, 8):
        (inputs / "vertex.buffer.1").write_bytes(struct.pack("<6f3I", 1, 4, 2, 0, 1, 2, width, 4, 0))
        data = probe("--probe-vertex-wave", root / "primitive-1714219.spv", inputs)
        if len(data) != 48 * 64:
            raise ValueError("vertex stride or lane count")
        for lane in range(64):
            y, x = divmod(lane // 4, width)
            expected = struct.pack("<8f", 0, 1, 0, 0, (x + lane % 2 - 1) / 4,
                                   (y + lane // 2 % 2 - 2) / 2, 0.0002, 1)
            if data[lane * 48:lane * 48 + 32] != expected:
                raise ValueError(f"parameter or position at lane {lane}, width {width}")


def physical(root, inputs):
    # A single mapped page contains 32 identical 16-byte buffer descriptors.
    descriptor = struct.pack("<4I", 0x3000000, 1 << 20, 4096, 0x4dfac)
    (inputs / "vertex.buffer.3").write_bytes(bytes(4) + descriptor * 32)
    (inputs / "vertex.buffer.4").write_bytes(struct.pack("<4I3Q2I", 1, 1, 32, 0, 0x2000000,
                                                        0x2000200, 4, 1, 0))
    for slot in (2, 6):
        (inputs / f"vertex.buffer.{slot}").write_bytes(bytes(32768))
    for value, expected in ((1, 3), (2, 10)):
        (inputs / "vertex.buffer.1").write_bytes(struct.pack("<f", value) * 8192)
        data = probe("--probe-vertex-wave", root / "primitive-3989078.spv", inputs)
        if len(data) != 32 * 64 or any(p != (expected,) * 4 for p in struct.iter_unpack("<4f16x", data)):
            raise ValueError(f"physical position for input {value}")


def fragment(root, inputs):
    (inputs / "fragment.texture.0").write_bytes(bytes((255, 0, 0, 255)) * 512)
    expected = b"".join(bytes(16) if x + y < 7 else struct.pack("<4f", .25, .5, .75, 1)
                        for y in range(8) for x in range(8))
    expected += struct.pack("<f", 1) * 64
    for base in (0, 60):
        data = probe("--probe-spirv", "--wave-quad", str(base), "--clear-sentinel",
                     root / "zero.spv", root / "pixel-3152466.spv", inputs)
        if data != expected:
            raise ValueError(f"color or depth at quad base {base}")


for case in (vertex, physical, fragment):
    with tempfile.TemporaryDirectory() as temporary:
        case(Path(sys.argv[2]), Path(temporary))
