"""Compare every embedded shader in a local Animal Well 01.000.011 image."""
import argparse
from collections import Counter
import csv
import hashlib
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[2] / "tools"))
import analyze_shaders as analyzer

COLUMNS = ("stage", "sha256", "records", "instructions", "ir32", "ir64",
           "msl", "bindings", "rgba8", "rejection")
STAGES = {"pixel": 59, "primitive": 2, "compute": 41}
# Pin the input set separately from translator output, including duplicate registrations.
INVENTORY = "a235dc1fe10f14eeaa244a295f751b57a005fe15476c58cf4bddfbaa7544653b"


def inventory(rows):
    entries = sorted(f"{stage} {digest} {refs}\n" for stage, digest, refs in rows)
    if hashlib.sha256("".join(entries).encode()).hexdigest() != INVENTORY:
        raise ValueError("wrong AW inventory: expected 108 records from 01.000.011")


def validate(rows):
    if Counter(r["stage"] for r in rows) != STAGES:
        raise ValueError(f"expected unique shader counts {STAGES}")
    inventory((r["stage"], r["sha256"], r["records"]) for r in rows)
    seen = set()
    for r in rows:
        key = r["stage"], r["sha256"]
        if key in seen or None in r or None in r.values() or int(r["instructions"]) < 1:
            raise ValueError(f"duplicate or malformed row for {key}")
        seen.add(key)
        for field in ("sha256", "ir32", "ir64"):
            if not re.fullmatch("[0-9a-f]{64}", r[field]):
                raise ValueError(f"{key}: invalid {field}")
        if r["stage"] == "compute" or r["rejection"]:
            if any(r[f] for f in ("msl", "bindings", "rgba8")) or (r["stage"] == "compute" and r["rejection"]):
                raise ValueError(f"{key}: conflicting expectations")
        elif not (re.fullmatch("[0-9a-f]{64}", r["msl"]) and
                  re.fullmatch("[0-9a-f]{64}", r["bindings"]) and
                  re.fullmatch("[0-9a-f]{32}", r["rgba8"])):
            raise ValueError(f"{key}: expected source and binding hashes and four RGBA pixels")


def read_manifest(path):
    with path.open(newline="") as stream:
        reader = csv.DictReader(stream)
        if reader.fieldnames != list(COLUMNS):
            raise ValueError("unexpected golden header")
        rows = list(reader)
    validate(rows)
    return rows


def measure(s, metal):
    for phase in ("decode", "ir32", "ir64"):
        if s.checks[phase] != "ok":
            raise ValueError(f"{s.id} {phase} failed: {s.errors}")
    values = s.values
    row = dict(stage=s.stage, sha256=s.digest, records=str(s.refs), instructions=values["decode"],
               ir32=values["ir32"], ir64=values["ir64"], msl="", bindings="", rgba8="", rejection="")
    if s.stage == "compute":
        if s.checks["direct_msl"] != "not_applicable" or s.checks["metal"] != "not_applicable":
            raise ValueError(f"{s.id}: unexpected compute backend status")
    elif s.checks["direct_msl"] == "failed":
        # A known rejection is an exact regression boundary, never a successful draw.
        error, = s.errors
        row["rejection"] = f"{error[5]} {error[-1]}".strip()
    elif s.checks["direct_msl"] == "ok":
        row["msl"], row["bindings"] = values["direct_msl"].split()
        if metal and s.checks["metal"] == "ok":
            row["rgba8"] = values["metal"]
        elif metal and s.checks["metal"] != "unavailable":
            raise ValueError(f"{s.id}: Metal {s.checks['metal']} {s.errors}")
    else:
        raise ValueError(f"{s.id}: missing direct translation result")
    return row


