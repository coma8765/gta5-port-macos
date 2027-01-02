"""Replay Animal Well captures through the live RDNA -> SPIR-V -> MSL -> Metal tools."""

import argparse
import csv
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parents[2] / "tools/anyps5"))
from export_shader_projection import LiveExporter, PROOF
from frame_manifest import capture_segments, is_digest, require, sha
from metal_pack import STAGES


FIELDS = ("stage", "rdna", "spirv", "lowered_spirv", "msl", "bindings")
FULL = ("1", "41", "6511")
PROJECTED = ("7711", "7713")


def baseline():
    frames = json.loads((HERE / "frames.json").read_bytes())
    require(frames.keys() == set(FULL + PROJECTED), "unexpected capture set")
    for seq, spec in frames.items():
        files = {"frame.ps5s"}
        if seq in FULL:
            files.update(("registration.json", "linear-sampled-0.rgba"))
            require(is_digest(spec["rgba"]) and len(spec["targets"]) == 20 and
                    all(k.isdecimal() and is_digest(v) for k, v in spec["targets"].items()),
                    f"{seq} invalid Metal expectations")
        else:
            require("targets" not in spec and "rgba" not in spec, f"{seq} projected readback")
        require(spec["inputs"].keys() == files and all(map(is_digest, spec["inputs"].values()))
                and is_digest(spec["order"]) and spec["draws"] > 0, f"{seq} invalid request")

    variants = {seq: set() for seq in frames}
    with (HERE / "aw.csv").open(newline="") as source:
        rows = csv.reader(source)
        require(tuple(next(rows)) == (*FIELDS, "sequences"), "invalid variant header")
        seen = set()
        for *fields, sequences in rows:
            key = tuple(fields)
            require(len(key) == len(FIELDS) and key[0] in STAGES and key not in seen and
                    all(is_digest(v) or (k == "lowered_spirv" and not v)
                        for k, v in zip(FIELDS[1:], key[1:])), "invalid or repeated variant")
            seen.add(key)
            for seq in sequences.split(" "):
                require(seq in variants and key not in variants[seq], "invalid sequence list")
                variants[seq].add(key)
    return frames, variants


def stage_inputs(source, dest, spec):
    # Ignore any retained export, pack, proof, cache or readback in the capture tree.
    dest.mkdir(parents=True)
    for name, expected in spec["inputs"].items():
        data = (source / name).read_bytes()
        require(sha(data) == expected, f"{dest.name} {name} input mismatch")
        (dest / name).write_bytes(data)
    if "registration.json" in spec["inputs"]:
        require((source / "ready").read_bytes() == b"1\n", f"{dest.name} incomplete request")
        (dest / "ready").write_bytes(b"1\n")


def check_draws(pack, rdna, expected, variants):
    require(pack["draw_count"] == pack["translated_pairs"] == len(pack["draws"]) ==
            expected["draws"], "missing or untranslated draws")
    stream, seen = [], set()
    for ordinal, draw in enumerate(pack["draws"], start=1):
        require(draw["ordinal"] == ordinal and draw["status"] == "translated",
                f"draw {ordinal} out of order or untranslated")
        row = [draw["packet_word_offset"], draw["first_vertex"], draw["vertex_count"]]
        for stage in STAGES:
            item = draw[stage]
            label = f"draw {ordinal} {stage}"
            require(item["status"] == "translated" and item["guest_entry"] in rdna,
                    f"{label} missing translation or RDNA")
            variant = (stage, rdna[item["guest_entry"]], item["module_sha256"],
                       item.get("translated_spirv_sha256", ""), item["msl_sha256"], item["abi_sha256"])
            if variant not in variants:
                for n, field in enumerate(FIELDS, start=1):
                    if not any(key[:n] == variant[:n] for key in variants):
                        raise ValueError(f"{label} {field} mismatch ({variant[n - 1]})")
            seen.add(variant)
            row.extend((*variant, item["reflection_sha256"]))
        stream.append(row)
    require(seen == variants, "missing stage variants")
    require(sha(json.dumps(stream, separators=(",", ":")).encode("ascii")) == expected["order"],
            "draw context, reflection or order mismatch")
    return {row[0] for row in stream}


