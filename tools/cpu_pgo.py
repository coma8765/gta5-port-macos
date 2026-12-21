"""Train and compare the Apple silicon CPU adapter using generated controls."""
import argparse
import json
import os
from pathlib import Path
import platform
import re
from statistics import median
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
# Only targets linked to ps5_cpu. Some CPU tests compile a separate adapter.
CONTROLS = ("cpu_test", "bmi_test", "shifts_test", "vector_blend_test", "native_blocks_test")


def run(*args, capture=False, **kwargs):
    return subprocess.run(args, check=True, text=True, timeout=300,
                          stdout=subprocess.PIPE if capture else None, **kwargs).stdout


def build(directory, unicorn, profile, mode):
    print(f"Building {directory}", flush=True)
    flags = {"baseline": "", "generate": "-fprofile-instr-generate",
             "use": f"-fprofile-instr-use={profile}"}
    run("cmake", "-S", ROOT, "-B", directory, "-G", "Unix Makefiles",
        "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_OSX_ARCHITECTURES=arm64",
        "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON", "-DBUILD_TESTING=ON", "-DPS5_CPU_AUTO_PGO=OFF", "-DPS5_OPTIMIZED_UNICORN=OFF",
        "-DPS5_CPU=ON", "-DPS5_FEXCORE=OFF",
        f"-DUNICORN_ROOT={unicorn}", f"-DPS5_CPU_PROFILE_GENERATE={int(mode == 'generate')}",
        f"-DPS5_CPU_PROFILE_USE={profile if mode == 'use' else ''}")
    commands = json.loads((directory / "compile_commands.json").read_text())
    adapter = [c["command"] for c in commands if "CMakeFiles/ps5_cpu.dir/" in c["command"]
               and c["file"].endswith("/unicorn.cpp")]
    if (len(adapter) != 1 or flags[mode] not in adapter[0] or
            (mode == "baseline" and "-fprofile-instr-" in adapter[0])):
        raise RuntimeError(f"Unexpected {mode} adapter flags: {adapter}")
    run("cmake", "--build", directory, "--parallel", "2", "--target", *CONTROLS)


def controls(directory, instrumented=False):
    inputs = []
    for target in CONTROLS:
        raw = directory / f"{target}.profraw"
        args = ["--benchmark"] if instrumented and target == "native_blocks_test" else []
        # Direct invocation treats a skipped control (77) as a failure.
        run(directory / target, *args, cwd=directory,
            env={**os.environ, "LLVM_PROFILE_FILE": str(raw)})
        if instrumented:
            if not raw.is_file() or not raw.stat().st_size:
                raise RuntimeError(f"Missing training data for {target}")
            inputs.append(raw)
    return inputs


def benchmark_rows(output):
    rows = {}
    for name, fast, ns in re.findall(r"^(\S+) fast=([01]) median_ns=(\d+) p95_ns=\d+$",
                                     output, re.MULTILINE):
        key = f"{name}/fast={fast}"
        if key in rows or int(ns) == 0:
            raise ValueError(f"Invalid sample for {key}")
        rows[key] = int(ns)
    required = {f"{name}/fast={fast}" for name in ("registers", "movsb", "stosb")
                for fast in (0, 1)}
    if not required <= rows.keys():
        raise ValueError("Incomplete CPU benchmark")
    return rows


def compare(work, rounds):
    samples = {"baseline": [], "use": []}
    for i in range(rounds):
        for mode in list(samples)[::(-1 if i % 2 else 1)]:
            directory = work / mode
            rows = benchmark_rows(run(directory / "native_blocks_test", "--benchmark",
                                      cwd=directory, capture=True))
            if samples["baseline"] and rows.keys() != samples["baseline"][0].keys():
                raise ValueError("Inconsistent benchmark cases")
            samples[mode].append(rows)
    print("case baseline_ns use_ns change")
    for key in samples["baseline"][0]:
        a, b = (median(row[key] for row in group) for group in samples.values())
        print(f"{key} {a:g} {b:g} {b/a-1:+.1%}")
    (work / "samples.json").write_text(json.dumps(samples, indent=2) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--unicorn-root", required=True, type=Path)
    parser.add_argument("--output", type=Path, default=ROOT / "build-pgo")
    parser.add_argument("--rounds", type=int, default=5)
    args = parser.parse_args()
    if platform.system() != "Darwin" or platform.machine() != "arm64" or args.rounds < 1:
        parser.error("Requires native ARM64 macOS and positive rounds")
    unicorn = args.unicorn_root.resolve()
    for path in ("include/unicorn/unicorn.h", "lib/libunicorn.a"):
        if not (unicorn / path).is_file():
            parser.error(f"Missing {unicorn / path}")
    profdata = run("xcrun", "--find", "llvm-profdata", capture=True).strip()
    args.output.mkdir(parents=True, exist_ok=True)
    work = Path(tempfile.mkdtemp(dir=args.output.resolve(), prefix="run-"))
    profile = work / "cpu.profdata"
    build(work / "generate", unicorn, profile, "generate")
    inputs = controls(work / "generate", True)
    run(profdata, "merge", "-j", "2", "-o", profile, *inputs)
    report = run(profdata, "show", "--function=Unicorn3run", profile, capture=True)
    (work / "profile.txt").write_text(report)
    if not re.search(r"Function count: [1-9]", report):
        raise RuntimeError(f"No Unicorn::run activity in {profile}")
    for mode in ("baseline", "use"):
        build(work / mode, unicorn, profile, mode)
        controls(work / mode)
    compare(work, args.rounds)
    print(f"Validated profile: {profile}")


if __name__ == "__main__":
    main()
