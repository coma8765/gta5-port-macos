"""Opt-in menu restart check. Use a fresh Release build and private reviewed P6 images."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile


def check(ok, reason):
    if not ok:
        raise RuntimeError(reason)


def flips(text):
    values = tuple(map(int, text.split(",")))
    if len(values) != 3 or not 0 < values[0] < values[1] < values[2] < 2**64:
        raise argparse.ArgumentTypeError("expected three increasing positive flip numbers")
    return values


def image(path):
    data = path.read_bytes()
    header = re.match(rb"P6\n([1-9][0-9]{0,9}) ([1-9][0-9]{0,9})\n255\n", data)
    check(header, "invalid P6 header")
    width, height = map(int, header.groups())
    rgb = data[header.end():]
    check(len(rgb) == width * height * 3, "incomplete P6 image")
    check(rgb.count(rgb[:3]) != width * height, "solid menu image")
    return hashlib.sha256(data).digest()


def references(directory):
    expected = tuple(image(directory / (name + ".ppm"))
                     for name in ("menu", "navigation", "confirmation"))
    check(len(set(expected)) == 3, "duplicate reference images")
    return expected


def evidence(log, warm, sequence):
    # Qualification can create engines of its own. Only the final live engine counts.
    before, marker, live = log.rpartition("CPU_BACKEND ")
    check(marker and live.startswith("fexcore\n"), "missing checked live backend")
    reports = re.findall(r"^\{\n.*?^\}", before, re.M | re.S)
    check(reports, "missing qualification")
    qualification = json.loads(reports[-1])
    check(qualification.get("status") == "pass" and qualification.get("correctness_only") is True,
          "missing correctness qualification")
    check(qualification.get("qualification_cache") == ("hit" if warm else None),
          "unexpected qualification cache state")
    rows = [line.split() for line in live.splitlines() if line.startswith("ARM_NATIVE ")]
    check(len(rows) == 1 and len(rows[0]) == 10 and rows[0][1] == str(sequence),
          "missing final ARM64 counters")
    fields = rows[0]
    charges, blocks, retired = int(fields[4]), int(fields[5]), int(fields[8])
    check(charges > 0 and blocks > 0 and retired >= 0, "no generated ARM64 execution")
    return dict(native_charges=charges, native_blocks=blocks, fex_retired=retired)


def launch(live, library, source, targets, expected, directory, warm):
    directory.mkdir(mode=0o700)
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PS5_", "DYLD_"))}
    env["PS5_SCOPED_READBACK_DIR"] = str(directory.resolve())
    command = [live, source, "--execute-session", "--menu-probe-flips", ",".join(map(str, targets)),
               "--shader-library", library, "--validate-runtime", "--extended-mappings", "--scoped-seconds", "1800"]
    log = directory / "session.log"
    with log.open("wb") as err:
        result = subprocess.run(command, stdout=subprocess.PIPE, stderr=err, timeout=1920, env=env)
    (directory / "report.json").write_bytes(result.stdout)
    check(result.returncode == 0, f"session {directory.name} failed, inspect its private report")
    report = json.loads(result.stdout)
    check(report["executed"] and report["reason"] == "menu_probe_complete" and
          report["menu_deliveries"] == 4 and report["specialized_attempts"] == 0 and
          report["indexed_flips"] == report["shared_indexed_flips"] >= 0 and
          report["worker_create_errors"] == 0, "incomplete or specialized menu session")
    counts = evidence(log.read_text(), warm, targets[-1])
    for number, digest in zip(targets, expected):
        check(image(directory / f"flip-{number}.ppm") == digest, f"unexpected image at flip {number}")
    return counts


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("build", "shader-library", "animal", "pathless", "animal-reference", "pathless-reference", "output"):
        parser.add_argument("--" + key, required=True, type=Path)
    for key in ("animal-flips", "pathless-flips"):
        parser.add_argument("--" + key, required=True, type=flips)
    args = parser.parse_args(argv)
    cache = args.build / ".cpu-qualification"
    check(not os.path.lexists(cache), "use a fresh build")
    check(not args.animal.samefile(args.pathless), "expected two guest inputs")
    first = args.animal, args.animal_flips, references(args.animal_reference)
    second = args.pathless, args.pathless_flips, references(args.pathless_reference)
    check(first[2] != second[2], "expected distinct guest references")
    args.output.mkdir(mode=0o700)
    for number, guest in enumerate((first, second, first) * 2, 1):
        warm = number > 3
        counts = launch(args.build / "ps5_live", args.shader_library, *guest, args.output / str(number), warm)
        # Only CPU qualification persists. Preserve each fresh result and reuse the third.
        if number < 3:
            archive = Path(tempfile.mkdtemp(prefix=".cold-", dir=args.build))
            cache.rename(archive / cache.name)
        print(json.dumps(dict(session=number, qualification="hit" if warm else "fresh", **counts)),
              flush=True)


if __name__ == "__main__":
    main()
