"""Check Automatic session restarts with actual compiler output and Metal pixels."""

import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile


def alternate_compiler(root):
    # The pack identity hashes the translator executable. Keep its behavior
    # identical while changing its identity, without modifying installed tools.
    tools = Path(os.environ.get("PS5_WINDOW_SHADER_EXPORTER", sys.argv[2]))
    alternate = root / "alternate"
    translator = alternate / "metal-build/translate_stage"
    translator.parent.mkdir(parents=True)
    for directory in ("compiler-x86-build", "spirv-tools-build", "apple-toolchain"):
        (alternate / directory).symlink_to(tools / directory)
    original = shlex.quote(str(tools / "metal-build/translate_stage"))
    translator.write_text(f'#!/bin/sh\nexec {original} "$@"\n')
    translator.chmod(0o700)


def sessions(root):
    alternate_compiler(root)
    result = subprocess.run([sys.argv[1], root], capture_output=True, timeout=135)
    log = result.stderr.decode()
    print(log, flush=True)
    if result.returncode == 77:
        sys.exit(77)
    assert result.returncode == 0

    red, green = bytes((255, 0, 0, 255)), bytes((0, 255, 0, 255))
    full = red * (320 * 180)

    def quarter(color):
        return (color * 160 + bytes(160 * 4)) * 90 + bytes(320 * 90 * 4)

    a, b = quarter(red), quarter(green)
    expected = {
        "cold-a": a, "cold-b": b, "cold-return": a,
        "held-a": None, "stale-b": None, "retry-b": b, "retry-a": a,
        "warm-a": a, "warm-b": b, "warm-return": full, "descriptor": full,
        "changed-cold": a, "changed-warm": full,
    }
    sections = log.split("SESSION ")[1:]
    assert [part.splitlines()[0] for part in sections] == list(expected)
    output = result.stdout
    for part in sections:
        name, trace = part.split("\n", 1)
        pixels = expected[name]
        warm = name.startswith("warm-") or name == "changed-warm"
        queued, failed = int(not warm), int(pixels is None)
        lookup = f"prepared=0 memory=0 restored={int(warm)} missing={queued}"
        stats = f"unique={queued} dedup=0 completed={queued - failed} failed={failed}"
        assert f"RT_SHADER_LOOKUP 1 {lookup} " in trace, name
        assert stats in trace and trace.count("RT_SHADER_END") == 1, name
        assert trace.count("RT_SHADER_FRAME") == 1 - failed, name
        assert (root / name / "1").exists() != warm, name
        if name == "stale-b":
            assert "stage=import reason=ordered_metal_pack_capture_mismatch" in trace
        if name == "changed-cold":
            assert "reason=realtime_prewarm_identity_mismatch" in trace
        if pixels is not None:
            assert output[:len(pixels)] == pixels, f"{name}: wrong Metal readback"
            output = output[len(pixels):]
    assert not output

    def pack(name):
        return json.loads((root / name / "1/pack/pack.json").read_bytes())

    assert pack("stale-b") == pack("held-a")
    assert (root / "stale-b/1/frame.ps5s").read_bytes() == (root / "cold-b/1/frame.ps5s").read_bytes()
    assert pack("changed-cold")["toolchain_sha256"] != pack("retry-a")["toolchain_sha256"]
    # Only the current inputs may own a persistent entry. The new compiler
    # replaces A's marker while B and the alternate descriptor remain distinct.
    markers = [p for p in (root / "shared").iterdir() if re.fullmatch("[0-9a-f]{64}", p.name)]
    assert sorted(p.read_text().splitlines()[1] for p in markers) == sorted(
        str(root / name / "1") for name in ("retry-b", "descriptor", "changed-cold"))


if __name__ == "__main__":
    if not __debug__:
        raise RuntimeError("verification requires Python assertions")
    with tempfile.TemporaryDirectory() as directory:
        sessions(Path(directory).resolve())
