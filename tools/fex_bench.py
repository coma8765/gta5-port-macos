"""Run a local gameplay benchmark (zero lag by default). Use a new private directory per run.

Pass the same --marker, --skip, --frames and --dispatches as tools/cpu_bench.py.
--frames counts steady frames. --load is the first frame of the marker.
Use --backend unicorn first, then --backend fexcore --reference BASE_RUN.
For normal one-frame CPU lead, pass --async-gameplay on both runs.
For an extended prewarmed shader index, pass the same trusted --shader-exporter
directory on all runs. Shader preparation stays disabled and misses fail scoring.
The existing RT_FRAME unicorn_us field measures the entire CPU engine interval.
For FEX runs, gameplay.json also reports fex_elapsed from steady fex_ns
deltas, including first-use calls and any compilation inside the timer.
Use --counters-only with PS5_FEX_CONTINUOUS=1 and PS5_FEX_PRIMARY=1 on a
runner reporting FEX_TIMING_SKIPPED_RUNS. This sets PS5_FEX_TIMING=0 and
writes counters-only.json instead of gameplay.json. Outer CPU, thread and
compilation clocks remain available. No ExecuteThread score is produced.
"""

import argparse
import csv
import json
import math
import os
from pathlib import Path
import resource
import statistics
import subprocess
import time

import cpu_bench
import ssh_bench as bench
from ssh_bench import require

FRAME_KEYS = ("sequence", "ticket", "slot", "display_ticket", "render_wait_ticket",
              "dispatches", "fast_service_returns", "nonblack_pixels")


def stable_guest(value):
    if isinstance(value, dict):
        return {k: stable_guest(v) for k, v in value.items()
                if k not in {"elapsed_us", "gpu_backend_us", "frame_counter_delta", "us", "since_last_us"}}
    if isinstance(value, list):
        return [stable_guest(v) for v in value]
    return value


def frames(log):
    with log.open() as stream:
        return [json.loads(line[9:]) for line in stream if line.startswith("RT_FRAME ")]


def fallback_rows(lines):
    """Sparse cumulative [calls, charged guest instructions, resume ns] by policy.reason."""
    rows = {}
    for line in lines:
        if not line.startswith("FEX_FALLBACK "):
            continue
        _, label, data = line.split(maxsplit=2)
        seq = label if label == "total" else int(label)
        require(seq not in rows, f"duplicate fallback sample {seq}")
        row = json.loads(data)
        require(isinstance(row, dict), "invalid fallback sample")
        for key, values in row.items():
            policy, _, reason = key.partition(".")
            require(policy in ("normal", "repeat_pc", "exit_limit") and reason and
                    isinstance(values, list) and len(values) == 3 and
                    all(type(v) is int and v >= 0 for v in values),
                    f"invalid fallback bucket {key} at {seq}")
        rows[seq] = row
    previous = {}
    for seq in sorted(rows.keys() - {"total"}) + (["total"] if "total" in rows else []):
        row = rows[seq]
        for key, old in previous.items():
            require(all(a <= b for a, b in zip(old, row.get(key, (0, 0, 0)))),
                    f"decreasing fallback bucket {key} at {seq}")
        previous = row
    return rows


def fallback_totals(record):
    return record["fallback_calls"], record["fallback_instructions"], record["fallback_ns"]


def validate_fallback(row, record, seq):
    actual = tuple(sum(v[i] for v in row.values()) for i in range(3))
    require(actual == fallback_totals(record), f"fallback totals disagree at {seq}")


def fallback_report(start, end, record, frames=None):
    # Subtract before normalizing so even large nanosecond counters reconcile exactly.
    report = {}
    for key, values in end.items():
        calls, insns, ns = (b - a for a, b in zip(start.get(key, (0, 0, 0)), values))
        if calls or insns or ns:
            report[key] = dict(calls=calls / frames if frames else calls,
                               instructions=insns / frames if frames else insns,
                               ns=ns / frames if frames else ns,
                               instruction_fraction=insns / record["fallback_instructions"] if insns else 0,
                               time_fraction=ns / record["fallback_ns"] if ns else 0)
    return report


def check_backend(lines, backend, *, counters_only=False):
    selected = [line for line in lines if line.startswith("CPU_BACKEND ")]
    records = [json.loads(line[10:]) for line in lines if line.startswith("FEX_STATS ")]
    reasons = fallback_rows(lines)
    markers = [line for line in lines if line.startswith("FEX_TIMING")]
    if counters_only:
        require(backend == "fexcore", "counters-only requires the FEX JIT")
    else:
        require(not markers, "counters-only runs cannot report engine time shares")
    if backend == "unicorn":
        require(not reasons and not records and all(x == "CPU_BACKEND unicorn" for x in selected),
                "unexpected backend in control")
        return
    require(selected == ["CPU_BACKEND " + backend] and len(records) == 1,
            "missing or ambiguous FEXCore selection")
    record = records[0]
    for key in ("native_instructions", "fallback_instructions", "fallback_calls", "fallback_ns", "dispatches"):
        require(type(record.get(key)) is int and record[key] >= 0, "invalid FEX counter " + key)
    require(record["native_instructions"] and record["dispatches"], "no native FEX execution")
    if reasons:
        require("total" in reasons, "missing launch fallback totals")
        validate_fallback(reasons["total"], record, "launch")
        record["fallback_reasons"] = fallback_report({}, reasons["total"], record)
    if counters_only:
        require(markers == ["FEX_TIMING counters_only", f"FEX_TIMING_SKIPPED_RUNS {record['dispatches']}"],
                "unexpected FEX timing mode or skipped run count")
        require(all(record.get(k) == 0 for k in ("native_ns", "cold_ns", "fallback_ns")),
                "unexpected launch timing in counters-only run")
        return without_detail(record)
    return record


