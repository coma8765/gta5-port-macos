"""Opt-in menu restart check. Use a fresh Release build and private reviewed P6 images."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def check(ok, reason):
    if not ok:
        raise RuntimeError(reason)


def flips(text):
    values = tuple(map(int, text.split(",")))
    if len(values) != 3 or not 0 < values[0] < values[1] < values[2] < 2**64:
        raise argparse.ArgumentTypeError("expected three increasing positive flip numbers")
    return values


def session_seconds(text):
    if not re.fullmatch(r"[1-9][0-9]{0,3}", text) or int(text) > 5400:
        raise argparse.ArgumentTypeError("expected 1 to 5400 seconds")
    return int(text)


def indexed_executable(text):
    if not os.path.isabs(text) or not os.path.isfile(text):
        raise argparse.ArgumentTypeError("expected an absolute path to a regular file")
    try:
        path = Path(text).resolve(strict=True)
    except (OSError, RuntimeError):
        raise argparse.ArgumentTypeError("cannot resolve indexed tool") from None
    if not os.access(path, os.X_OK):
        raise argparse.ArgumentTypeError("expected an executable file")
    return str(path)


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
    check(marker and live.startswith("native-arm64\n"), "missing native ARM64 backend")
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


def check_menu_input(report, targets):
    deliveries = report.get("menu_deliveries")
    check(type(deliveries) is int and deliveries == 4, "incomplete menu input")
    events = report.get("menu_events")
    check(isinstance(events, list) and len(events) == deliveries, "missing or invalid menu events")
    expected = (("down", "press"), ("down", "release"), ("cross", "press"), ("cross", "release"))
    for entry, (button, event) in zip(events, expected):
        check(isinstance(entry, dict) and entry.keys() == {"button", "event", "surface"}
              and entry["button"] == button and entry["event"] == event
              and type(entry["surface"]) is int, "invalid menu event")
    # Both reads can follow the same retirement. These IDs only locate the reads.
    down_press, down_release, cross_press, cross_release = (entry["surface"] for entry in events)
    check(targets[0] <= down_press <= down_release < targets[1] <= cross_press <= cross_release < targets[2],
          "menu events outside expected surface order")


def launch(live, library, source, targets, expected, directory, warm, *, required_flips,
           shader_exporter=None, seconds=1800, indexed_tools=None):
    directory.mkdir(mode=0o700)
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PS5_", "DYLD_"))}
    env["PS5_SCOPED_READBACK_DIR"] = str(directory.resolve())
    if indexed_tools is not None:
        first_draw, spirv_val, translate_stage = indexed_tools
        env.update(PS5_INDEXED_FIRST_DRAW=first_draw, PS5_INDEXED_SPIRV_VAL=spirv_val,
                   PS5_INDEXED_TRANSLATE_STAGE=translate_stage)
    command = [live, source, "--execute-session", "--menu-probe-flips", ",".join(map(str, targets)),
               "--shader-library", library, "--validate-runtime", "--extended-mappings", "--scoped-seconds", str(seconds)]
    if shader_exporter is not None:
        # The renderer creates this directory exclusively on first use.
        command.extend(["--shader-requests", directory.resolve() / "shader-requests",
                        "--shader-exporter", shader_exporter])
    log = directory / "session.log"
    with log.open("wb") as err:
        result = subprocess.run(command, stdout=subprocess.PIPE, stderr=err, timeout=seconds + 300, env=env)
    (directory / "report.json").write_bytes(result.stdout)
    try:
        report = json.loads(result.stdout)
    except ValueError as error:
        raise RuntimeError(f"session {directory.name} exited {result.returncode} without a valid report") from error
    check(isinstance(report, dict), "invalid session report")
    reason = report.get("reason")
    if not isinstance(reason, str) or not re.fullmatch(r"[a-zA-Z0-9_+-]{1,96}", reason):
        reason = "invalid_reason"
    check(result.returncode == 0 and reason == "menu_probe_complete" and report.get("executed"),
          f"session {directory.name} stopped with {reason} (exit {result.returncode})")
    check(report.get("worker_create_errors") == 0, "worker creation failed")
    routes = ("shared_indexed_flips", "automatic_dispatches", "automatic_flips",
              "chain_dispatches", "chain_flips", "cpu_feedback_draws", "feedback_dispatches", "shared_feedback_draws")
    for key in ("specialized_attempts", "indexed_flips", *routes):
        check(type(report.get(key)) is int and report[key] >= 0, f"missing or invalid {key}")
    check(report["specialized_attempts"] == 0, "specialized renderer attempted")
    check(report["cpu_feedback_draws"] == 0, "CPU feedback executed")
    check(report["feedback_dispatches"] == report["shared_feedback_draws"], "unaccounted feedback draws")
    indexed = report["indexed_flips"]
    check(report["shared_indexed_flips"] == indexed, "unaccounted indexed flips")
    check(report["automatic_flips"] == report["automatic_dispatches"], "incomplete automatic dispatch")
    check(report["chain_flips"] <= report["chain_dispatches"], "unaccounted chain flips")
    check(report[required_flips] > 0, f"no presentation via {required_flips}")
    check_menu_input(report, targets)
    counts = evidence(log.read_text(), warm, targets[-1])
    for number, digest in zip(targets, expected):
        check(image(directory / f"flip-{number}.ppm") == digest, f"unexpected image at flip {number}")
    return dict(counts, **{key: report[key] for key in routes})


def arm_case(argv):
    # This probe cannot reuse the menu matrix. CPU qualification and a
    # title-code cache are independent, and the probe must never run a guest.
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from arm_startup import CASES, preflight
    parser = argparse.ArgumentParser(allow_abbrev=False)
    parser.add_argument('--arm-case', required=True, choices=CASES)
    parser.add_argument('--build', type=Path, required=True)
    parser.add_argument('--source', type=Path)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--cache-root', type=Path)
    parser.add_argument('--replay', type=Path)
    parser.add_argument('--reference', type=Path)
    parser.add_argument('--first', type=int)
    parser.add_argument('--last', type=int)
    args = parser.parse_args(argv)
    if args.arm_case == 'optimized':
        if (not args.replay or not args.reference or args.first is None or args.last is None or
                args.source or args.output or args.cache_root):
            parser.error('optimized needs --replay DIR --reference DIR --first N --last N')
        from arm_runtime_criteria import main as criteria
        return criteria([str(args.replay / 'stderr.log'), '--arm-case', 'optimized', '--build', str(args.build),
                         '--reference', str(args.reference), '--first', str(args.first), '--last', str(args.last)])
    if (not args.source or not args.output or args.replay or args.reference or
            args.first is not None or args.last is not None):
        parser.error('preflight needs --source IMAGE --output NEW_DIR')
    if args.arm_case == 'warm' and not args.cache_root:
        parser.error('warm needs --cache-root DIR')
    try:
        report = preflight(args.build, args.source, args.output, args.arm_case, args.cache_root)
    except (OSError, ValueError, subprocess.TimeoutExpired) as exc:
        reason = str(exc) if type(exc) is ValueError else 'preflight failed'
        report = dict(status='unverified', reason=reason)
    print(json.dumps(report, sort_keys=True))
    return 1 if report['status'] == 'unsupported' else 2


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if any(x == '--arm-case' or x.startswith('--arm-case=') for x in argv):
        return arm_case(argv)
    parser = argparse.ArgumentParser(description=__doc__,
        epilog='For ARM preflight and replay controls see --arm-case cold --help.')
    for key in ("build", "shader-library", "animal", "pathless", "animal-reference", "pathless-reference", "output"):
        parser.add_argument("--" + key, required=True, type=Path)
    parser.add_argument("--session-seconds", type=session_seconds, default=1800,
                        help="wall-clock budget per menu probe in seconds (1..5400, default 1800)")
    parser.add_argument("--shader-exporter", type=Path, help="trusted local exporter for extended shader libraries")
    compiler = parser.add_argument_group("indexed compiler",
                                         "Supply all three trusted absolute executable paths or omit all three.")
    for tool in ("first-draw", "spirv-val", "translate-stage"):
        compiler.add_argument("--indexed-" + tool, type=indexed_executable, metavar="PATH")
    for key in ("animal-flips", "pathless-flips"):
        parser.add_argument("--" + key, required=True, type=flips)
    args = parser.parse_args(argv)
    indexed_tools = args.indexed_first_draw, args.indexed_spirv_val, args.indexed_translate_stage
    if not any(indexed_tools):
        indexed_tools = None
    elif not all(indexed_tools):
        parser.error("supply --indexed-first-draw, --indexed-spirv-val and --indexed-translate-stage together")
    if args.shader_exporter is not None:
        check(args.shader_exporter.is_dir(), "expected a shader exporter directory")
        args.shader_exporter = args.shader_exporter.resolve(strict=True)
    cache = args.build / ".cpu-qualification"
    check(not os.path.lexists(cache), "use a fresh build")
    check(not args.animal.samefile(args.pathless), "expected two guest inputs")
    first = args.animal, args.animal_flips, references(args.animal_reference)
    second = args.pathless, args.pathless_flips, references(args.pathless_reference)
    check(first[2] != second[2], "expected distinct guest references")
    args.output.mkdir(mode=0o700)
    for number, guest in enumerate((first, second, first) * 2, 1):
        warm = number > 3
        counts = launch(args.build / "ps5_live", args.shader_library, *guest, args.output / str(number),
                        warm, seconds=args.session_seconds, shader_exporter=args.shader_exporter,
                        indexed_tools=indexed_tools,
                        required_flips="shared_indexed_flips" if guest is second else "automatic_flips")
        # Only CPU qualification persists. Preserve each fresh result and reuse the third.
        if number < 3:
            archive = Path(tempfile.mkdtemp(prefix=".cold-", dir=args.build))
            cache.rename(archive / cache.name)
        print(json.dumps(dict(session=number, qualification="hit" if warm else "fresh", **counts)),
              flush=True)


if __name__ == "__main__":
    sys.exit(main())
