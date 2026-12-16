"""Audit generated shader profiles without opening a GPU device."""
from pathlib import Path
import subprocess
import sys
import tempfile


def audit(mode, requirements=False):
    capture = subprocess.check_output([sys.argv[2], mode], timeout=5)
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / "profile.ps5s"
        path.write_bytes(capture)
        command = [sys.argv[1], "--submission", path]
        if requirements:
            command.append("--requirements")
        output = subprocess.check_output(command, text=True, timeout=5)
    if not requirements:
        assert "0x" not in output
    return [dict(field.split("=", 1) for field in line.split()) for line in output.splitlines()]


def no_scalars(draw):
    assert {"parameters", "phase", "filter_step", "color"}.isdisjoint(draw)


def color_inputs(mode, errors):
    first, second, third, summary = audit(mode)
    assert first["profile"] == "color" and first["image"] == "ok"
    assert {"image1", "image2", "filter_step"}.isdisjoint(first)
    assert summary["status"] == ("incomplete" if errors else "checked")
    no_scalars(second)
    no_scalars(third)
    *ranges, ids, second, third, summary = audit(mode, True)
    assert len(ranges) == 6 and "filter_step" not in ids
    no_scalars(second)
    no_scalars(third)
    for field, address, size in (("parameters", "0x16000", "8"), ("phase", "0x15570", "4"),
                                 ("color", "0x154e0", "16")):
        status = errors.get(field, "ok")
        assert first[field] == status, first
        # --requirements describes byte coverage even when values are invalid.
        r = ranges[int(ids[field])]
        assert r["address"] == address and r["bytes"] == size
        assert r["captured"] == ("false" if status == "missing_range" else "true")


color_inputs("color", {})
color_inputs("color_zero", {"parameters": "invalid_color_scale"})
color_inputs("color_phase", {"phase": "invalid_color_phase"})
color_inputs("color_alpha", {"color": "invalid_color_vector"})
color_inputs("color_short", {"color": "missing_range"})
color_inputs("color_missing", dict.fromkeys(("parameters", "phase", "color"), "missing_range"))
first, _, _, summary = audit("color_corrupt")
assert first["fragment_shader"] == "invalid_color_load" and first["profile"] == "unresolved"
assert "image" not in first and summary["status"] == "incomplete"
no_scalars(first)

first, second, third, summary = audit("procedural")
assert "color" not in first
assert summary["status"] == "checked" and first["profile"] == "procedural"
assert first["parameters"] == first["phase"] == "ok" and "filter_step" not in first
assert second["profile"] == "masked" and second["image_source"] == "prior_target"
no_scalars(second)
for mode in ("procedural_zero", "procedural_bad_y"):
    first, _, _, summary = audit(mode)
    assert first["parameters"] == "invalid_procedural_divisor" and first["phase"] == "ok", first
    assert summary["status"] == "incomplete"
first, _, _, summary = audit("procedural_nonfinite_phase")
assert first["phase"] == "invalid_procedural_phase" and first["parameters"] == "ok", first
assert summary["status"] == "incomplete"

first, second, third, summary = audit("interpolated")
assert summary["status"] == "checked" and first["profile"] == "modulated"
assert second["profile"] == third["profile"] == "interpolated"
no_scalars(second)

for mode, profile in (("filter_x", "horizontal_filter"), ("filter_y", "vertical_filter")):
    first, second, third, summary = audit(mode)
    assert summary["status"] == "checked" and first["profile"] == profile
    assert first["filter_step"] == "ok" and "phase" not in first and "parameters" not in first
    assert "image1" not in first and first["image_version"] == "1"
    *ranges, first, second, third, summary = audit(mode, True)
    assert summary["ranges"] == "4" and "parameters" not in first and "phase" not in first
    step = ranges[int(first["filter_step"])]
    assert step["bytes"] == "4" and step["address"] == "0x15584" and step["captured"] == "true"
    no_scalars(second)
assert audit("filter_missing")[0]["filter_step"] == "missing_range"
assert audit("filter_nan")[0]["filter_step"] == "invalid_filter_spacing"
*ranges, first, second, third, summary = audit("filter_missing", True)
assert ranges[int(first["filter_step"])]["captured"] == "false"

first, second, third, summary = audit("alpha_history")
assert summary["status"] == "checked" and summary["executed"] == "false"
assert first["profile"] == third["profile"] == "alpha_composite"
for slot in ("image", "image1", "image2"):
    assert first[slot] == first[slot+"_clear"] == "ok"
    assert first[slot+"_source"] == "clear" and first[slot+"_version"] == "1"
assert third["image_version"] == "1" and third["image_source"] == "clear"
assert third["image1_source"] == third["image2_source"] == "prior_target"
assert third["image1_version"] == second["target_store_version"] == "2"
assert third["image2_version"] == first["target_store_version"] == "2"
no_scalars(first)
no_scalars(third)
assert "image1" not in second and "image2" not in second
assert audit("alpha_overwrite")[-1]["fills"] == "missing_batch_release"

