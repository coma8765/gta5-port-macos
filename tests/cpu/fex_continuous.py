"""A matching result via Unicorn alone does not prove FEX linkage."""
import json
import os
import subprocess
import sys

result = subprocess.run([sys.argv[1]], stderr=subprocess.PIPE, text=True)
sys.stderr.write(result.stderr)
result.check_returncode()
rows = {}
for line in result.stderr.splitlines():
    if line.startswith("FEX_FRAME "):
        sequence, charged, native, calls, *_ = map(int, line.split()[1:])
        rows[sequence] = (charged, native, calls)
if not any(s.startswith("FEX_GUEST ") for s in result.stderr.splitlines()):
    raise RuntimeError("missing guest-address context")
# MOV, 300 iterations of ADD/SUB/Jcc, CMP/Jcc, MOV/JMP, JMP, ADD.
# The last INT3 belongs to the service adapter.
counts = tuple(b - a for a, b in zip(rows[0], rows[1]))
if counts != (908, 907, 1):
    raise RuntimeError(f"expected one continuous 907-instruction call, got {counts}")
vector = tuple(b - a for a, b in zip(rows[1], rows[2]))
if vector != (7, 6, 1):
    raise RuntimeError(f"expected six continuous register VEX operations, got {vector}")
scalar = tuple(b - a for a, b in zip(rows[3], rows[4]))
if scalar != (7, 6, 2):
    raise RuntimeError(f"expected six native ops with one lazy MXCSR import, got {scalar}")
# ADD, three loads, FMA and the store must all retire natively. LAHF,
# STMXCSR and INT3 observe the handoff. The number of TLB refills may vary.
fused = tuple(b - a for a, b in zip(rows[5], rows[6]))
if fused[:2] != (9, 6):
    raise RuntimeError(f"expected six native ops including fused cancellation, got {fused}")

# A retained interval's historical cause must not also appear in the
# opcode breakdown, which reports observed refusals only.
probe = subprocess.run([sys.argv[1], "--retained"], stderr=subprocess.PIPE, text=True,
                       env={**os.environ, "PS5_FEX_PRIMARY": "0", "PS5_FEX_COVERAGE": "0", "PS5_FEX_PROFIT": "1",
                            "PS5_FEX_VEX_PROFILE": "1"})
sys.stderr.write(probe.stderr)
probe.check_returncode()


def record(prefix):
    line, = (s for s in probe.stderr.splitlines() if s.startswith(prefix))
    return json.loads(line[len(prefix):])


costs = record("FEX_FALLBACK total ")
stats = record("FEX_STATS ")
opcodes = record("FEX_OPCODES total ")
expected = {"normal." + mode + cause for mode in ("", "profit.")
            for cause in ("unsupported", "unsupported_0f")}
if set(costs) != expected or any(c[1] != 2 for c in costs.values()):
    raise RuntimeError(f"incorrect retained probe attribution {costs}")
if opcodes != {"normal.unsupported.op9f": costs["normal.unsupported"],
               "normal.unsupported_0f.op0fc8": costs["normal.unsupported_0f"]}:
    raise RuntimeError(f"historical probe leaked into observed opcodes {opcodes}")
for index, key in enumerate(("fallback_calls", "fallback_instructions", "fallback_ns")):
    if sum(c[index] for c in costs.values()) != stats[key]:
        raise RuntimeError(f"retained interval mismatch for {key}")

probe = subprocess.run([sys.argv[1], "--groups"], stderr=subprocess.PIPE, text=True, check=True,
                       env={**os.environ, "PS5_FEX_PRIMARY": "1", "PS5_FEX_COVERAGE": "0",
                            "PS5_FEX_VEX_PROFILE": "1"})
groups = record("FEX_OPCODES total ")
if set(groups) != {"normal.unsupported.opd3.ext2.reg", "normal.unsupported.opd3.ext3.mem"}:
    raise RuntimeError(f"incorrect group attribution {groups}")
if [sum(c[i] for c in groups.values()) for i in range(3)] != record("FEX_FALLBACK total ")["normal.unsupported"]:
    raise RuntimeError("group cost totals changed")

# A nested ClearCache used to restore execute mode while CompileCode was
# still copying code. Require actual generation past the initial cache.
roll = subprocess.run([sys.argv[1], "--rollover"], stderr=subprocess.PIPE, text=True)
sys.stderr.write(roll.stderr)
roll.check_returncode()
counters = next(json.loads(line[10:]) for line in roll.stderr.splitlines()
                if line.startswith("FEX_STATS "))
emitted = next(int(line.split()[4]) for line in roll.stderr.splitlines()
               if line.startswith("FEX_COMPILE "))
