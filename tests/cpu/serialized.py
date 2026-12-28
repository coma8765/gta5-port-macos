"""Full serialized run, separate from CTest. Usage: python3 tests/cpu/serialized.py build"""
import hashlib
import json
import os
import shutil
import stat
import math
import platform
import re
import tempfile
import xml.etree.ElementTree as ET
from pathlib import Path
import subprocess
import sys
import time


def duration(value):
    if type(value) not in (float, int) or not math.isfinite(value) or value < 0:
        raise ValueError("invalid duration")
    return value


def measure(build, *, correctness_only=False):
    report = dict(schema_version=1, track="cpu", backend="unicorn", mode="serialized",
                  scope="synthetic_diagnostic", status="fail", reason="worker_failed",
                  last_stage="none")

    def run(target, *args, timeout=10):
        command = [build / target, *args]
        if target != "cpu_test" or os.environ.get("PS5_EXPERIMENT_ARM_NATIVE") != "1":
            return subprocess.check_output(command, timeout=timeout)
        # Each cancellation control also creates its own FEX engine. Keep its
        # teardown reports distinct from the live parent's telemetry. Relay
        # diagnostics on every exit, including timeouts, in bounded chunks.
        with tempfile.TemporaryFile(mode="w+", encoding="utf-8", errors="backslashreplace") as log:
            try:
                return subprocess.check_output(command, timeout=timeout, stderr=log)
            finally:
                log.seek(0)
                for chunk in iter(lambda: log.readline(4096), ""):
                    for line in chunk.splitlines():
                        print("[cpu_test]", line, file=sys.stderr)

    def benchmark(command, mode, contexts):
        result = json.loads(run("ps5_serialized", command, timeout=180))
        batches = result["batches"]
        if result["mode"] != mode or result["contexts"] != contexts or len(batches) != 3:
            raise ValueError("unexpected benchmark mode or batch count")
        duration(result["service_batch_us"])
        for batch in batches:
            switches = batch["switches"]
            if type(switches) is not int or (switches != 0 if contexts == 1 else switches < 2000):
                raise ValueError("invalid switch count")
            if duration(batch["p50_ms"]) > duration(batch["p95_ms"]):
                raise ValueError("inverted percentiles")
        worst = max(batch["p95_ms"] for batch in batches)
        result.update(worst_p95_ms=worst, timing="within_target" if worst <= 10 else
                      "profile" if worst <= 16.67 else "over_budget")
        return result

    try:
        cold = []
        for _ in range(20):
            start = time.monotonic_ns()
            run("ps5_serialized", "smoke")
            cold.append(duration((time.monotonic_ns() - start) / 1e6))
        report.update(cold_launches=len(cold), cold_p95_ms=sorted(cold)[18],
                      last_stage="cold_launches_complete")

        latency = []
        for _ in range(100):
            result = json.loads(run("cpu_test"))
            if result["contexts_started"] != 2 or duration(result["cancellation_ms"]) > 100:
                raise ValueError("invalid cancellation result")
            latency.append(result["cancellation_ms"])
        report.update(cancellations=len(latency), cancellation_contexts=2,
                      max_cancellation_ms=max(latency), last_stage="cancellations_complete")

        for seed in range(100):
            report["failing_seed"] = seed
            run("ps5_serialized", str(seed))
        del report["failing_seed"]
        report.update(first_seed=0, last_seed=99, seed_count=100, locked_increments_per_seed=200000,
                      payload=12345, tls=[101, 102], last_stage="scheduling_complete")
        if correctness_only:
            report.update(status="pass", reason="ok", correctness_only=True)
            return report
        report["baseline"] = benchmark("bench", "single", 1)
        report["last_stage"] = "baseline_complete"
        pair = benchmark("bench-pair", "serialized_pair", 2)
        worst = max(report["baseline"], pair, key=lambda mode: mode["worst_p95_ms"])
        report.update(benchmark=pair, worst_p95_ms=worst["worst_p95_ms"], timing=worst["timing"],
                      status="pass", reason="ok", last_stage="benchmark_complete")
    except FileNotFoundError:
        report.update(status="blocked", reason="missing_worker")
    except PermissionError:
        report.update(status="blocked", reason="worker_unavailable")
    except subprocess.CalledProcessError as error:
        if error.returncode == 77:
            report.update(status="blocked", reason="host_unavailable")
        report["worker_exit"] = error.returncode
    except subprocess.TimeoutExpired:
        report.update(reason="worker_timeout")
    except (ValueError, KeyError, TypeError, OverflowError):
        report.update(reason="invalid_worker_result")
    except OSError:
        report.update(status="blocked", reason="worker_unavailable")
    return report


