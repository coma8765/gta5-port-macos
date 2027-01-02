"""Produce a private, capture-bound offline Metal translation pack."""

import argparse
from concurrent.futures import FIRST_COMPLETED, ThreadPoolExecutor, wait
from itertools import islice
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
from typing import NamedTuple, Optional

from stage_compiler import (CROSS_REVISION, METAL_KIND, METAL_STANDARD, STAGES, check_reflection,
                            check_varyings, constant_storage_address_space, push_dwords, run,
                            stage_abi, translate_stage)
from barycentric import fragment_module, plan, vertex_module
from frame_manifest import PRODUCER_REVISION, is_digest, require, sha, stage_context, validate_module, verify_ordered

def json_bytes(value):
    return (json.dumps(value, sort_keys=True, indent=2) + "\n").encode()


def save_json(path, value):
    path.write_bytes(json_bytes(value))


def snapshot_inputs(manifest, frame_bytes, source, snapshot):
    (snapshot / "frame.json").write_bytes(frame_bytes)
    paths = set()
    for row in manifest["draws"]:
        for stage in STAGES:
            result = row.get(stage, {})
            if "module" not in result:
                continue
            digest = result["module_sha256"]
            offset = row["packet_word_offset"]
            require(is_digest(digest) and type(offset) is int and offset >= 0, "invalid_input_artifact_identity")
            module, reflection = digest + ".spv", f"{offset}-{stage}.json"
            require(result["module"] == module and result["reflection"] == reflection,
                    "invalid_input_artifact_path")
            paths.update((module, reflection))
    for name in paths:
        artifact = source / name
        require(not artifact.is_symlink() and artifact.is_file(), "input_artifact_not_regular")
        (snapshot / name).write_bytes(artifact.read_bytes())


def inline_precise_arithmetic(msl):
    # For legacy sidecars generated from existing MSL without translate_stage. Preserve
    # NoContraction on the arithmetic even when the helper is inlined.
    helper = re.compile(
        r"^\[\[clang::optnone\]\]( [^\n]*\bspvF"
        r"(?:Add|Sub|Mul|MulVectorMatrix|MulMatrixVector|MulMatrixMatrix)"
        r"\([^\n]+\)\n\{\n)", re.MULTILINE)
    return helper.sub(
        r"static inline __attribute__((always_inline))\1#pragma clang fp contract(off)\n", msl)


def readonly_fragment_modules(manifest, snapshot):
    """Require every use of a fragment module to have read-only storage."""
    candidates, excluded = set(), set()
    for draw in manifest["draws"]:
        fragment = draw.get("fragment", {})
        if "module_sha256" not in fragment:
            continue
        if not fragment.get("reflection"):
            excluded.add(fragment["module_sha256"])
            continue
        reflection = json.loads((snapshot / fragment["reflection"]).read_bytes())
        storage = [b for b in reflection["bindings"] if b["kind"] == METAL_KIND["storage_buffer"][1]]
        readonly = storage and all(
            binding["count"] > 0 and all(
                binding.get(field) == [False] * binding["count"]
                for field in ("buffer_written", "buffer_atomic"))
            for binding in storage)
        (candidates if readonly else excluded).add(fragment["module_sha256"])
    return candidates - excluded


def prepare_stages(draws, translate, jobs, prepare_pair):
    # One writer per immutable module, in order of first use. A completed
    # translation wakes every draw that needs its own reflection checks.
    unique = {}
    remaining = [0] * len(draws)
    for index, draw in enumerate(draws):
        for stage in STAGES:
            source = draw.get(stage, {})
            if "module" in source:
                key = stage, source["module_sha256"]
                unique.setdefault(key, (source, []))[1].append(index)
                remaining[index] += 1

    ready = [i for i, count in enumerate(remaining) if not count]
    pending = iter(unique.items())
    active = {}
    results = [None] * len(draws)
    with ThreadPoolExecutor(max_workers=jobs) as workers:
        while True:
            # Submit links to this same pool before filling the free slots
            # with later stages. Only this thread can claim a pair or recipe.
            for index in sorted(ready):
                results[index] = prepare_pair(index, workers)
            ready.clear()
            for (stage, _), (source, users) in islice(pending, jobs - len(active)):
                active[workers.submit(translate, stage, source)] = users
            if not active:
                break
            done, _ = wait(active, return_when=FIRST_COMPLETED)
            for future in done:
                future.result()
                for index in active.pop(future):
                    remaining[index] -= 1
                    if not remaining[index]:
                        ready.append(index)
    return results


