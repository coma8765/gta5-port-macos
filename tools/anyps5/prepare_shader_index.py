"""Preflight trusted local shader packs for the experimental FEX launcher."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import tempfile

from frame_manifest import is_digest
from metal_pack import json_bytes


def sha(data):
    return hashlib.sha256(data).hexdigest()


def verified_pack(directory):
    data = (directory / "pack/pack.json").read_bytes()
    pack = json.loads(data)
    compiler = sha(json_bytes(pack["toolchain"]))
    if compiler != pack["toolchain_sha256"]:
        raise ValueError(f"invalid toolchain identity in {directory}")
    return sha(data), compiler


def prepare(base, stores, reference):
    original = json.loads((base / "index.json").read_bytes())
    if original["version"] != 2:
        raise ValueError("expected a v2 shader index")
    _, compiler = verified_pack(reference)
    sources = {}
    seen = set()

    def add(directory, keys, expected=None):
        if not directory.is_absolute():
            raise ValueError("expected absolute shader source")
        if directory not in sources:
            digest, toolchain = verified_pack(directory)
            sources[directory] = dict(frame_directory=str(directory), keys=[], pack_sha256=digest,
                                      share_ranges=toolchain == compiler)
        source = sources[directory]
        if expected is not None and expected != source["pack_sha256"]:
            raise ValueError(f"changed shader pack in {directory}")
        for key in keys:
            if not is_digest(key) or key in seen:
                raise ValueError("invalid or duplicate shader key")
            seen.add(key)
            source["keys"].append(key)
        if not 1 <= len(source["keys"]) <= 128:
            raise ValueError("invalid shader source size")

    for source in original["sources"]:
        add(Path(source["frame_directory"]), source["keys"], source.get("pack_sha256"))
    for store in stores:
        info = store.lstat()
        if store.is_symlink() or info.st_uid != os.geteuid() or info.st_mode & 0o077:
            raise ValueError("expected private shader store")
        for marker in sorted(store.iterdir()):
            # Aliases lack a source draw. Never promote one into an exact key.
            if not is_digest(marker.name) or marker.name in seen:
                continue
            if marker.is_symlink() or not marker.is_file() or marker.stat().st_size > 4161:
                raise ValueError("invalid shader marker")
            digest, directory = marker.read_text().split("\n")
            add(Path(directory), [marker.name], digest)
    if not sources or len(sources) > 512 or len(seen) >= 4096:
        raise ValueError("prepared index exceeds extended cache capacity")
    return dict(version=2, prewarm_toolchain_sha256=compiler, sources=list(sources.values()))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base", type=Path, required=True)
    parser.add_argument("--reference", type=Path, required=True, help="Trusted exporter frame directory")
    parser.add_argument("--store", type=Path, action="append", default=[])
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if args.output.resolve() == args.base.resolve():
        parser.error("use a separate prepared index directory")
    document = prepare(args.base, args.store, args.reference)
    args.output.mkdir(mode=0o700, parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=args.output, delete=False) as out:
        out.write(json_bytes(document))
    Path(out.name).replace(args.output / "index.json")
    print(f"Prepared {sum(len(s['keys']) for s in document['sources'])} shader keys")


if __name__ == "__main__":
    main()
