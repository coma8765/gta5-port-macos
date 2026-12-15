"""Independent PS5S writer and pixel oracle for the generated compute/draw ABI."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib


def words(*values):
    return struct.pack(f"<{len(values)}I", *values)


def capture(*, origin=1, count=4, mask=0xff, output=0x5000, target_size=4096,
            shader=0x05000001, tail=(), source=220, extra=(), flags=0x41):
    # High words are significant for both program and resource bindings.
    base = 1 << 32
    commands = words(
        0xc0067600, 14, 0x3000, 1, 0x4000, 1, 0x5000, 1,
        0xc0031500, count, 1, 1, flags,
        0xc0057600, 0, 0xff3c2814, 1, output, 1, 1,
        0xc0067600, 8, 0x1000, 1, 0x2000, 1, 0x6000, 1,
        *extra, 0xc0012d00, 3, 2, *tail)
    vertex = words(0x01030000, 0x01030100, 0x01030001)
    fragment = words(0x7e0002ff, 0x3f000000, 0x020f0100)
    compute = words(0x7e0002ff, mask, shader)
    pixels = bytes([255-source, 40, 60, 128, 235, 240, 60, 128,
                    235, 40, 220, 128, 0, 255, 255, 255])
    data = bytearray(struct.pack("<4s4IQI", b"PS5S", 1, origin, 1, 1, base+64, 4))
    for address, program in [(0x100, commands), (0x1000, vertex), (0x2000, fragment)]:
        data += struct.pack("<QI", base+address, len(program)//4) + program
    for address, resource in [(0x3000, compute), (0x4000, pixels),
                              (0x5000, bytes(16)), (0x6000, bytes(target_size))]:
        data += struct.pack("<QI", base+address, len(resource)) + resource
    return data + words(zlib.crc32(data))


def run(path, data, reject=None):
    path.write_bytes(data)
    result = subprocess.run([sys.argv[1], path, "--compute-draw"],
                            capture_output=True, timeout=20)
    if reject:
        if result.returncode != 1 or result.stdout or reject not in result.stderr:
            raise RuntimeError(f"expected {reject!r} without pixels, got {result.stderr!r}")
    elif result.returncode == 77:
        sys.exit(77)
    elif result.returncode or len(result.stdout) != 4096:
        raise RuntimeError(f"expected one RGBA8 target, got {result.stderr!r}")
    return result.stdout


with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "mixed.ps5s"
    first = run(path, capture())
    if first != run(path, capture()):
        raise RuntimeError("nondeterministic replay")
    for y in range(32):
        for x in range(32):
            if x + y == 31:
                continue  # Ignore the shared edge.
            expected = (20, 40, 60, 255)
            if x + y < 31:
                expected = ((15, 80, 45, 255) if x >= 16 else
                            (15, 30, 85, 255) if y >= 16 else (65, 30, 45, 255))
            offset = 4 * (y*32 + x)
            actual = first[offset:offset+4]
            if any(abs(a-b) > int(x+y < 31) for a, b in zip(actual, expected)):
                raise RuntimeError((x, y, actual, expected))
    if abs(run(path, capture(source=100))[0] - 35) > 1:
        raise RuntimeError("input update lost")
    if abs(run(path, capture(mask=0))[0] - 19) > 1:
        raise RuntimeError("compute mask ignored")
    run(path, capture(origin=2), b"generated_only")
    run(path, capture(count=5), b"dispatch_size")
    run(path, capture(flags=0x61), b"unsupported_dispatch")
    run(path, capture(output=0x4000), b"texture_dependency")
    run(path, capture(target_size=4095), b"resource_size")
    run(path, capture(shader=0), b"unsupported_compute_store offset=2")
    run(path, capture(extra=(0xc0017600, 9, 0)), b"shader_binding")
    run(path, capture(extra=(0xc0017600, 12, 0x6100)), b"missing_range")
    run(path, capture(tail=(0xc0012d00, 3, 2)), b"workload_order")
    run(path, capture(extra=(0xc0017600, 7, 1)), b"offset=28")
    run(path, capture(extra=(0xc0036300, 0x5000, 1, 0x80000000, 1)), b"table_dependency")

    if len(sys.argv) == 3:
        output = Path(sys.argv[2])
        output.mkdir(exist_ok=True)
        (output / "mixed.ps5s").write_bytes(capture())
        (output / "mixed.rgba").write_bytes(first)
        # Serialize the unmodified RGBA8 rows with PNG filter type zero.
        def chunk(kind, payload):
            return (struct.pack(">I", len(payload)) + kind + payload +
                    struct.pack(">I", zlib.crc32(kind + payload)))

        header = struct.pack(">2I5B", 32, 32, 8, 6, 0, 0, 0)
        rows = b"".join(b"\0" + first[i:i+128] for i in range(0, len(first), 128))
        (output / "mixed.png").write_bytes(
            b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) +
            chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))