class CompilerIdentity(NamedTuple):
    toolchain: dict
    namespace: Optional[str]
    resources: Optional[Path]


def _identify(helper, validator, metal, metallib, assembler, disassembler, inline_precise,
              constant_fragment_buffers, scalar_regions, jobs, cached):
    with ThreadPoolExecutor(max_workers=jobs) as workers:
        validator_version = workers.submit(run, validator, "--version")
        revision = workers.submit(run, helper, "--revision")
        metal_version = workers.submit(run, metal, "--version")
        library_version = workers.submit(run, metallib, "--version")
        if cached:
            resources = workers.submit(run, metal, "-print-resource-dir")
        files = {"translator": helper, "validator": validator, "metal": metal, "metallib": metallib}
        if assembler is not None:
            files.update(spirv_assembler=assembler, spirv_disassembler=disassembler)
        # Overlap reading tool binaries with the version probes.
        digests = workers.map(lambda path: sha(path.read_bytes()), files.values())
        toolchain = {f"{name}_sha256": value for name, value in zip(files, digests)}
        require(revision.result() == CROSS_REVISION, "unexpected_spirv_cross_revision")

    toolchain.update(validator_version=validator_version.result(), spirv_cross_revision=CROSS_REVISION,
                     metal_version=metal_version.result(),
                     metallib_version=library_version.result(), standard=METAL_STANDARD,
                     resource_mode="discrete")
    if assembler is not None:
        toolchain["barycentric_lowering"] = "perspective_triangle_list_phase_v1"
    if inline_precise:
        toolchain["precise_arithmetic"] = "inline_no_contraction_v2"
    if constant_fragment_buffers:
        toolchain["fragment_storage"] = "constant_readonly_v1"
    if scalar_regions and inline_precise:
        toolchain["scalar_regions"] = "guarded_binary32_v2"
    if not cached:
        return CompilerIdentity(toolchain, None, None)
    from metal_artifact_cache import ArtifactCache
    source = Path(__file__).resolve()
    resources = Path(resources.result())
    namespace = ArtifactCache.namespace(toolchain, resources,
        [source, source.with_name("stage_compiler.py"), source.with_name("barycentric.py"),
         source.with_name("frame_manifest.py"),
         source.with_name("metal_artifact_cache.py"), source.with_name("metal_regions.py"),
         source.with_name("metal_ranges.py")])
    return CompilerIdentity(toolchain, namespace, resources)


class MetalCompiler:
    """One worker with fixed, immutable compiler installation and environment."""

    def __init__(self, helper, spirv_bin, metal_bin, jobs=8):
        require(1 <= jobs <= 8, "invalid_metal_jobs")
        self.jobs = jobs
        self.bin = metal_bin
        self.tools = (helper, spirv_bin / "spirv-val", metal_bin / "metal", metal_bin / "metallib",
                      spirv_bin / "spirv-as", spirv_bin / "spirv-dis")
        self.identity = _identify(*self.tools, True, True, True, jobs, True)
        self.installation = self._installation()
        self.headers = None

    def _installation(self):
        # A replacement or in-place edit invalidates the whole compiler, including
        # its PCH. Only _identify's content hashes determine cache compatibility.
        resources = self.identity.resources
        paths = (*self.tools, resources, *sorted(resources.rglob("*")))
        return [(s.st_dev, s.st_ino, s.st_size, s.st_mtime_ns, s.st_ctime_ns)
                for s in map(Path.stat, paths)]

    def current(self):
        try:
            return self.installation == self._installation()
        except FileNotFoundError:
            return False

    def prepare_headers(self, directory):
        """Build only the standard library in a new, private worker directory."""
        directory.mkdir(mode=0o700)
        source = directory / "headers.metal"
        source.write_text("#include <metal_stdlib>\n#include <simd/simd.h>\n")
        run(self.bin / "metal", f"-std={METAL_STANDARD}", "-fno-modules",
            "-x", "metal-header", source, "-o", directory / "standard.pch")
        self.headers = (directory / "standard.pch").resolve()

    def build_verified(self, capture, frame, output, cache):
        from metal_pack_verify import verify_pack
        pending = []
        status, artifacts = _pack(capture, frame, output, *self.tools, artifact_cache_dir=cache,
                                  jobs=self.jobs, identity=self.identity, headers=self.headers,
                                  single_use=self.headers is None, pending_cache=pending)
        require(status == 0, "incomplete_metal_pack")
        verify_pack(output, capture, frame, self.bin / "metal-nm", self.bin / "air-validate", self.jobs,
                    expected_toolchain=self.identity.toolchain)
        require(self.current(), "compiler_installation_changed")
        for inputs, outputs in pending:
            artifacts.store(inputs, outputs)
        return artifacts.hits, artifacts.misses


