"""Independent synthetic loader snapshots. No compiler, CPU or profile inputs."""
import hashlib
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "content"))
from parity import pack


CODE = b"\x90\x0f\x0b\xc3"  # Entry is UD2. No guest instruction may be run.
RX, DATA = 0x2000, 0x5000
PIN = "PS5_SELECTED_EXECUTABLE_SHA256"


def elf(kind=3, rx=RX, entry=None, flags=5, second=None, relocations=((DATA + 192, 8),)):
    file = bytearray(1024)
    file[:7] = b"\x7fELF\x02\x01\x01"
    struct.pack_into("<HHIQQ", file, 16, kind, 62, 1, rx + 1 if entry is None else entry, 64)
    headers = [(1, flags, 512, rx, len(CODE), 4096),
               (1, 6, 768, DATA, 256, 4096), (2, 6, 768, DATA, 64, 64)]
    if second is not None:
        headers.append((1, 5, 640, second, 2, 4096))
    struct.pack_into("<HHH", file, 52, 64, 56, len(headers))
    for i, (typ, perms, off, va, size, mem) in enumerate(headers):
        struct.pack_into("<IIQQQQQQ", file, 64 + 56*i, typ, perms, off, va, 0, size, mem, 1)
    file[512:512 + len(CODE)] = CODE
    file[640:642] = b"\xcc\xc3"
    struct.pack_into("<6Q", file, 768, 7, DATA + 64, 8, 24 * len(relocations), 9, 24)
    for i, (target, typ) in enumerate(relocations):
        struct.pack_into("<QQQ", file, 832 + i*24, target, typ, RX)
    return bytes(file)


def self_image():
    # The SELF records, not the embedded ELF's logical offsets, locate text.
    raw = elf(kind=0xfe10)
    image = bytearray(1536)
    struct.pack_into("<I", image, 0, 0x1d3d154f)
    struct.pack_into("<H2xQH", image, 12, 512, len(image), 2)
    struct.pack_into("<QQQQ", image, 32, 0x2804, 1024, len(CODE), len(CODE))
    struct.pack_into("<QQQQ", image, 64, 0x102804, 1280, 256, 256)
    image[96:352] = raw[:256]
    image[1024:1024 + len(CODE)] = CODE
    image[1280:] = raw[768:]
    return image


def run(tool, root):
    folder = root / "folder"
    (folder / "sce_sys").mkdir(parents=True)
    (folder / "sce_sys/param.json").write_text("{}")
    entry, package, output = folder / "eboot.bin", root / "package.dat", root / "new text"
    # A profile open would block. Exercise the same extractor with and without
    # an inherited picker assertion even when the cold experiment is disabled.
    trace = root / "trace"
    os.mkfifo(trace)
    env = {**os.environ, "PS5_ARM_PRIVATE_TRACE": str(trace), "PS5_EXPERIMENT_ARM_COLD": "0"}
    env.pop(PIN, None)

    def invoke(source=folder, pin=None, reason=None, base=RX + 0x800000):
        result = subprocess.run([tool, source, output], env=env if pin is None else {**env, PIN: pin},
                                text=True, capture_output=True, timeout=5)
        if reason:
            assert result.returncode == 1 and not result.stdout and reason in result.stderr, result
            assert reason == "output_create_failed" or not output.exists()
            return
        assert result.returncode == 0 and result.stdout == f"{base} {base + 1}\n", result
        assert output.read_bytes() == CODE and not (output.stat().st_mode & 0o077)
        output.unlink()

    entry.write_bytes(elf(kind=2))
    invoke(base=RX)
    entry.write_bytes(self_image())
    invoke()
    raw = elf(kind=0xfe10)
    wrapped = struct.pack("<8sQQ", b"TESTWR01", 24, len(raw)) + raw
    pin = hashlib.sha256(wrapped).hexdigest()
    entry.write_bytes(wrapped)
    package.write_bytes(pack(folder, reverse=True))
    for source in (folder, package):
        invoke(source, pin)
        invoke(source, "", "selected_executable_changed")
    # Same-size replacement outside RX must invalidate the whole-file pin.
    entry.write_bytes(wrapped[:-1] + b"\xff")
    package.write_bytes(pack(folder))
    for source in (folder, package):
        invoke(source, pin, "selected_executable_changed")
        invoke(source)
    output.write_bytes(b"keep")
    invoke(reason="output_create_failed")
    assert output.read_bytes() == b"keep"
    output.unlink()
    output.symlink_to(entry)
    invoke(reason="output_create_failed")
    assert output.is_symlink() and entry.read_bytes() == wrapped[:-1] + b"\xff"
    output.unlink()

    for data, reason in [
        (elf()[:-1], "module_truncated"),
        (elf(entry=RX + len(CODE)), "invalid_entry"),
        (elf(flags=7), "unsupported_permissions"),
        (elf(kind=0xfe10, rx=RX + 1), "unsupported_text_alignment"),
        (elf(rx=(1 << 47) - 4096), "address_limit"),
        (elf(second=RX), "overlapping_loads"),
        (elf(rx=RX + 1, second=RX + 4097), "shared_text_page"),
        (elf(second=RX + 4096), "unsupported_text_layout"),
        (elf(second=RX + 8192), "unsupported_text_layout"),
        (elf(relocations=((RX, 8),)), "invalid_relative"),
        (elf(relocations=((RX, 7),)), "invalid_relocation_target"),
        (elf(relocations=((DATA + 4092, 1),)), "invalid_relocation_target"),
        (elf(relocations=((DATA + 192, 11),)), "unsupported_relocation"),
        (elf(relocations=((DATA + 192, 8), (DATA + 199, 8))), "overlapping_relocations"),
    ]:
        entry.write_bytes(data)
        invoke(reason=reason)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(sys.argv[1], Path(tmp))
