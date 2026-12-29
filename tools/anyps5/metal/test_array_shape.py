"""Cross-check the MSL texture type and ABI for generated fragment reads."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def module(array):
    # SPIR-V 1.3. Fetch at the origin from a single descriptor. An array
    # layer changes the coordinate width, never the descriptor count.
    words = [0x07230203, 0x00010300, 0, 18, 0]

    def emit(op, *args):
        words.extend([(len(args) + 1) << 16 | op, *args])

    emit(17, 1)
    emit(14, 0, 1)
    emit(15, 4, 9, 0x6e69616d, 0, 8)
    emit(16, 9, 7)
    emit(71, 7, 34, 0)
    emit(71, 7, 33, 68)
    emit(71, 8, 30, 0)
    emit(19, 1)
    emit(33, 2, 1)
    emit(22, 3, 32)
    emit(23, 4, 3, 4)
    emit(25, 5, 3, 1, 0, int(array), 0, 1, 0)
    emit(32, 6, 0, 5)
    emit(59, 6, 7, 0)
    emit(32, 11, 3, 4)
    emit(59, 11, 8, 3)
    emit(21, 12, 32, 1)
    emit(23, 13, 12, 3 if array else 2)
    emit(43, 12, 14, 0)
    emit(46, 13, 15)
    emit(54, 1, 9, 0, 2)
    emit(248, 10)
    emit(61, 5, 16, 7)
    emit(95, 4, 17, 16, 15, 2, 14)
    emit(62, 8, 17)
    emit(253)
    emit(56)
    return struct.pack(f"<{len(words)}I", *words)


with tempfile.TemporaryDirectory() as folder:
    for array, shape in ((False, "2d"), (True, "2d_array")):
        spv = Path(folder) / f"{shape}.spv"
        msl, abi = spv.with_suffix(".metal"), spv.with_suffix(".json")
        spv.write_bytes(module(array))
        if len(sys.argv) == 3:
            subprocess.run([sys.argv[2], "--target-env", "vulkan1.1", spv], check=True)
        subprocess.run([sys.argv[1], spv, "fragment", msl, abi], check=True)
        resource, = json.loads(abi.read_text())["resources"]
        if (resource["shape"] != shape or resource["count"] != 1 or resource["binding"] != 68
                or resource["sample_scalar"] != "float" or f"texture{shape}<float" not in msl.read_text()):
            raise AssertionError("fragment image shape disagrees with MSL")
