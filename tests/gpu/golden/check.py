"""Check a generated pixel program through the offline probe and optionally Metal."""
import argparse
import difflib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def rgba(pixels, label):
    if (len(pixels) != 4 or any(len(p) != 4 for p in pixels)
            or any(type(c) is not int or not 0 <= c <= 255 for p in pixels for c in p)):
        raise ValueError(f"{label}: expected four RGBA8 pixels in row order")
    return bytes(c for p in pixels for c in p)


def translate(probe, fixture, bindings, work):
    lines = (fixture / "pixel.words").read_text().splitlines()
    words = [int(w, 16) for line in lines for w in line.partition("#")[0].split()]
    shader = work / "pixel-golden.bin"
    shader.write_bytes(struct.pack(f"<{len(words)}I", *words))
    report = subprocess.check_output(
        [probe, "--no-metal", "--pixel-inspect", "-", shader], text=True)
    # A probe process can succeed even when an individual phase failed.
    lines = report.splitlines()
    for phase in ("decode", "ir32", "ir64", "direct_msl"):
        prefix = f"R\t{shader.name}\t{phase}\t"
        results = [line[len(prefix):] for line in lines if line.startswith(prefix)]
        if len(results) != 1 or not results[0].startswith("ok\t"):
            detail = " ".join(" ".join(results).split()) or "missing result"
            raise ValueError(f"{phase} failed: {detail}")

    # Each Metal slot must resolve to the intended direct user-data descriptors.
    expected = [f"sample {i} {b['image_sgpr']} {b['sampler_sgpr']}" for i, b in enumerate(bindings)]
    samples = [line for line in lines if line.startswith("sample ")]
    if samples != expected:
        raise ValueError(f"binding mismatch: expected {expected}, got {samples}")
    # This runner provides one full RGBA output, no user buffer and no 3D textures.
    _, mask, rest = report.partition("\nwrite_mask 15\n")
    source, resources, _ = rest.partition(f"B\t{shader.name}\t0\t0\n")
    if not mask or not resources or not source:
        raise ValueError(f"expected write_mask 15, pixel source and 2D bindings:\n{report}")
    return source


def render(executable, source, textures, expected, work):
    shader = work / "translated.metal"
    shader.write_text(source)
    paths = []
    for index, texture in enumerate(textures):
        path = work / f"texture-{index}.rgba"
        path.write_bytes(texture)
        paths.append(path)
    draw = subprocess.run([executable, shader, *paths], stdout=subprocess.PIPE)
    if draw.returncode == 77:
        return 77
    draw.check_returncode()
    if len(draw.stdout) != len(expected):
        raise ValueError(f"expected {len(expected)} readback bytes, got {len(draw.stdout)}")
    for i, (got, want) in enumerate(zip(draw.stdout, expected)):
        if got != want:
            x, y = i // 4 % 2, i // 8
            raise ValueError(f"pixel ({x}, {y}) {'RGBA'[i % 4]}: expected {want}, got {got}")
    print("Metal matched all four RGBA8 pixels")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fixture", type=Path)
    parser.add_argument("--probe", required=True, type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--metal", type=Path, help="render with the offscreen Metal helper")
    mode.add_argument("--print-source", action="store_true", help="print a candidate for review")
    args = parser.parse_args()
    case = json.loads((args.fixture / "case.json").read_text())
    bindings = case["bindings"]
    if not 1 <= len(bindings) <= 16:
        raise ValueError("expected 1 to 16 texture bindings")
    for i, binding in enumerate(bindings):
        for key in ("image_sgpr", "sampler_sgpr"):
            if type(binding[key]) is not int or binding[key] < 0:
                raise ValueError(f"slot {i}: expected a direct register index for {key}")
    textures = [rgba(b["rgba"], f"slot {i}") for i, b in enumerate(bindings)]
    expected = rgba(case["expected_rgba"], "expected_rgba")
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        source = translate(args.probe, args.fixture, bindings, work)
        if args.metal:
            # Exercise fresh output independently, even when the source snapshot is stale.
            return render(args.metal, source, textures, expected, work)
        if args.print_source:
            sys.stdout.write(source)
            return 0
        golden = args.fixture / "expected.metal"
        reference = golden.read_text()
        if source != reference:
            sys.stderr.writelines(difflib.unified_diff(
                reference.splitlines(keepends=True), source.splitlines(keepends=True),
                fromfile=str(golden), tofile="translated.metal"))
            return 1
        print("Decode, IR32, IR64, bindings, write mask and direct MSL matched")
        return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (KeyError, OSError, ValueError, struct.error, subprocess.CalledProcessError) as error:
        sys.exit(f"pixel golden: {error}")
