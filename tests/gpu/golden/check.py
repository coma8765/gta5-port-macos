"""Verify captured RDNA → SPIR-V → MSL → Metal programs and their ordered output."""

import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from cases import STAGES, Variant, load_cases, select
from export_shader_projection import LiveExporter, PROOF
from frame_manifest import capture_segments, require, sha


def stage_inputs(source, dest, inputs):
    # Ignore any retained export, pack, proof, cache or readback in the capture tree.
    dest.mkdir(parents=True)
    for name, expected in inputs.items():
        data = (source / name).read_bytes()
        require(sha(data) == expected, f"{dest.name} {name} input mismatch")
        (dest / name).write_bytes(data)
    if "registration.json" in inputs:
        require((source / "ready").read_bytes() == b"1\n", f"{dest.name} incomplete request")
        (dest / "ready").write_bytes(b"1\n")


def check_draws(pack, rdna, case):
    require(pack["draw_count"] == pack["translated_pairs"] == len(pack["draws"]) ==
            case.draws, "missing or untranslated draws")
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
            variant = Variant(stage, rdna[item["guest_entry"]], item["module_sha256"],
                              item.get("translated_spirv_sha256", ""), item["msl_sha256"],
                              item["abi_sha256"])
            if variant not in case.variants:
                for n, field in enumerate(Variant._fields, start=1):
                    if not any(key[:n] == variant[:n] for key in case.variants):
                        raise ValueError(f"{label} {variant.shader} {field} mismatch ({variant[n - 1]})")
            seen.add(variant)
            row.extend((*variant, item["reflection_sha256"]))
        stream.append(row)
    require(seen == case.variants, "missing stage variants")
    require(sha(json.dumps(stream, separators=(",", ":")).encode("ascii")) == case.order,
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


def replay(renderer, frame, case, packets):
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
            receipt["capture_sha256"] == case.inputs["frame.ps5s"] and
            receipt["registration_sha256"] == case.inputs["registration.json"] and
            receipt["manifest_sha256"] == sha(manifest.read_bytes()), "wrong GPU completion")
    check_rgba(receipt["flip"], result.stdout, case.readback)
    check_targets(directory, receipt["resources"], case.readback["targets"], packets)


def check_rgba(flip, data, expected):
    width, height = expected["width"], expected["height"]
    require((flip["width"], flip["height"], flip["row_bytes"]) == (width, height, width * 4)
            and len(data) == width * height * 4 and sha(data) == expected["rgba"],
            "final RGBA readback mismatch")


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


def run_case(compiler, source, case, renderer):
    parent = compiler.work.parent
    frame = (parent / "projected" if case.projected else parent) / str(case.sequence)
    print(f"Capture {case.key}, sequence {case.sequence}", flush=True)
    stage_inputs(case.source(source), frame, case.inputs)
    compiler.build(frame, projected=case.projected)
    pack = json.loads((frame / "pack/pack.json").read_bytes())
    require(pack["sequence"] == case.sequence and
            pack["capture_sha256"] == case.inputs["frame.ps5s"], "wrong Metal pack")
    _, segments = capture_segments((frame / "frame.ps5s").read_bytes())
    rdna = {entry: sha(data) for entry, data in segments[3:]}
    require(len(rdna) == len(segments) - 3, "ambiguous capture address")
    packets = check_draws(pack, rdna, case)
    print(f"{case.draws} draw pairs compiled and linked", flush=True)
    if not case.projected:
        replay(renderer, frame, case, packets)
        print(f"Metal matched final RGBA and {len(case.readback['targets'])} draw readbacks")
    # Release only the temporary request. Other captures can reuse this sequence.
    shutil.rmtree(frame)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tools", type=Path, required=True)
    parser.add_argument("--captures", type=Path, default=os.environ.get("SHADER_CAPTURES") or None)
    parser.add_argument("--shader", help="Only run complete requests using this shader file stem")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--projected", action="store_true")
    mode.add_argument("--renderer", type=Path)
    args = parser.parse_args()
    cases = select(load_cases(), args.projected, args.shader)
    if args.captures is None:
        print("SKIP set SHADER_CAPTURES to the private shader request directory")
        return 77
    with tempfile.TemporaryDirectory(prefix="shader-golden-") as tmp:
        compiler = new_exporter(Path(tmp).resolve(), args.tools)
        for case in cases:
            run_case(compiler, args.captures, case, args.renderer)
    return 0


if __name__ == "__main__":
    os.umask(0o077)
    try:
        sys.exit(main())
    except (OSError, ValueError, KeyError, subprocess.SubprocessError) as exc:
        sys.exit(f"Shader golden failed: {exc}")