DISABLED_TIMERS = {"primary_dispatch_ns", "outside_primary_ns", "first_use_ns", "fex_ns",
                   "fallback_ns", "engine_ns"}


def without_detail(record):
    """Keep counts and instruction fractions, including per-reason fallback counts."""
    omitted = DISABLED_TIMERS | {"native_ns", "cold_ns", "dispatcher_overhead_ms", "engine_residual_ms"}
    result = {k: v for k, v in record.items() if k not in omitted}
    if "fallback_reasons" in result:
        result["fallback_reasons"] = {
            reason: {k: v for k, v in row.items() if k not in ("ns", "time_fraction")}
            for reason, row in result["fallback_reasons"].items()}
    return result


def steady(lines, first, last, *, per_frame=None, counters_only=False):
    keys = ("charged", "native", "calls", "primary_dispatch_ns", "mixed_or_fallback_runs",
            "outside_primary_ns", "runs", "budget", "callbacks", "fragments", "hits",
            "first_use_ns", "rejected", "boundary", "thread_ns", "precompiled",
            "fex_ns", "fallback_ns", "fallback_calls", "engine_ns", "fp_helpers",
            "services", "direct_jumps", "loads", "stores", "branches", "link_hits", "memory_declines")
    link_keys = ("block_exits", "chained", "fused", "side_exits")
    ir_keys = ("ir_hits", "ir_misses", "ir_continued", "ir_late_misses")
    schema = None
    rows = {}
    for line in lines:
        if line.startswith("FEX_FRAME "):
            seq, *values = map(int, line.split()[1:])
            require(seq not in rows, f"duplicate CPU frame {seq}")
            if schema is None:
                schema = keys
                if len(values) > len(schema):
                    schema += link_keys
                if len(values) > len(schema):
                    schema += ir_keys
            row = dict(zip(schema, values, strict=True))
            if counters_only:
                require(all(row[k] == 0 for k in DISABLED_TIMERS),
                        f"unexpected detailed timer at frame {seq}")
            row["fallback_instructions"] = (row["charged"] - row["native"] - row["fp_helpers"]
                                            - row["services"] - row["direct_jumps"])
            rows[seq] = row
    require(all(i in rows for i in range(first, last + 1)), "missing CPU frame counters")
    require(last > first, "empty CPU sample")
    if "ir_hits" in rows[first]:
        # Each completed checked MOV contributes one load/store. A late
        # miss follows at least one nonterminal hit within the same call.
        for seq in range(first, last + 1):
            current = rows[seq]
            previous = rows[seq - 1] if seq > first else {}
            step = {k: current[k] - previous.get(k, 0) for k in ir_keys + ("loads", "stores", "calls")}
            hits, misses, continued, late = (step[k] for k in ir_keys)
            require(0 <= late <= continued <= hits <= step["loads"] + step["stores"]
                    and late <= misses <= step["calls"],
                    f"inconsistent checked MOV counters at frame {seq}")
    delta = {k: rows[last][k] - rows[first][k] for k in rows[first]}
    require(delta["native"] > 0 and delta["charged"] >= delta["native"],
            "no native gameplay or invalid accounting")
    result = {k: v / (last - first) for k, v in delta.items()}
    require(delta["calls"] > 0 and delta["primary_dispatch_ns"] >= delta["fex_ns"],
            "inconsistent FEX dispatch counters")
    if "chained" in delta:
        require(0 <= delta["fused"] <= delta["chained"] <= delta["block_exits"] and
                0 <= delta["side_exits"] <= delta["calls"], "inconsistent native link counters")
    if "ir_hits" in delta:
        attempts = delta["ir_hits"] + delta["ir_misses"]
        result["ir_hit_fraction"] = delta["ir_hits"] / attempts if attempts else None
    # Includes adapter work, register transfers and scalar helpers inside dispatch.
    result["dispatcher_overhead_ms"] = (result["primary_dispatch_ns"] - result["fex_ns"]) / 1e6
    result["engine_residual_ms"] = (result["engine_ns"] - result["fallback_ns"] - result["fex_ns"]) / 1e6
    compilation = {}
    lookups = {}
    for line in lines:
        if line.startswith("FEX_COMPILE "):
            seq, *values = map(int, line.split()[1:])
            require(seq not in compilation and len(values) == 4, "bad FEX compile sample")
            compilation[seq] = values
        elif line.startswith("FEX_LOOKUP "):
            seq, probes, ns = map(int, line.split()[1:])
            require(seq not in lookups and probes >= 0 and ns >= 0, "bad FEX lookup sample")
            lookups[seq] = probes, ns
    lookup_keys = ("lookup_probes", "lookup_ns")
    if lookups:
        require(not counters_only, "lookup timing in counters-only run")
        require(lookups.keys() == rows.keys(), "lookup frame set differs")
        previous = (0, 0)
        for seq in sorted(lookups):
            require(all(a <= b for a, b in zip(previous, lookups[seq])),
                    f"decreasing lookup counters at {seq}")
            previous = lookups[seq]
        for name, a, b in zip(lookup_keys, lookups[first], lookups[last]):
            result[name] = (b - a) / (last - first)
    if compilation:
        require(compilation.keys() == rows.keys(), "compile frame set differs")
        names = ("compiled_regions", "compile_ns", "emitted_bytes", "checked_refills")
        for seq in range(first + 1, last + 1):
            require(all(a <= b for a, b in zip(compilation[seq - 1], compilation[seq])),
                    f"decreasing compilation counters at {seq}")
        for name, a, b in zip(names, compilation[first], compilation[last]):
            result[name] = (b - a) / (last - first)
    result["instructions_per_fex_call"] = delta["native"] / delta["calls"]
    if not counters_only:
        result["fex_time_fraction"] = delta["fex_ns"] / delta["engine_ns"]
        result["fallback_time_fraction"] = delta["fallback_ns"] / delta["engine_ns"]
    reasons = fallback_rows(lines)
    if reasons:
        require(reasons.keys() - {"total"} == rows.keys(), "fallback frame set differs")
        for seq, row in rows.items():
            validate_fallback(reasons[seq], row, seq)
        result["fallback_reasons"] = fallback_report(reasons[first], reasons[last], delta, last - first)
    require(result["fallback_instructions"] >= 0 and
            delta["fex_ns"] + delta["fallback_ns"] <= delta["engine_ns"],
            "overlapping or inconsistent FEX counters")
    result["native_fraction"] = delta["native"] / delta["charged"]
    result["precompiled_fraction"] = delta["precompiled"] / delta["charged"]
    result["reuse_fraction"] = delta["hits"] / delta["calls"]
    if per_frame is not None:
        for seq in range(first + 1, last + 1):
            step = {k: rows[seq][k] - rows[seq - 1][k] for k in rows[seq]}
            if compilation:
                step.update({k: b - a for k, a, b in zip(names, compilation[seq - 1], compilation[seq])})
            if lookups:
                step.update({k: b - a for k, a, b in zip(lookup_keys, lookups[seq - 1], lookups[seq])})
            per_frame[seq] = without_detail(step) if counters_only else step
    return without_detail(result) if counters_only else result


