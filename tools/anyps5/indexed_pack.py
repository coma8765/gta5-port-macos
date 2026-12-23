"""Compile an explicit prefix of indexed draws from one verified PS5S capture."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


STAGES = ("vertex", "fragment")
ARTIFACTS = {stage + ext for stage in STAGES for ext in (".json", ".abi.json", ".spv", ".metal")}


def hash_file(sha, path, *, sized=False):
    with path.open("rb") as stream:
        if sized:
            sha.update(os.fstat(stream.fileno()).st_size.to_bytes(8, "little"))
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            sha.update(chunk)


def digest(path):
    sha = hashlib.sha256()
    hash_file(sha, path)
    return sha.hexdigest()


def capture_digest(frame, ranges):
    if ranges is None:
        return digest(frame)
    sha = hashlib.sha256(b"PS5I1")
    hash_file(sha, frame, sized=True)
    hash_file(sha, ranges, sized=True)
    return sha.hexdigest()


def artifact(path):
    if path.is_symlink() or not path.is_file() or not path.stat().st_size:
        raise ValueError(f"missing or invalid artifact {path.name}")
    return path


def build_pair(run, args, snapshot, pair, ordinal, ranges=None):
    if ranges is None:
        run(args.first_draw, "--indexed-pair", snapshot, str(ordinal), pair)
    else:
        run(args.first_draw, "--indexed-stream-pair", snapshot, ranges, str(ordinal), pair)
    if pair.is_symlink() or not pair.is_dir():
        raise ValueError("invalid compiler output directory")
    draw = None
    for stage in STAGES:
        spv = artifact(pair / (stage + ".spv"))
        module = json.loads(artifact(pair / (stage + ".json")).read_bytes())
        if (not isinstance(module, dict) or module.get("stage") != stage or
                module.get("capture_sha256") != args.sha256 or module.get("spirv_sha256") != digest(spv) or
                not isinstance(module.get("draw"), dict) or not module["draw"].get("index_count") or
                (draw is not None and module["draw"] != draw)):
            raise ValueError(f"pair{ordinal} {stage} metadata mismatch")
        draw = module["draw"]
        if ranges is not None:
            address = draw.get("segment_address")
            if (type(address) is not int or address <= 0 or address % 4 or
                    type(draw.get("ordinal")) is not int or draw["ordinal"] != ordinal):
                raise ValueError(f"pair{ordinal} {stage} stream draw mismatch")
        run(args.spirv_val, "--target-env", "vulkan1.1", spv)
        abi = pair / (stage + ".abi.json")
        extra = ["--simd32-vertex"] if stage == "vertex" else []
        run(args.translate_stage, spv, stage, pair / (stage + ".metal"), abi,
            "--inline-precise", "--scalar-regions", *extra)
        reflection = json.loads(artifact(abi).read_bytes())
        if not isinstance(reflection, dict) or reflection.get("entry_point") != stage + "_main":
            raise ValueError(f"pair{ordinal} {stage} ABI mismatch")

    if {p.name for p in pair.iterdir()} != ARTIFACTS:
        raise ValueError(f"pair{ordinal} unexpected output files")
    manifest = {name: digest(artifact(pair / name)) for name in sorted(ARTIFACTS)}
    (pair / "manifest.json").write_text(json.dumps(manifest, sort_keys=True) + "\n", encoding="ascii")


def pack(args):
    if args.count <= 0 or not re.fullmatch(r"[0-9a-f]{64}", args.sha256):
        raise ValueError("expected positive count and lowercase SHA-256")
    for tool in (args.first_draw, args.spirv_val, args.translate_stage):
        if not tool.is_absolute() or not tool.is_file() or not os.access(tool, os.X_OK):
            raise ValueError(f"expected absolute executable path for {tool}")
    if not args.capture.is_file():
        raise ValueError("expected a regular capture file")
    if args.ranges is not None and not args.ranges.is_file():
        raise ValueError("expected a regular ranges file")
    dest = args.output.absolute()
    if os.path.lexists(dest):
        raise FileExistsError(dest)
    with tempfile.TemporaryDirectory(prefix=".indexed-", dir=dest.parent) as root:
        work = Path(root)
        snapshot = work / "capture.ps5s"
        shutil.copyfile(args.capture, snapshot)
        snapshot.chmod(0o400)
        ranges = None
        if args.ranges is not None:
            ranges = work / "ranges.bin"
            shutil.copyfile(args.ranges, ranges)
            ranges.chmod(0o400)
            if ranges.stat().st_size == 16 and ranges.read_bytes() == bytes(16):
                raise ValueError("empty ranges record, omit --ranges and use the frame digest")
        if capture_digest(snapshot, ranges) != args.sha256:
            raise ValueError("capture SHA-256 mismatch")
        result = work / "result"
        result.mkdir(mode=0o700)
        env = dict(os.environ, ANYPS5_NO_SHADER_CACHE="1", ANYPS5_SHADER_CACHE_DIR=str(work / "cache"))

        def run(*command):
            subprocess.run(command, cwd=work, env=env, stdin=subprocess.DEVNULL, check=True)

        for ordinal in range(args.count):
            build_pair(run, args, snapshot, result / f"pair{ordinal}", ordinal, ranges)
        if capture_digest(snapshot, ranges) != args.sha256:
            raise ValueError("capture SHA-256 mismatch after compilation")
        if os.path.lexists(dest):
            raise FileExistsError(dest)
        result.rename(dest)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path, metavar="CAPTURE.ps5s")
    parser.add_argument("output", type=Path, metavar="NEW_DIRECTORY")
    parser.add_argument("--ranges", type=Path, help="paired stream ranges file")
    parser.add_argument("--sha256", required=True,
                        help="frame SHA-256 or, with --ranges, SHA-256 of PS5I1 followed by "
                             "the frame and ranges, each prefixed by its LE64 byte length")
    parser.add_argument("--count", required=True, type=int)
    for flag in ("--first-draw", "--spirv-val", "--translate-stage"):
        parser.add_argument(flag, required=True, type=Path, help="absolute path to trusted host tool")
    args = parser.parse_args(argv)
    try:
        pack(args)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"indexed_pack: {error}\n")


if __name__ == "__main__":
    main()
