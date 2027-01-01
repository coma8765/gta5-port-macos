"""Private Release launch-to-first-packet timings. See docs/benchmarking/SESSIONS.md."""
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
    from .arm_runtime_criteria import coverage
    from .session_matrix import indexed_executable
    from . import ssh_bench as bench
else:
    from arm_runtime_criteria import coverage
    from session_matrix import indexed_executable
    import ssh_bench as bench


BASE = "44fa9ca8c2d27cf79fcab759d5c33bac4a44f2069515a97ecf1f8b1dc89ad1b0"
OWNER_BASE = "5fbc7622cf16c2318e57d0fa988e0ae838f3aeeeb581daf6034c7a37f9d6bd73"
BASE_MODES = {BASE: "legacy", OWNER_BASE: "owner-v1"}


OPTIONS = ["--execute-session", "--extended-mappings", "--validate-runtime",
           "--stop-after-first-submission", "--scoped-seconds", "1200"]


def startup_coverage(log):
    sample = coverage(log.splitlines())
    if sample["status"] != "pass" or sample["sequence"] != 0:
        raise ValueError("startup coverage failed: " + sample.get(
            "reason", "require sequence zero, owner execution, no rejections and >=98% precompiled"))
    return dict(precompiled_charges=sample["precompiled"], checked_charges=sample["fex"],
                other_charges=sample["other"], total_charges=sample["total"],
                precompiled_pct=sample["precompiled_pct"], rejected=sample["rejected"],
                owner_runs=sample["owner_runs"], adapter_runs=sample["adapter_runs"])


def score(report, log, returncode, *, warmup=False, require_coverage=False, archived_baseline=None):
    if (returncode != 0 or report.get("executed") is not True or
            report.get("reason") != "submission_ready" or
            report.get("graphics_submission") != "graphics" or
            type(report.get("command_words")) is not int or report["command_words"] <= 0):
        raise ValueError("first graphics packet not reached")
    for key in ("worker_create_errors", "retired_submissions", "retired_dma",
                "indexed_flips", "chain_flips", "frames"):
        if type(report.get(key)) is not int or report[key] != 0:
            raise ValueError("unexpected " + key)
    if not warmup and log.count('"qualification_cache"') != 1:
        raise ValueError("missing or ambiguous qualification cache evidence")
    if not warmup and not re.search(r'^\s*"qualification_cache":\s*"hit"\s*,?$', log, re.M):
        raise ValueError("qualification cache miss")
    counters = {}
    if require_coverage:
        counters = startup_coverage(log)
    if archived_baseline is None:
        lines = bench.native_log(log)
    else:
        # Only these offline archives predate the separate ARM64 owner marker.
        # Their final engine must still prove it executed generated code.
        _, marker, live = ("\n" + log).rpartition("\nCPU_BACKEND ")
        if archived_baseline not in BASE_MODES or not marker or not live.startswith("fexcore\n"):
            raise ValueError("unexpected archived baseline backend")
        lines = live.splitlines()
    line, = [s for s in lines if s.startswith("ARM_NATIVE ")]
    seq, probes, entries, charges, blocks, validations, rejected, fex, ticks = map(int, line.split()[1:])
    if (seq or rejected or min(entries, charges, blocks, validations) <= 0 or
            min(probes, fex, ticks) < 0):
        raise ValueError("invalid native execution evidence")
    return dict(command_words=report["command_words"], entries=entries, blocks=blocks,
                fex_retired=fex, observed_packets=1, retired_submissions=0, rendered_frames=0,
                presented_frames=0, gpu_ms=None, presentation_fps=None, **counters)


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


INDEXED = ("PS5_INDEXED_FIRST_DRAW", "PS5_INDEXED_SPIRV_VAL", "PS5_INDEXED_TRANSLATE_STAGE")


def indexed_config(paths):
    if not any(paths):
        return {}
    if len(paths) != len(INDEXED) or not all(paths):
        raise ValueError("supply all three indexed compiler paths together")
    return {key: dict(path=path, sha256=bench.digest(Path(path))) for key, path in zip(INDEXED, paths)}


def launch_env(indexed):
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PS5_", "DYLD_"))}
    if indexed:
        if indexed_config([indexed[key]["path"] for key in INDEXED]) != indexed:
            raise ValueError("indexed tools changed")
        env.update({key: indexed[key]["path"] for key in INDEXED})
    return env