def fex_elapsed(per_frame):
    """Summarize the entire steady window without rounding before the cutoff."""
    times = sorted(row["fex_ns"] for row in per_frame.values())
    require(times and times[0] >= 0, "missing or decreasing FEX elapsed counter")
    n = len(times)
    return dict(frames=n, mean_ms=statistics.mean(times) / 1e6,
                median_ms=statistics.median(times) / 1e6,
                p95_ms=times[math.ceil(.95 * n) - 1] / 1e6,
                p99_ms=times[math.ceil(.99 * n) - 1] / 1e6,
                frames_at_or_below_30ms=sum(ns <= 30_000_000 for ns in times))


def write_frame_csv(path, records, warmup, per_frame):
    """Join validated frame timings to the same cumulative intervals as steady()."""
    measured = records[warmup:]
    require(0 < warmup < len(records), "need a preceding frame and a steady window")
    if per_frame:
        require(per_frame.keys() == set(range(warmup + 1, len(records) + 1)),
                "wrong steady counter window")
    # Some phases are optional. Keep missing values blank rather than inventing zeros.
    phases = sorted({k for row in measured for k in row if k.endswith("_us")})
    counters = tuple(per_frame[warmup + 1]) if per_frame else ()
    with path.open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(("sequence", "frame_ns", "dispatches", "fast_service_returns", *phases, *counters))
        prev = records[warmup - 1]
        end = max(prev["guest_ret_ns"], prev["retire_ns"])
        for row in measured:
            seq = row["sequence"]
            current = max(row["guest_ret_ns"], row["retire_ns"])
            writer.writerow((seq, current - end, row["dispatches"], row["fast_service_returns"],
                             *(row.get(k) for k in phases), *(per_frame[seq][k] for k in counters)))
            end = current


def write_fallback_csv(path, steady):
    buckets = steady["fallback_reasons"]
    with path.open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(("policy", "reason", "calls_per_frame", "instructions_per_frame",
                         "ms_per_frame", "fallback_instruction_pct", "fallback_time_pct",
                         "guest_instruction_pct", "engine_time_pct"))
        for key, row in sorted(buckets.items(), key=lambda item: -item[1]["ns"]):
            writer.writerow((*key.split(".", 1), row["calls"], row["instructions"],
                             row["ns"] / 1e6, 100 * row["instruction_fraction"],
                             100 * row["time_fraction"], 100 * row["instructions"] / steady["charged"],
                             100 * row["ns"] / steady["engine_ns"]))


def gameplay_options(args):
    options = ["--benchmark-advance", "--long-frame-after", str(args.load - 1),
               f"--experimental-frame-lag={int(args.async_gameplay)}"]
    if getattr(args, "shader_exporter", None):
        options += ["--shader-exporter", str(args.shader_exporter.resolve(strict=True)),
                    "--shader-requests", str(args.output.resolve() / "observations" / "shader-requests"),
                    "--no-shader-prep"]
    return options


def check_lag(records, lag):
    require(all(type(f.get("frame_lag")) is int and f["frame_lag"] == lag for f in records),
            "wrong frame lag")
    if lag:
        require(any(f.get("cross_frame") is True for f in records), "no cross-frame progress")


def stamp_sample(sample):
    # Darwin libc++ steady_clock (RT_FRAME) includes sleep. Python's
    # monotonic_ns uses mach_absolute_time, which excludes it.
    sample["clock"] = "CLOCK_MONOTONIC_RAW"
    sample["monotonic_ns"] = time.clock_gettime_ns(time.CLOCK_MONOTONIC_RAW)
    sample["uptime_ns"] = time.clock_gettime_ns(time.CLOCK_UPTIME_RAW)


