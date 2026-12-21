"""Verify known triangle, load, full-sample and inverse-alpha programs supplied by the caller."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def main(exe, vertex, load, sample, inverse_alpha):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)

        def draw(pixel, expected):
            result = subprocess.run([exe, vertex, pixel, root], capture_output=True)
            if result.returncode == 77:
                sys.exit(77)
            if result.returncode:
                raise RuntimeError(result.stderr.decode())
            if len(result.stdout) != 1024:
                raise RuntimeError("expected 64 float4 pixels")
            for i, value in enumerate(struct.iter_unpack("<4f", result.stdout)):
                x, y = i % 8, i // 8
                reference = expected(x, y) if x+y < 7 else (0.,)*4
                if value != reference:
                    raise ValueError((pixel, x, y, value, reference))

        for color in [(0.25, 0.75, -0.5, 1.), (0., 0.125, 0.25, 0.75)]:
            (root/"fragment.buffer.1").write_bytes(struct.pack("<4f", *color))
            draw(load, lambda x, y: color)
        for phase in [0, 1]:
            def texel(x, y):
                return ((x+phase) % 2, y % 2, x//4, (y//4+phase) % 2)
            texture = bytes(255*c for y in range(8) for x in range(8) for c in texel(x, y))
            (root/"fragment.texture.0").write_bytes(texture)
            draw(sample, texel)
            draw(inverse_alpha, lambda x, y: (*texel(x, y)[:3], 1-texel(x, y)[3]))
    print("6 draws, 384 RGBA32Float pixels matched")


if __name__ == "__main__":
    main(*sys.argv[1:])
