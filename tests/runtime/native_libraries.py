"""Generated native extraction cases. Pass --mapped to require application path discovery."""
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from native_text import CODE, DATA, PIN, RX, callback_image


def library(init=True):
    raw = callback_image()
    struct.pack_into("<H", raw, 16, 0xfe18)
    struct.pack_into("<QQ", raw, 64 + 112 + 32, 240, 240)
    # A still-imported libc callback and a defined function in library ID 5.
    names = b"guest\0AEJdIVZTEmo#F#A\0"
    raw[1152:1152 + len(names)] = names
    struct.pack_into("<Q", raw, 768 + 4 * 16 + 8, 128 + len(names))
    struct.pack_into("<I", raw, 768 + 704 + 4, 3)
    struct.pack_into("<IBBHQQ", raw, 768 + 512 + 48, 134, 0x12, 0, 1, RX + 1, 1)
    struct.pack_into("<4Q", raw, 768 + 11 * 16, 0x61000043, 0x101 << 32 | 128,
                     0x61000047, 5 << 48 | 1 << 32 | 128)
    if init:
        struct.pack_into("<QQ", raw, 768 + 13 * 16, 12, RX + 3)
    return raw


def run(tool, root, mapped):
    folder = root / "app"
    (folder / "sce_sys").mkdir(parents=True)
    (folder / "sce_sys/param.json").write_text("{}")
    (folder / "eboot.bin").write_bytes(callback_image("guest", "guest"))
    env = os.environ.copy()
    env.pop(PIN, None)
    image = root / "main"

    def invoke(directory, error=None):
        result = subprocess.run([tool, folder, image, "--libraries", directory],
                                capture_output=True, text=True, env=env, timeout=10)
        if error:
            assert result.returncode == 1 and not result.stdout and not image.exists(), result
            if error == "unverified_application_library" and not mapped and (
                    result.stderr.strip() == "native_text: application_discovery_unavailable"):
                print("Application path unavailable in this loader. Extraction refused.")
                return False
            assert error in result.stderr, result
            return True
        assert result.returncode == 0 and image.read_bytes() == CODE, result
        assert result.stdout == f"{RX + 0x800000} {RX + 0x800001}\n"
        image.unlink()
        assert not directory.stat().st_mode & 0o077
        assert all(not f.stat().st_mode & 0o077 for f in directory.iterdir())
        return json.loads((directory / "manifest.json").read_text())

    single = root / "single"
    assert invoke(single) == {"version": 1, "libraries": []}
    invoke(single, "output_create_failed")
    assert (single / "manifest.json").exists()
    guest = folder / "Media/Modules/guest.prx"
    guest.parent.mkdir(parents=True)
    guest.write_bytes(b"unverified")
    discovered = invoke(root / "rejected", "unverified_application_library")
    assert not (root / "rejected").exists()
    if not discovered:
        return
    for init in (True, False):
        guest.write_bytes(library(init))
        path = root / str(init)
        base = 0x50000000 + RX
        assert invoke(path) == {"version": 1, "libraries": [
            {"index": 1, "base": base, "entry": base + (3 if init else 1),
             "sha256": hashlib.sha256(guest.read_bytes()).hexdigest()}]}
        assert (path / "1.image").read_bytes() == CODE
        assert (path / "1.callbacks").read_text() == f"{0x50000000 + DATA + 1016} rcx\n"
        assert not (path / "1.tables").read_bytes()
        assert "1 symbol" in (path / "1.seeds").read_text()
    invalid = library()
    struct.pack_into("<Q", invalid, 768 + 792, RX)
    guest.write_bytes(invalid)
    invoke(root / "readonly", "invalid_relocation_target")
    assert not (root / "readonly").exists()
    guest.write_bytes(library())
    (folder / "guest.prx").write_bytes(library())
    invoke(root / "ambiguous", "unverified_application_library")
    assert not (root / "ambiguous").exists()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(sys.argv[1], Path(tmp), "--mapped" in sys.argv)