if emitted <= 16 * 1024 * 1024 or counters["native_instructions"] != 192 * 1024 or counters["fallback_calls"]:
    raise RuntimeError("missing native code cache rollover")

# Exercise ordinary hooks immediately and checked TCG after warming retention.
prefix_counts = {}
for option, after, primary, banks, counters_only in (
        ("--coverage", 0, False, False, False),
        ("--coverage-guarded", 2, False, False, False),
        ("--coverage-guarded", 0, True, True, False),
        ("--coverage", 0, True, False, True),
        ("--prefix", 0, True, False, True),
        ("--prefix", 0, True, True, False),
        ("--prefix", 0, True, True, True)):
    prefix = option == "--prefix"
    diagnostic = subprocess.run(
        [sys.argv[1], option], stderr=subprocess.PIPE, text=True,
        env={**os.environ, "PS5_FEX_PROFIT": "1", "PS5_FEX_COVERAGE": str(int(not primary)),
             "PS5_FEX_PRIMARY": str(int(primary)), "PS5_FEX_BANKS": str(int(banks)),
             "PS5_FEX_PREFIX_POLLS": str(int(prefix)), "PS5_FEX_TIMING": "0" if counters_only else "1",
             "PS5_FEX_COVERAGE_AFTER": str(after), "PS5_FEX_PRECISE_POLLS": "1"})
    sys.stderr.write(diagnostic.stderr)
    diagnostic.check_returncode()
    lines = diagnostic.stderr.splitlines()
    markers = [s for s in lines if s.startswith("FEX_COVERAGE ")]
    if markers != ([] if primary else [f"FEX_COVERAGE after={after} timing=excluded"]):
        raise RuntimeError("coverage activation boundary")
    if lines.count("FEX_PREFIX_POLLS 1") != int(prefix):
        raise RuntimeError("prefix reservation activation")
    samples = {}
    execution = {}
    detailed = False
    for line in lines:
        if line.startswith("FEX_FRAME "):
            seq, *values = map(int, line.split()[1:])
            # Dispatch, residual, cold, ExecuteThread, fallback and run clocks.
            if counters_only and any(values[i] for i in (3, 5, 11, 16, 17, 19)):
                raise RuntimeError(f"unexpected detailed clocks at frame {seq}")
            if values[14] <= 0:
                raise RuntimeError("thread CPU clock missing")
            detailed |= values[16] > 0 and values[19] > 0
            # Compare charged/native instructions, runs, budgets, callbacks,
            # rejections, fallback calls, helpers and services, independent of clock policy.
            execution[seq] = tuple(values[i] for i in (0, 1, 6, 7, 8, 12, 18, 20, 21))
            samples[seq] = values[0], values[1], values[18]  # charged, native, fallback calls
    checks = [(3, (201, 120, 80)), (4, (4, 1, 2)), (5, (22, 19, 0))]
    if prefix:
        # Three series of cuts after 1..6 instructions, then six complete
        # poll-crossing runs. LAHF is the only fallback, at position five.
        checks.append((6, (105, 87, 12)))
    for seq, expected in checks:
        delta = tuple(b - a for a, b in zip(samples[seq-1], samples[seq]))
        if delta != expected:
            raise RuntimeError(f"coverage sample {seq} got {delta}, expected {expected}")
    totals = next(json.loads(s[10:]) for s in lines if s.startswith("FEX_STATS "))
    costs = next(json.loads(s.split(" ", 2)[2]) for s in lines if s.startswith("FEX_FALLBACK total "))
    for i, key in enumerate(("fallback_calls", "fallback_instructions", "fallback_ns")):
        if sum(c[i] for c in costs.values()) != totals[key]:
            raise RuntimeError(f"coverage fallback mismatch for {key}")

    if lines.count("FEX_TIMING counters_only") != int(counters_only):
        raise RuntimeError("wrong timing policy")
    if counters_only and (totals["fallback_ns"] or totals["native_ns"] or totals["cold_ns"]):
        raise RuntimeError("unexpected per-dispatch clock data")
    skipped = [s for s in lines if s.startswith("FEX_TIMING_SKIPPED_RUNS ")]
    expected_skips = [f"FEX_TIMING_SKIPPED_RUNS {totals['dispatches']}"] if counters_only else []
    if skipped != expected_skips or totals["dispatches"] <= 0:
        raise RuntimeError(f"incorrect skipped run clock count {skipped}")
    if prefix and banks:
        if not counters_only and not detailed:
            raise RuntimeError("missing detailed ExecuteThread or run timing")
        prefix_counts[counters_only] = execution

if prefix_counts[True] != prefix_counts[False]:
    raise RuntimeError("timing policy changed prefix execution counts")
