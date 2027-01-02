"""Generated direct queue controls, with optional pinned compiler checks."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from anyps5.frame_manifest import entry_point, require
from test_shader_1663 import request


def check_module(path, validator, local, store):
    # Independent test oracle. The shared publication gate in #2544 still
    # admits graphics stages only.
    blob = path.read_bytes()
    subprocess.run([validator, "--target-env", "vulkan1.1", path], check=True)
    require(path.read_bytes() == blob, "compute module changed during validation")
    entry_point(blob, 5)  # GLCompute
    words = struct.unpack(f"<{len(blob) // 4}I", blob)
    cursor = 5
    sizes, stores = [], []
    while cursor < len(words):
        count, opcode = divmod(words[cursor], 65536)
        args = words[cursor + 1:cursor + count]
        if opcode == 15:  # OpEntryPoint
            entry = args[1]
        elif opcode == 16 and args[1] == 17:  # OpExecutionMode LocalSize
            sizes.append((args[0], args[2:]))
        elif opcode in (62, 99):  # OpStore, OpImageWrite
            stores.append(opcode)
        cursor += count
    require(sizes == [(entry, local)], "wrong compute local size")
    require(stores == ([] if store is None else [store]), "wrong compute store")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        fixture = root / "linked.ps5c"
        fixture.write_bytes(request())
        subprocess.run([sys.argv[1], fixture], check=True)
        if len(sys.argv) == 3:
            check_module(root / "buffer.spv", sys.argv[2], (8, 1, 1), 62)
            check_module(root / "image.spv", sys.argv[2], (8, 4, 1), 99)
            check_module(root / "linked.spv", sys.argv[2], (8, 4, 1), None)
