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

from fex_bench import FRAME_KEYS, frames
from ssh_bench import native_log


def check(ok, reason):
    if not ok:
        raise RuntimeError(reason)


def launcher(build, source):
    settings = dict(re.findall(r"^(\w+):\w+=(.*)$", (build / "CMakeCache.txt").read_text(), re.M))
    if settings.get("PS5_ARM_STATIC_LAUNCH") == "ON":
        # Use the worker generator from the same revision as each build.
        script = Path(settings["CMAKE_HOME_DIRECTORY"]) / "tools/arm_prebuild.py"
        return [sys.executable, "-B", script, "--build-dir", build, "--source", source, "--launch"]
    return [build / "ps5_live", source]


def run(build, directory, name, command):
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PS5_", "DYLD_"))}
    with (directory / (name + ".log")).open("wb") as err:
        p = subprocess.run([*launcher(build, command[0]), *command[1:]], stdout=subprocess.PIPE,
                           stderr=err, timeout=3600, env=env)
    (directory / (name + ".json")).write_bytes(p.stdout)
    check(p.returncode == 0, f"{name} failed in {directory}")
    return json.loads(p.stdout)


def capture(build, directory, args):
    directory.mkdir(mode=0o700)
    for title, source, profile in (("animal", args.animal, "exact"), ("pathless", args.pathless, "scoped")):
        report = json.loads(subprocess.check_output(
            [build / "ps5_inventory_probe", "--startup", source], timeout=90))
        check(report["profile"] == profile and not any(report[key] for key in
              ("unresolved", "startup_issues", "rejected_slots", "unqualified_dependencies")),
              f"{title} startup regression")
        (directory / (title + ".inventory")).write_text(json.dumps(report))
    run(build, directory, "tp", [args.pathless, "--execute-session", "--stop-after-first-submission",
        "--extended-mappings", "--validate-runtime", "--scoped-seconds", "1200"])
    run(build, directory, "aw", [args.animal, "--execute-launch",
        "--experimental-realtime", args.library, "--headless-audio", "--realtime-gameplay",
        directory / "obs", "--realtime-frames", "1940", "--realtime-samples", directory / "samples",
        "--benchmark-advance", "--long-frame-after", "1803", "--experimental-frame-lag=0",
        "--shader-exporter", args.exporter, "--shader-requests", directory / "obs/shader-requests",
        "--no-shader-prep"])


def compare(a, b):
    def samples(folder):
        return {p.name: hashlib.sha256(p.read_bytes()).digest()
                for p in (folder / "samples").glob("*.rgba")}
    def pathless(folder):
        row = json.loads((folder / "tp.json").read_bytes())
        native_log((folder / "tp.log").read_text())
        check(row["executed"] and row["reason"] == "submission_ready" and row["command_words"] > 0 and
              row["graphics_submission"] in ("graphics", "compute") and not row["retired_submissions"] and
              row["workers_started"] > 0 and not row["worker_create_errors"], "Pathless startup failed")
        return row
    ref, trial = pathless(a), pathless(b)
    for field in ("workers_started", "workers_exited", "mapped_bytes", "worker_calls", "service_count",
                  "guest_pc", "return_pc", "nid", "graphics_submission", "command_words"):
        check(ref[field] == trial[field], f"Pathless {field} changed")
    for folder in (a, b):
        lines = native_log((folder / "aw.log").read_text())
        stats, = [json.loads(line.split(" ", 1)[1]) for line in lines if line.startswith("FEX_STATS ")]
        check(stats["native_instructions"] > 0, "Animal Well did not retire native instructions")
        row = json.loads((folder / "aw.json").read_bytes())
        check(row["executed"] and row["source_unchanged"] and
              row["reason"] == "live_frame_limit" and row["submissions_returned"] == 1940,
              "Animal Well did not reach the frame limit cleanly")
    x, y = frames(a / "aw.log"), frames(b / "aw.log")
    check(len(x) == len(y) == 1940, "incomplete gameplay")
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
    base, trial = args.output / "baseline", args.output / "candidate"
    for binary, directory in ((args.baseline, base), (args.candidate, trial)):
        capture(binary, directory, args)
    for title in ("animal", "pathless"):
        name = title + ".inventory"
        check((base / name).read_bytes() == (trial / name).read_bytes(), f"{title} inventory changed")
    print(json.dumps(compare(base, trial)))


if __name__ == "__main__":
    main()