CONTROLS = {"cpu_control", "runtime.startup", "runtime.indirect", "runtime.session",
            "runtime.read", "runtime.callable", "runtime.bounded", "runtime.traps",
            "loader_plan", "runtime.native_startup", "runtime.live_gate", "runtime.native_boundary",
            "runtime.live_backing", "runtime.live_limits"}


PATTERN = "^(" + "|".join(map(re.escape, sorted(CONTROLS))) + ")$"


def configuration(build):
    return json.loads(subprocess.check_output([build / "ps5_serialized", "configuration"], timeout=5))


def qualify(build, *, correctness_only=False):
    """Require the controls from this build before assigning timing results."""
    result = dict(schema_version=1, track="cpu", backend="unicorn", mode="serialized",
                  scope="generated_only", parallel="unsupported", private_eligible=False,
                  host=dict(architecture=platform.machine(), macos=platform.mac_ver()[0]),
                  status="blocked", reason="missing_worker", last_stage="none")
    try:
        config = configuration(build)
        result["configuration"] = config
        if (config["version"] != "2.1.4" or config["build"] != "Release"
                or result["host"]["architecture"] != "arm64" or not result["host"]["macos"]):
            result.update(reason="unsupported_configuration")
            return result
        result.update(last_stage="configuration_checked", reason="missing_controls")
        with tempfile.TemporaryDirectory() as scratch:
            path = Path(scratch) / "controls.xml"
            env = dict(os.environ, PS5_CONTROL_ROOT=str(build.resolve()))
            if not (build / "CMakeCache.txt").exists():
                env["PATH"] = str(build.resolve() / "bin") + os.pathsep + os.environ.get("PATH", "")
            run = subprocess.run(["ctest", "--test-dir", build, "-R", PATTERN, "--output-junit", path],
                                 stdout=sys.stderr, timeout=120, env=env)
            checks = {}
            for case in ET.parse(path).iter("testcase"):
                status = case.attrib["status"]
                if case.find("failure") is not None or case.find("error") is not None:
                    status = "fail"
                elif status == "run" and case.find("skipped") is not None:
                    status = "skipped"
                if case.attrib["name"] in checks:
                    raise ValueError("duplicate control")
                checks[case.attrib["name"]] = status
        result["controls"] = checks
        # CTest also returns 8 for a registered executable that was never built.
        # Only excuse that exit when the report accounts for every control.
        missing_binary = (run.returncode == 8 and checks.keys() == CONTROLS
                          and "notrun" in checks.values())
        if ((run.returncode and not missing_binary)
                or any(s not in ("run", "notrun", "disabled", "skipped") for s in checks.values())):
            result.update(status="fail", reason="control_failed")
            return result
        if checks.keys() != CONTROLS or any(s != "run" for s in checks.values()):
            return result
        result.update(measure(build, correctness_only=correctness_only))
        result["scope"] = "generated_only"
        if result["status"] == "pass" and not correctness_only:
            worst = max(result[key]["worst_p95_ms"] for key in ("baseline", "benchmark"))
            result["real_time"] = ("within_target" if worst <= 10 else "profile_and_retest"
                                   if worst <= 16.67 else "over_budget")
    except (FileNotFoundError, PermissionError):
        if result["last_stage"] == "configuration_checked":
            result.update(status="fail", reason="qualification_failed")
    except (subprocess.SubprocessError, ValueError, KeyError, TypeError, ET.ParseError, OSError):
        result.update(status="fail", reason="qualification_failed")
    return result


# The live target links this entire list with the archive ID. Never accept a
# caller-selected subset, additional paths or a caller-supplied cache location.
LIVE = ("ps5_serialized", "cpu_test", "startup_test", "indirect_test", "session_test",
        "ps5run", "bounded_test", "traps_test", "loader_plan_test", "native_startup_test",
        "native_boundary_test", "live_backing_test", "live_limits_test", "ps5_live")


def verify_build(build, build_id, names):
    if not re.fullmatch(r"ps5-live-[0-9a-f]{64}", build_id) or names != ":".join(LIVE):
        raise SystemExit("qualification build mismatch")
    marker = build_id.encode() + b"\0"
    for name in LIVE:
        path = build / name
        if not path.is_file() or not os.access(path, os.X_OK) or marker not in path.read_bytes():
            raise SystemExit("qualification build mismatch")


