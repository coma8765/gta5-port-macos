"""Index draw variants from accepted live captures for the experimental renderer."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile

from frame_manifest import is_digest


def index(executable, sources):
    directories = [path.resolve(strict=True) for path in sources]
    for directory in directories:
        if not (directory / "accepted").is_file():
            raise ValueError(f"source was not accepted: {directory}")
    paths = [directory / "frame.ps5s" for directory in directories]
    if any("\n" in str(path) for path in paths):
        raise ValueError("invalid capture path")
    run = subprocess.run([executable], input="".join(f"{path}\n" for path in paths),
                         capture_output=True, text=True, check=True)
    entries = {}
    selected = {}
    manifests = {}
    current = None
    expected_paths = iter(paths)
    rows = {}
    for line in run.stdout.splitlines():
        offset, key = line.split(" ", 1)
        if offset == "frame":
            if rows:
                raise ValueError(f"incomplete shader scan for {current.name}")
            path = Path(key)
            if path != next(expected_paths, None):
                raise ValueError("unexpected frame in shader scan")
            current = path.parent
            manifest = json.loads((current / "export/frame.json").read_bytes())
            rows = {str(row["packet_word_offset"]): row for row in manifest["draws"]}
            continue
        if not is_digest(key):
            raise ValueError("invalid shader key in scan")
        row = rows.pop(offset)
        # Draw identity is capture-bound. Request identities and stage binary
        # digests must agree whenever the live selector claims equivalence.
        identity = tuple(row[stage][field] for stage in ("vertex", "fragment")
                         for field in ("request_sha256", "module_sha256"))
        if key in entries:
            if entries[key] != identity:
                raise ValueError(f"ambiguous shader variant at {current.name}:{offset}")
            continue
        if current not in manifests:
            pack = json.loads((current / "pack/pack.json").read_bytes())
            manifests[current] = {str(row["packet_word_offset"]): row for row in pack["draws"]}
        translation = manifests[current][offset]
        if translation["status"] != "translated":
            raise ValueError(f"shader variant lacks a Metal translation at {current.name}:{offset}")
        entries[key] = identity
        selected.setdefault(current, []).append(key)

    if rows:
        raise ValueError(f"incomplete shader scan for {current.name}")
    if next(expected_paths, None) is not None:
        raise ValueError("incomplete shader scan")
    if len(entries) > 1024 or len(selected) > 128:
        raise ValueError("index exceeds runtime limits")
    if not entries:
        raise ValueError("index has no shader variants")
    return {"version": 2, "sources": [{"frame_directory": str(path), "keys": keys}
                                      for path, keys in selected.items()]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--keys", required=True, type=Path, help="realtime_shader_keys executable")
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("sources", nargs="+", type=Path)
    args = parser.parse_args()
    try:
        document = index(args.keys, args.sources)
        args.output.mkdir(exist_ok=True)
        with tempfile.NamedTemporaryFile(mode="w", dir=args.output, delete=False) as output:
            json.dump(document, output, indent=2)
            output.write("\n")
        Path(output.name).replace(args.output / "index.json")
    except (OSError, ValueError, subprocess.CalledProcessError, KeyError) as error:
        parser.exit(1, f"{error}\n")
    print(f"Indexed {sum(len(row['keys']) for row in document['sources'])} shader variants "
          f"from {len(document['sources'])} source captures")


if __name__ == "__main__":
    main()
