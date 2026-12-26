"""Compare two Release builds on matching private Animal Well and The Pathless inputs.

Use a fresh output directory outside the repository. This runs real guest code,
loads local shader tooling and writes private checkpoints and frame samples.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

from fex_bench import FRAME_KEYS, frames


def check(ok, reason):
    if not ok:
        raise RuntimeError(reason)


def run(build, directory, name, command):
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PS5_", "DYLD_"))}
    if name == "aw":
        env.update(PS5_FEX_PRIMARY="1", PS5_FEX_CONTINUOUS="1")
    with (directory / (name + ".log")).open("wb") as err:
        p = subprocess.run([build / "ps5_live", *command], stdout=subprocess.PIPE, stderr=err,
                           timeout=3600, env=env)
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
    run(build, directory, "tp", [args.pathless, "--execute-scoped", "--checkpoint-after-calls",
        "1000000", "--checkpoint-save", directory / "one.ps5state"])
    run(build, directory, "aw", [args.animal, "--execute-launch", "--experimental-fexcore",
        "--experimental-realtime", args.library, "--headless-audio", "--realtime-gameplay",
        directory / "obs", "--realtime-frames", "1940", "--realtime-samples", directory / "samples",
        "--benchmark-advance", "--long-frame-after", "1803", "--experimental-frame-lag=0",
        "--shader-exporter", args.exporter, "--shader-requests", directory / "obs/shader-requests",
        "--no-shader-prep"])


def resume(build, directory, image, checkpoint):
    result = run(build, directory, "resume", [image, "--execute-scoped", "--checkpoint-load", checkpoint,
        "--checkpoint-observe-from", "1000000", "--checkpoint-after-calls", "1010000",
        "--checkpoint-save", directory / "resumed.ps5state"])
    check(result["reason"] == "checkpoint_saved" and result["service_count"] == 1010000,
          "resume boundary not reached")
    digest, = [s for s in (directory / "resume.log").read_text().splitlines()
               if s.startswith("checkpoint_observed=")]
    check(int(digest.split()[0].split("=")[1]) == 10000, "incomplete observation")
    return digest


def compare(a, b):
    def samples(folder):
        return {p.name: hashlib.sha256(p.read_bytes()).digest()
                for p in (folder / "samples").glob("*.rgba")}
    def pathless(folder):
        row = json.loads((folder / "tp.json").read_bytes())
        check(row["reason"] == "checkpoint_saved" and row["service_count"] == 1000000 and
              row["workers_started"] > 0 and not row["worker_create_errors"], "Pathless startup failed")
        return row
    ref, trial = pathless(a), pathless(b)
    for field in ("workers_started", "workers_exited", "mapped_bytes", "worker_calls",
                  "guest_pc", "return_pc", "nid"):
        check(ref[field] == trial[field], f"Pathless {field} changed")
    for folder in (a, b):
        lines = (folder / "aw.log").read_text().splitlines()
        stats, = [json.loads(line.split(" ", 1)[1]) for line in lines if line.startswith("FEX_STATS ")]
        check("CPU_BACKEND fexcore" in lines and stats["native_instructions"] > 0,
              "Animal Well did not retire native instructions")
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
    result = compare(base, trial)
    initial = base / "one.ps5state"
    check(resume(args.baseline, base, args.pathless, initial) ==
          resume(args.candidate, trial, args.pathless, initial), "checkpoint replay sequence changed")
    print(json.dumps(dict(result, resumed_calls=10000)))


if __name__ == "__main__":
    main()