first, _, _, summary = audit("alpha_unbound")
assert summary["status"] == "checked" and first["image1"] == "unbound_zero"
assert "image1_version" not in first and first["image2_version"] == "1"
first, _, _, summary = audit("alpha_feedback")
assert first["image2_source"] == "surface_feedback" and "target_store_version" not in first
first, _, _, summary = audit("alpha_bad_image")
assert summary["status"] == "incomplete" and first["image1"] == "unsupported_tiled_image"
assert first["image"] == first["image2"] == "ok" and "image_version" not in first
first, _, _, summary = audit("alpha_bad_sampler")
assert first["image"] == first["image1"] == first["image2"] == "unsupported_sampler"
assert "target_store_version" not in first
assert audit("partial_mask")[2]["color_mask"] == "ok"
assert audit("invalid_mask")[2]["color_mask"] == "unsupported_color_mask"

for mode, field in (("filter_corrupt", "fragment_shader"), ("invalid_vertex", "vertex_shader")):
    first, _, _, summary = audit(mode)
    assert summary["status"] == "incomplete" and first[field] != "ok"
    no_scalars(first)
    assert {"image", "viewport", "vertices", "dimensions", "selectors", "target_store_version"}.isdisjoint(first)

for mode in ("bad_parameters", "mod_nan", "mod_tiny", "mod_huge", "mod_frequency", "mod_phase"):
    first, _, _, summary = audit(mode)
    assert summary["status"] == "incomplete", (mode, first)
    bad, good = ("phase", "parameters") if mode == "mod_phase" else ("parameters", "phase")
    assert first[bad] == "invalid_modulation_parameters" and first[good] == "ok", (mode, first)

for mode, field, missing, other in (
    ("mod_no_vertices", "parameters", "vertices", "phase"),
    ("mod_no_dimensions", "phase", "dimensions", "parameters"),
):
    first, _, _, summary = audit(mode)
    assert first[field] == "invalid_modulation_parameters" and summary["status"] == "incomplete", first
    assert first[missing] == first[other] == "missing_range", first
    assert "modulation" not in first

for mode, result in (("mod_edge", "ok"), ("mod_angle", "invalid_modulation_parameters"),
                     ("mod_uv", "invalid_modulation_uv")):
    first, _, _, summary = audit(mode)
    assert first["phase"] == first["parameters"] == "ok" and first["modulation"] == result, first
    assert summary["status"] == ("checked" if result == "ok" else "incomplete")

# Scalar loads can all be valid while arithmetic on the active inputs
# exceeds the supported binary32 range.
for mode, reason in (("color_range", "color_range"), ("color_product", "color_range"),
                     ("procedural_range", "procedural_range"),
                     ("procedural_reciprocal", "procedural_range")):
    first, _, _, summary = audit(mode)
    assert summary["status"] == "incomplete", (mode, first)
    assert first["parameters"] == first["phase"] == first["vertex_bounds"] == "ok"
    assert first["graph"] == reason, (mode, first)
    if mode.startswith("color"):
        assert first["color"] == "ok"

for mode, index, reason in (
    ("color_uv", 0, "invalid_batch_uv"), ("procedural_uv", 0, "invalid_batch_uv"),
    ("filter_uv", 0, "invalid_batch_uv"), ("alpha_uv", 0, "invalid_batch_uv"),
    ("interpolated_uv", 1, "invalid_batch_uv"), ("color_vertex", 0, "invalid_primitive_vertex"),
    ("masked_nan", 2, "invalid_primitive_vertex"),
):
    *draws, summary = audit(mode)
    assert summary["status"] == "incomplete", (mode, draws)
    assert draws[index]["vertex_bounds"] == reason and "graph" not in draws[index]
    assert all(draw.get("vertex_bounds", draw.get("modulation")) == "ok" for draw in draws[:index])

for mode in ("masked_uv", "masked_padding", "color", "procedural"):
    first, second, third, summary = audit(mode)
    assert summary["status"] == "checked" and summary["executed"] == "false"
    assert second["vertex_bounds"] == third["vertex_bounds"] == "ok"
    if mode in ("color", "procedural"):
        assert first["vertex_bounds"] == first["graph"] == "ok"
    assert "graph" not in second and "graph" not in third

for mode, field in (("color_no_viewport", "viewport"), ("procedural_no_vertices", "vertices"),
                    ("color_partial", "color"), ("color_short", "color")):
    first, _, _, summary = audit(mode)
    assert summary["status"] == "incomplete" and first[field] == "missing_range"
    assert "graph" not in first and first["parameters"] == "ok"
    if mode == "color_partial":
        assert first["phase"] == "invalid_color_phase" and first["vertex_bounds"] == "ok"


for mode in ("restored", "restored_short", "restored_missing"):
    *draws, summary = audit(mode)
    assert len(draws) == 16 and summary["dispatches"] == "4"
    assert summary["status"] == ("checked" if mode == "restored" else "incomplete")
    assert draws[14]["vertices"] == ("ok" if mode == "restored" else "missing_range")
    assert draws[15]["vertices"] == draws[15]["vertex_bounds"] == "ok"
    for draw in draws[14:]:
        assert draw["ordering"] == draw["selectors"] == draw["raster"] == "ok"
        assert draw["target_source"] == "prior_target"
