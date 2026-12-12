"""The local image command must never reach the generated execution path."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "content"))
from parity import pack


def require(condition, message):
    if not condition:
        raise ValueError(message)


def check(image, reason, code=0):
    before = hashlib.sha256(image.read_bytes()).digest()
    result = subprocess.run([sys.argv[1], image, "--json"], stdout=subprocess.PIPE, timeout=20)
    require(result.returncode == code, f"unexpected exit {result.returncode}")
    require(before == hashlib.sha256(image.read_bytes()).digest(), "source changed")
    report = json.loads(result.stdout)
    require(report["schema_version"] == 1 and report["track"] == "bounded", "report schema")
    require(report["executed"] is False and report["dispatch_count"] == 0, "unexpected dispatch")
    require(all(report[key] is None for key in ("target", "guest_pc", "resume_pc")),
            "unexpected guest state")
    require(report["elapsed_ms"] >= 0 and report["source_unchanged"] is True, "verification failed")
    if code:
        require(report["status"] == "fail" and report["module"] is None, "invalid image accepted")
        return
    require(report["last_stage"] == "static_check" and report["module"] == "eboot.bin",
            "unexpected startup stage")
    require(report["status"] == "blocked" and report["reason"] == report["blockers"][0] == reason,
            "wrong first blocker")
    require(report["blockers"][-4:] == ["startup_abi_unverified", "tls_unverified",
                                        "initializers_unverified", "backend_unqualified"],
            "missing prerequisites")
    return report


source = Path(sys.argv[2])
if source.is_dir():
    with tempfile.TemporaryDirectory() as scratch:
        image = Path(scratch) / "test.ffpfsc"
        image.write_bytes(pack(source / "A", reverse=True))
        check(image, "startup_abi_unverified")
        # A short JSON report can remain buffered until after main returns.
        with image.open("rb") as readonly:
            result = subprocess.run([sys.argv[1], image, "--json"], stdout=readonly, timeout=20)
            require(result.returncode == 1, "failed report write returned success")
        image.write_bytes(pack(source / "C", reverse=True))
        check(image, "eboot.bin:unresolved_symbol:6:fixture_read")
        image.write_bytes(b"invalid")
        check(image, None, 1)
else:
    private = check(source, "eboot.bin:unsupported_wrapper:fakelib/libSceAgcDriver.sprx")
    require("deferred_traps_unverified" in private["blockers"], "missing deferred trap blocker")