def load_commands(images):
    # One process per batch. The system tools can be arm64e and the Rosetta
    # helper is x86_64. Keep each universal binary's native slice separate.
    info = subprocess.check_output(["/usr/bin/otool", "-l", *sorted(images)], text=True, timeout=10)
    sections = re.split(r"^(/.+?)(?: \(architecture ([^()]+)\))?:\n", info, flags=re.M)
    commands = {}
    for i in range(1, len(sections), 3):
        name, arch, body = sections[i:i + 3]
        if arch in (None, "arm64", "arm64e") or Path(name) not in commands:
            commands[Path(name)] = body
    if set(commands) != images or any("cmd LC_SEGMENT_64" not in text for text in commands.values()):
        raise ValueError("unknown image")
    return commands


def dependencies(executables):
    """Follow each Mach-O load chain with its own dyld run-path stack."""
    found = set()
    images = {path.resolve(strict=True) for path in executables}
    commands = load_commands(images)
    for exe in images:
        pending, seen = [(exe, [])], set()
        while pending:
            image, inherited = pending.pop()
            if image in seen:
                continue
            seen.add(image)
            if image not in commands:
                commands.update(load_commands({image}))
            info = commands[image]
            paths, loads = [], []
            for command in info.split("Load command ")[1:]:
                kind = command.split(None, 3)[2]
                if kind == "LC_ID_DYLIB" or not (kind.endswith("_DYLIB") or kind == "LC_RPATH"):
                    continue
                name = re.search(r"^\s*(?:name|path) (.+) \(offset \d+\)$", command, re.M)
                if not name:
                    raise ValueError("unrecognized load command")
                path = name[1].replace("@loader_path", str(image.parent)).replace(
                    "@executable_path", str(exe.parent))
                (paths if kind == "LC_RPATH" else loads).append(path)
            paths += inherited
            for path in loads:
                if path.startswith(("/usr/lib/", "/System/Library/")):
                    continue
                if path.startswith("@rpath/"):
                    path = next((root + path[6:] for root in paths if Path(root + path[6:]).is_file()), "")
                if not Path(path).is_absolute():
                    raise ValueError("unresolved library")
                library = Path(path).resolve(strict=True)
                found.add(library)
                pending.append((library, paths))
    return found


def snapshot(build, build_id):
    """Only digest local generated controls. No input image or launch arguments."""
    cache = build / "CMakeCache.txt"
    settings = dict(re.findall(r"^(\w+):\w+=(.*)$", cache.read_text(), re.M))
    script = Path(__file__).resolve()
    root = script.parents[2]
    config = configuration(build)
    if (settings["CMAKE_BUILD_TYPE"] != "Release" or settings["PS5_SSH_BENCH"] != "OFF"
            or Path(settings["CMAKE_HOME_DIRECTORY"]).resolve() != root
            or platform.machine() != "arm64" or not platform.mac_ver()[0]
            or config["version"] != "2.1.4" or config["build"] != "Release"
            or not config["compiler"] or not config["page_size"]
            or any(key.startswith("DYLD_") for key in os.environ)):
        raise ValueError("uncacheable configuration")

    ctest = Path(shutil.which("ctest") or "").resolve(strict=True)
    tests = json.loads(subprocess.check_output(
        [ctest, "--test-dir", build, "-R", PATTERN, "--show-only=json-v1"], timeout=10))["tests"]
    if len(tests) != len(CONTROLS) or {t["name"] for t in tests} != CONTROLS:
        raise ValueError("different controls")
    args = {Path(arg) for test in tests for arg in test["command"] if os.path.isabs(arg)}
    if not {build / name for name in LIVE[1:]}.issubset(args):
        raise ValueError("different executables")
    clang = subprocess.check_output(["/usr/bin/xcrun", "--find", "clang"], text=True, timeout=5).strip()
    tools = {ctest, Path(sys.executable), Path(clang), Path(settings["CMAKE_CXX_COMPILER"]),
             Path(settings["FIXTURE_LLVM"]) / "ld.lld", build / "ps5_rosetta_helper",
             *(Path(test["command"][0]) for test in tests)}
    tools.update(build / name for name in LIVE)
    if not all(os.access(tool, os.X_OK) for tool in tools):
        raise ValueError("missing tool")
    files = {cache, script, build / "CTestTestfile.cmake", root / "tests/content/parity.py",
             root / "tests/integration/preflight.py", *tools, *dependencies(tools)}
    files.update(build.rglob("CTestTestfile.cmake"))
    files.update(arg for arg in args if not arg.is_dir())
    files.update(p for p in (build / "fixtures").rglob("*") if not p.is_dir())
    env = {k: v for k, v in os.environ.items()
           if k.startswith(("CTEST_", "PYTHON", "SDKROOT", "DEVELOPER_DIR", "PATH"))}
    identity = [build_id, LIVE, config, platform.uname(), platform.mac_ver(), os.cpu_count(),
                sys.version, tests, env]
    for path in sorted(files):
        digest = hashlib.sha256()
        with path.open("rb") as stream:
            for block in iter(lambda: stream.read(1024 * 1024), b""):
                digest.update(block)
        identity.append((str(path), str(path.resolve()), digest.hexdigest()))
    return hashlib.sha256(json.dumps(identity, sort_keys=True, allow_nan=False).encode()).hexdigest()


