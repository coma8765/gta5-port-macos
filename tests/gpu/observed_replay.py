"""Exercise the raw RGBA stdout contract with generated PS5S submissions."""
from pathlib import Path
import subprocess
import sys
import tempfile


def fixture(mode):
    return subprocess.check_output([sys.argv[2], mode], timeout=5)


def replay(data, *options):
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / "capture.ps5s"
        path.write_bytes(data)
        result = subprocess.run([sys.argv[1], "--submission", path, *options],
                                capture_output=True, timeout=20)
        assert path.read_bytes() == data
        return result


def reject(data, *options):
    result = replay(data, *options)
    assert result.returncode == 1 and result.stdout == b"", result.stderr
    line = result.stderr.decode().strip()
    assert "0x" not in line and "address" not in line and "operation" not in line, line
    return dict(field.split("=", 1) for field in line.split())


capture = fixture("replay")
assert reject(capture, "--verify", "--verify")["reason"] == "invalid_arguments"
assert reject(b"PS5S", "--verify") == {
    "reason": "truncated_submission", "stage": "submission", "byte_offset": "4"}
for options in ((), ("--verify",)):
    overflow = reject(fixture("fill_overflow"), *options)
    assert overflow == dict(reason="buffer_overflow", origin="generated", queue="1",
                            sequence="1", prior_draws="0", stage="resource",
                            packet_word_offset="31"), overflow
    trailing = reject(fixture("alpha_overwrite"), *options)
    assert trailing == dict(reason="missing_batch_release", origin="generated", queue="1",
                            sequence="1", prior_draws="3", stage="resource",
                            packet_word_offset="368", range_bytes="393216"), trailing
    assert "draw_index_zero_based" not in trailing
    second = reject(fixture("second_mask"), *options)
    assert second == dict(reason="unsupported_color_mask", origin="generated", queue="17",
                          sequence="93", draw_index_zero_based="1", stage="packet",
                          packet_word_offset="267"), second
    shader = reject(fixture("second_shader"), *options)
    assert shader == dict(reason="missing_mask_end", origin="generated", queue="17",
                          sequence="93", draw_index_zero_based="1", stage="fragment",
                          shader_word_offset="42"), shader
parameters = reject(fixture("bad_parameters"), "--verify")
assert parameters["reason"] == "invalid_modulation_parameters"
assert parameters["draw_index_zero_based"] == "0" and parameters["packet_word_offset"] == "192"
missing = reject(fixture("filter_missing"), "--verify")
assert missing["reason"] == "missing_range" and missing["stage"] == "resource", missing
assert missing["draw_index_zero_based"] == "0" and missing["range_bytes"] == "4"
assert "packet_word_offset" in missing

# Every pixel is red after four fills and three dependent draws, including
# the final draw into a blue target. Neither pass may leak a second image.
expected = bytes((255, 0, 0, 255)) * (320 * 180)
for options, passes, verified in (((), "1", "false"), (("--verify",), "2", "true")):
    result = replay(capture, *options)
    if result.returncode == 77 and passes == "1":
        assert not result.stdout
        sys.exit(77)
    assert result.returncode == 0 and result.stdout == expected, result.stderr
    tag, *fields = result.stderr.decode().split()
    assert tag == "offscreen"
    assert dict(field.split("=", 1) for field in fields) == dict(
        draws="3", images="4", width="320", height="180", bytes=str(len(expected)), presented="false",
        passes=passes, verified=verified, origin="generated", queue="17", sequence="93")

first = replay(capture, "--first-draw", "--verify")
if first.returncode == 77:
    sys.exit(77)
assert first.returncode == 0 and first.stdout, first.stderr
tag, *fields = first.stderr.decode().split()
assert tag == "offscreen"
first_fields = dict(field.split("=", 1) for field in fields)
assert first_fields["draws"] == "1" and first_fields["first_draw_only"] == "true"
assert first_fields["coverage"] == "true" and first_fields["presented"] == "false"
assert first_fields["passes"] == "2" and first_fields["verified"] == "true"

for mode in ("mod_nan", "mod_tiny", "mod_huge", "mod_frequency", "mod_phase", "mod_angle", "mod_uv"):
    error = reject(fixture(mode), "--verify")
    assert error["reason"] == ("invalid_modulation_uv" if mode == "mod_uv"
                               else "invalid_modulation_parameters"), (mode, error)
    assert error["draw_index_zero_based"] == "0" and error["packet_word_offset"] == "192"

edge = replay(fixture("mod_edge"), "--verify")
assert edge.returncode == 0 and edge.stdout == expected, edge.stderr

# The same generated programs and active vertex slices fail preflight at
# their concrete shader instruction or their draw packet, before readback.
for mode, reason, offset in (("color_range", "color_range", 9),
                             ("color_product", "color_range", 22),
                             ("procedural_range", "procedural_range", 4),
                             ("procedural_reciprocal", "procedural_range", 14)):
    error = reject(fixture(mode), "--verify")
    assert error["reason"] == reason and error["stage"] == "fragment", (mode, error)
    assert error["shader_word_offset"] == str(offset) and error["draw_index_zero_based"] == "0"

for mode, index, reason in (
    ("color_uv", 0, "invalid_batch_uv"), ("procedural_uv", 0, "invalid_batch_uv"),
    ("filter_uv", 0, "invalid_batch_uv"), ("alpha_uv", 0, "invalid_batch_uv"),
    ("interpolated_uv", 1, "invalid_batch_uv"), ("color_vertex", 0, "invalid_primitive_vertex"),
    ("masked_nan", 2, "invalid_primitive_vertex"),
):
    error = reject(fixture(mode), "--verify")
    assert error["reason"] == reason and error["stage"] == "packet", (mode, error)
    assert error["draw_index_zero_based"] == str(index)
    assert error["packet_word_offset"] == str((192, 267, 342)[index])

for mode in ("masked_uv", "masked_padding", "procedural", "color"):
    result = replay(fixture(mode), "--verify")
    assert result.returncode == 0 and len(result.stdout) == len(expected), (mode, result.stderr)
    if mode != "color":
        assert result.stdout == expected
