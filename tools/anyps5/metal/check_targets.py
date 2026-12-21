"""Check packed MRT shaders loading consecutive float4s from a supplied buffer."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def main(exe, vertex, *fragments):
    if not 1 <= len(fragments) <= 8:
        raise ValueError("supply fragments exporting one through eight consecutive targets")
    with tempfile.TemporaryDirectory() as tmp:
        colors = [(i/8, -i/4, .25, .75) for i in range(8)]
        (Path(tmp)/"fragment.buffer.1").write_bytes(
            b"".join(struct.pack("<4f", *color) for color in colors))
        for count, fragment in enumerate(fragments, 1):
            output = subprocess.check_output([exe, vertex, fragment, tmp])
            expected = [color if i//8 + i%8 < 7 else (0.,)*4
                        for color in colors[:count] for i in range(64)]
            if list(struct.iter_unpack("<4f", output)) != expected:
                raise ValueError((fragment, count, "MRT readback mismatch"))
            print(f"{count} targets matched")


if __name__ == "__main__":
    main(*sys.argv[1:])
