"""The local image command must never reach the generated execution path."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "content"))
from parity import pack


def check(image, reason, code=0):
    before = hashlib.sha256(image.read_bytes()).digest()
    result = subprocess.run([sys.argv[1], image, "--json"], stdout=subprocess.PIPE, timeout=20)
    assert result.returncode == code
    assert before == hashlib.sha256(image.read_bytes()).digest()
    report = json.loads(result.stdout)
    assert report["schema_version"] == 1 and report["track"] == "bounded"
    assert report["executed"] is False and report["dispatch_count"] == 0
    assert all(report[key] is None for key in ("target", "guest_pc", "resume_pc"))
    assert report["elapsed_ms"] >= 0 and report["source_unchanged"] is True
    if code:
        assert report["status"] == "fail" and report["module"] is None
        return
    assert report["last_stage"] == "static_check" and report["module"] == "eboot.bin"
    assert report["status"] == "blocked" and report["reason"] == report["blockers"][0] == reason
    assert report["blockers"][-4:] == ["startup_abi_unverified", "tls_unverified",
                                      "initializers_unverified", "backend_unqualified"]
    return report


source = Path(sys.argv[2])
if source.is_dir():
    with tempfile.TemporaryDirectory() as scratch:
        image = Path(scratch) / "test.ffpfsc"
        image.write_bytes(pack(source / "A", reverse=True))
        check(image, "startup_abi_unverified")
        image.write_bytes(pack(source / "C", reverse=True))
        check(image, "eboot.bin:unresolved_symbol:6:fixture_read")
        image.write_bytes(b"invalid")
        check(image, None, 1)
else:
    private = check(source, "eboot.bin:unsupported_wrapper:fakelib/libSceAgcDriver.sprx")
    assert "deferred_traps_unverified" in private["blockers"]
