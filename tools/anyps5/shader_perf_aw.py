"""Compare fresh and retained Animal Well projections under identical GPU inputs."""

from hashlib import sha256
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
from tempfile import TemporaryDirectory
from time import perf_counter_ns
from unittest.mock import patch


# Sequence and unique exported draws from the recorded stall report.
AW_DRAWS = {
    981: 2, 2020: 17, 2071: 1, 2083: 1, 2158: 2, 2430: 3, 2590: 3,
    2606: 1, 2630: 2, 3094: 3, 3110: 2, 3147: 1, 4368: 4,
}


def _run(*command):
    env = os.environ.copy()
    for key in ("PS5_RT_PIPELINE_ARCHIVE", "PS5_RT_CAPTURE_PIPELINES"):
        env.pop(key, None)
    result = subprocess.run(command, capture_output=True, timeout=180, env=env)
    if result.returncode:
        detail = result.stderr.decode(errors="replace")[-2000:]
        raise RuntimeError(f"{command[0]} exited {result.returncode}: {detail}")
    return result


def _digest(path):
    return sha256(path.read_bytes()).hexdigest()


def _exports(directory):
    return {p.name: _digest(p) for p in directory.iterdir() if p.is_file()}


def _guest_export(tool, directory):
    expected = directory / "export"
    manifest = json.loads((expected / "frame.json").read_bytes())
    status = 0 if manifest["available_pairs"] == manifest["draw_count"] else 3
    output = directory / "guest-export"
    command = [tool, "--frame", directory / "frame.ps5s", output]
    env = dict(os.environ, ANYPS5_NO_SHADER_CACHE="1")
    start = perf_counter_ns()
    result = subprocess.run(command, capture_output=True, timeout=180, env=env)
    elapsed = perf_counter_ns() - start
    if result.returncode != status or _exports(output) != _exports(expected):
        raise ValueError(f"AW guest export mismatch at {manifest['sequence']}")
    return elapsed / 1e6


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
        "export": _exports(export),
    }
    return sha256(json.dumps(identity, sort_keys=True).encode()).hexdigest()


def _cold(directory, helper, spirv, metal, worker=None):
    import metal_pack
    capture = directory / "frame.ps5s"
    manifest = directory / "export/frame.json"
    pack = directory / "pack"
    cache = directory / "cache"
    if pack.exists() or cache.exists():
        raise ValueError("AW cold preparation requires an empty workspace")
    # AW requests run serially here. Observe only the verified build, leaving
    # tool identification, header setup and the compiler cache namespace alone.
    tools = {helper: "spirv_translate", metal / "metal": "metal_compile", metal / "metallib": "metal_link"}
    phases = {phase: [] for phase in tools.values()}
    run = metal_pack.run

    def timed(tool, *args):
        if tool not in tools:
            return run(tool, *args)
        begin = perf_counter_ns()
        result = run(tool, *args)
        phases[tools[tool]].append((perf_counter_ns() - begin) / 1e6)
        return result

    start = perf_counter_ns()
    compiler = worker or metal_pack.MetalCompiler(helper, spirv, metal)
    with patch.object(metal_pack, "run", timed):
        hits, misses = compiler.build_verified(capture, manifest, pack, cache)
    elapsed = perf_counter_ns() - start
    if hits or not misses:
        raise RuntimeError("AW compiler did not confirm an entirely cold artifact cache")
    return elapsed / 1e6, phases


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
    result = _run(probe, directory, _digest(directory / "pack/pack.json"))
    if len(result.stdout) != count * 16 * 16 * 4:
        raise ValueError(f"AW incomplete projection readback at {directory}")
    samples = re.findall(rb"^AW_PIPELINE ns=(\d+)$", result.stderr, re.M)
    if len(samples) != count or any(int(ns) <= 0 for ns in samples):
        raise ValueError(f"AW missing or invalid pipeline timing at {directory}")
    return result.stdout, [int(ns) / 1e6 for ns in samples]


def run_aw(root, project_build, metal_build, tools, scratch):
    """Yield per-projection measurements. Capture copying and GPU checks are untimed."""
    gpu = Path(project_build).resolve() / "experiments/gpu"
    helper = Path(metal_build).resolve() / "translate_stage"
    spirv, metal = (Path(tools[key]).resolve() for key in ("spirv", "metal"))
    probe = gpu / "aw_projection_probe"
    from metal_pack import MetalCompiler
    start = perf_counter_ns()
    worker = MetalCompiler(helper, spirv, metal)
    worker.prepare_headers(scratch / "standard-headers")
    setup_ms = (perf_counter_ns() - start) / 1e6
    print(f"Metal worker setup {setup_ms:.3f} ms", flush=True)
    for sequence, count in AW_DRAWS.items():
        source = Path(root).resolve() / str(sequence)
        identity = _source_identity(source, sequence, count)
        with TemporaryDirectory(prefix=f"aw-{sequence}-", dir=scratch) as temp:
            work = Path(temp).resolve()
            shutil.copyfile(source / "frame.ps5s", work / "frame.ps5s")
            shutil.copytree(source / "export", work / "export")
            guest_ms = _guest_export(tools["first_draw"], work) if "first_draw" in tools else None
            cold, phases = _cold(work, helper, spirv, metal)
            report = _run(gpu / "window_shader_store_test", "--measure", work)
            timings = _store_timings(report.stdout, sequence, count)
            expected, retained_pipeline = _pixels(probe, source, count)
            actual, phases["pipeline"] = _pixels(probe, work, count)
            if actual != expected:
                byte = next(i for i, pair in enumerate(zip(actual, expected)) if pair[0] != pair[1])
                raise ValueError(f"AW {sequence} GPU mismatch at draw {byte // 1024}, byte {byte % 1024}")
            prepared = work / "worker"
            prepared.mkdir()
            shutil.copyfile(work / "frame.ps5s", prepared / "frame.ps5s")
            shutil.copytree(work / "export", prepared / "export")
            worker_ms, worker_phases = _cold(prepared, helper, spirv, metal, worker)
            rebuilt, worker_phases["pipeline"] = _pixels(probe, prepared, count)
            if rebuilt != expected:
                raise ValueError(f"AW {sequence} worker GPU mismatch")
            if _source_identity(source, sequence, count) != identity:
                raise ValueError(f"AW source changed during measurement at {sequence}")
        yield {
            "id": f"aw-{sequence}", "draws": count, "cold_ms": cold, **timings,
            "worker_cold_ms": worker_ms, "worker_setup_ms": setup_ms, "guest_export_ms": guest_ms,
            "phases_ms": {"retained_pipeline": retained_pipeline,
                          **{"cold_" + key: values for key, values in phases.items()},
                          **{"worker_" + key: values for key, values in worker_phases.items()}},
            "input_sha256": identity, "output_sha256": sha256(actual).hexdigest(),
        }
