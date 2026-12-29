"""Drive fresh Automatic renderer processes with generated PS5S and verify Metal readback."""

import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def run(root, mode, *, reason=None, expected=None, draws=1, lookup=None, projected=None):
    result = subprocess.run([sys.argv[1], root, mode], capture_output=True, timeout=40)
    log = result.stderr.decode()
    print(mode, log, sep="\n", flush=True)
    if result.returncode == 77:
        sys.exit(77)
    if reason:
        assert result.returncode == 1 and not result.stdout
        assert f"reason={reason}\n" in log
        assert "RT_SHADER_FRAME" not in log
        if mode not in ("cancel", "foreign"):
            assert log.count("RT_SHADER_FAILURE") == 1
            assert re.search(rf"RT_SHADER_FAILURE [01] stage=\w+ reason={reason}\b", log)
        if mode == "invalid":
            assert "reason=unsupported_compiled_fixed_function_state draw=1" in log
        return
    assert result.returncode == 0 and result.stdout == expected
    assert f"RT_SHADER_FRAME 1 draws={draws} " in log and "RT_SHADER_FAILURE" not in log
    assert f"RT_SHADER_LOOKUP 1 {lookup} " in log
    if projected is None:
        assert "RT_EXPORT_WORKER" not in log and "RT_SHADER_EXPORT" not in log
    else:
        assert f"RT_EXPORT_WORKER sequence=1 projected={int(projected)} " in log
        assert f"RT_SHADER_IMPORT 1 projected={int(projected)} " in log
        assert "RT_SHADER_PIPELINE" in log


def markers(root):
    return [p for p in (root / "store").glob("*") if re.fullmatch("[0-9a-f]{64}", p.name)]


def errors(root):
    run(root, "missing", reason="missing_shader_tool_root")
    run(root, "external", reason="ordered_metal_pack_capture_mismatch")
    (root / "library").mkdir()
    (root / "library/index.json").write_text("{")
    run(root, "malformed", reason="invalid_realtime_shader_index")
    assert not markers(root)


def compiler(root):
    red, green = bytes((255, 0, 0, 255)), bytes((0, 255, 0, 255))
    quarter = (red * 160 + bytes(160 * 4)) * 90 + bytes(320 * 90 * 4)
    full = red * (320 * 180)
    run(root, "cold", expected=quarter, projected=False,
        lookup="prepared=0 memory=0 restored=0 missing=1")
    key, = markers(root)
    assert len(list((root / "store/artifacts-v1").glob("*/*.json"))) >= 3
    run(root, "subset", draws=2, expected=full, projected=True,
        lookup="prepared=0 memory=0 restored=1 missing=1")
    log = (root / "subset/projected/1/shader-export.log").read_text()
    assert "Metal artifact cache hits=3 misses=0" in log
    assert len(markers(root)) == 2
    for mode, expected in (("warm", full), ("offline", full), ("mutable", green * (320 * 180))):
        run(root, mode, draws=2, expected=expected, lookup="prepared=0 memory=0 restored=2 missing=0")

    # Compare the same first draw against an explicit v2 library without a worker.
    control = root / "control"
    (control / "library").mkdir(parents=True)
    source = dict(frame_directory=key.read_text().splitlines()[1], keys=[key.name])
    (control / "library/index.json").write_text(json.dumps(dict(version=2, sources=[source])))
    run(control, "prepared", expected=quarter, lookup="prepared=1 memory=0 restored=0 missing=0")

    run(control, "required", reason="missing_shader_tool_root")
    (control / "library/index.json").write_text("{")
    run(control, "corrupt", reason="invalid_realtime_shader_index")
    assert not markers(control) and not (control / "corrupt/1").exists()
    fresh = root / "independent"
    fresh.mkdir()
    run(fresh, "foreign", reason="cancelled")
    run(fresh, "cancel", reason="cancelled")
    assert not markers(fresh) and not list((fresh / "store/artifacts-v1").glob("*/*.json"))
    # A valid imported pair can still fail at replay. No cache marker may survive.
    run(fresh, "invalid", reason="unsupported_compiled_fixed_function_state")
    assert not markers(fresh) and not list((fresh / "store/artifacts-v1").glob("*/*.json"))
    run(fresh, "writeback", reason="scoped_write_failed")
    assert not markers(fresh) and not list((fresh / "store/artifacts-v1").glob("*/*.json"))
    run(fresh, "all", draws=2, expected=full, projected=False,
        lookup="prepared=0 memory=0 restored=0 missing=2")
    assert len(markers(fresh)) == 2


if __name__ == "__main__":
    if not __debug__:
        raise RuntimeError("verification requires Python assertions")
    with tempfile.TemporaryDirectory() as directory:
        {"errors": errors, "compiler": compiler}[sys.argv[2]](Path(directory).resolve())
