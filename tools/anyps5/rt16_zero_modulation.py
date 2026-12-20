"""Build a private zero-modulation sidecar from a trusted Metal pack.

Runtime selection still requires a per-draw zero modulation witness and
the reviewed normalized sampling domain. Never replace the original library.
"""
import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile

from frame_manifest import require, sha
from metal_pack import METAL_STANDARD
from rt16_composition import checked


LIBRARY = "6ba17e2dce84ab6123cc5f10d05a4e44b88b4bcfae8151628a84ab8cdbe33c8c"
VERTEX = "76f7a78fdd57501ee259882291ad754add8a75d2b6e838077cfdbe252e78b924"
FRAGMENT = "163f8e4f2f39c687c0f3369705965bc5bf939c4c1a98811dce79421eb8d13a7e"
# Digests of reviewed source and binding files, in that order.
STAGES = {
    "vertex": ("b03990b53d278dfd34e9dc7a29e487b95cd496a357c6de1de2942c4d119c7b6f",
               "f45510a9399b0ac570d80d33cc95bc464520fcc7b511d122d39927bcbb6da883"),
    "fragment": ("4ef78d6231e84e25e332c9b4e607f026630c56f120bb9ce644861ac9d01aedda",
                 "32ef523456ace1d10296ad8251f4b2b6ab1f764580e72b3f081cfd62574feb76"),
}
OUTPUT_MSL = "ee14ddf549d03fe6a4b07b360b9ed1ddc3276ab2fb58f24d427081092c05e446"


def specialize(source):
    # Keep the sample and key test. The ballot's predicate selects live pixels.
    matches = list(re.finditer(r"(?m)^    uint4 \w+ = spvSubgroupBallot\((\w+)\);$", source))
    require(len(matches) == 1, "unexpected ballot pattern")
    match = matches[0]
    end = source.index("\n}\n", match.end())
    result = (source[:match.start()] +
              f"    if (!{match[1]} && !gl_HelperInvocation) discard_fragment();\n"
              "    out_mrt_0=float4(0.0f);" + source[end:])
    require(sha(result.encode()) == OUTPUT_MSL, "unexpected specialized source")
    return result


def prepare(frame):
    pack = frame / "pack"
    manifest = json.loads((pack / "pack.json").read_bytes())
    source = None
    for row in manifest["draws"]:
        if (row["vertex"]["module_sha256"], row["fragment"]["module_sha256"]) != (VERTEX, FRAGMENT):
            continue
        linked = json.loads(checked(pack, row["metal_translation_manifest"],
                                    row["metal_translation_manifest_sha256"]))
        require(linked["status"] == "translated" and linked["pair_id"] == row["pair_id"]
                and linked["artifact_sha256"] == LIBRARY, "unrecognized linked pair")
        checked(pack, linked["artifact_path"], LIBRARY)
        require(not row.get("barycentric_lowering") and not linked.get("barycentric_lowering"),
                "unexpected barycentric lowering")
        for name, hashes in STAGES.items():
            stage, link = row[name], linked[name]
            require(link["artifact_path"] == linked["artifact_path"] and
                    link["artifact_sha256"] == LIBRARY and stage["entry_point"] == name + "_main",
                    "stage library or entry mismatch")
            for field in ("module_sha256", "request_sha256", "entry_point", "translation_key", "binding_remap"):
                require(stage[field] == link[field], "stage identity mismatch")
            for field in ("translated_spirv_sha256", "translated_spirv_path"):
                require(field not in link and field not in stage, "unexpected module lowering")
            module = stage["module_sha256"]
            checked(frame / "export", module + ".spv", module)
            require((stage["msl_sha256"], stage["abi_sha256"]) == hashes, "unexpected source or ABI")
            msl = checked(pack, stage["msl_path"], hashes[0]).decode()
            abi = json.loads(checked(pack, stage["abi_path"], hashes[1]))
            require(abi == stage["binding_remap"], "binding mismatch")
            if name == "fragment":
                source = msl
    require(source is not None, "reviewed pair missing")
    return LIBRARY, VERTEX, FRAGMENT, specialize(source)


def build(frame, tools, output):
    library, vertex, fragment, source = prepare(frame)
    output.mkdir(mode=0o700, parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as directory:
        tmp = Path(directory)
        msl, air, lib = (tmp / ("variant." + ext) for ext in ("metal", "air", "metallib"))
        msl.write_bytes(source.encode())
        subprocess.run([tools / "metal", f"-std={METAL_STANDARD}",
                        f"-fmodules-cache-path={tmp}/cache", "-c", msl, "-o", air], check=True)
        subprocess.run([tools / "metallib", air, "-o", lib], check=True)
        data = lib.read_bytes()
        require(data.startswith(b"MTLB"), "invalid Metal library")
        result = tmp / "result"
        result.write_bytes(f"RT16zero1 {library} {vertex} {fragment} {sha(data)}\n".encode("ascii") + data)
        result.chmod(0o600)
        return result.replace(output / f"{library}-{vertex}-{fragment}.rt16-zero")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("frame", "tools", "output"):
        parser.add_argument(name, type=Path)
    args = parser.parse_args()
    build(args.frame, args.tools, args.output)
