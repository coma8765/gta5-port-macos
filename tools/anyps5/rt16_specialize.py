"""Build precise helper-inlining sidecars for nonterminal draws of a trusted pack."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile

from frame_manifest import require, sha
from metal_pack import METAL_STANDARD, inline_precise_arithmetic
from rt16_composition import checked_fragment


def prepare(frame):
    pack = frame / "pack"
    rows = json.loads((pack / "pack.json").read_bytes())["draws"]
    sources = {}
    for row in rows[:-1]:
        key, module, source, _ = checked_fragment(pack, row)
        fragment = row["fragment"]
        require(fragment["entry_point"] == "fragment_main", "unexpected fragment entry")
        original = sources.setdefault((key, module), source)
        require(original == source, "ambiguous inline shader identity")
    result = {}
    for identity, source in sources.items():
        transformed = inline_precise_arithmetic(source)
        if transformed != source:
            result[identity] = transformed
    return result


def publish(tmp, output, key, module, data):
    require(data, "empty inline library")
    header = f"RT16inline1 {key} {module} {sha(data)}\n".encode("ascii")
    result = tmp / "result"
    result.write_bytes(header + data)
    result.replace(output / (key + "-" + module + ".rt16-inline"))


def build(frame, tools, output):
    sources = prepare(frame)
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as directory:
        tmp = Path(directory)
        libraries = {}
        for (key, module), source in sources.items():
            digest = sha(source.encode())
            if digest not in libraries:
                msl, air, lib = (tmp / (digest + "." + ext) for ext in ("metal", "air", "metallib"))
                msl.write_text(source)
                subprocess.run([tools / "metal", f"-std={METAL_STANDARD}",
                                f"-fmodules-cache-path={tmp}/cache", "-c", msl, "-o", air], check=True)
                subprocess.run([tools / "metallib", air, "-o", lib], check=True)
                libraries[digest] = lib.read_bytes()
            publish(tmp, output, key, module, libraries[digest])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("frame", "tools", "output"):
        parser.add_argument(name, type=Path)
    args = parser.parse_args()
    build(args.frame, args.tools, args.output)
