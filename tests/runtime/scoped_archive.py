"""Exercise split content, scoped startup and guest pread on both CPUs."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

live, fixture, *private = sys.argv[1:]
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    source = root / "source"
    subprocess.run([fixture, source, "1", "archive"], check=True)
    app = root / "app0"
    app.mkdir()
    (source / "sce_sys").rename(app / "sce_sys")
    data = bytes(range(128))
    if private:
        # Only stage a tiny range. No game code is run by this test.
        with Path(private[0]).open("rb") as f:
            data = f.read(128)
    assert len(data) >= 41
    archive = app / "test.pack"
    base = {k: v for k, v in os.environ.items() if k not in
            ("PS5_VERIFY_ARCHIVE_READ", "PS5_VERIFY_ARCHIVE_SUFFIX")}
    for payload, enabled, suffix, verified in (
        (data, True, None, True),
        (data[:37] + b"Test", True, ".pack", True),
        (data[:37], True, ".pack", False),
        (data, True, ".PACK", False),
        (data, False, ".pack", False),
    ):
        env = base.copy()
        if enabled:
            env["PS5_VERIFY_ARCHIVE_READ"] = "1"
        if suffix is not None:
            env["PS5_VERIFY_ARCHIVE_SUFFIX"] = suffix
        archive.write_bytes(payload)
        expected = int.from_bytes(payload[37:41], "little")
        count = len(payload[37:41])
        for backend in ("--unicorn", "--experimental-fexcore"):
            result = subprocess.run([live, root, "--execute-scoped", backend, "--validate-runtime"],
                                    capture_output=True, text=True, timeout=180, env=env)
            assert result.returncode == 1, (backend, result.stdout, result.stderr[-500:])
            assert result.stderr.count("ARCHIVE_READ_VERIFIED ") == int(verified), result.stdout
            if verified:
                assert "ARCHIVE_READ_VERIFIED offset=37 bytes=4 " in result.stderr
            assert "ARCHIVE_READ_UNVERIFIED" not in result.stderr
            report, = [json.loads(line) for line in result.stderr.splitlines()
                       if line.startswith('{"type":"runtime_validation"')]
            stop = report["current"]
            assert report["reason"] == "unresolved_call" and stop["nid"] == "BBBBBBBBBBB", report["reason"]
            assert [row["nid"] for row in report["history"][-2:]] == ["1G3lF1Gg1k8", "+r3rMFwItV4"]
            assert stop["args"][:2] == [expected, count], (backend, "guest payload mismatch")
            print(backend, "guest pread verified", count)
