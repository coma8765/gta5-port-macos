"""Audit private #942 session archives offline. Never starts a runner."""
import argparse
import json
import math
from pathlib import Path
import re
import statistics

if __package__:
    from . import session_bench as startup
else:
    import session_bench as startup

BASE = startup.BASE


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def digest(value):
    return isinstance(value, str) and re.fullmatch("[0-9a-f]{64}", value)


def positive(value):
    return type(value) in (int, float) and math.isfinite(value) and value > 0


def load(path):
    return json.loads(path.read_bytes())


def archive(folder, slots="ab", *, baseline=False):
    series = load(folder / "results.json")
    ctx = series["context"]
    settings = ctx["settings"]
    require(all(digest(value) for value in (series["binary"], ctx["boot"], ctx["fex"], ctx["unicorn"])),
            "missing build or host identity")
    require(all(isinstance(ctx[k], str) and ctx[k].strip() for k in ("cpu", "os", "compiler"))
            and ctx["args"] == startup.OPTIONS, "invalid startup environment")
    require(settings["CMAKE_BUILD_TYPE"] == "Release" and
            all(settings[k] == "ON" for k in ("PS5_CPU", "PS5_FEXCORE", "PS5_FEX_CHECKED_IR")),
            "expected Release with checked FEX")
    require(isinstance(ctx["inputs"], list) and len(ctx["inputs"]) == len(slots) and
            len(set(ctx["inputs"])) == len(slots) and isinstance(ctx["headers"], list) and
            all(digest(item) for item in ctx["inputs"] + ctx["headers"]), "invalid workload identity")
    require(all(isinstance(v, str) for v in settings.values()), "invalid build settings")
    indexed = ctx.get("indexed", {})
    require(isinstance(indexed, dict) and (not indexed or
            (set(indexed) == set(startup.INDEXED) and
             all(tool.keys() == {"path", "sha256"} and Path(tool["path"]).is_absolute() and
                 digest(tool["sha256"]) for tool in indexed.values()))), "invalid indexed tools")
    startup.validate_series(series, slots)
    startup.comparable(ctx, series["revision"], single=slots == "a")
    for i, slot in enumerate(slots):
        for n, row in enumerate([series["warmup"][i], *series[slot]]):
            directory = folder / f"{slot}-{n}"
            log = (directory / "stderr").read_text()
            evidence = startup.score(load(directory / "stdout"), log, row["exit_code"], warmup=n == 0,
                                     require_coverage=slots == "a" and not baseline,
                                     archived_baseline=series["revision"] if baseline else None)
            require(row.keys() == evidence.keys() | {"exit_code", "peers", "elapsed_ms", "reason"} and
                    positive(row["elapsed_ms"]) and type(row["exit_code"]) is int and
                    type(row["peers"]) is int and all(type(row[k]) is type(v) and row[k] == v
                                                       for k, v in evidence.items()),
                    "startup evidence mismatch")
    return series


def spread(values):
    return dict(median=statistics.median(values), minimum=min(values), maximum=max(values))


def menu(report, series, slot, *, single=False):
    if report is None:
        return None
    require(report["binary"] == series["binary"] and report["revision"] == series["revision"] and
            report["context"] == series["context"], "menu archive identity mismatch")
    if single:
        require("b" not in report, "expected single menu")
    data = report[slot]
    if data is None:
        return None
    rows = data["samples"]
    require(type(data["compatible"]) is bool and isinstance(rows, list), "invalid menu status")
    if not rows:
        require(data.keys() == {"compatible", "samples"}, "unexpected unmeasured menu fields")
        return dict(compatible=data["compatible"], presentation_fps=None)
    options = data["options"]
    require(isinstance(options, list) and options[:1] == ["--execute-session"] and
            all(isinstance(arg, str) for arg in options) and
            all(options.count(flag) == 1 for flag in ("--execute-session", "--validate-runtime", "--extended-mappings"))
            and not any(arg.startswith(("--execute-scoped", "--experimental-", "--unset-experimental-",
                                        "--unicorn", "--large-mappings", "--stop-after-first-submission"))
                        for arg in options), "expected automatic common session")
    require(data.keys() == {"compatible", "samples", "workload", "cache", "options", "indexed"} and
            series["context"]["generated"]["recipe"] and data["indexed"] and
            data["indexed"] == series["context"].get("indexed") and
            data["compatible"] and len(rows) >= 2 and digest(data["workload"]) and
            data["cache"] in ("cold", "warm"), "invalid menu conditions")
    rates, gpu = [], []
    for row in rows:
        times = row.get("host_present_ns")
        require(row.keys() == {"host_present_ns", "submitted", "rendered", "gpu_ms", "error"} and
                row["error"] is None and type(row["submitted"]) is int and row["submitted"] > 0 and
                type(row["rendered"]) is int and row["rendered"] > 0, "invalid presentation sample")
        if single and times is None:
            rates.append(None)
        else:
            require(isinstance(times, list) and
                    2 <= len(times) <= row["rendered"] and all(type(t) is int and t >= 0 for t in times) and
                    all(a < b for a, b in zip(times, times[1:])), "invalid presentation sample")
            # N host presentation timestamps bound N-1 intervals.
            rates.append((len(times) - 1) * 1e9 / (times[-1] - times[0]))
        if row["gpu_ms"] is not None:
            require(positive(row["gpu_ms"]), "invalid GPU interval")
            gpu.append(row["gpu_ms"])
    require(not gpu or len(gpu) == len(rows), "partial GPU timing")
    require(None not in rates or all(rate is None for rate in rates), "partial presentation timing")
    result = dict(compatible=True, presentation_fps=spread(rates) if None not in rates else None,
                  gpu_ms=spread(gpu) if gpu else None,
                  counts=[dict(submitted=r["submitted"], rendered=r["rendered"],
                               presented=len(r["host_present_ns"]) if r["host_present_ns"] else None)
                          for r in rows])
    if single:
        result.update(samples=[dict(presentation_fps=rate, gpu_ms=row["gpu_ms"], error=row["error"])
                               for rate, row in zip(rates, rows)],
                      workload=data["workload"], cache=data["cache"], options=options)
    return result


