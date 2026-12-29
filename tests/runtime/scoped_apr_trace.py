"""Exercise the generated APR fixture with private read metadata enabled and disabled."""
import os
import re
import subprocess
import sys


def run(setting):
    env = os.environ.copy()
    env.pop("PS5_TRACE_APR_READS", None)
    if setting is not None:
        env["PS5_TRACE_APR_READS"] = setting
    return subprocess.run([sys.argv[1]], env=env, capture_output=True, text=True,
                          timeout=30, check=True)


baseline = run(None)
assert "APR_READ_ATTEMPT" not in baseline.stderr
assert run("10").stderr == baseline.stderr
traced = run("1")
assert traced.stdout == baseline.stdout
pattern = re.compile(r"APR_READ_ATTEMPT file=(\d+) offset=(\d+) requested=(\d+) source=(\d+) status=(-?\d+)")
rows = []
for line in traced.stderr.splitlines():
    match = pattern.fullmatch(line)
    assert match, line
    rows.append(tuple(map(int, match.groups())))

# The command budget rejects over-budget submissions before either touches the source.
# A failed final chunk still reports bytes returned by previous chunks.
mib = 1 << 20
assert rows[:10] == [
    (1, 0, 64*mib, 0, 2),
    (1, 0, 128*mib, 0, 2),
    (1, 0, 128*mib, 0, 2),
    (1, 0, 1 << 32, 0, 2),
    (1, 0, 1 << 31, 0, 2),
    (1, 0, 1 << 31, 0, 2),
    (0, 0, 257*mib, 0, 14),
    (0, 0, 64*mib+33, 0, -1),
    (0, 0, 64*mib+33, 64*mib, 5),
    (0, 0, 64*mib+33, 64*mib+17, 0),
]
assert rows[10:12] == [(0, 0x12345678, 4, 4, 0), (0, 0x400000015, 4, 2, 0)]
assert (99, 0x12345678, 4, 0, 2) in rows
assert (0, 0x400000015, 4, 2, 14) in rows
assert (0, 7, 4, 0, 5) in rows
