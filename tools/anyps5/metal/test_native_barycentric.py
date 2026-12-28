"""Translate a generated fragment input without requiring a GPU or a guest."""

import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def module(builtin):
    # SPIR-V 1.3 fragment: read a vec3, store it unchanged to color 0.
    words = [0x07230203, 0x00010300, 0, 12, 0]

    def emit(op, *args):
        words.extend([(len(args) + 1) << 16 | op, *args])

    def string(text):
        data = text.encode()
        return struct.unpack("<" + "I" * (len(data) // 4 + 1), data + bytes(4 - len(data) % 4))

    emit(17, 1)  # Shader
    if builtin:
        emit(17, 5284)  # FragmentBarycentricKHR
        emit(10, *string("SPV_KHR_fragment_shader_barycentric"))
    emit(14, 0, 1)  # Logical GLSL450
    emit(15, 4, 9, *string("main"), 7, 8)
    emit(16, 9, 7)  # OriginUpperLeft
    emit(5, 7, *string("gl_BaryCoordKHR"))  # The name alone must never qualify.
    emit(71, 7, 11 if builtin else 30, builtin)  # BuiltIn or Location
    emit(71, 8, 30, 0)
    emit(19, 1)  # void
    emit(33, 2, 1)  # function
    emit(22, 3, 32)  # float
    emit(23, 4, 3, 3)  # vec3
    emit(32, 5, 1, 4)
    emit(32, 6, 3, 4)
    emit(59, 5, 7, 1)
    emit(59, 6, 8, 3)
    emit(54, 1, 9, 0, 2)
    emit(248, 10)
    emit(61, 4, 11, 7)
    emit(62, 8, 11)
    emit(253)
    emit(56)
    return struct.pack("<" + "I" * len(words), *words)


def main():
    with tempfile.TemporaryDirectory() as folder:
        for builtin in (5286, 5287, 0):
            spv = Path(folder) / f"{builtin}.spv"
            msl, abi = spv.with_suffix(".metal"), spv.with_suffix(".json")
            spv.write_bytes(module(builtin))
            if len(sys.argv) == 3:
                subprocess.run([sys.argv[2], "--target-env", "vulkan1.1", spv], check=True)
            result = subprocess.run([sys.argv[1], spv, "fragment", msl, abi], capture_output=True)
            if builtin == 5287:  # BaryCoordNoPerspKHR
                if not result.returncode or b"unsupported_native_barycentric" not in result.stderr:
                    raise AssertionError("linear coordinates accepted")
                continue
            result.check_returncode()
            reflection = json.loads(abi.read_bytes())
            native = "[[barycentric_coord, center_perspective]]" in msl.read_text()
            if builtin:
                if reflection.get("native_barycentric") is not True or reflection["inputs"] or not native:
                    raise AssertionError("native smooth builtin lost")
            elif "native_barycentric" in reflection or len(reflection["inputs"]) != 1 or native:
                raise AssertionError("named varying mistaken for native builtin")


if __name__ == "__main__":
    main()
