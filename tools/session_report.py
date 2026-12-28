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


def archive(folder):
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
    require(isinstance(ctx["inputs"], list) and len(ctx["inputs"]) == 2 and
            len(set(ctx["inputs"])) == 2 and isinstance(ctx["headers"], list) and
            len(ctx["headers"]) == len(settings["PS5_ARM_NATIVE_HEADERS"].split(";")) and
            all(digest(item) for item in ctx["inputs"] + ctx["headers"]), "invalid workload identity")
    require(all(settings["PS5_ARM_NATIVE_HEADERS"].split(";")) and
            all(isinstance(v, str) for v in settings.values()), "invalid build settings")
    indexed = ctx.get("indexed", {})
    require(isinstance(indexed, dict) and (not indexed or
            (set(indexed) == set(startup.INDEXED) and
             all(tool.keys() == {"path", "sha256"} and Path(tool["path"]).is_absolute() and
                 digest(tool["sha256"]) for tool in indexed.values()))), "invalid indexed tools")
    startup.validate_series(series)
    for i, slot in enumerate("ab"):
        for n, row in enumerate([series["warmup"][i], *series[slot]]):
            directory = folder / f"{slot}-{n}"
            log = (directory / "stderr").read_text()
            evidence = startup.score(load(directory / "stdout"), log, row["exit_code"], warmup=n == 0)
            require(row.keys() == evidence.keys() | {"exit_code", "peers", "elapsed_ms", "reason"} and
                    positive(row["elapsed_ms"]) and type(row["exit_code"]) is int and
                    type(row["peers"]) is int and all(type(row[k]) is type(v) and row[k] == v
                                                       for k, v in evidence.items()),
                    "startup evidence mismatch")
    return series


def spread(values):
    return dict(median=statistics.median(values), minimum=min(values), maximum=max(values))


def menu(report, series, slot):
    if report is None:
        return None
    require(report["binary"] == series["binary"] and report["revision"] == series["revision"] and
            report["context"] == series["context"], "menu archive identity mismatch")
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
                type(row["rendered"]) is int and isinstance(times, list) and
                2 <= len(times) <= row["rendered"] and all(type(t) is int and t >= 0 for t in times) and
                all(a < b for a, b in zip(times, times[1:])), "invalid presentation sample")
        # N host presentation timestamps bound N-1 intervals.
        rates.append((len(times) - 1) * 1e9 / (times[-1] - times[0]))
        if row["gpu_ms"] is not None:
            require(positive(row["gpu_ms"]), "invalid GPU interval")
            gpu.append(row["gpu_ms"])
    require(not gpu or len(gpu) == len(rows), "partial GPU timing")
    return dict(compatible=True, presentation_fps=spread(rates), gpu_ms=spread(gpu) if gpu else None,
                counts=[dict(submitted=r["submitted"], rendered=r["rendered"],
                             presented=len(r["host_present_ns"])) for r in rows])


def audit(baseline, candidate, baseline_revision=BASE):
    base, trial = archive(baseline), archive(candidate)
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
            require(all(a[k] == b[k] for k in ("workload", "cache", "options")) and
                    len(a["samples"]) == len(b["samples"]), "different menu conditions")
            change["delta_presentation_fps"] = (right["presentation_fps"]["median"] -
                                                left["presentation_fps"]["median"])
    return changes


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("candidate", type=Path)
    parser.add_argument("--baseline-revision", choices=startup.BASE_MODES, default=BASE)
    args = parser.parse_args()
    try:
        print(json.dumps(audit(args.baseline, args.candidate, args.baseline_revision), allow_nan=False, indent=2))
    except (ValueError, KeyError, TypeError, IndexError, AttributeError, OverflowError, OSError) as exc:
        parser.error(str(exc))
