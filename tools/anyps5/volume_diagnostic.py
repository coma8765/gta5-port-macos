"""Generated volume draw for a separately authorized Metal session only.

Run python3 -B tools/anyps5/volume_diagnostic.py --metal PATH_TO_GPU_REPLAY
with the optional archive renderer from docs/testing/METAL.md. No game inputs.
"""
import argparse
import struct

from archive_fixture import submission, words
from test_archive_replay import run, vertex

# Move s12:s14 to v0:v2, sample RGBA at LOD zero, wait and export v0:v3.
PIXEL = words(0x7e00020c, 0x7e02020d, 0x7e04020e, 0xf09c0f10, 0x00400000,
              0xbf8c3f70, 0xf800180f, 0x03020100, 0xbf810000)
RED = (1., 0., 0., 1.)
GREEN = (0., 1., 0., 1.)
# Off-center coordinates distinguish nearest from interpolation. Wrapping
# either out-of-range coordinate would select the opposite slice.
CASES = ((2, -0.25, RED), (2, 0.375, RED), (2, 0.625, GREEN),
         (2, 1.25, GREEN), (1, 1.25, RED))


def fixture(depth, z):
    # 2x2 RGBA8 with a single colored texel at (1,1) in each padded plane.
    data = bytearray(512 * depth)
    data[260:264] = bytes((255, 0, 0, 255))
    if depth == 2:
        data[772:776] = bytes((0, 255, 0, 255))
    image = [0x700, 0x43800000, 0x80004000, 0xa0000fac, depth-1, 0, 0, 0]
    sampler = [0x92, 0x00fff000, 0x05000000, 0]
    xyz = struct.unpack("<3I", struct.pack("<3f", 0.625, 0.625, z))
    return image + sampler + list(xyz), bytes(data)


def draw(depth, z):
    user, data = fixture(depth, z)
    return submission(vertex(), PIXEL, bytes(32), mode=9, pixel_user=user,
                      resources=[(0x70000, data)])


def check_pixels(pixels, color):
    if len(pixels) != 64:
        raise ValueError(f"expected 64 pixels, received {len(pixels)}")
    for i, value in enumerate(pixels):
        expected = color if i//8 > i%8 else (0.,)*4
        if value != expected:
            raise ValueError(f"pixel {i} expected {expected}, received {value}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--metal", required=True, metavar="GPU_REPLAY", help="run generated draws on Metal")
    args = parser.parse_args()
    for depth, z, color in CASES:
        pixels = run(args.metal, draw(depth, z))
        print(f"depth={depth} z={z} sampled={pixels[56] if len(pixels) == 64 else 'invalid extent'}")
        check_pixels(pixels, color)
