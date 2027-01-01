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


def callback_image(module="libc", library="libc", names=("AEJdIVZTEmo",), *,
                   abi=0x209, version=0x101, library_version=1, info=0x12, addend=0, relocation=7):
    """Native imports with independent library and module IDs and reversed PLT order."""
    file = bytearray(elf(kind=0xfe10)[:768]) + bytearray(1024)
    struct.pack_into("<H", file, 7, abi)
    struct.pack_into("<Q", file, 64 + 56 + 32, 1024)
    struct.pack_into("<QQ", file, 64 + 112 + 32, 192, 192)
    strings = bytearray(b"\0")

    def name(value):
        start = len(strings)
        strings.extend(value.encode() + b"\0")
        return start

    tags = [(1, name(module + ".prx")), (0x61000045, 2 << 48 | version << 32 | name(module)),
            (0x61000049, 3 << 48 | library_version << 32 | name(library))]
    for i, nid in enumerate(names, 1):
        struct.pack_into("<IB", file, 768 + 512 + i * 24, name(nid + "#D#C"), info)
        struct.pack_into("<QQq", file, 768 + 768 + i * 24, DATA + 1024 - i * 8,
                         i << 32 | relocation, addend)
    file[1024:1024 + len(strings)] = strings
    struct.pack_into("<II", file, 768 + 704, 1, len(names) + 1)
    tags += [(5, DATA + 256), (10, len(strings)), (4, DATA + 704), (6, DATA + 512),
             (11, 24), (23, DATA + 792), (2, 24 * len(names)), (20, 7), (0, 0)]
    for i, tag in enumerate(tags):
        struct.pack_into("<QQ", file, 768 + i * 16, *tag)
    return file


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

    facts = root / "callback slots"

    def invoke(source=folder, pin=None, reason=None, base=RX + 0x800000, callbacks=None):
        extra = [] if callbacks is None else ["--callbacks", facts]
        result = subprocess.run([tool, source, output, *extra], env=env if pin is None else {**env, PIN: pin},
                                text=True, capture_output=True, timeout=5)
        if reason:
            assert result.returncode == 1 and not result.stdout and reason in result.stderr, result
            assert reason == "output_create_failed" or not output.exists()
            return
        assert result.returncode == 0 and result.stdout == f"{base} {base + 1}\n", result
        assert output.read_bytes() == CODE and not (output.stat().st_mode & 0o077)
        output.unlink()
        if callbacks is not None:
            assert not (facts.stat().st_mode & 0o077)
            assert facts.read_text() == callbacks
            facts.unlink()

    slot = 0x800000 + DATA + 1016
    comparisons = ("AEJdIVZTEmo", "NesIgTmfF0Q")
    entry.write_bytes(callback_image(names=(*comparisons, "8G2LB+A3rzg", "tsvEmnenz48")))
    invoke(callbacks=f"{slot - 24} cxa_atexit\n{slot - 16} atexit\n{slot - 8} bsearch\n{slot} qsort\n")
    for library, nid, kind in (("libkernel", "6UgtwV+0zb4", "thread_create"),
                               ("libScePosix", "Jmi+9w9u0E4", "posix_thread_create")):
        entry.write_bytes(callback_image("libkernel", library, (nid,)))
        invoke(callbacks=f"{slot} {kind}\n")
    for options in (dict(abi=1), dict(version=1), dict(library_version=2), dict(info=0x11),
                    dict(addend=1), dict(relocation=6), dict(module="other"), dict(library="other")):
        entry.write_bytes(callback_image(names=comparisons, **options))
        invoke(callbacks="")
    entry.write_bytes(callback_image(names=("6UgtwV+0zb4",)))
    invoke(callbacks="")
    facts.write_bytes(b"keep")
    invoke(callbacks="", reason="output_create_failed")
    assert facts.read_bytes() == b"keep" and not output.exists()
    facts.unlink()

    # Unrelated writable bytes, BSS and padding never enter the table snapshot.
    tables = root / "tables"
    for flags in (4, 6):
        data = bytearray(elf(kind=2, second=RX+4096))
        struct.pack_into("<I", data, 64 + 3*56 + 4, flags)
        entry.write_bytes(data)
        subprocess.run([tool, folder, output, "--tables", tables], env=env, check=True,
                       capture_output=True, timeout=5)
        assert output.read_bytes() == CODE
        assert tables.read_bytes() == (struct.pack("<QQ", RX+4096, 2) + b"\xcc\xc3" if flags == 4 else b"")
        assert not tables.stat().st_mode & 0o077
        output.unlink()
        result = subprocess.run([tool, folder, output, "--tables", tables], env=env,
                                capture_output=True, timeout=5)
        assert result.returncode == 1 and not output.exists() and tables.exists()
        tables.unlink()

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

    # Extraction must honor the patch pin while inheriting base metadata.
    paired = root / "paired"
    (paired / "app0/sce_sys").mkdir(parents=True)
    (paired / "app0/sce_sys/param.json").write_text("{}")
    base_image = self_image()
    (paired / "app0/eboot.bin").write_bytes(base_image)
    (paired / "patch0-union").mkdir()
    (paired / "patch0-union/eboot.bin").write_bytes(wrapped)
    invoke(paired, pin)
    invoke(paired, hashlib.sha256(base_image).hexdigest(), "selected_executable_changed")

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

    # A larger RX budget still requires all claimed bytes in the file.
    truncated = bytearray(elf())
    struct.pack_into("<QQ", truncated, 64 + 32, 144 << 20, 144 << 20)
    for data, reason in [
        (truncated, "module_truncated"),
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