def native_program(header, scoped_sources, version=0, *, image_range=False):
    # Code generation may change. Match the immutable guest bytes, their
    # addresses, and the ordered entry table independently of block bodies.
    identity = hashlib.sha256()
    table = None
    populated = set()
    markers = []
    range_count = 0
    with header.open("rb") as lines:
        for line in lines:
            if b"PS5_ARM_OWNER_GRAPHS" in line or b"PS5_ARM_DATA_OFFSETS" in line:
                markers.append(line.strip())
            if image_range and b"PS5_ARM_IMAGE_RANGE" in line:
                match = re.fullmatch(rb"#define PS5_ARM_IMAGE_RANGE (0x[0-9a-f]+)ULL, ([0-9]+)ULL", line.strip())
                if not match:
                    raise ValueError("malformed native image range")
                base, size = int(match[1], 16), int(match[2])
                if not 0 < base < base + size <= 1 << 47:
                    raise ValueError("invalid native image range")
                range_count += 1
                identity.update(line)
            if version == 2 and b"control_graph" in line:
                raise ValueError("stale control graph")
            if scoped_sources and b"fp::select_ss<" in line and not re.search(
                    rb"fp::select_ss<[^>]+>\(m, \d+, .+\), \d+\)", line):
                raise ValueError("regenerate stale scalar source operands")
            if line.startswith((b"static constexpr Span ", b"static constexpr Entry ")):
                table = line.split()[3]
            if table and line.strip().startswith(b"{"):
                populated.add(table)
            if line.startswith(b"static constexpr uint8_t "):
                populated.add(b"bytes")
                identity.update(line)
            elif table:
                identity.update(line)
            if line.strip() == b"};":
                table = None
    if table or not {b"bytes", b"spans[]", b"entries[]"} <= populated:
        raise ValueError("missing generated program tables")
    expected = [f"#define PS5_ARM_OWNER_GRAPHS {version}".encode(),
                b"#define PS5_ARM_DATA_OFFSETS 1"] if version else []
    if image_range and range_count != 1:
        raise ValueError("native image range differs from generator")
    if markers != expected:
        raise ValueError("native graph mode differs from generator")
    return identity.hexdigest()


def native_headers(settings, single):
    direct = settings.get("PS5_ARM_NATIVE_HEADER", "")
    plural = settings["PS5_ARM_NATIVE_HEADERS"]
    if direct:
        if (not single or plural or not Path(direct).is_absolute() or ";" in direct or
                any(settings.get(key) not in ("ON", "OFF") for key in
                    ("PS5_ARM_FIXED_PAGES", "PS5_ARM_SERVICE_RESUME"))):
            raise ValueError("invalid single native header configuration")
        return [direct], True
    headers = plural.split(";")
    if not all(headers) or settings.get("PS5_ARM_FIXED_PAGES") == "ON":
        raise ValueError("invalid native registry configuration")
    return headers, False


def generated(build, source, headers, recipe, *, direct=False, single=False):
    registry = build / "native_registry.hpp"
    if direct:
        if len(headers) != 1 or registry.exists():
            raise ValueError("ambiguous direct native header build")
    else:
        body = registry.read_text()
        if re.findall(r'^#include "([^"]+)"', body, re.M) != headers:
            raise ValueError("native registry differs from configured headers")
    emitter = source / "tools/arm_native.py"
    graph = source / "tools/native_graph_emit.py"
    source_text = emitter.read_text()
    image_range = single and "#define PS5_ARM_IMAGE_RANGE " in source_text
    versions = re.findall(r"#define PS5_ARM_OWNER_GRAPHS (\d+)", source_text)
    if versions not in ([], ["1"], ["2"]):
        raise ValueError("unknown owner graph generator")
    version = int(versions[0]) if versions else 0
    if (version == 1) != ("control_{name}" in graph.read_text()):
        raise ValueError("inconsistent graph emitters")
    if not direct and (body.count("#ifdef PS5_ARM_OWNER_GRAPHS") != (len(headers) if version else 0) or
            body.count("PS5_ARM_OWNER_GRAPHS != 2") != (len(headers) if version == 2 else 0)):
        raise ValueError("stale native graph registry")
    generator = source / "tools/native_fp.py"
    calls = [line for line in generator.read_text().splitlines() if "fp::select_ss<" in line]
    if len(calls) != 1:
        raise ValueError("unknown scalar generator")
    scoped_sources = "{lhs}" in calls[0]
    paths = list(map(Path, headers))
    dependencies = [emitter, generator, graph]
    if single and "native_warm.fallback_paths(" in source_text:
        dependencies.append(source / "tools/native_warm.py")
    modified = max(p.stat().st_mtime_ns for p in dependencies)
    built = (build / "ps5_live").stat().st_mtime_ns
    if ((recipe and not recipe.stat().st_size) or (not direct and registry.stat().st_mtime_ns > built) or
            any(not modified <= p.stat().st_mtime_ns <= built for p in paths)):
        raise ValueError("regenerate programs and rebuild ps5_live")
    return dict(recipe=bench.digest(recipe) if recipe else None,
                mode=f"owner-v{version}" if version else "legacy", graph=bench.digest(graph),
                generator=bench.digest(generator), emitter=bench.digest(emitter),
                registry=None if direct else bench.digest(registry),
                programs=[native_program(p, scoped_sources, version, image_range=image_range) for p in paths])


