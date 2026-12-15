"""Independent PS5S fixtures for the read-only vertex attribute diagnostic."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib


table = 0x123400000100
base = 0x1234fffffff0
items = [struct.pack("<4I4B", 0x80000000, 0x7fc00000+i, i, 0x3f800000, i, 127, 128, 255)
         for i in range(6)]
records = b"".join(item + bytes([0xe0+i])*12 for i, item in enumerate(items))


def capture(origin=1, control=0x38fac, payload=records, extra=b""):
    # No rendering or GPU completion required for resource inspection.
    blob = bytearray(struct.pack("<4s4IQI", b"PS5S", 1, origin, 1, 1, 0x1000, 2))
    blob += struct.pack("<QI3I", 0x2000, 3, 0xc0012d00, 6, 2) + bytes(24)
    descriptors = struct.pack("<QIIQII", (32 << 48) | base, 6, 0x4dfac,
                              (32 << 48) | (base+16), 6, control) + extra
    for address, resource in [(base, payload), (table, descriptors)]:
        blob += struct.pack("<QI", address, len(resource)) + resource
    return blob + struct.pack("<I", zlib.crc32(blob))


with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / "vertices.ps5s"

    def run(blob, address, error=None, status=1):
        path.write_bytes(blob)
        result = subprocess.run([sys.argv[1], path, "--vertex-attributes", address],
                                capture_output=True, timeout=10)
        if error is None:
            if result.returncode or result.stdout != b"".join(items):
                raise RuntimeError(("expected six packed records", result.stderr))
        elif result.returncode != status or result.stdout or error not in result.stderr:
            raise RuntimeError(("unexpected diagnostic", address, result.returncode, result.stderr))

    run(capture(), hex(table))
    run(capture(origin=2), str(table))
    run(capture(control=0x01014fac), hex(table), b"unsupported_vertex_control")
    run(capture(payload=records[:-1]), hex(table), b"missing_range")
    run(capture(extra=b"x"), hex(table), b"invalid_vertex_descriptors")
    run(capture(), hex(table+4), b"missing_range")
    corrupt = capture()
    corrupt[-1] ^= 1
    run(corrupt, hex(table), b"submission_crc_mismatch")
    run(b"PS5G"+capture()[4:], hex(table), b"invalid_submission_magic")
    for invalid in ["", "0x", "-1", "+1", "0x10g", " 100", str(1 << 64)]:
        run(capture(), invalid, b"invalid_descriptor_address", 2)
