"""Run trusted sparse wave64 fixtures in isolated Metal processes."""
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import os
import re
import subprocess
from tempfile import TemporaryDirectory
from pathlib import Path


def identity(directory):
    digest = sha256()
    for path in sorted(directory.iterdir()):
        if not path.is_file():
            raise ValueError(f"unexpected fixture entry {path}")
        digest.update(path.name.encode() + b"\0" + sha256(path.read_bytes()).digest())
    return digest.hexdigest()


def execute(tool, directory, mode, archive):
    args = [tool, "--wave-quad", "0"]
    if (directory / "clear-sentinel").exists():
        args.append("--clear-sentinel")
    args.extend(["--measure-preparation", "--verify-resident", directory / "vertex.spv",
                 directory / "fragment.spv", directory])
    env = os.environ.copy()
    for key in ("PS5_RT_CAPTURE_PIPELINES", "PS5_RT_PIPELINE_ARCHIVE"):
        env.pop(key, None)
    if mode == "record":
        env["PS5_RT_CAPTURE_PIPELINES"] = str(archive)
    if mode == "persistent":
        env["PS5_RT_PIPELINE_ARCHIVE"] = str(archive)
    result = subprocess.run(args, capture_output=True, env=env, timeout=120)
    log = result.stderr.decode(errors="replace")
    timing = re.search(r"^PREP first_ms=(\S+) cached_ms=(\S+) p95_ms=(\S+)$", log, re.M)
    if result.returncode or not timing or "RESIDENT exact=1" not in log:
        raise RuntimeError(f"{directory.name} {mode} preparation failed: {log[-800:]}")
    if mode == "persistent" and "archive_loaded=1 requests=1 archive_hits=1" not in log:
        raise RuntimeError(f"{directory.name} pipeline archive miss: {log[-400:]}")
    if not result.stdout or result.stdout != (directory / "expected.bin").read_bytes():
        raise ValueError(f"{directory.name} {mode} readback mismatch")
    return tuple(map(float, timing.groups())), sha256(result.stdout).hexdigest()


def run_case(directory, metal_build, scratch):
    with TemporaryDirectory(dir=scratch) as tmp:
        archive = Path(tmp).resolve() / "pipelines.archive"
        tool = metal_build / "execute_draw"
        # Exclude recording from both timed launches. The driver cache is left intact.
        cold, output = execute(tool, directory, "cold", archive)
        execute(tool, directory, "record", archive)
        persistent, _ = execute(tool, directory, "persistent", archive)
        return dict(id=directory.name, draws=1, input_sha256=identity(directory),
                    output_sha256=output, cold_ms=cold[0], persistent_ms=persistent[0],
                    resident_ms=persistent[1], resident_p95_ms=persistent[2])


def run_pathless(root, metal_build, scratch, workers):
    cases = sorted(p for p in root.iterdir() if re.fullmatch(r"pixel-[0-9]+", p.name))
    if len(cases) != 457:
        raise ValueError(f"expected 457 Pathless fixtures, got {len(cases)}")
    with ThreadPoolExecutor(max_workers=workers) as pool:
        yield from pool.map(lambda case: run_case(case, metal_build, scratch), cases)