def comparable(ctx, revision, *, single=False):
    headers, direct = native_headers(ctx["settings"], single)
    native = ctx.get("generated")
    if not isinstance(native, dict) or native.get("mode") not in ("legacy", "owner-v1", "owner-v2"):
        raise ValueError("comparison unavailable: missing native execution mode")
    if revision in BASE_MODES and native["mode"] != BASE_MODES[revision]:
        raise ValueError("native mode inconsistent with pinned revision")
    if (native.keys() != {"recipe", "mode", "graph", "generator", "emitter", "registry", "programs"} or
            (native["recipe"] is not None and not re.fullmatch("[a-f0-9]{64}", native["recipe"])) or
            not isinstance(native["programs"], list) or not native["programs"] or
            len(native["programs"]) != len(ctx["headers"]) or
            len(ctx["headers"]) != len(headers) or
            (direct and native["registry"] is not None) or
            (not direct and not re.fullmatch("[a-f0-9]{64}", native["registry"] or "")) or
            not all(re.fullmatch("[a-f0-9]{64}", x) for x in
                    [native["graph"], native["generator"], native["emitter"],
                     *native["programs"], *ctx["headers"]])):
        raise ValueError("invalid generated program identity")
    if native["recipe"] is None:
        return ctx
    settings = dict(ctx["settings"])
    del settings["PS5_ARM_NATIVE_HEADER" if direct else "PS5_ARM_NATIVE_HEADERS"]
    return dict(ctx, settings=settings, headers=native["programs"],
                generated=(native["recipe"], native["mode"], native["graph"]))


class Unmatched(ValueError):
    """Valid series without a common measurement basis."""


def check_match(left, right, before, after, *, single=False):
    a = comparable(left, before, single=single)
    b = comparable(right, after, single=single)
    if left["generated"]["mode"] != right["generated"]["mode"]:
        raise Unmatched("comparison unavailable: different native execution modes")
    if a != b or before == after:
        raise Unmatched("different conditions or identical revisions")


def measure(binary, source, folder, lease, *, warmup, indexed=None, require_coverage=False):
    bench.preflight()
    folder.mkdir(mode=0o700)
    (folder / "thermal").write_text(bench.output("pmset", "-g", "therm"))
    env = launch_env(indexed)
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
        row.update(score(report, (folder / "stderr").read_text(), proc.returncode, warmup=warmup,
                         require_coverage=require_coverage))
        if row["peers"]:
            raise ValueError("concurrent runner")
    except (KeyError, TypeError, ValueError) as exc:
        row["error"] = str(exc)
    return row


def context(build, sources, paths=(), recipe=None):
    settings = {}
    source = None
    for line in (build / "CMakeCache.txt").read_text().splitlines():
        if line.startswith("CMAKE_HOME_DIRECTORY:INTERNAL="):
            source = Path(line.split("=", 1)[1])
        match = re.match(r"^(PS5_\w+|CMAKE_(?:BUILD_TYPE|OSX_SYSROOT|CXX_\w+)|UNICORN_ROOT|FEX_ROOT):\w+=(.*)", line)
        if match:
            settings[match[1]] = match[2]
    if settings.get("CMAKE_BUILD_TYPE") != "Release" or not all(
            settings.get(k) == "ON" for k in ("PS5_CPU", "PS5_FEXCORE", "PS5_FEX_CHECKED_IR")):
        raise ValueError("Release with checked FEX required")
    if not source:
        raise ValueError("missing build source")
    headers, direct = native_headers(settings, len(sources) == 1)
    boot = bench.output("sysctl", "-n", "kern.bootsessionuuid")
    native = generated(build, source, headers, recipe, direct=direct, single=len(sources) == 1)
    return dict(generated=native, indexed=indexed_config(paths), boot=hashlib.sha256(boot.encode()).hexdigest(),
                cpu=bench.output("sysctl", "-n", "machdep.cpu.brand_string"),
                os=bench.output("sw_vers", "-buildVersion"), args=OPTIONS,
                compiler=bench.output(settings["CMAKE_CXX_COMPILER"], "--version"),
                settings=settings, inputs=[fingerprint(p) for p in sources],
                headers=[bench.digest(Path(p)) for p in headers],
                fex=bench.digest(Path(settings["FEX_ROOT"]) / "lib/libFEXCore.a"),
                unicorn=bench.digest(Path(settings["UNICORN_ROOT"]) / "lib/libunicorn.a"))


