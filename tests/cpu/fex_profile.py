"""Exercise real FEX compilation and profile reuse without a guest image."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def run(binary, path):
    result = subprocess.run([binary], check=True, capture_output=True, text=True,
                            env=dict(os.environ, PS5_FEX_AOT_CACHE=str(path)))
    log = result.stderr
    if re.findall(r"^CPU_BACKEND (.*)$", log, re.M) != ["fexcore", "fexcore-aot"]:
        raise ValueError("missing JIT or AOT adapter")
    stats = [json.loads(line[10:]) for line in log.splitlines() if line.startswith("FEX_STATS ")]
    if len(stats) != 2 or any(min(x["native_instructions"], x["fallback_instructions"]) <= 0
                              for x in stats):
        raise ValueError("expected both FEX execution and measured fallback")
    info = re.search(r"FEX_PRECOMPILE entries=(\d+) compiled=(\d+)", log)
    native = re.search(r"FEX_AOT instructions=(\d+)", log)
    if not info or not int(info[2]) or not native or not int(native[1]):
        raise ValueError("no precompiled guest instructions executed")
    return int(info[1])


def main(binary):
    with tempfile.TemporaryDirectory() as folder:
        path = Path(folder) / "entries"
        if run(binary, path) or not path.is_file():
            raise ValueError("cold launch did not publish a fresh plan")
        original = path.read_bytes()
        if not run(binary, path) or path.read_bytes() != original:
            raise ValueError("warm launch did not reuse the immutable plan")
        for invalid in (original[:17], bytes(32) + original[32:], b"unrelated file"):
            path.write_bytes(invalid)
            if run(binary, path) or path.read_bytes() != invalid:
                raise ValueError("invalid plan accepted or overwritten")
        # A matching key does not confer authority to dereference a host
        # address. Out-of-range guest PCs must be ignored on admission.
        path.write_bytes(original + b"\xff" * 8)
        if not run(binary, path):
            raise ValueError("expected revalidation of individual entries")


if __name__ == "__main__":
    main(sys.argv[1])