def check_targets(directory, resources, targets, packets):
    seen = set()
    for i, record in enumerate(resources):
        if record["writer"] != "draw":
            continue
        packet = record["writer_packet_word_offset"]
        key = str(packet)
        require(key not in seen and key in targets and packet in packets,
                f"unexpected or repeated draw writer {packet}")
        require(record["file"] == f"resource-{i}.bin", "wrong readback file")
        data = (directory / record["file"]).read_bytes()
        require(len(data) == record["bytes"] and sha(data) == record["sha256"] == targets[key],
                f"draw writer {packet} readback mismatch")
        seen.add(key)
    require(seen == targets.keys(), f"missing draw readbacks {sorted(targets.keys() - seen)}")


def replay(renderer, frame, expected, packets):
    directory = frame / "completion"
    manifest = frame / "export/frame.json"
    command = [renderer, "--submission", frame / "frame.ps5s", "--ordered-frame", manifest,
               "--registration", frame / "registration.json", "--metal-pack", frame / "pack/pack.json",
               "--completion-dir", directory]
    if (frame / PROOF).exists():
        command.extend(("--storage-proof", frame / PROOF))
    result = subprocess.run(command, stdout=subprocess.PIPE, timeout=60)
    if result.returncode == 77:
        print("SKIP Metal device unavailable")
        sys.exit(77)
    result.check_returncode()
    receipt = json.loads((directory / "completion.json").read_bytes())
    require(receipt["status"] == "gpu_completed" and receipt["sequence"] == int(frame.name) and
            receipt["capture_sha256"] == expected["inputs"]["frame.ps5s"] and
            receipt["registration_sha256"] == expected["inputs"]["registration.json"] and
            receipt["manifest_sha256"] == sha(manifest.read_bytes()), "wrong GPU completion")
    flip = receipt["flip"]
    require((flip["width"], flip["height"], flip["row_bytes"]) == (3840, 2160, 15360) and
            len(result.stdout) == 2160 * 15360 and sha(result.stdout) == expected["rgba"],
            "final RGBA readback mismatch")
    check_targets(directory, receipt["resources"], expected["targets"], packets)


def new_exporter(root, tools):
    work, scratch = root / "exporter", root / "scratch"
    work.mkdir()
    scratch.mkdir()
    # Share only executables. The live exporter starts with an empty artifact cache.
    names = ["compiler-x86-build", "metal-build", "spirv-tools-build"]
    if not os.environ.get("METAL_BIN_DIR"):
        names.append("apple-toolchain")
    for name in names:
        (work / name).symlink_to((tools / name).resolve(strict=True), target_is_directory=True)
    return LiveExporter(work, scratch)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tools", type=Path, required=True)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--projected", action="store_true")
    mode.add_argument("--renderer", type=Path)
    args = parser.parse_args()
    frames, variants = baseline()
    source = os.environ.get("AW_CAPTURES")
    if not source:
        print("SKIP set AW_CAPTURES to the private Animal Well shader request directory")
        return 77
    with tempfile.TemporaryDirectory(prefix="aw-golden-") as tmp:
        root = Path(tmp).resolve()
        compiler = new_exporter(root, args.tools)
        for seq in PROJECTED if args.projected else FULL:
            rel = Path("projected") / seq if args.projected else Path(seq)
            frame, spec = root / rel, frames[seq]
            print(f"AW sequence {seq}", flush=True)
            stage_inputs(Path(source) / rel, frame, spec)
            compiler.build(frame, projected=args.projected)
            pack = json.loads((frame / "pack/pack.json").read_bytes())
            require(pack["sequence"] == int(seq) and
                    pack["capture_sha256"] == spec["inputs"]["frame.ps5s"], "wrong Metal pack")
            _, segments = capture_segments((frame / "frame.ps5s").read_bytes())
            rdna = {entry: sha(data) for entry, data in segments[3:]}
            require(len(rdna) == len(segments) - 3, "ambiguous capture address")
            packets = check_draws(pack, rdna, spec, variants[seq])
            print(f"{spec['draws']} draw pairs compiled and linked", flush=True)
            if args.renderer:
                replay(args.renderer, frame, spec, packets)
                print(f"Metal matched final RGBA and {len(spec['targets'])} draw readbacks")
    return 0


if __name__ == "__main__":
    os.umask(0o077)
    try:
        sys.exit(main())
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as exc:
        sys.exit(f"AW golden failed: {exc}")
