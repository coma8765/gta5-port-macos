"""Private Release launch-to-first-packet timings. See docs/session-bench.md."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import re
import statistics
import subprocess
from threading import Event
import time

if __package__:
    from . import ssh_bench as bench
else:
    import ssh_bench as bench


OPTIONS = ["--execute-session", "--extended-mappings", "--validate-runtime",
           "--stop-after-first-submission", "--scoped-seconds", "1200"]


def score(report, log, returncode, *, warmup=False):
    if (returncode != 0 or report.get("executed") is not True or
            report.get("reason") != "submission_ready" or
            report.get("graphics_submission") != "graphics" or
            type(report.get("command_words")) is not int or report["command_words"] <= 0):
        raise ValueError("first graphics packet not reached")
    for key in ("worker_create_errors", "retired_submissions", "retired_dma",
                "indexed_flips", "chain_flips", "frames"):
        if type(report.get(key)) is not int or report[key] != 0:
            raise ValueError("unexpected " + key)
    if not warmup and not re.search(r'^\s*"qualification_cache":\s*"hit"\s*,?$', log, re.M):
        raise ValueError("qualification cache miss")
    if re.findall(r"^CPU_BACKEND (.+)$", log, re.M)[-1:] != ["fexcore"]:
        raise ValueError("unexpected backend")
    line, = [s for s in log.splitlines() if s.startswith("ARM_NATIVE ")]
    seq, probes, entries, charges, blocks, validations, rejected, fex, ticks = map(int, line.split()[1:])
    if (seq or rejected or min(entries, blocks, validations) <= 0 or
            min(probes, charges, fex, ticks) < 0):
        raise ValueError("invalid native execution evidence")
    return dict(command_words=report["command_words"], entries=entries, blocks=blocks,
                fex_retired=fex, observed_packets=1, retired_submissions=0, rendered_frames=0,
                presented_frames=0, gpu_ms=None, presentation_fps=None)


def summary(rows):
    if len(rows) < 2 or any("error" in row for row in rows):
        raise ValueError("incomplete samples")
    if len({row["command_words"] for row in rows}) != 1:
        raise ValueError("different packet lengths")
    times = [row["elapsed_ms"] for row in rows]
    return dict(median_ms=statistics.median(times), min_ms=min(times), max_ms=max(times))


def fingerprint(source):
    if source.is_file():
        return bench.digest(source)
    files = [(str(p.relative_to(source)), bench.digest(p))
             for p in sorted(source.rglob("*")) if p.is_file()]
    if not files:
        raise ValueError("empty input")
    return hashlib.sha256(json.dumps(files).encode()).hexdigest()


def measure(binary, source, folder, lease, *, warmup):
    bench.preflight()
    folder.mkdir(mode=0o700)
    (folder / "thermal").write_text(bench.output("pmset", "-g", "therm"))
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PS5_", "DYLD_"))}
    samples = []
    done = Event()

    def monitor(proc):
        while not done.is_set():
            try:
                samples.append(bench.sample_load(proc.pid))
            except Exception:
                proc.kill()
                raise
            if time.monotonic_ns() - start > 1500 * 10**9:
                proc.kill()
                raise TimeoutError("runner timeout")
            done.wait(5)

    with (folder / "stdout").open("wb") as out, (folder / "stderr").open("wb") as err, \
            ThreadPoolExecutor(max_workers=1) as pool:
        start = time.monotonic_ns()
        with subprocess.Popen([binary, source, *OPTIONS], cwd=folder, env=env,
                              stdin=subprocess.DEVNULL, stdout=out, stderr=err,
                              pass_fds=(lease.fileno(),)) as proc:
            try:
                task = pool.submit(monitor, proc)
                proc.wait()
                elapsed = (time.monotonic_ns() - start) / 1e6
            finally:
                done.set()
                if proc.poll() is None:
                    proc.kill()
            task.result()
    bench.save(folder / "load.json", samples)
    row = dict(elapsed_ms=elapsed, exit_code=proc.returncode,
               peers=max((s["other_runners"] for s in samples), default=0))
    try:
        report = json.loads((folder / "stdout").read_bytes())
        row["reason"] = report["reason"]
        row.update(score(report, (folder / "stderr").read_text(), proc.returncode, warmup=warmup))
        if row["peers"]:
            raise ValueError("concurrent runner")
    except (KeyError, TypeError, ValueError) as exc:
        row["error"] = str(exc)
    return row


def context(build, sources):
    settings = {}
    for line in (build / "CMakeCache.txt").read_text().splitlines():
        match = re.match(r"^(PS5_\w+|CMAKE_(?:BUILD_TYPE|OSX_SYSROOT|CXX_\w+)|UNICORN_ROOT|FEX_ROOT):\w+=(.*)", line)
        if match:
            settings[match[1]] = match[2]
    if settings.get("CMAKE_BUILD_TYPE") != "Release":
        raise ValueError("Release required")
    headers = settings["PS5_ARM_NATIVE_HEADERS"].split(";")
    boot = bench.output("sysctl", "-n", "kern.bootsessionuuid")
    return dict(boot=hashlib.sha256(boot.encode()).hexdigest(),
                cpu=bench.output("sysctl", "-n", "machdep.cpu.brand_string"),
                os=bench.output("sw_vers", "-buildVersion"), args=OPTIONS,
                compiler=bench.output(settings["CMAKE_CXX_COMPILER"], "--version"),
                settings=settings, inputs=[fingerprint(p) for p in sources],
                headers=[bench.digest(Path(p)) for p in headers],
                fex=bench.digest(Path(settings["FEX_ROOT"]) / "lib/libFEXCore.a"),
                unicorn=bench.digest(Path(settings["UNICORN_ROOT"]) / "lib/libunicorn.a"))


def full_revision(value):
    return isinstance(value, str) and bool(re.fullmatch(r"[a-f0-9]{40}(?:[a-f0-9]{24})?", value))


def validate_series(series):
    if not full_revision(series.get("revision")):
        raise ValueError("need full revision")
    if ("summary" not in series or len(series["warmup"]) != 2 or
            len(series["a"]) != len(series["b"])):
        raise ValueError("need completed series")
    for i, key in enumerate("ab"):
        rows = series[key]
        if summary(rows) != series["summary"][key]:
            raise ValueError("inconsistent summary")
        for row in [series["warmup"][i], *rows]:
            if ("error" in row or row["exit_code"] or row["peers"] or
                    row["reason"] != "submission_ready" or row["observed_packets"] != 1 or
                    row["retired_submissions"] or row["rendered_frames"] or row["presented_frames"] or
                    row["gpu_ms"] is not None or row["presentation_fps"] is not None or
                    row["command_words"] != rows[0]["command_words"] or
                    min(row["entries"], row["blocks"], row["command_words"], row["elapsed_ms"]) <= 0 or
                    row["fex_retired"] < 0):
                raise ValueError("invalid archived sample")


def compare(base, trial):
    validate_series(base)
    validate_series(trial)
    if base["context"] != trial["context"] or base["revision"] == trial["revision"]:
        raise ValueError("different conditions or identical revisions")
    changes = []
    for key in ("a", "b"):
        before, after = base[key], trial[key]
        if len(before) != len(after):
            raise ValueError("different sample counts")
        left, right = base["summary"][key], trial["summary"][key]
        if before[0]["command_words"] != after[0]["command_words"]:
            raise ValueError("different first packet lengths")
        changes.append(dict(slot=key, baseline=left, candidate=right,
                            delta_ms=right["median_ms"] - left["median_ms"]))
    return changes


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("revision", help="full commit used to build ps5_live")
    parser.add_argument("a", type=Path)
    parser.add_argument("b", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--runs", type=int, default=3)
    parser.add_argument("--wait", type=int, default=0, help="seconds to wait for an exclusive host lock")
    parser.add_argument("--baseline", type=Path, help="earlier results.json")
    args = parser.parse_args()
    if args.runs < 2 or not full_revision(args.revision):
        parser.error("provide a full revision and at least two runs")
    build = args.build.resolve()
    binary = build / "ps5_live"
    sources = [args.a.resolve(strict=True), args.b.resolve(strict=True)]
    with bench.host_lock(wait=args.wait) as lease:
        args.output.mkdir(mode=0o700)
        conditions = context(build, sources)
        if conditions["inputs"][0] == conditions["inputs"][1]:
            raise ValueError("two different inputs required")
        if args.baseline:
            base = json.loads(args.baseline.read_bytes())
            validate_series(base)
            if (conditions != base["context"] or
                    base["revision"] == args.revision or len(base["a"]) != args.runs):
                raise ValueError("baseline conditions differ")
        result = dict(context=conditions, revision=args.revision, binary=bench.digest(binary),
                      a=[], b=[], warmup=[])
        for n in range(args.runs + 1):
            for index, source in enumerate(sources):
                key = "ab"[index]
                folder = args.output / f"{key}-{n}"
                try:
                    row = measure(binary, source, folder, lease, warmup=n == 0)
                except TimeoutError:
                    row = dict(error="timeout")
                result[key if n else "warmup"].append(row)
                bench.save(args.output / "progress.json", result)
                print(key, n, row, flush=True)
                if "error" in row:
                    raise SystemExit("invalid sample, see private progress.json")
        if conditions != context(build, sources) or result["binary"] != bench.digest(binary):
            raise ValueError("inputs or build changed")
        result["summary"] = {key: summary(result[key]) for key in "ab"}
        if args.baseline:
            result["comparison"] = compare(base, result)
        else:
            validate_series(result)
        bench.save(args.output / "results.json", result)
        print(result.get("comparison", result["summary"]))


if __name__ == "__main__":
    main()
