"""Require lazy dispatch to exercise both reuse and materialization."""
import os
import re
import subprocess
import sys

for lazy in ("0", "1"):
    for banks in ("0", "1"):
        env = dict(os.environ, PS5_FEX_PRIMARY="1", PS5_FEX_LAZY_STATE=lazy,
                   PS5_FEX_BANKS=banks, PS5_FEX_VECTOR_HINTS=banks, PS5_FEX_DIRTY_GPRS=banks)
        result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True, env=env)
        sys.stderr.write(result.stderr)
        result.check_returncode()
        markers = [s for s in result.stderr.splitlines() if s.startswith("FEX_LAZY_STATE ")]
        if lazy == "1" and "RESIDENT_AVAILABLE" in result.stderr:
            if len(markers) != 1 or not re.fullmatch(
                    r"FEX_LAZY_STATE resumes=[1-9]\d* spills=[1-9]\d*", markers[0]):
                raise RuntimeError(f"missing lazy transfers for {banks=}")
        elif markers:
            raise RuntimeError("unexpected lazy dispatch")