def check_monitor(samples, load_ns, first_retire_ns, *, exit_sample=None):
    """Check contention and startup against the same recorded frame clock."""
    def check_stamp(sample):
        require(isinstance(sample, dict) and sample.get("clock") == "CLOCK_MONOTONIC_RAW",
                "missing or incompatible monitor clock")
        stamp, uptime = sample.get("monotonic_ns"), sample.get("uptime_ns")
        require(type(stamp) is int and type(uptime) is int and
                stamp > previous and uptime > previous_uptime, "invalid monitor timestamps")
        # Allow scheduling jitter between clock reads, but reject a change
        # in the sleep offset across the run, including during startup.
        if first is not None:
            require(abs(stamp - uptime - offset) <= 20_000_000, "monitor clock drift or sleep")
        return stamp, uptime

    first = None
    previous = previous_uptime = -1
    for sample in samples:
        stamp, uptime = check_stamp(sample)
        require(type(sample.get("contended")) is bool, "missing contention status")
        if first is None:
            first, offset = stamp, stamp - uptime
        require(stamp < load_ns or not sample["contended"], "contention at load or during gameplay")
        previous, previous_uptime = stamp, uptime
    require(first is not None and previous >= load_ns, "no monitor sample from load onward")
    require(first <= first_retire_ns, "first retirement precedes first monitor sample")
    # The guest may finish during the last proc.wait(). Check that interval
    # for sleep without treating the exit clock read as a host load poll.
    if exit_sample is not None:
        check_stamp(exit_sample)
    return (first_retire_ns - first) / 1e9


def arm_report(lines, warmup, last, requested, counters_only=False):
    """Count actual generated execution separately from residual FEX and the pooled native field."""
    keys = ('probes', 'entries', 'charges', 'blocks', 'validations', 'rejected', 'fex_retired', 'ticks_ns')
    samples = [line.split()[1:] for line in lines if line.startswith('ARM_NATIVE ')]
    terminal = [line.split()[1:] for line in lines if line.startswith('ARM_NATIVE_THREADS ')]
    if requested in (None, '', '0'):
        require(not samples and not terminal, 'unexpected ARM execution')
        return None
    frames = [line.split()[1:5] for line in lines if line.startswith('FEX_FRAME ')]
    require(requested == '1' and len(samples) == len(frames) == last and 0 < warmup < last,
            'incomplete ARM trace')
    require(len(terminal) == 1 and len(terminal[0]) == 3, 'missing ARM thread report')
    threads = {k: int(v) for k, v in (s.split('=') for s in terminal[0])}
    require(set(threads) == {'workers', 'handoffs', 'gpu_owner_runs'} and min(threads.values()) >= 0,
            'invalid ARM thread counts')
    previous = [0] * (len(keys) + 3)
    for n, ((seq, *values), (idx, *fex)) in enumerate(zip(samples, frames), 1):
        require(n == int(seq) == int(idx) and len(values) == len(keys), 'invalid ARM frame')
        current = list(map(int, values + fex))
        delta = [x - y for x, y in zip(current, previous)]
        probes, entries, charges, blocks, checks, rejected, residual, ns, total, native, calls = delta
        require(min(delta) >= 0 and entries <= probes and entries <= blocks and entries <= charges
                and bool(entries) == bool(charges) and rejected <= checks
                and charges + residual <= native <= total and (not residual or calls),
                'inconsistent ARM frame accounting')
        require(not counters_only or not ns, 'unexpected ARM timer')
        if n == warmup:
            before = current
        previous = current
    result = dict(zip((*keys, 'guest', 'pooled_native', 'fex_calls'),
                      (x-y for x, y in zip(previous, before)), strict=True))
    require(result['guest'] > 0 and result['charges'] > 0, 'ARM program never executed in scoring window')
    return dict(result, mode='arm', launch_threads=threads,
                arm_fraction=result['charges']/result['guest'],
                fex_fraction=result['fex_retired']/result['guest'],
                fex_call_fraction=result['fex_calls']/(result['entries']+result['fex_calls']))


def static_report(lines, warmup, last, requested, counters_only=False):
    keys = ("chunks", "charges", "calls", "returns", "checks", "partials", "declines", "ticks_ns")
    rows = [line.split()[1:] for line in lines if line.startswith("FEX_STATIC ")]
    terminal = [line.split()[1:] for line in lines if line.startswith("FEX_STATIC_TOTAL ")]
    if requested in (None, "", "0"):
        require(not rows and not terminal, "unexpected static regions")
        return None
    require(requested in ("shadow", "native") and len(rows) == last and 0 < warmup < last,
            "missing static samples")
    prev = [0] * len(keys)
    for seq, (index, mode, *values) in enumerate(rows, 1):
        require(int(index) == seq and mode == requested and len(values) == len(keys),
                "invalid static frame")
        current = list(map(int, values))
        delta = [a - b for a, b in zip(current, prev)]
        chunks, work, calls, returns, checks, partials, _, ns = delta
        require(min(delta) >= 0 and chunks <= work <= chunks * 1024 and calls + returns <= work,
                "invalid static counts")
        require(checks == (chunks if mode == "shadow" else 0) and partials <= checks,
                "missing static checks")
        require(not counters_only or not ns, "unexpected static timer")
        if seq == warmup:
            before = current
        prev = current
    require(terminal == [[str(prev[k]) for k in (0, 1, 4)]], "inconsistent static totals")
    result = dict(zip(keys, (a-b for a, b in zip(prev, before))))
    return dict(result, mode=requested, exercised=bool(result["charges"]))


