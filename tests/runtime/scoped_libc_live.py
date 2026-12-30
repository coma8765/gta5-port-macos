"""Check scheduler results and non-returning libc traps in generated native sessions."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def check(root, build, fixture):
    tools = Path(__file__).resolve().parents[2] / "tools"
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PS5_", "DYLD_"))}
    for mode, nid, reason in (
        ("libc-detach", "BBBBBBBBBBB", "unresolved_call"),
        ("libc-assert", "-QgqOT5u2Vk", "guest_assert_failed"),
        ("libc-throw", "W0j6vCxh9Pc", "guest_throw_cpp_error"),
    ):
        app = root / mode
        subprocess.run([fixture, app, "1", mode], check=True)
        process = subprocess.run(
            [sys.executable, "-B", tools / "arm_prebuild.py", "--build-dir", build, "--source", app,
             "--launch", "--execute-session", "--native-arm64", "--validate-runtime", "--scoped-seconds", "20"],
            text=True, capture_output=True, timeout=120, env=env)
        assert process.returncode == 1 and "ARM_STATIC_OWNER admitted=1" in process.stderr, process.stderr[-500:]
        info = json.loads(process.stdout)
        assert info["executed"] and info["reason"] == reason and not info["worker_create_errors"], info
        report, = [json.loads(s) for s in process.stderr.splitlines() if s.startswith('{"type":"runtime_validation"')]
        current = report["current"]
        assert current["nid"] == info["nid"] == nid and current["result"] is None, current
        assert [e["result"] for e in report["history"] if e["nid"] == "L7f7zYwBvZA"] == [0, 4, 4, 4, 4]
        if mode == "libc-detach":
            assert current["args"][:3] == [85, 42, 4], current
        else:
            assert report["category"] == "guest_termination"
            assert current["return_pc"] == info["return_pc"] == 0x80180A
            assert current["args"][:3] == [0xFFFFFFFE, 42, 4]
        assert info.get("terminal_error") == (-2 if mode == "libc-throw" else None)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as folder:
        check(Path(folder), sys.argv[1], sys.argv[2])
