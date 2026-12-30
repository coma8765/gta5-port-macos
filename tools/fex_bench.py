"""Offline ARM64 telemetry and historical FEX benchmark log readers."""

import csv
import json
import math
import statistics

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


def check_lag(records, lag):
    require(all(type(f.get("frame_lag")) is int and f["frame_lag"] == lag for f in records),
            "wrong frame lag")
    if lag:
        require(any(f.get("cross_frame") is True for f in records), "no cross-frame progress")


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


def arm_report(lines, warmup, last, required=True, counters_only=False):
    """Count actual generated execution separately from residual FEX and the pooled native field."""
    keys = ('probes', 'entries', 'charges', 'blocks', 'validations', 'rejected', 'fex_retired', 'ticks_ns')
    samples = [line.split()[1:] for line in lines if line.startswith('ARM_NATIVE ')]
    terminal = [line.split()[1:] for line in lines if line.startswith('ARM_NATIVE_THREADS ')]
    if not required and not samples and not terminal:
        return None
    frames = [line.split()[1:5] for line in lines if line.startswith('FEX_FRAME ')]
    require(len(samples) == len(frames) == last and 0 < warmup < last,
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