def invert_report(lines, warmup, last, requested, counters_only=False):
    """Validate cumulative checked-loop counters over the requested steady window."""
    keys = ("chunks", "iterations", "charges", "bridge_ns", "region_calls",
            "region_fex_ns", "checks", "partials", "declines")
    samples = {}
    for line in lines:
        if not line.startswith("FEX_INVERT "):
            continue
        _, seq, mode, *values = line.split()
        seq = int(seq)
        require(mode in ("profile", "native", "shadow") and mode == requested,
                "unexpected inversion experiment mode")
        require(seq not in samples and len(values) == len(keys), "invalid inversion sample")
        samples[seq] = dict(zip(keys, map(int, values)))
    terminal = [line.split()[1:] for line in lines if line.startswith("FEX_INVERT_TOTAL ")]
    if requested in (None, "", "0"):
        require(not terminal, "unexpected inversion totals")
        return None
    require(list(samples) == list(range(1, last + 1)), "missing inversion frames")
    prev = dict.fromkeys(keys, 0)
    for current in samples.values():
        delta = {k: current[k] - prev[k] for k in keys}
        require(min(delta.values()) >= 0, "decreasing inversion count")
        chunks, iters, charges, ns, calls, fex_ns, checks, partial, _ = delta.values()
        require(not counters_only or ns == fex_ns == 0, "unexpected inversion timer")
        require(checks == (chunks if requested == "shadow" else 0) and partial <= checks <= calls,
                "missing inversion shadow checks")
        require(chunks - partial <= iters <= 68 * chunks and
                0 <= charges - 15 * iters <= 14 * partial, "invalid inversion retirement")
        require(requested != "profile" or chunks == ns == 0, "native work in control")
        prev = current
    require(terminal == [[str(prev[k]) for k in ("chunks", "charges", "checks")]],
            "missing or inconsistent inversion totals")
    totals = {k: samples[last][k] - samples[warmup][k] for k in keys}
    return dict(mode=requested, exercised=bool(totals["region_calls"] if requested == "profile"
                                              else totals["charges"]), **totals)


