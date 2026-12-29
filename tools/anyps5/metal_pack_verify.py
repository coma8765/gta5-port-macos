"""Independent validation of on-disk Metal packs before publication."""

from concurrent.futures import ThreadPoolExecutor
import json
import subprocess

from frame_manifest import require, sha
from metal_pack import json_bytes


def check_symbols(libraries, output):
    entries = {str(path): set() for path in libraries}
    for line in output.splitlines():
        path, _, symbol = line.rpartition(":")
        if path in entries and symbol.strip():
            entries[path].add(symbol.split()[-1])
    for path, names in entries.items():
        if not {"vertex_main", "fragment_main"} <= names:
            raise ValueError(f"missing Metal entry point in {path}")


def verify_pack(directory, capture_path, frame_path, metal_nm, validator, jobs=4, *, expected_toolchain=None):
    if not __debug__:
        raise RuntimeError("metal_pack_verification_requires_assertions")
    capture_sha = sha(capture_path.read_bytes())
    frame_bytes = frame_path.read_bytes()
    frame = json.loads(frame_bytes)
    pack = json.loads((directory / "pack.json").read_bytes())
    frame_sha = sha(frame_bytes)
    require(pack["version"] == frame["version"] == 1 and all(
        frame[k] == pack[k] for k in ("origin", "queue", "sequence", "submit_pc", "draw_count")),
        "pack_identity_mismatch")
    if expected_toolchain is not None:
        require(pack["toolchain"] == expected_toolchain, "pack_toolchain_mismatch")
        require(pack["translated_pairs"] == frame["draw_count"] > 0 and
                all(row["status"] == "translated" for row in pack["draws"]), "incomplete_metal_pack")
    assert frame["capture_sha256"] == pack["capture_sha256"] == capture_sha
    assert pack["source_frame_sha256"] == frame_sha
    assert pack["toolchain_sha256"] == sha(json_bytes(pack["toolchain"]))
    assert pack["bound"] is pack["rendered"] is pack["presented"] is False
    assert pack["draw_count"] == len(pack["draws"]) == len(frame["draws"])
    tested = set()
    stages = set()
    linked_count = 0
    for row, source in zip(pack["draws"], frame["draws"]):
        for name in ("ordinal", "packet_word_offset", "vertex_count", "first_vertex"):
            assert row[name] == source[name]
        assert row["source_status"] == source["status"]
        assert row["input_diagnostics"] == source["missing_or_unsupported_inputs"]
        if "barycentric_lowering" in row:
            rule = row["barycentric_lowering"]
            assert rule["vertex_start"] == source["first_vertex"]
            assert rule["vertex_count"] == source["vertex_count"]
            assert rule["kind"] == "perspective_triangle_list_basis"
            assert rule["interpolation"] == "center_perspective"
            if pack["toolchain"]["barycentric_lowering"] == "perspective_triangle_list_phase_v1":
                assert rule["basis_offset"] == source["first_vertex"] % 3
        stages.update(row.get("unlowered_stage_keys", []))
        for stage in ("vertex", "fragment"):
            result = row[stage]
            if "translation_key" in result:
                stages.add(result["translation_key"])
            if result["status"] != "translated":
                require(row["status"] == "unavailable", "missing_translated_stage")
                continue
            require(result["entry_point"] == result["binding_remap"]["entry_point"] == stage + "_main",
                    "wrong_metal_entry_point")
            producer = source[stage]
            reflection = frame_path.parent / producer["reflection"]
            assert result["reflection_path"] == producer["reflection"]
            assert result["reflection_sha256"] == sha(reflection.read_bytes())
            assert result["module_sha256"] == producer["module_sha256"]
            assert result["request_sha256"] == producer["request_sha256"]
            assert result["guest_entry"] == producer["guest_entry"]
            for role in ("msl", "air", "abi"):
                assert result[f"{role}_sha256"] == sha((directory / result[f"{role}_path"]).read_bytes())
            assert result["binding_remap"] == json.loads((directory / result["abi_path"]).read_bytes())
            if "barycentric_lowering" in row:
                spv = (directory / result["translated_spirv_path"]).read_bytes()
                assert sha(spv) == result["translated_spirv_sha256"] != producer["module_sha256"]

        if "pair_id" not in source:
            assert row["status"] == "unavailable" and "metal_translation_manifest" not in row
            continue
        assert row["pair_id"] == source["pair_id"]
        assert row["metal_translation_manifest"] == source["metal_translation_manifest"]
        sidecar_bytes = (directory / row["metal_translation_manifest"]).read_bytes()
        assert sha(sidecar_bytes) == row["metal_translation_manifest_sha256"]
        sidecar = json.loads(sidecar_bytes)
        require(sidecar["version"] == 1, "invalid_metal_sidecar_version")
        assert sidecar["source_frame_sha256"] == frame_sha and sidecar["capture_sha256"] == capture_sha
        assert sidecar["pair_id"] == row["pair_id"] and sidecar["toolchain_sha256"] == pack["toolchain_sha256"]
        assert sidecar["status"] == row["status"]
        assert sidecar.get("barycentric_lowering") == row.get("barycentric_lowering")
        if row["status"] == "unavailable":
            assert "reason" in sidecar and "artifact_path" not in sidecar
            continue

        linked_count += 1
        library = directory / sidecar["artifact_path"]
        digest = sha(library.read_bytes())
        assert digest == sidecar["artifact_sha256"]
        for stage in ("vertex", "fragment"):
            abi = sidecar[stage]
            assert abi["artifact_path"] == sidecar["artifact_path"] and abi["artifact_sha256"] == digest
            for role in ("entry_point", "binding_remap", "request_sha256", "module_sha256", "translation_key"):
                assert abi[role] == row[stage][role]
            for role in ("translated_spirv_path", "translated_spirv_sha256"):
                assert abi.get(role) == row[stage].get(role)
        tested.add(library)

    def inspect_batch(batch):
        result = subprocess.run([metal_nm, "-A", *batch], check=True, capture_output=True, text=True)
        check_symbols(batch, result.stdout)

    # metal-nm can label symbols by file. air-validate accepts only one file,
    # but is independent of the symbol pass. Share the worker budget for both.
    libraries = sorted(tested)
    with ThreadPoolExecutor(max_workers=jobs) as workers:
        checks = [workers.submit(inspect_batch, libraries[i:i + 32]) for i in range(0, len(libraries), 32)]
        checks.extend(workers.submit(subprocess.run, [validator, path], check=True) for path in libraries)
        for check in checks:
            check.result()
    assert len(stages) == pack["unique_stage_attempts"]
    assert len(tested) == pack["unique_linked_libraries"]
    assert linked_count == pack["translated_pairs"]
    print(f"verified {pack['draw_count']} rows, {linked_count} linked pairs and {len(tested)} Metal libraries")
