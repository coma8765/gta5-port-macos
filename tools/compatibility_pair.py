"""Compare native ARM64 Release builds on private Animal Well and The Pathless inputs.

Compare Animal Well gameplay and The Pathless startup through its first submission.
Use a fresh output directory outside the repository. This runs real guest code,
loads local shader tooling and writes private frame samples.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys

from arm_runtime_criteria import uint
from fex_bench import FRAME_KEYS, frames
from ssh_bench import native_log

FRAME_LIMIT = 1940


def check(ok, reason):
    if not ok:
        raise RuntimeError(reason)


def worker_generator(build):
    settings = dict(re.findall(r"^(\w+):\w+=(.*)$", (build / "CMakeCache.txt").read_text(), re.M))
    if settings.get("PS5_ARM_STATIC_LAUNCH") == "ON":
        # Use the worker generator from the same revision as each build.
        return Path(settings["CMAKE_HOME_DIRECTORY"]) / "tools/arm_prebuild.py"


def live_log(log, sequence, *, static_baseline):
    # 9deb03ff labels even an admitted generated worker by its checked adapter.
    # Only consider the final engine. Qualification runs have separate counters.
    _, marker, live = log.rpartition("CPU_BACKEND ")
    if not (static_baseline and marker and live.startswith("fexcore\n")):
        return native_log(log)
    lines = live.splitlines()
    owners = [s for s in lines if s.startswith(("ARM_STATIC_OWNER ", "ARM_COLD_OWNER "))]
    check(owners == ["ARM_STATIC_OWNER admitted=1"], "expected one admitted static baseline owner")
    lines = lines[lines.index(owners[0]) + 1:]

    def terminal(tag):
        # Both records are cumulative through the last submission.
        rows = [s for s in lines if s.startswith(tag + " ")]
        prefix = f"{tag} {sequence} "
        check(rows and rows[-1].startswith(prefix) and sum(s.startswith(prefix) for s in rows) == 1,
              f"expected one final {tag} sample at {sequence}")
        return map(uint, rows[-1].split()[2:])

    runs, _, _ = terminal("ARM_OWNER")
    probes, entries, charges, blocks, validations, rejected, _, _ = terminal("ARM_NATIVE")
    check(runs and validations and not rejected and 0 < entries <= min(probes, charges, blocks),
          "missing or inconsistent generated ARM64 execution in baseline")
    return lines


def run(build, directory, name, command, *, baseline):
    script = worker_generator(build)
    launch = ([sys.executable, "-B", script, "--build-dir", build, "--source", command[0], "--launch",
               *command[1:]] if script else [build / "ps5_live", *command])
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PS5_", "DYLD_"))}
    env["PS5_FEX_TIMING"] = "1"  # Include ARM_OWNER counters.
    log = directory / (name + ".log")
    with log.open("wb") as err:
        p = subprocess.run(launch, stdout=subprocess.PIPE, stderr=err, timeout=3600, env=env)
    (directory / (name + ".json")).write_bytes(p.stdout)
    check(p.returncode == 0, f"{name} failed in {directory}")
    try:
        lines = live_log(log.read_text(), 0 if name == "tp" else FRAME_LIMIT,
                         static_baseline=baseline and script is not None)
    except (ValueError, RuntimeError) as error:
        raise RuntimeError(f"{log} failed ARM64 validation ({error})") from error
    return json.loads(p.stdout), lines


def pathless(build, directory, args, *, baseline):
    directory.mkdir(mode=0o700)
    for title, source, profile in (("animal", args.animal, "exact"), ("pathless", args.pathless, "scoped")):
        report = json.loads(subprocess.check_output(
            [build / "ps5_inventory_probe", "--startup", source], timeout=90))
        check(report["profile"] == profile and not any(report[key] for key in
              ("unresolved", "startup_issues", "rejected_slots", "unqualified_dependencies")),
              f"{title} startup regression")
        (directory / (title + ".inventory")).write_text(json.dumps(report))
    row, _ = run(build, directory, "tp", [args.pathless, "--execute-session", "--native-arm64",
        "--stop-after-first-submission", "--extended-mappings", "--validate-runtime",
        "--scoped-seconds", "1200"], baseline=baseline)
    check(row["executed"] and row["reason"] == "submission_ready" and row["command_words"] > 0 and
          row["graphics_submission"] in ("graphics", "compute") and not row["retired_submissions"] and
          row["workers_started"] > 0 and not row["worker_create_errors"], "Pathless startup failed")
    return row


def animal(build, directory, args, *, baseline):
    row, lines = run(build, directory, "aw", [args.animal, "--execute-launch",
        "--experimental-realtime", args.library, "--headless-audio", "--realtime-gameplay",
        directory / "obs", "--realtime-frames", str(FRAME_LIMIT), "--realtime-samples", directory / "samples",
        "--benchmark-advance", "--long-frame-after", "1803", "--experimental-frame-lag=0",
        "--shader-exporter", args.exporter, "--shader-requests", directory / "obs/shader-requests",
        "--no-shader-prep"], baseline=baseline)
    stats, = [json.loads(line.split(" ", 1)[1]) for line in lines if line.startswith("FEX_STATS ")]
    check(stats["native_instructions"] > 0, "Animal Well did not retire native instructions")
    check(row["executed"] and row["source_unchanged"] and
          row["reason"] == "live_frame_limit" and row["submissions_returned"] == FRAME_LIMIT,
          "Animal Well did not reach the frame limit cleanly")
    return frames(directory / "aw.log")


def compare(args):
    def samples(folder):
        return {p.name: hashlib.sha256(p.read_bytes()).digest()
                for p in (folder / "samples").glob("*.rgba")}

    a, b = args.output / "baseline", args.output / "candidate"
    ref = pathless(args.baseline, a, args, baseline=True)
    trial = pathless(args.candidate, b, args, baseline=False)
    for title in ("animal", "pathless"):
        name = title + ".inventory"
        check((a / name).read_bytes() == (b / name).read_bytes(), f"{title} inventory changed")
    for field in ("workers_started", "workers_exited", "mapped_bytes", "worker_calls", "service_count",
                  "guest_pc", "return_pc", "nid", "graphics_submission", "command_words"):
        check(ref[field] == trial[field], f"Pathless {field} changed")
    x = animal(args.baseline, a, args, baseline=True)
    y = animal(args.candidate, b, args, baseline=False)
    check(len(x) == len(y) == FRAME_LIMIT, "incomplete gameplay")
    for left, right in zip(x, y):
        check(all(r["backend"] == "metal" and r["status"] == "gpu_completed" for r in (left, right)),
              "incomplete Metal frame")
        for key in FRAME_KEYS:
            check(left[key] == right[key], f"Animal Well {key} changed at {left['sequence']}")
    check(all(r["nonblack_pixels"] for r in y[-120:]), "black gameplay frame")
    captures = samples(a)
    check({"1.rgba", "21.rgba", "962.rgba", "963.rgba"} <= captures.keys() and
          captures == samples(b), "missing or changed Metal samples")
    return dict(animal_frames=len(y), matching_samples=len(captures), pathless_workers=trial["workers_started"],
                pathless_calls=trial["service_count"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("baseline", "candidate", "animal", "pathless", "library", "exporter", "output"):
        parser.add_argument("--" + key, required=True, type=Path)
    args = parser.parse_args()
    args.output.mkdir(mode=0o700)
    print(json.dumps(compare(args)))


if __name__ == "__main__":
    main()