def score(args, rss, *, exit_sample=None):
    run = args.output
    log = run / "stderr.log"
    lines = log.read_text().splitlines()
    counters_only = getattr(args, "counters_only", False)
    if counters_only:
        require(args.backend == "fexcore" and args.reference and not args.coverage_only,
                "counters-only requires a referenced JIT run")
    require(not any(x.startswith(("FEX_REPLAY ", "FEX_COVERAGE ", "ARM_PC_SAMPLE ")) for x in lines),
            "diagnostic execution is unscored")
    records = frames(log)
    require(len(records) == args.frames, "incomplete frames")
    with (run / "load.jsonl").open() as monitor:
        startup = check_monitor(map(json.loads, monitor), records[args.load - 1]["resume_ns"],
                                records[0]["retire_ns"], exit_sample=exit_sample)
    require(not any(x.startswith("RT_SHADER_REQUEST") for x in lines), "cold shader request")
    counters = check_backend(lines, args.backend, counters_only=counters_only)
    result = bench.score(run, "native", args, peak_peers=None)
    if args.backend == "unicorn":
        require(result["blocks"] and result["batches"], "missing optimized Unicorn counters")
    window_args = (args.marker, args.skip, args.count, *args.dispatches)
    sample = cpu_bench.window(log, *window_args)
    require(sample[0]["frame"] == args.load, "load transition moved")
    require(all(f["nonblack_pixels"] > 0 for f in records[args.warmup:]), "black gameplay frame")
    times = sorted(r["unicorn_us"] for r in sample[args.skip:])
    warm = result["windows"]["warm"]
    report = dict(backend=args.backend, frame_lag=result["frame_lag"],
                  cross_frame_count=result["cross_frame_count"], first=warm["first"], last=warm["last"],
                  cpu_median_ms=statistics.median(times) / 1000,
                  cpu_p95_ms=times[math.ceil(.95 * len(times)) - 1] / 1000,
                  cpu_p99_ms=times[math.ceil(.99 * len(times)) - 1] / 1000,
                  gpu=warm["phases"]["gpu"], fps=warm["fps"], frame_ms=warm["mean_ms"],
                  children_peak_rss_bytes=rss, launch_fex_counters=counters,
                  first_retire_from_first_poll_s=startup)
    per_frame = {}
    if counters:
        report["steady"] = steady(lines, args.warmup, args.frames, per_frame=per_frame,
                                  counters_only=counters_only)
        if counters_only:
            report["counters_only"] = True
        else:
            report["fex_elapsed"] = fex_elapsed(per_frame)
        if args.backend == "fexcore-aot":
            info = next(line for line in lines if line.startswith("FEX_PRECOMPILE "))
            report["precompile"] = {k: int(v) for k, v in
                                    (p.split("=") for p in info.split()[1:])}
            report["plan_bytes"] = args.plan.stat().st_size
    if args.reference:
        ref = args.reference
        require(json.loads((ref / "gameplay.json").read_text())["backend"] == "unicorn",
                "reference must be a scored Unicorn run")
        require((ref / "inputs.json").read_bytes() == (run / "inputs.json").read_bytes(), "inputs changed")
        base = ref / "stderr.log"
        cpu_bench.compare(base, log, *window_args)
        expected = frames(base)
        check_lag(expected, result["frame_lag"])
        require(len(expected) == len(records), "frame count changed")
        for a, b in zip(expected, records):
            for key in FRAME_KEYS:
                require(a[key] == b[key], f"{key} diverged at frame {a['sequence']}")
        for seq, digest in result["samples"].items():
            require(bench.digest(ref / "samples" / f"{seq}.rgba") == digest, f"sample {seq} changed")
        def guest(folder):
            return stable_guest(json.loads((folder / "stdout.log").read_text()))
        require(guest(ref) == guest(run), "guest summary changed")
    if not counters_only and "fallback_reasons" in report.get("steady", {}):
        write_fallback_csv(run / "fallback.csv", report["steady"])
    write_frame_csv(run / "frames.csv", records, args.warmup, per_frame)
    inversion = invert_report(lines, args.warmup, args.frames, os.environ.get("PS5_FEX_EXPERIMENT_INVERT"),
                              counters_only)
    n0 = any(line.startswith("FEX_N0 ") for line in lines)
    regions = static_report(lines, args.warmup, args.frames, os.environ.get("PS5_FEX_EXPERIMENT_REGIONS"),
                            counters_only)
    arm = arm_report(lines, args.warmup, args.frames, os.environ.get("PS5_EXPERIMENT_ARM_NATIVE"), counters_only)
    if arm:
        require(args.backend == "fexcore" and args.reference and not (n0 or inversion or regions),
                "need isolated ARM run")
        report["arm_native"] = arm
    if regions:
        require(args.backend == "fexcore" and args.reference and not n0 and not inversion,
                "need isolated static run")
        require(regions["charges"] <= sum(row["native"] for row in per_frame.values()), "static charge overflow")
        report["static_regions"] = regions
    if inversion:
        require(args.backend == "fexcore" and args.reference and not n0, "need isolated inversion run")
        report["inversion"] = inversion
    if os.environ.get("PS5_FEX_N0") == "1":
        require(n0, "N0 requested but no diagnostic marker found")
    if n0:
        require((run / "n0-sites.tsv").is_file() and
                all((run / f"n0-{seq}.{ext}").is_file() for seq in range(args.warmup + 1, args.frames + 1) for ext in ("bin", "ns")),
                "incomplete N0 trace")
        require(args.backend == "fexcore" and args.reference and not counters_only,
                "N0 requires a referenced timed JIT diagnostic")
        report = dict(diagnostic="N0", timing_eligible=False, first=warm["first"], last=warm["last"])
        bench.save(run / "n0.json", report)
    elif regions and regions["mode"] == "shadow":
        report = dict(diagnostic="static-shadow", timing_eligible=False, first=warm["first"],
                      last=warm["last"], static_regions=regions)
        bench.save(run / "static-shadow.json", report)
    elif inversion and inversion["mode"] == "shadow":
        report = dict(diagnostic="invert-shadow", timing_eligible=False, first=warm["first"],
                      last=warm["last"], inversion=inversion)
        bench.save(run / "invert-shadow.json", report)
    else:
        bench.save(run / ("counters-only.json" if counters_only else "gameplay.json"), report)
    print(json.dumps(report, indent=2))


def coverage_metrics(sample, per_frame):
    """Report diagnostic shares separately from any scored frame times."""
    require("fallback_reasons" in sample, "missing coverage fallback counters")
    require(per_frame and all(0 <= row[2] <= row[1] and row[1] > 0 for row in per_frame),
            "invalid frame coverage")
    fields = ("charged", "native", "fallback_instructions", "services", "fp_helpers",
              "direct_jumps", "calls", "fallback_calls", "runs", "budget", "callbacks",
              "compiled_regions", "compile_ns", "emitted_bytes", "checked_refills")
    return dict(timing="excluded", first=per_frame[0][0], last=per_frame[-1][0],
                native_fraction=sample["native_fraction"],
                minimum_fraction=min(row[-1] for row in per_frame),
                instructions_per_call=sample["instructions_per_fex_call"],
                frames_at_95=sum(row[2] * 100 >= 95 * row[1] for row in per_frame),
                diagnostic_fex_time_fraction=sample["fex_time_fraction"],
                diagnostic_fallback_time_fraction=sample["fallback_time_fraction"],
                per_frame={key: sample[key] for key in fields if key in sample})


