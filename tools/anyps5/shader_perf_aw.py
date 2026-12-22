"""Compare fresh and retained Animal Well projections under identical GPU inputs."""

from hashlib import sha256
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
from time import perf_counter_ns


# Sequence and unique exported draws from the recorded stall report.
AW_DRAWS = {
    981: 2, 2020: 17, 2071: 1, 2083: 1, 2158: 2, 2430: 3, 2590: 3,
    2606: 1, 2630: 2, 3094: 3, 3110: 2, 3147: 1, 4368: 4,
}
HERE = Path(__file__).resolve().parent


def _run(*command):
    env = os.environ.copy()
    for key in ("PS5_RT_PIPELINE_ARCHIVE", "PS5_RT_CAPTURE_PIPELINES"):
        env.pop(key, None)
    result = subprocess.run(command, capture_output=True, timeout=180, env=env)
    if result.returncode:
        detail = result.stderr.decode(errors="replace")[-2000:]
        raise RuntimeError(f"{command[0]} exited {result.returncode}: {detail}")
    return result.stdout


def _digest(path):
    return sha256(path.read_bytes()).hexdigest()


def _source_identity(directory, sequence, count):
    export = directory / "export"
    manifest = json.loads((export / "frame.json").read_bytes())
    capture = _digest(directory / "frame.ps5s")
    if (manifest["sequence"] != sequence or manifest["draw_count"] != count
            or manifest["capture_sha256"] != capture):
        raise ValueError(f"AW projection mismatch at {sequence}")
    # Bind both the test input and the independent retained-library oracle.
    identity = {
        "capture": capture,
        "pack": _digest(directory / "pack/pack.json"),
        "export": {p.name: _digest(p) for p in export.iterdir() if p.is_file()},
    }
    return sha256(json.dumps(identity, sort_keys=True).encode()).hexdigest()


def _cold(directory, helper, spirv, metal):
    capture = directory / "frame.ps5s"
    manifest = directory / "export/frame.json"
    pack = directory / "pack"
    cache = directory / "cache"
    if pack.exists() or cache.exists():
        raise ValueError("AW cold preparation requires an empty workspace")
    start = perf_counter_ns()
    report = _run(sys.executable, "-B", HERE / "metal_pack.py", capture, manifest,
                  pack, helper, spirv / "spirv-val", "--spirv-as", spirv / "spirv-as",
                  "--spirv-dis", spirv / "spirv-dis", "--metal", metal / "metal",
                  "--metallib", metal / "metallib", "--artifact-cache", cache)
    _run(sys.executable, "-B", HERE / "test_metal_pack.py", pack, capture, manifest,
         "--metal-nm", metal / "metal-nm", "--air-validate", metal / "air-validate")
    elapsed = perf_counter_ns() - start
    if not re.search(rb"^Metal artifact cache hits=0 misses=[1-9][0-9]*$", report, re.MULTILINE):
        raise RuntimeError("AW compiler did not confirm an entirely cold artifact cache")
    return elapsed / 1e6


def _store_timings(report, sequence, count):
    frame, draws, first, retained, retained95, warm, warm95 = map(int, report.strip().split(b","))
    if ((frame, draws) != (sequence, count) or min(first, retained, warm) <= 0
            or retained95 < retained or warm95 < warm):
        raise ValueError(f"AW store timing mismatch at {sequence}")
    return {
        "persistent_ms": first / 1000,
        "reverified_ms": retained / 1000,
        "reverified_p95_ms": retained95 / 1000,
        "resident_ms": warm / 1000,
        "resident_p95_ms": warm95 / 1000,
    }


def _pixels(probe, directory, count):
    pixels = _run(probe, directory, _digest(directory / "pack/pack.json"))
    if len(pixels) != count * 16 * 16 * 4:
        raise ValueError(f"AW incomplete projection readback at {directory}")
    return pixels


def run_aw(root, project_build, metal_build, tools, scratch):
    """Yield per-projection measurements. Capture copying and GPU checks are untimed."""
    gpu = Path(project_build).resolve() / "experiments/gpu"
    helper = Path(metal_build).resolve() / "translate_stage"
    spirv, metal = (Path(tools[key]).resolve() for key in ("spirv", "metal"))
    probe = gpu / "aw_projection_probe"
    for sequence, count in AW_DRAWS.items():
        source = Path(root).resolve() / str(sequence)
        identity = _source_identity(source, sequence, count)
        with TemporaryDirectory(prefix=f"aw-{sequence}-", dir=scratch) as temp:
            work = Path(temp).resolve()
            shutil.copyfile(source / "frame.ps5s", work / "frame.ps5s")
            shutil.copytree(source / "export", work / "export")
            cold = _cold(work, helper, spirv, metal)
            report = _run(gpu / "window_shader_store_test", "--measure", work)
            timings = _store_timings(report, sequence, count)
            expected = _pixels(probe, source, count)
            actual = _pixels(probe, work, count)
            if actual != expected:
                byte = next(i for i, pair in enumerate(zip(actual, expected)) if pair[0] != pair[1])
                raise ValueError(f"AW {sequence} GPU mismatch at draw {byte // 1024}, byte {byte % 1024}")
            if _source_identity(source, sequence, count) != identity:
                raise ValueError(f"AW source changed during measurement at {sequence}")
        yield {
            "id": f"aw-{sequence}", "draws": count, "cold_ms": cold, **timings,
            "input_sha256": identity, "output_sha256": sha256(actual).hexdigest(),
        }
