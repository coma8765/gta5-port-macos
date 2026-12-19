"""Verify ordered export against the packet stream and the paired entry point."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


from frame_manifest import verify


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exporter", type=Path)
    parser.add_argument("capture", type=Path)
    parser.add_argument("validator", type=Path)
    args = parser.parse_args()
    os.umask(0o077)
    env = dict(os.environ, ANYPS5_NO_SHADER_CACHE="1")
    data = args.capture.read_bytes()
    with tempfile.TemporaryDirectory() as work:
        out = Path(work) / "frame"
        command = [args.exporter.resolve(), "--frame", args.capture.resolve(), out]
        result = subprocess.run(command, env=env, capture_output=True)
        manifest = verify(data, out, args.validator.resolve())
        supported = manifest["draw_count"] > 0 and manifest["available_pairs"] == manifest["draw_count"]
        assert result.returncode == (0 if supported else 3)
        original = (out / "frame.json").read_bytes()
        assert subprocess.run(command, env=env, capture_output=True).returncode == 1
        assert (out / "frame.json").read_bytes() == original
        corrupted = Path(work) / "corrupted.ps5s"
        corrupted.write_bytes(data[:-1] + bytes([data[-1] ^ 1]))
        bad = Path(work) / "bad"
        assert subprocess.run([command[0], "--frame", corrupted, bad], env=env, capture_output=True).returncode == 1
        assert not bad.exists()
        first = manifest["draws"][0]
        if "pair_id" in first:
            pair = Path(work) / "pair"
            subprocess.run([command[0], "--pair", command[2], pair], env=env, check=True, capture_output=True)
            for stage in ("vertex", "fragment"):
                assert (pair / f"{stage}.spv").read_bytes() == (out / first[stage]["module"]).read_bytes()
                assert (pair / f"{stage}.json").read_bytes() == (out / first[stage]["reflection"]).read_bytes()
        print(f"verified draws={manifest['draw_count']} compiled_pairs={manifest['compiled_pairs']} "
              f"unique_modules={manifest['unique_modules']}")


if __name__ == "__main__":
    main()