def coverage_report(args):
    """Check guest work and state without creating a performance score."""
    run, ref = args.output, args.reference
    log = run / "stderr.log"
    lines = log.read_text().splitlines()
    require([x for x in lines if x.startswith("FEX_COVERAGE ")] ==
            [f"FEX_COVERAGE after={args.warmup} timing=excluded"], "wrong coverage boundary")
    require("FEX_TIMING counters_only" not in lines, "counters-only runs cannot report engine time shares")
    require(not any(x.startswith(("FEX_REPLAY ", "RT_SHADER_REQUEST")) for x in lines),
            "unexpected replay or cold shader")
    check_backend(lines, "fexcore")
    require((run / "exit.txt").read_text().strip() == "0", "incomplete coverage run")
    require(json.loads((ref / "gameplay.json").read_text())["backend"] == "unicorn",
            "coverage requires a scored Unicorn control")
    require((run / "inputs.json").read_bytes() == (ref / "inputs.json").read_bytes(), "inputs changed")
    base = ref / "stderr.log"
    cpu_bench.compare(base, log, args.marker, args.skip, args.count, *args.dispatches)
    expected, actual = frames(base), frames(log)
    for records in (expected, actual):
        check_lag(records, int(args.async_gameplay))
    require(len(expected) == len(actual) == args.frames, "frame count changed")
    for a, b in zip(expected, actual):
        for key in FRAME_KEYS:
            require(a[key] == b[key], f"{key} diverged at frame {a['sequence']}")
    require(all(x["nonblack_pixels"] for x in actual[args.warmup:]), "black gameplay frame")

    def captures(directory):
        return {p.name: bench.digest(p) for p in (directory / "samples").glob("*.rgba")}

    def guest(directory):
        return stable_guest(json.loads((directory / "stdout.log").read_text()))

    require(captures(ref) == captures(run), "capture mismatch")
    require(guest(ref) == guest(run), "guest state mismatch")
    sample = steady(lines, args.warmup, args.frames)
    rows = {}
    for line in lines:
        if line.startswith("FEX_FRAME "):
            seq, total, native, *_ = map(int, line.split()[1:])
            rows[seq] = total, native
    per_frame = []
    for seq in range(args.warmup + 1, args.frames + 1):
        total, native = (b - a for a, b in zip(rows[seq - 1], rows[seq]))
        require(0 <= native <= total and total > 0, "invalid frame coverage")
        per_frame.append([seq, total, native, native / total])
    report = coverage_metrics(sample, per_frame)
    with (run / "coverage.csv").open("w", newline="") as out:
        writer = csv.writer(out)
        writer.writerow(("frame", "charged", "native", "native_fraction"))
        writer.writerows(per_frame)
    write_fallback_csv(run / "fallback.csv", sample)
    bench.save(run / "coverage.json", report)
    print(json.dumps(report, indent=2))


def runners():
    for row in bench.output("ps", "-A", "-o", "pid=,pcpu=,comm=").splitlines():
        pid, cpu, *cmd = row.split(None, 2)
        if cmd and Path(cmd[0]).name == "ps5_live":
            # An idle scoped (non-rendering) process is distinct from
            # a live benchmark. Keep monitoring it on subsequent polls.
            if float(cpu) == 0:
                check = subprocess.run(["ps", "-p", pid, "-o", "state=,command="],
                                       capture_output=True, text=True)
                words = check.stdout.split()
                if words and words[0].startswith("S") and "--execute-scoped" in words:
                    continue
            yield int(pid), float(cpu)


def interactive_peer():
    # A live UI can spend hours at RT_DECISION. Admit at most one sleeping
    # interactive process. Any progress during measurement invalidates the run.
    peers = list(runners())
    if not peers:
        return None
    require(len(peers) == 1 and peers[0][1] < 5, "another live runner is busy")
    pid = peers[0][0]
    files = bench.output("lsof", "-a", "-p", str(pid), "-d", "2", "-Fn").splitlines()
    log = Path(next(x[1:] for x in files if x.startswith("n/")))
    before = log.stat()
    require(log.is_file() and time.time() - before.st_mtime > 5, "interactive runner recently active")
    with log.open("rb") as stream:
        stream.seek(max(0, before.st_size - 256))
        require(stream.read().splitlines()[-1].startswith(b"RT_DECISION "), "peer not at input gate")
    return [pid, log, before]


def contention(pid, idle):
    peers = [(p, c) for p, c in runners() if p != pid]
    if idle:
        other, log, before = idle
        after = log.stat()
        if (before.st_ino, before.st_size, before.st_mtime_ns) != (after.st_ino, after.st_size, after.st_mtime_ns):
            idle[2] = after
            return True
        return any(p != other or c >= 5 for p, c in peers)
    return bool(peers)