def same_menu(a, b):
    return (all(a[k] == b[k] for k in ("workload", "cache", "options")) and
            len(a["samples"]) == len(b["samples"]))


def single_archive(folder, *, baseline=False):
    series = archive(folder, "a", baseline=baseline)
    path = folder / "menu.json"
    evidence = load(path) if path.exists() else None
    return series, menu(evidence, series, "a", single=True)


def single_report(candidate, baseline=None):
    trial, right = single_archive(candidate)
    mode = trial["context"]["generated"]["mode"]
    result = dict(revision=trial["revision"], binary=trial["binary"], context=trial["context"],
                  candidate=trial["summary"]["a"], samples=trial["a"], candidate_menu=right,
                  baseline_revision=BASE, delta_ms=None, delta_presentation_fps=None)
    if baseline is None:
        reason = (f"different native execution modes ({startup.BASE_MODES[BASE]} vs {mode})"
                  if mode != startup.BASE_MODES[BASE] else "no baseline archive")
    else:
        base, left = single_archive(baseline, baseline=True)
        require(base["revision"] == BASE and trial["revision"] != BASE and
                base["binary"] != trial["binary"], "invalid build pair")
        try:
            change, = startup.compare(base, trial, "a")
        except startup.Unmatched as exc:
            reason = str(exc)
        else:
            result.update(baseline=change["baseline"], delta_ms=change["delta_ms"], baseline_menu=left)
            if not all(item and item["presentation_fps"] for item in (left, right)):
                result["menu_unavailable"] = "missing baseline or candidate presentation timing"
            elif not same_menu(left, right):
                result["menu_unavailable"] = "different menu conditions"
            else:
                result["delta_presentation_fps"] = (right["presentation_fps"]["median"] -
                                                    left["presentation_fps"]["median"])
            return result
    result.update(startup_unavailable=reason, menu_unavailable=reason)
    return result


def audit(baseline, candidate, baseline_revision=BASE):
    base, trial = archive(baseline, baseline=True), archive(candidate)
    require(baseline_revision in startup.BASE_MODES and base["revision"] == baseline_revision and
            base["binary"] != trial["binary"], "invalid build pair")
    changes = startup.compare(base, trial)
    menus = [load(p) if p.exists() else None for p in (baseline / "menu.json", candidate / "menu.json")]
    for change in changes:
        slot = change["slot"]
        left, right = [menu(m, s, slot) for m, s in zip(menus, (base, trial))]
        change.update(baseline_revision=baseline_revision, native_mode=base["context"]["generated"]["mode"])
        change.update(samples=len(base[slot]), baseline_menu=left, candidate_menu=right,
                      delta_presentation_fps=None)
        if all(item and item["presentation_fps"] for item in (left, right)):
            a, b = [m[slot] for m in menus]
            require(same_menu(a, b), "different menu conditions")
            change["delta_presentation_fps"] = (right["presentation_fps"]["median"] -
                                                left["presentation_fps"]["median"])
    return changes


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--single", action="store_true", help="report absolute single-input results")
    parser.add_argument("baseline", type=Path, nargs="?")
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--baseline-revision", choices=startup.BASE_MODES, default=BASE)
    args = parser.parse_args(argv)
    if args.single and args.baseline_revision != BASE:
        parser.error("single-input reports use the 44fa9ca8 baseline")
    if not args.single and not args.baseline:
        parser.error("paired reports require a baseline")
    try:
        result = (single_report(args.candidate, args.baseline) if args.single else
                  audit(args.baseline, args.candidate, args.baseline_revision))
        print(json.dumps(result, allow_nan=False, indent=2))
    except (ValueError, KeyError, TypeError, IndexError, AttributeError, OverflowError, OSError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