def private_cache(build):
    parent = build.stat()
    if parent.st_uid != os.getuid() or parent.st_mode & 0o022:
        raise PermissionError("unsafe build directory")
    directory = build / ".cpu-qualification"
    directory.mkdir(mode=0o700, exist_ok=True)
    info = directory.lstat()
    if info.st_uid != os.getuid() or info.st_mode != stat.S_IFDIR | 0o700:
        raise PermissionError("unsafe cache")
    return directory / "success"


# Store only a canonical successful summary, never paths, environment, or timing.
SUCCESS = dict(status="pass", reason="ok", last_stage="benchmark_complete",
               controls={name: "run" for name in CONTROLS}, cold_launches=20,
               cancellations=100, first_seed=0, last_seed=99, seed_count=100)


CORRECTNESS = dict(SUCCESS, last_stage="scheduling_complete", correctness_only=True)


def receipt(key, summary=SUCCESS):
    return json.dumps(dict(summary, fingerprint=key), sort_keys=True).encode()


def matches(path, key, summary=SUCCESS):
    try:
        with open(path, "rb", opener=lambda p, flags: os.open(p, flags | os.O_NOFOLLOW | os.O_NONBLOCK)) as f:
            info = os.fstat(f.fileno())
            return (info.st_uid == os.getuid() and info.st_mode == stat.S_IFREG | 0o600
                    and info.st_nlink == 1 and 0 <= time.time() - info.st_mtime < 86400
                    and f.read(4096) == receipt(key, summary))
    except OSError:
        return False


def publish(path, key, summary=SUCCESS):
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as f:
        temp = Path(f.name)
        try:
            f.write(receipt(key, summary))
            f.flush()
            os.replace(temp, path)
        finally:
            temp.unlink(missing_ok=True)


def live_qualification(build, build_id, names, *, correctness_only=False):
    summary = CORRECTNESS if correctness_only else SUCCESS
    verify_build(build, build_id, names)
    # SSH packages omit CMakeCache.txt. Incomplete dependency inspection and
    # unsafe cache directories still require the selected checks on every invocation.
    errors = (OSError, ValueError, KeyError, IndexError, TypeError, subprocess.SubprocessError)
    path = None
    try:
        if (build / "CMakeCache.txt").is_file():
            path = private_cache(build)
            if correctness_only:
                path = path.with_name("correctness-only")
        key = snapshot(build, build_id) if path else None
        hit = bool(key and matches(path, key, summary))
    except errors:
        key, hit = None, False
    # Retire a previous success even if the fresh run is interrupted or
    # dependency inspection was inconclusive this time.
    if path and not hit:
        try:
            path.unlink(missing_ok=True)
        except OSError:
            key = None
    if hit:
        result = dict(summary, qualification_cache="hit")
    else:
        result = qualify(build, correctness_only=True) if correctness_only else qualify(build)
    verify_build(build, build_id, names)
    if key and result["status"] == "pass":
        try:
            if key != snapshot(build, build_id):
                raise SystemExit("qualification inputs changed")
        except errors:
            raise SystemExit("qualification inputs unavailable") from None
        if not hit:
            if any(result.get(k) != v for k, v in summary.items()):
                raise SystemExit("incomplete qualification")
            try:
                publish(path, key, summary)
            except OSError:
                pass
    return result


def run(args):
    if len(args) == 1:
        return qualify(Path(args[0]).resolve())
    if len(args) == 4 and args[3] == "--correctness-only":
        return live_qualification(Path(args[0]).resolve(), *args[1:3], correctness_only=True)
    if len(args) == 3:
        return live_qualification(Path(args[0]).resolve(), *args[1:])
    raise SystemExit("qualification build mismatch")


if __name__ == "__main__":
    result = run(sys.argv[1:])
    print(json.dumps(result, indent=2))
    sys.exit({"pass": 0, "blocked": 77, "fail": 1}[result["status"]])