def backend_selector(backend):
    # Pin the original optimized reference even on pre-automatic runners.
    return "--experimental-native-blocks" if backend == "unicorn" else "--experimental-" + backend


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("build", "image", "shaders", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--reference", type=Path)
    parser.add_argument("--shader-exporter", type=Path, help="trusted local exporter for extended shader indices")
    parser.add_argument("--plan", type=Path)
    parser.add_argument("--backend", choices=("unicorn", "fexcore", "fexcore-aot"), required=True)
    parser.add_argument("--load", type=int, required=True)
    parser.add_argument("--marker", type=lambda s: list(map(int, s.split(","))), required=True)
    parser.add_argument("--skip", type=int, required=True)
    parser.add_argument("--frames", dest="count", type=int, default=120)
    parser.add_argument("--dispatches", type=int, nargs=2, required=True)
    parser.add_argument("--async-gameplay", action="store_true",
                        help="use normal one-frame CPU lead for both control and candidate")
    parser.add_argument("--coverage-only", action="store_true",
                        help="diagnostic single-instruction reentry after warmup, never score timing")
    parser.add_argument("--counters-only", action="store_true",
                        help="disable JIT detail timers and report only outer timings and counters")
    args = parser.parse_args()
    if (args.backend == "fexcore-aot") != bool(args.plan):
        parser.error("provide --plan only for fexcore-aot")
    if args.backend != "unicorn" and not args.reference:
        parser.error("FEXCore requires a scored --reference")
    if args.load < 2 or args.count < 120 or args.skip < len(args.marker):
        parser.error("require a load marker after frame one and at least 120 steady frames")
    args.warmup = args.load + args.skip - 1
    args.frames = args.warmup + args.count
    if args.counters_only:
        if args.backend != "fexcore" or args.coverage_only:
            parser.error("--counters-only requires --backend fexcore without --coverage-only")
        os.environ["PS5_FEX_TIMING"] = "0"
    if args.coverage_only:
        if args.backend != "fexcore":
            parser.error("coverage diagnostics require --backend fexcore")
        os.environ.update(PS5_FEX_CONTINUOUS="1", PS5_FEX_COVERAGE="1",
                          PS5_FEX_COVERAGE_AFTER=str(args.warmup))
    invert = os.environ.get("PS5_FEX_EXPERIMENT_INVERT")
    static = os.environ.get("PS5_FEX_EXPERIMENT_REGIONS")
    arm = os.environ.get("PS5_EXPERIMENT_ARM_NATIVE")
    if arm not in (None, "", "0") and (arm != "1" or args.coverage_only or args.backend != "fexcore"
            or os.environ.get("PS5_FEX_N0") == "1" or any(x not in (None, "", "0") for x in (invert, static))):
        parser.error("require an isolated ARM native experiment")
    if static not in (None, "", "0"):
        if (static not in ("shadow", "native") or args.backend != "fexcore" or
                args.coverage_only or os.environ.get("PS5_FEX_N0") == "1" or invert not in (None, "", "0")):
            parser.error("require an isolated FEX static region experiment")
    if invert not in (None, "", "0"):
        if (invert not in ("profile", "shadow", "native") or args.backend != "fexcore" or
                args.coverage_only or os.environ.get("PS5_FEX_N0") == "1"):
            parser.error("require an isolated FEX profile, shadow or native experiment")
    if os.environ.get("PS5_FEX_N0") == "1":
        os.environ["PS5_FEX_N0_BEGIN"] = str(args.warmup)
        os.environ["PS5_FEX_N0_END"] = str(args.frames)
    args.within_ms = 32
    args.capture_unique = False
    args.custom_args = gameplay_options(args)
    os.umask(0o077)
    require(bench.output("uname", "-m") == "arm64", "requires Apple silicon")
    power_source = bench.output("pmset", "-g", "batt").splitlines()[0]
    require("lowpowermode 1" not in " ".join(bench.output("pmset", "-g").split()), "low power mode")
    with bench.host_lock() as lease:
        run_locked(args, power_source, lease)


def save_inputs(args, run):
    inputs = dict(image=bench.digest(args.image), shaders=bench.digest(args.shaders / "index.json"),
                  load=args.load, frames=args.count, marker=args.marker, skip=args.skip,
                  dispatches=args.dispatches)
    # Keep existing zero-lag control manifests byte-identical.
    if args.async_gameplay:
        inputs["frame_lag"] = 1
    if getattr(args, "shader_exporter", None):
        exporter = args.shader_exporter.resolve(strict=True)
        inputs["shader_exporter"] = dict(
            directory=str(exporter), prepare_shaders=False,
            files={name: bench.digest(exporter / name) for name in (
                "metal-cache.conf", "prepare_live_shader_handoff.py",
                "inspect_continuation_export.py", "regenerate_frame_pack.sh")})
    bench.save(run / "inputs.json", inputs)
    if args.reference:
        require((args.reference / "inputs.json").read_bytes() == (run / "inputs.json").read_bytes(),
                "inputs changed (check --async-gameplay on both runs)")


def run_locked(args, power_source, lease):
    idle = interactive_peer()
    run = args.output.resolve()
    binary = args.build.resolve() / "ps5_live"
    require("CMAKE_BUILD_TYPE:STRING=Release" in (args.build / "CMakeCache.txt").read_text(),
            "need a Release build")
    run.mkdir(parents=True)
    cmd = [binary, args.image.resolve(), "--execute-launch"]
    cmd.append(backend_selector(args.backend))
    if args.plan:
        os.environ["PS5_FEX_AOT_CACHE"] = str(args.plan.absolute())
    cmd += ["--experimental-realtime", args.shaders.resolve(), "--headless-audio",
            "--realtime-gameplay", run / "observations", "--realtime-frames", str(args.frames),
            "--realtime-samples", run / "samples", *args.custom_args]
    save_inputs(args, run)
    bench.save(run / "context.json", dict(binary=bench.digest(binary), command=list(map(str, cmd)),
               power_source=power_source, interactive_peer=bool(idle), model=bench.output("sysctl", "-n", "machdep.cpu.brand_string"), power=bench.output("pmset", "-g")))
    with (run / "stdout.log").open("w") as out, (run / "stderr.log").open("w") as err, \
            (run / "load.jsonl").open("w") as load:
        with subprocess.Popen(cmd, cwd=run, stdin=subprocess.DEVNULL, stdout=out, stderr=err,
                              pass_fds=(lease.fileno(),)) as proc:
            while proc.poll() is None:
                sample = bench.sample_load(proc.pid)
                sample["contended"] = contention(proc.pid, idle) or sample["other_cpu"] > 400
                stamp_sample(sample)
                print(json.dumps(sample), file=load, flush=True)
                try:
                    proc.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    pass
    (run / "exit.txt").write_text(str(proc.returncode))
    require(proc.returncode == 0, f"ps5_live exited {proc.returncode}, see {run}")
    if args.coverage_only:
        return coverage_report(args)
    exit_sample = {}
    stamp_sample(exit_sample)
    require(not contention(proc.pid, idle), "concurrent runner at exit")
    score(args, resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss, exit_sample=exit_sample)


if __name__ == "__main__":
    main()
