"""Partition the selected CTest names once per runner in deterministic order."""
from pathlib import Path
import sys

# Live sessions pay for CPU qualification once per machine. Group by
# measured post-qualification time, keeping the groups near 20 seconds.
LIVE = [
    ["runtime.scoped_validation_live"],
    ["runtime.scoped_fex", "runtime.scoped_recycle_live"],
    ["runtime.scoped_archive", "runtime.session_launch", "runtime.session_graphics"],
]


def partition(names, count):
    if not 1 <= count <= 8:
        raise ValueError("Expected 1 to 8 test jobs")
    shards = [[] for _ in range(count)]
    live_jobs = min(len(LIVE), count - 1)
    remaining = set(names)
    for i, group in enumerate(LIVE):
        if live_jobs:
            shards[i % live_jobs].extend(group)
            remaining.difference_update(group)
    # Spread the slow Rosetta controls across workers when possible.
    ordered = sorted(remaining, key=lambda n: (not n.startswith("cpu.rosetta"), n))
    for i, name in enumerate(ordered):
        shards[live_jobs + i % (count - live_jobs)].append(name)
    if not all(shards) or sorted(n for shard in shards for n in shard) != sorted(names):
        raise ValueError("Expected each selected test exactly once across nonempty shards")
    return shards


if __name__ == "__main__":
    index, total = map(int, sys.argv[1:])
    names = Path("selected.txt").read_text().splitlines()
    shard = partition(names, total)[index]
    print(f"Job {index + 1}/{total} runs {len(shard)} of {len(names)} tests")
    Path("shard.txt").write_text("".join(name + "\n" for name in shard))
