"""Estimate service CPU time between observed flips in a scoped stderr log."""
import argparse
import json
from pathlib import Path
import re


LIMIT_NS = 5_000_000
# ServiceTimer prints an empty module as two adjacent spaces.
SAMPLE = re.compile(r"SERVICE_NS [0-9]+ ([0-9]+) \S* \S+ ([0-9]+) [01]")


def reduce_trace(lines):
    buckets = []
    for number, line in enumerate(lines, 1):
        if not line.lstrip().startswith("SERVICE_NS"):
            continue
        match = SAMPLE.fullmatch(line.strip())
        if not match:
            raise ValueError(f"line {number}: malformed SERVICE_NS record")
        flip, ns = map(int, match.groups())
        if flip == len(buckets):
            buckets.append(dict(flip=flip, samples=0, estimated_ns=0))
        elif flip != len(buckets) - 1:
            raise ValueError(f"line {number}: missing or out-of-order flip boundary")
        # Charge each attempt to its entry flip, including deferred attempts.
        buckets[-1]["samples"] += 1
        buckets[-1]["estimated_ns"] += ns

    if len(buckets) < 3:
        raise ValueError("missing flip boundaries for a complete interval")
    intervals = buckets[1:-1]
    for interval in intervals:
        interval["violates_limit"] = interval["estimated_ns"] >= LIMIT_NS
    return dict(
        certification_allowed=False,
        note="SERVICE_NS estimates only. Nested, cross-flip and deferred CPU attribution is incomplete.",
        limit_ns=LIMIT_NS,
        startup=buckets[0],
        intervals=intervals,
        tail=buckets[-1],
        violations=sum(interval["violates_limit"] for interval in intervals),
    )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=Path)
    args = parser.parse_args()
    try:
        with args.trace.open(encoding="utf-8") as stream:
            print(json.dumps(reduce_trace(stream), indent=2))
    except (OSError, ValueError) as error:
        parser.error(str(error))
