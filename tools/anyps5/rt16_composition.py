"""Build a private, content-addressed terminal fragment from a trusted Metal pack."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile

from frame_manifest import is_digest, require, sha
from metal_pack import (METAL_STANDARD, constant_storage_address_space,
                        inline_precise_arithmetic, readonly_fragment_modules)


def checked(root, path, digest):
    file = (root / path).resolve()
    require(file.is_relative_to(root.resolve()), "path outside pack")
    data = file.read_bytes()
    require(sha(data) == digest, "artifact hash mismatch")
    return data


def checked_fragment(pack, row):
    linked = json.loads(checked(pack, row["metal_translation_manifest"],
                                row["metal_translation_manifest_sha256"]))
    key = linked["artifact_sha256"]
    checked(pack, linked["artifact_path"], key)
    fragment = row["fragment"]
    module = fragment["module_sha256"]
    require(is_digest(module), "invalid module digest")
    require(linked["pair_id"] == row["pair_id"] and
            linked.get("barycentric_lowering") == row.get("barycentric_lowering"),
            "composition pair mismatch")
    for field in ("module_sha256", "request_sha256", "entry_point", "translation_key", "binding_remap"):
        require(linked["fragment"][field] == fragment[field], "fragment identity mismatch")
    for field in ("translated_spirv_sha256", "translated_spirv_path"):
        require(linked["fragment"].get(field) == fragment.get(field), "fragment lowering mismatch")
    if "translated_spirv_path" in fragment:
        checked(pack, fragment["translated_spirv_path"], fragment["translated_spirv_sha256"])
    source = checked(pack, fragment["msl_path"], fragment["msl_sha256"]).decode()
    abi = json.loads(checked(pack, fragment["abi_path"], fragment["abi_sha256"]))
    require(abi == fragment["binding_remap"], "binding mismatch")
    return key, module, source, abi


def prepare(frame, *, finite_domain=False):
    pack = frame / "pack"
    manifest = json.loads((pack / "pack.json").read_bytes())
    key, module, source, abi = checked_fragment(pack, manifest["draws"][-1])
    uses = []
    for draw in manifest["draws"]:
        stage = draw["fragment"]
        if stage["module_sha256"] == module:
            checked(frame / "export", stage["reflection_path"], stage["reflection_sha256"])
            uses.append({"fragment": {"module_sha256": module, "reflection": stage["reflection_path"]}})
    require(module in readonly_fragment_modules({"draws": uses}, frame / "export"),
            "composition requires read-only storage")
    source = constant_storage_address_space(inline_precise_arithmetic(source), abi)
    if finite_domain:
        from rt16_finite_domain import specialize
        source = specialize(source)
    return key, module, source


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("frame", "tools", "output"):
        parser.add_argument(name, type=Path)
    parser.add_argument("--finite-domain", action="store_true",
                        help="require a reviewed FP32 coordinate and color rewrite; use a separate output directory")
    args = parser.parse_args()
    key, module, source = prepare(args.frame, finite_domain=args.finite_domain)
    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output) as directory:
        tmp = Path(directory)
        msl, air, lib = (tmp / ("fragment." + ext) for ext in ("metal", "air", "metallib"))
        msl.write_text(source)
        subprocess.run([args.tools / "metal", f"-std={METAL_STANDARD}",
                        f"-fmodules-cache-path={tmp}/cache", "-c", msl, "-o", air], check=True)
        subprocess.run([args.tools / "metallib", air, "-o", lib], check=True)
        data = lib.read_bytes()
        header = f"RT16v1 {key} {module} {sha(data)}\n".encode("ascii")
        result = tmp / "result"
        result.write_bytes(header + data)
        result.replace(args.output / (key + "-" + module + ".rt16"))


if __name__ == "__main__":
    main()