def pack(capture, frame, output, helper, validator, metal, metallib, assembler=None, disassembler=None,
         inline_precise=True, constant_fragment_buffers=True, artifact_cache_dir=None,
         scalar_regions=True, jobs=4):
    return _pack(capture, frame, output, helper, validator, metal, metallib, assembler, disassembler,
                 inline_precise, constant_fragment_buffers, artifact_cache_dir, scalar_regions, jobs)[0]


def _pack(capture, frame, output, helper, validator, metal, metallib, assembler=None, disassembler=None,
         inline_precise=True, constant_fragment_buffers=True, artifact_cache_dir=None,
         scalar_regions=True, jobs=4, identity=None, headers=None, single_use=False, pending_cache=None):
    require(1 <= jobs <= 8, "invalid_metal_jobs")
    capture_data = capture.read_bytes()
    frame_bytes = frame.read_bytes()
    frame_data = json.loads(frame_bytes)
    require(frame_data["capture_sha256"] == sha(capture_data), "capture_digest_mismatch")
    require(frame_data["compiler_revision"] == PRODUCER_REVISION and frame_data["spirv_target"] == "vulkan1.1",
            "unsupported_shader_producer")
    toolchain, namespace, _ = identity or _identify(
        helper, validator, metal, metallib, assembler, disassembler, inline_precise,
        constant_fragment_buffers, scalar_regions, jobs, artifact_cache_dir is not None)
    toolchain_sha = sha(json_bytes(toolchain))
    artifact_cache = None
    if artifact_cache_dir is not None:
        from metal_artifact_cache import ArtifactCache
        if headers or single_use:
            mode = "standard-pch-v1" if headers else "no-modules-v1"
            namespace = sha(json_bytes([namespace, mode]))
        artifact_cache = ArtifactCache.from_namespace(artifact_cache_dir, namespace)

    def store(inputs, outputs):
        # A verified worker admits new stages and libraries only after the
        # per-draw ABI, library symbols and AIR have all passed validation.
        if pending_cache is None:
            artifact_cache.store(inputs, outputs)
        else:
            pending_cache.append((inputs, outputs))

    with tempfile.TemporaryDirectory(prefix="metal-pack-input-", dir=output.parent) as scratch:
        snapshot = Path(scratch)
        snapshot_inputs(frame_data, frame_bytes, frame.parent, snapshot)
        validated = {}
        manifest, commands = verify_ordered(capture_data, snapshot, validator, jobs,
                                            live=identity is not None, validated=validated)
        constant_modules = readonly_fragment_modules(manifest, snapshot) if constant_fragment_buffers else set()
        output.mkdir()
        (output / "metal").mkdir()
        (output / "artifacts").mkdir()
        (output / "diagnostics").mkdir()
        cache = artifact_cache.compiler_modules() if artifact_cache else snapshot / "module-cache"
        stage_cache, pair_cache, lowered = {}, {}, {}

        def translate(stage, result, replacement=None):
            digest = result["module_sha256"]
            effective = replacement[1] if replacement else digest
            constant_storage = stage == "fragment" and digest in constant_modules
            # The same module may have different access proofs across captures.
            mode = "constant" if constant_storage else ""
            key = sha((toolchain_sha + stage + digest + effective + mode).encode("ascii"))
            if key in stage_cache:
                return stage_cache[key]
            stem = f"artifacts/{key}"
            msl, air, abi = [output / (stem + "." + ext) for ext in ("metal", "air", "json")]
            state = {"module_sha256": digest, "translation_key": key}
            try:
                if replacement:
                    state.update(translated_spirv_path=replacement[0], translated_spirv_sha256=effective)
                inputs = ["stage", stage, digest, effective, constant_storage]
                outputs = {"msl": msl, "air": air, "abi": abi}
                restored = artifact_cache and artifact_cache.restore(inputs, outputs)
                options = ["--inline-precise"] if inline_precise else []
                if inline_precise and scalar_regions and stage == "fragment":
                    options.append("--scalar-regions")
                remap = translate_stage(validated[effective], helper, msl, abi, options,
                                        constant_storage=constant_storage, restored=restored)
                save_json(abi, remap)
                if not restored:
                    def compile_air(modules, flags=()):
                        return run(metal, f"-std={METAL_STANDARD}", f"-fmodules-cache-path={modules}",
                                   *flags, "-c", msl, "-o", air)

                    try:
                        flags = ["-fno-modules"] if single_use else []
                        if headers:
                            flags = ["-fno-modules", "-include-pch", headers]
                        result_log = compile_air(cache, flags)
                    except ValueError:
                        if not (artifact_cache or flags):
                            raise
                        # Corrupt or outdated compiler-owned headers must not
                        # strand a valid shader. Leave concurrent users alone.
                        result_log = compile_air(snapshot / "module-cache")
                    if result_log:
                        (output / f"diagnostics/{key}.log").write_text(result_log + "\n")
                require(air.stat().st_size > 0, "empty_metal_air")
                if artifact_cache and not restored:
                    store(inputs, outputs)
                state.update(status="translated", entry_point=remap["entry_point"], binding_remap=remap,
                             msl_path=stem + ".metal", msl_sha256=sha(msl.read_bytes()),
                             air_path=stem + ".air", air_sha256=sha(air.read_bytes()),
                             abi_path=stem + ".json", abi_sha256=sha(abi.read_bytes()))
            except (KeyError, OSError, ValueError) as error:
                state.update(status="unavailable", reason=str(error))
            stage_cache[key] = state
            return state

        def lower(stage, result, lowering, offset):
            # Keep exact ranges in both manifests, outside the shader recipe.
            shape = {k: v for k, v in lowering.items() if k not in ("vertex_start", "vertex_count")}
            if stage == "fragment":
                del shape["basis_offset"]
            recipe = sha(json_bytes([stage, result["module_sha256"], shape]))
            if recipe not in lowered:
                text_in, text_out = (snapshot / f"{recipe}-{ext}.spvasm" for ext in ("in", "out"))
                binary = snapshot / f"{recipe}.spv"
                inputs, outputs = ["lower", recipe], {"spirv": binary}
                restored = artifact_cache and artifact_cache.restore(inputs, outputs)
                if not restored:
                    run(disassembler, "--raw-id", snapshot / result["module"], "-o", text_in)
                    patch = vertex_module if stage == "vertex" else fragment_module
                    text_out.write_text(patch(text_in.read_text(), lowering))
                    run(assembler, "--target-env", "vulkan1.1", "--preserve-numeric-ids", text_out, "-o", binary)
                module = validate_module(binary, stage, validator, offset)
                validated[module.digest] = module
                data = binary.read_bytes()
                digest = sha(data)
                path = f"artifacts/{digest}.spv"
                (output / path).write_bytes(data)
                if artifact_cache and not restored:
                    # The scratch binary goes away before pack verification.
                    store(inputs, {"spirv": output / path})
                lowered[recipe] = path, digest
            return lowered[recipe]

        def link(key):
            vertex, fragment = (stage_cache[k] for k in key)
            path = f"artifacts/{sha(''.join(key).encode('ascii'))}.metallib"
            artifact = output / path
            inputs = ["link", *key, vertex["air_sha256"], fragment["air_sha256"]]
            outputs = {"metallib": artifact}
            restored = artifact_cache and artifact_cache.restore(inputs, outputs)
            if not restored:
                run(metallib, output / vertex["air_path"], output / fragment["air_path"], "-o", artifact)
            library = artifact.read_bytes()
            require(library.startswith(b"MTLB"), "invalid_metal_library_header")
            if artifact_cache and not restored:
                store(inputs, outputs)
            return path, sha(library)

        def prepare_pair(index, workers):
            draw, command = manifest["draws"][index], commands[index]
            row = {k: draw[k] for k in ("ordinal", "packet_word_offset", "vertex_count", "first_vertex")}
            row["source_status"] = draw["status"]
            row["input_diagnostics"] = draw["missing_or_unsupported_inputs"]
            row.update(status="unavailable")
            reflections = {}
            def make_stage(stage, lowering=None):
                source = draw.get(stage, {})
                if "module" not in source:
                    return {"status": "unavailable", "reason": source.get("error", "source_stage_unavailable")}
                with stage_context(stage, row["packet_word_offset"]):
                    replacement = lower(stage, source, lowering, row["packet_word_offset"]) if lowering else None
                stage_result = translate(stage, source, replacement).copy()
                reflection = (snapshot / source["reflection"]).read_bytes()
                stage_result.update(request_sha256=source["request_sha256"],
                                    module_sha256=source["module_sha256"], guest_entry=source["guest_entry"],
                                    reflection_path=source["reflection"], reflection_sha256=sha(reflection))
                reflections[stage] = json.loads(reflection)
                if stage_result["status"] == "translated":
                    try:
                        check_reflection(stage, stage_result["binding_remap"], reflections[stage], lowering)
                    except ValueError as error:
                        stage_result.update(status="unavailable", reason=str(error))
                return stage_result

            for stage in STAGES:
                row[stage] = make_stage(stage)
                if identity is not None and row[stage]["status"] != "translated":
                    row["reason"] = f"{stage}: {row[stage]['reason']}"
                    return row, None, None
            if "pair_id" in draw:
                row["pair_id"] = draw["pair_id"]
                row["metal_translation_manifest"] = draw["metal_translation_manifest"]
                sidecar = {"version": 1, "capture_sha256": manifest["capture_sha256"],
                           "source_frame_sha256": sha(frame_bytes), "pair_id": draw["pair_id"],
                           "toolchain_sha256": toolchain_sha, "status": "unavailable"}
                try:
                    require(all(row[s]["status"] == "translated" for s in STAGES), "stage_translation_or_abi_unavailable")
                    lowering = None
                    if assembler is not None:
                        lowering = plan(row["vertex"]["binding_remap"], row["fragment"]["binding_remap"],
                                        reflections["fragment"]["fragment_parameters"], command[-1],
                                        row["first_vertex"], row["vertex_count"])
                    if lowering is not None:
                        row["unlowered_stage_keys"] = [row[stage]["translation_key"] for stage in STAGES]
                        row["barycentric_lowering"] = sidecar["barycentric_lowering"] = lowering
                        # Lowered recipes include the stage. Join both writers before
                        # advancing to another draw that may reuse either recipe.
                        results = [workers.submit(make_stage, stage, lowering) for stage in STAGES]
                        wait(results)
                        for stage, result in zip(STAGES, results):
                            row[stage] = result.result()
                            if row[stage]["status"] != "translated":
                                raise ValueError(f"{stage}: {row[stage]['reason']}")
                    with stage_context("fragment", row["packet_word_offset"]):
                        check_varyings(row["vertex"]["binding_remap"], row["fragment"]["binding_remap"],
                                       reflections["fragment"]["fragment_parameters"], lowering)
                    key = tuple(row[stage]["translation_key"] for stage in STAGES)
                    if key not in pair_cache:
                        pair_cache[key] = workers.submit(link, key)
                except (ValueError, OSError) as error:
                    sidecar["reason"] = row["reason"] = str(error)
                    key = None
                return row, sidecar, key
            row["reason"] = "source_pair_unavailable"
            return row, None, None

        # Report the first failing draw and publish sidecars in capture
        # order even when an independent pair finished sooner.
        rows = []
        for row, sidecar, key in prepare_stages(manifest["draws"], translate, jobs, prepare_pair):
            rows.append(row)
            if key is not None:
                try:
                    artifact, digest = pair_cache[key].result()
                    sidecar.update(status="translated", artifact_path=artifact, artifact_sha256=digest)
                    for stage in STAGES:
                        sidecar[stage] = {k: row[stage][k] for k in (
                            "request_sha256", "module_sha256", "entry_point", "binding_remap", "translation_key")}
                        if "barycentric_lowering" in row:
                            for field in ("translated_spirv_path", "translated_spirv_sha256"):
                                sidecar[stage][field] = row[stage][field]
                        sidecar[stage].update(artifact_path=artifact, artifact_sha256=digest)
                    row["status"] = "translated"
                except (ValueError, OSError) as error:
                    sidecar["reason"] = str(error)
                    row["reason"] = str(error)
            if identity is not None and row["status"] != "translated":
                raise ValueError(f"draw={row['ordinal']} packet_word_offset={row['packet_word_offset']} {row['reason']}")
            if sidecar is None:
                continue
            path = output / row["metal_translation_manifest"]
            if path.exists():
                require(path.read_bytes() == json_bytes(sidecar), "conflicting_pair_sidecar")
            else:
                save_json(path, sidecar)
            row["metal_translation_manifest_sha256"] = sha(path.read_bytes())
        linked = sum(job.exception() is None for job in pair_cache.values())
        translated = sum(row["status"] == "translated" for row in rows)
        save_json(output / "pack.json", {
            "version": 1, "capture_sha256": manifest["capture_sha256"], "source_frame_sha256": sha(frame_bytes),
            "origin": manifest["origin"], "submit_pc": manifest["submit_pc"],
            "queue": manifest["queue"], "sequence": manifest["sequence"],
            "toolchain": toolchain, "toolchain_sha256": toolchain_sha, "draws": rows,
            "draw_count": len(rows), "translated_pairs": translated,
            "unique_stage_attempts": len(stage_cache), "unique_linked_libraries": linked,
            "bound": False, "rendered": False, "presented": False,
        })
        print(f"ordered Metal pack draws={len(rows)} translated_pairs={translated} "
              f"stage_attempts={len(stage_cache)} linked_libraries={linked}")
        if artifact_cache:
            print(f"Metal artifact cache hits={artifact_cache.hits} misses={artifact_cache.misses}")
        return (0 if rows and translated == len(rows) else 3), artifact_cache


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("capture", "frame", "output", "helper", "validator"):
        parser.add_argument(name, type=Path)
    parser.add_argument("--jobs", type=int, choices=range(1, 9), default=4,
                        help="Concurrent compiler processes per pack (default 4, 1 for serial)")
    parser.add_argument("--artifact-cache", type=Path, help="Private directory for reusable verified compiler artifacts")
    parser.add_argument("--verify", action="store_true",
                        help="Check the resulting pack, entry points and AIR in this process")
    parser.add_argument("--single-use", action="store_true",
                        help="Avoid building reusable modules for an empty one-shot cache")
    parser.add_argument("--metal", type=Path)
    parser.add_argument("--metallib", type=Path)
    parser.add_argument("--spirv-as", type=Path, help="Enable verified triangle-list barycentric lowering")
    parser.add_argument("--spirv-dis", type=Path, help="Required alongside --spirv-as")
    parser.add_argument("--inline-precise-metal-ops", action=argparse.BooleanOptionalAction, default=True,
                        help="Inline SPIRV-Cross arithmetic helpers while preserving NoContraction")
    parser.add_argument("--scalar-regions", action=argparse.BooleanOptionalAction, default=True,
                        help="Use guarded FP32 range propagation with inlined precise helpers")
    parser.add_argument("--constant-fragment-buffers", action=argparse.BooleanOptionalAction, default=True,
                        help="Use Apple GPU constant address space for proven-read-only fragment storage")
    args = parser.parse_args()
    os.umask(0o077)
    try:
        metal = args.metal or Path(run("xcrun", "--find", "metal"))
        metallib = args.metallib or metal.with_name("metallib")
        require((args.spirv_as is None) == (args.spirv_dis is None), "supply_both_spirv_assembly_tools")
        status, _ = _pack(
            args.capture, args.frame, args.output.resolve(), args.helper.resolve(),
            args.validator.resolve(), metal.resolve(), metallib,
            args.spirv_as.resolve() if args.spirv_as else None,
            args.spirv_dis.resolve() if args.spirv_dis else None,
            inline_precise=args.inline_precise_metal_ops,
            constant_fragment_buffers=args.constant_fragment_buffers,
            scalar_regions=args.scalar_regions,
            artifact_cache_dir=args.artifact_cache, jobs=args.jobs, single_use=args.single_use)
        if args.verify and status == 0:
            from metal_pack_verify import verify_pack
            verify_pack(args.output.resolve(), args.capture, args.frame, metal.with_name("metal-nm"),
                        metal.with_name("air-validate"), args.jobs)
        return status
    except (AssertionError, RuntimeError, ValueError, OSError, KeyError, subprocess.CalledProcessError) as error:
        print(f"metal_pack_error={error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