def compare(expected, actual, metal):
    lookup = {(r["stage"], r["sha256"]): r for r in expected}
    differences = []
    for row in actual:
        key = row["stage"], row["sha256"]
        ref = lookup.pop(key)
        for field in COLUMNS:
            if field == "rgba8" and not metal:
                continue
            got, want = row[field], ref[field]
            if got == want:
                continue
            prefix = f"{key[0]} {key[1][:12]} {field}"
            if field == "rgba8" and len(got) == len(want) == 32:
                pairs = zip(bytes.fromhex(got), bytes.fromhex(want))
                i, (a, b) = next((i, pair) for i, pair in enumerate(pairs) if pair[0] != pair[1])
                differences.append(f"{prefix} ({i // 4 % 2},{i // 8}) {'RGBA'[i % 4]} expected {b}, got {a}")
            else:
                differences.append(f"{prefix} expected {want!r}, got {got!r}")
    if lookup or differences:
        raise ValueError(f"{len(lookup)} missing shaders, {len(differences)} mismatches\n" +
                         "\n".join(differences[:15]))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", type=Path, required=True)
    parser.add_argument("--image", type=Path, default=os.environ.get("AW") or None)
    parser.add_argument("--manifest", type=Path, default=HERE / "aw.csv")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--graphics", action="store_true", help="check verified offscreen draws")
    mode.add_argument("--metal", action="store_true")
    mode.add_argument("--candidate", type=Path, help="write a new review CSV after complete Metal execution")
    args = parser.parse_args()
    if not args.candidate:
        expected = read_manifest(args.manifest)
    if not args.image:
        if args.candidate:
            raise ValueError("--candidate requires AW or --image")
        print("Set AW to the local 01.000.011 image or eboot.bin to run the AW goldens")
        return 77
    if not args.image.is_file() or (args.image.name != "eboot.bin" and args.image.suffix.lower() != ".ffpfsc"):
        raise ValueError("AW must name an existing .ffpfsc file or eboot.bin")
    metal = args.metal or bool(args.candidate)
    with tempfile.TemporaryDirectory() as folder:
        # Reuse the analyzer's deduplication, native executable reader and phase validation.
        options = argparse.Namespace(inputs=[args.image], stage=None, inventory_only=False,
                                     probe=args.probe, timeout=30)
        shaders, sources, _ = analyzer.discover(options, Path(folder), {})
        if len(sources) != 1 or sources[0][3] != "ok":
            raise ValueError("embedded shader extraction failed")
        inventory((s.stage, s.digest, s.refs) for s in shaders)
        if args.graphics:
            import graphics
            programs = {(s.stage, s.digest): s.path.read_bytes() for s in shaders if s.stage != "compute"}
            return graphics.verify(args.probe, programs)

        def run(device):
            command = [args.probe, "--metal" if device else "--no-metal", "--golden"]
            output = subprocess.check_output(command + [s.path for s in shaders], text=True, timeout=90)
            analyzer.parse_probe(output, shaders)
            return [measure(s, device) for s in shaders]

        # Check the interface before binding the fixed inputs to a changed program.
        if args.metal:
            compare(expected, run(False), False)
        actual = run(metal)

    draws = sum(bool(r["rgba8"]) for r in actual)
    accepted = sum(bool(r["msl"]) for r in actual)
    if metal and draws != accepted:
        if draws or args.candidate:
            raise ValueError(f"incomplete Metal results: {draws} of {accepted}")
        compare(expected, actual, False)
        print("Metal unavailable, translation checked but execution skipped")
        return 77
    if args.candidate:
        validate(actual)
        with args.candidate.open("x", newline="") as stream:
            writer = csv.DictWriter(stream, fieldnames=COLUMNS, lineterminator="\n")
            writer.writeheader()
            writer.writerows(sorted(actual, key=lambda r: (r["stage"], r["sha256"])))
    else:
        compare(expected, actual, metal)
    rejected = sum(bool(r["rejection"]) for r in actual)
    print(f"{len(actual)} shaders checked at both wave widths, {accepted} direct translations, "
          f"{rejected} direct rejections, {STAGES['compute']} compute IR only, {draws} Metal draws")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (KeyError, ValueError, OSError, csv.Error, subprocess.SubprocessError) as error:
        sys.exit(f"AW goldens: {error}")
