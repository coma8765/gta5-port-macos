"""Validate restored FEX configuration and translation markers in two launch logs."""
import argparse
from pathlib import Path
import re

SWITCHES = {
    "GUARDLIT", "ENTRY_FAST", "FASTCUT", "CHECKPAGE", "SINGLE_ENTRY", "ENTRY_LOCAL",
    "REGCUT", "CUTMASK", "RAM_INLINE", "RAM_LIVE", "ADJACENT", "COLD_UNALIGNED",
    "VECTOR_PROOFS", "INLINE_DIVSS",
}
COUNTERS = {"RAM_INLINE": 1, "RAM_LIVE": 1, "VECTOR_PROOFS": 2}


def check(path, enabled, *, counters_only=False):
    seen = set()
    guest = False
    timing = False
    with path.open(encoding="utf-8", errors="replace") as stream:
        for number, line in enumerate(stream, 1):
            fields = line.split()
            if not fields or not fields[0].startswith("FEX_"):
                continue
            name, values = fields[0][4:], fields[1:]
            if name == "GUEST":
                if guest or not re.fullmatch(r"compiled=[1-9][0-9]* refills=[0-9]+", " ".join(values)):
                    raise SystemExit(f"{path}:{number} duplicate or invalid FEX guest")
                guest = True
                continue
            if name == "TIMING" and counters_only and not timing and values == ["counters_only"]:
                timing = True
                continue
            if name in {"ADMIT", "TIMING"}:
                raise SystemExit(f"{path}:{number} incompatible {line.strip()}")
            if name not in SWITCHES:
                continue
            if not enabled:
                raise SystemExit(f"{path}:{number} control enabled {name}")
            valid = values == ["1"]
            if name in COUNTERS:
                valid = len(values) == COUNTERS[name] and all(
                    re.fullmatch(r"[1-9][0-9]*", value) for value in values)
            if not valid:
                raise SystemExit(f"{path}:{number} invalid or inactive {line.strip()}")
            seen.add(name)
    if not guest:
        raise SystemExit(f"{path} missing compiled FEX guest")
    if timing != counters_only:
        raise SystemExit(f"{path} missing counters-only marker")
    if enabled and seen != SWITCHES:
        raise SystemExit(f"{path} missing {sorted(SWITCHES - seen)}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("control", type=Path)
    parser.add_argument("candidate", type=Path)
    args = parser.parse_args()
    check(args.control, False)
    check(args.candidate, True)
    print("All 14 restored FEX markers confirmed only in candidate. Check workload gates separately.")
