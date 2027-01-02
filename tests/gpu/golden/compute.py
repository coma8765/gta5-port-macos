"""Local compute inventory and isolated uint4 dispatch checks."""
import argparse
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

import check


def inventory(probe, image, folder):
    """Keep folder alive while using the returned full allocation paths."""
    options = argparse.Namespace(inputs=[image], stage=None, inventory_only=False,
                                 probe=probe, timeout=30)
    shaders, sources, _ = check.analyzer.discover(options, folder, {})
    if len(sources) != 1 or sources[0][3] != "ok":
        raise ValueError("embedded shader extraction failed")
    check.inventory((s.stage, s.digest, s.refs) for s in shaders)
    return {s.digest: s for s in shaders if s.stage == "compute"}


def verify(runner, programs, digest, submission, address, records):
    """Check a PS5S against an inventory row and independent uint4 records."""
    program = programs[digest]
    if program.stage != "compute" or program.digest != digest:
        raise ValueError("wrong inventory row")
    return _run(runner, digest, submission, address, records)


def _run(runner, digest, submission, address, records):
    payload = struct.pack("<Q", address) + b"".join(struct.pack("<4I", *r) for r in records)
    result = subprocess.run([runner, "--case", digest, submission], input=payload,
                            timeout=60, capture_output=True)
    if result.returncode == 77:
        return "unavailable"
    if result.returncode:
        raise ValueError(result.stderr.decode().strip())
    return "verified"


def control(runner):
    # Run the same PS5S and typed comparison interface used by local cases.
    raw = subprocess.check_output([runner, "--fixture"], timeout=10)
    identity, packet = raw.split(b"\n", 1)
    digest = identity.decode()
    with tempfile.TemporaryDirectory() as folder:
        path = Path(folder) / "control.ps5s"
        path.write_bytes(packet)
        # X and W are exchanged by the alternate generated kernel.
        records = [(3, 0xffffffff, 2, 0x7fc01234)] * 128

        def run():
            return _run(runner, digest, path, 0x234567900000, records)

        if run() == "unavailable":
            print("Metal unavailable")
            return 77
        records[-1] = (*records[-1][:3], 0x7fc01235)
        try:
            run()
        except ValueError as error:
            if str(error) != "wrong_output":
                raise
        else:
            raise ValueError("incorrect final word accepted")
        print("128 uint4 records verified, incorrect last word rejected, AW executions=0")
    return 0


def main():
    if sys.argv[1] == "--control":
        return control(Path(sys.argv[2]))
    image = os.environ.get("AW")
    if not image:
        print("Set AW to check compute inventory")
        return 77
    probe, runner = map(Path, sys.argv[1:])
    with tempfile.TemporaryDirectory() as folder:
        programs = inventory(probe, Path(image), Path(folder))
        # No real dispatch cases in this suite. Every row must reject
        # attribution of the generated control, even with valid commands.
        subprocess.run([runner, "--inventory"], input="\n".join(programs),
                       text=True, check=True, timeout=30)


if __name__ == "__main__":
    sys.exit(main())
