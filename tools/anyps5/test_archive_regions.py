"""Synthetic invocation CLI regression checks. No archive files required."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def main(exe):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        binary = root/"pixel-test.bin"
        binary.write_bytes(struct.pack("<4I", 0x7e0602f2, 0xf800180f, 0x03030303, 0xbf810000))
        header = bytearray(152)
        struct.pack_into("<3I", header, 0, 0x34333231, 24, 88)
        struct.pack_into("<2I", header, 64, len(header), 16)
        header[90] = 1
        binary.with_suffix(".header").write_bytes(header)
        user = root/"user"
        user.write_bytes(struct.pack("<32I", 4096, *([0]*31)))
        data = root/"words"
        data.write_bytes(bytes(16))
        empty = root/"empty"
        empty.touch()

        def attempt(args, error):
            result = subprocess.run([exe, "--invocation", "--position-xyz", "--user", user,
                                     *args, root, binary], capture_output=True)
            if error:
                assert result.returncode and error in result.stderr, result.stderr
                assert not binary.with_suffix(".spv").exists()
            else:
                assert result.returncode == 0, result.stderr
                assert binary.with_suffix(".spv").read_bytes()[:4] == bytes.fromhex("03022307")

        attempt(["--wave32","--subgroup64"], b"usage:")
        attempt(["--region","1000x",data], b"hexadecimal")
        attempt(["--region","fffffffffffffff1",data], b"invalid guest region")
        attempt(["--region","1000",empty], b"invalid guest region")
        attempt(["--region","0x1000",data,"--region","100f",data], b"overlapping")
        attempt(["--subgroup64","--region","0x1000",data,"--region","1010",data], None)


if __name__ == "__main__":
    main(sys.argv[1])
