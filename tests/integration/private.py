"""Opt-in, read-only regression for the image identified in PLAN.md."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys

probe, source = sys.argv[1], Path(sys.argv[2])
expected_hash = "17d74b91f326a9e84ceb98f1d71020940da658ae3e545663508fb701498cfce3"


def verify_image():
    digest = hashlib.sha256()
    with source.open("rb") as image:
        while block := image.read(1024 * 1024):
            digest.update(block)
    if source.stat().st_size != 109838336 or digest.hexdigest() != expected_hash:
        raise ValueError("image does not match the appendix")


verify_image()
try:
    result = json.loads(subprocess.check_output([probe, source], timeout=5))
    checks = {
        "entry_size": 36264122,
        "module_kind": "self",
        "wrapper_records": 12,
        "elf_offset": 0x1a0,
        "elf_type": 0xfe10,
        "program_headers": 14,
        "entry": 0x70,
        "relocation_counts": {"1": 2, "6": 3, "7": 406, "8": 2812},
        "status": "blocked",
        "reason": "missing_dependency",
        "last_stage": "stack_initialized",
    }
    for key, expected in checks.items():
        if result[key] != expected:
            raise ValueError(f"{key}: observed {result[key]}, expected {expected}")
    if (len(result["segments"]) != 5 or len(result["dependencies"]) != 17
            or result["unresolved"][:1] != ["libSceAgcDriver.prx"]):
        raise ValueError("unexpected module inventory")
    print(json.dumps({key: result[key] for key in
                      ("schema_version", "track", "last_stage", "status", "reason")}))
finally:
    verify_image()