def full_revision(value):
    return isinstance(value, str) and bool(re.fullmatch(r"[a-f0-9]{40}(?:[a-f0-9]{24})?", value))


def validate_series(series, slots="ab"):
    if not full_revision(series.get("revision")):
        raise ValueError("need full revision")
    if (set(series.get("summary", {})) != set(slots) or len(series["warmup"]) != len(slots) or
            set(series).intersection("ab") != set(slots) or
            (slots == "ab" and len(series["a"]) != len(series["b"]))):
        raise ValueError("need completed series")
    for i, key in enumerate(slots):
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


def compare(base, trial, slots="ab"):
    validate_series(base, slots)
    validate_series(trial, slots)
    check_match(base["context"], trial["context"], base["revision"], trial["revision"], single=slots == "a")
    changes = []
    for key in slots:
        before, after = base[key], trial[key]
        if len(before) != len(after):
            raise Unmatched("different sample counts")
        left, right = base["summary"][key], trial["summary"][key]
        if before[0]["command_words"] != after[0]["command_words"]:
            raise Unmatched("different first packet lengths")
        changes.append(dict(slot=key, baseline=left, candidate=right,
                            delta_ms=right["median_ms"] - left["median_ms"]))
    return changes


def arguments(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("revision", help="full commit used to build ps5_live")
    parser.add_argument("a", type=Path)
    parser.add_argument("b", type=Path, nargs="?")
    parser.add_argument("--single", action="store_true", help="collect one input only")
    parser.add_argument("output", type=Path)
    parser.add_argument("--runs", type=int, default=3)
    parser.add_argument("--wait", type=int, default=0, help="seconds to wait for an exclusive host lock")
    parser.add_argument("--baseline", type=Path, help="earlier results.json")
    for key in INDEXED:
        parser.add_argument("--" + key[4:].lower().replace("_", "-"), type=indexed_executable, dest=key)
    parser.add_argument("--native-recipe", type=Path, help="private shared native generation recipe")
    args = parser.parse_args(argv)
    if args.single != (args.b is None):
        parser.error("use one input with --single or two inputs without it")
    if args.single and args.baseline:
        parser.error("compare single-input archives offline with session_report.py")
    paths = [getattr(args, key) for key in INDEXED]
    if any(paths) and not all(paths):
        parser.error("supply all three indexed compiler paths together")
    if args.runs < 2 or not full_revision(args.revision):
        parser.error("provide a full revision and at least two runs")
    return args, paths


def main():
    args, paths = arguments()
    build = args.build.resolve()
    binary = build / "ps5_live"
    slots = "a" if args.single else "ab"
    sources = [getattr(args, key).resolve(strict=True) for key in slots]
    with bench.host_lock(wait=args.wait) as lease:
        args.output.mkdir(mode=0o700)
        conditions = context(build, sources, paths, args.native_recipe)
        comparable(conditions, args.revision, single=args.single)
        if len(set(conditions["inputs"])) != len(slots):
            raise ValueError("two different inputs required")
        if args.baseline:
            base = json.loads(args.baseline.read_bytes())
            validate_series(base)
            check_match(base["context"], conditions, base["revision"], args.revision)
            if len(base["a"]) != args.runs:
                raise ValueError("baseline conditions differ")
        result = dict(context=conditions, revision=args.revision, binary=bench.digest(binary),
                      warmup=[], **{key: [] for key in slots})
        for n in range(args.runs + 1):
            for index, source in enumerate(sources):
                key = slots[index]
                folder = args.output / f"{key}-{n}"
                try:
                    row = measure(binary, source, folder, lease, warmup=n == 0, indexed=conditions["indexed"],
                                  require_coverage=args.single and args.revision != BASE)
                except TimeoutError:
                    row = dict(error="timeout")
                result[key if n else "warmup"].append(row)
                bench.save(args.output / "progress.json", result)
                print(key, n, row, flush=True)
                if "error" in row:
                    raise SystemExit("invalid sample, see private progress.json")
        if conditions != context(build, sources, paths, args.native_recipe) or result["binary"] != bench.digest(binary):
            raise ValueError("inputs or build changed")
        result["summary"] = {key: summary(result[key]) for key in slots}
        if args.baseline:
            result["comparison"] = compare(base, result)
        else:
            validate_series(result, slots)
        bench.save(args.output / "results.json", result)
        print(result.get("comparison", result["summary"]))


if __name__ == "__main__":
    main()
