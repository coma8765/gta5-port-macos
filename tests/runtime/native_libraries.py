"""Generated native extraction and application library discovery cases."""
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from native_text import CODE, DATA, PIN, RX, callback_image


def importer(dependency, names, *, eager=False):
    """Generate lazy JUMP_SLOT imports or eager GLOB_DAT relocations."""
    raw = callback_image(dependency, dependency, names, relocation=6 if eager else 7)
    if eager:
        # Replace DT_JMPREL/PLTRELSZ/PLTREL with DT_RELA/RELASZ/RELAENT.
        struct.pack_into("<6Q", raw, 768 + 8 * 16, 7, DATA + 792, 8, 24 * len(names), 9, 24)
    return raw


def plugin_with_support(dependency, request):
    """Import the shared symbol directly and AccessInner via inner.prx."""
    raw = importer(dependency, (request, "AccessInner"))
    struct.pack_into("<H", raw, 16, 0xfe18)
    # Move the string table past the five extra dynamic tags. The second
    # symbol uses library ID 4 and module ID 3, independent of the first.
    size = struct.unpack_from("<Q", raw, 768 + 4 * 16 + 8)[0]
    names = raw[1024:1024 + size].replace(b"AccessInner#D#C", b"AccessInner#E#D")
    names += b"inner\0inner.prx\0guest\0"
    assert len(names) <= 192
    raw[1088:1088 + len(names)] = names
    struct.pack_into("<4Q", raw, 768 + 3 * 16, 5, DATA + 320, 10, len(names))
    struct.pack_into("<QQ", raw, 64 + 112 + 32, 17 * 16, 17 * 16)
    struct.pack_into("<12Q", raw, 768 + 11 * 16, 1, size + 6,
                     0x61000045, 3 << 48 | 0x101 << 32 | size, 0x61000049, 4 << 48 | 1 << 32 | size,
                     0x61000043, 0x101 << 32 | (size + 16), 0x61000047, 5 << 48 | 1 << 32 | (size + 16), 0, 0)
    return raw


def library(init=True, *, module="guest", export="AEJdIVZTEmo", dependency="libc",
            request="AEJdIVZTEmo", eager=False, version=0x101, info=0x12):
    raw = importer(dependency, (request,), eager=eager)
    struct.pack_into("<H", raw, 16, 0xfe18)
    struct.pack_into("<QQ", raw, 64 + 112 + 32, 240, 240)
    # Keep the imported callback and define a second symbol in library ID 5.
    names = f"{module}\0{export}#F#A\0".encode("ascii")
    assert struct.unpack_from("<Q", raw, 768 + 4 * 16 + 8)[0] <= 128 and len(names) <= 128
    raw[1152:1152 + len(names)] = names
    struct.pack_into("<Q", raw, 768 + 4 * 16 + 8, 128 + len(names))
    struct.pack_into("<I", raw, 768 + 704 + 4, 3)
    struct.pack_into("<IBBHQQ", raw, 768 + 512 + 48, 129 + len(module), info, 0, 1, RX + 1, 1)
    struct.pack_into("<4Q", raw, 768 + 11 * 16, 0x61000043, version << 32 | 128,
                     0x61000047, 5 << 48 | 1 << 32 | 128)
    if init:
        struct.pack_into("<QQ", raw, 768 + 13 * 16, 12, RX + 3)
    return raw


def run(tool, root):
    folder = root / "app"
    (folder / "sce_sys").mkdir(parents=True)
    (folder / "sce_sys/param.json").write_text("{}")
    (folder / "eboot.bin").write_bytes(callback_image("guest", "guest"))
    env = os.environ.copy()
    env.pop(PIN, None)
    image = root / "main"

    def invoke(directory, error=None, *, selection=folder):
        result = subprocess.run([tool, selection, image, "--libraries", directory],
                                capture_output=True, text=True, env=env, timeout=10)
        if error:
            assert result.returncode == 1 and not result.stdout and not image.exists(), result
            assert error in result.stderr, result
            return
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
    invoke(root / "rejected", "unverified_application_library")
    assert not (root / "rejected").exists()
    for init in (True, False):
        guest.write_bytes(library(init))
        path = root / str(init)
        # The first RX page may abut the end of the primary arena.
        base = 0x51000000
        assert invoke(path) == {"version": 1, "libraries": [
            {"index": 1, "base": base, "entry": base + (3 if init else 1),
             "sha256": hashlib.sha256(guest.read_bytes()).hexdigest()}]}
        assert (path / "1.image").read_bytes() == CODE
        assert (path / "1.callbacks").read_text() == f"{base - RX + DATA + 1016} qsort\n"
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

    # A split installation can contain an asset copy of the same library.
    # The worker identity must use the executable copy, even if both qualify.
    split = root / "split"
    app, source = split / "app0", split / "source"
    (app / "sce_sys").mkdir(parents=True)
    (app / "sce_sys/param.json").write_text("{}")
    (source / "sce_module").mkdir(parents=True)
    (source / "eboot.bin").write_bytes((folder / "eboot.bin").read_bytes())
    asset = app / "Media/Modules/guest.prx"
    asset.parent.mkdir(parents=True)
    asset.write_bytes(library())
    executable = source / "Media/Modules/guest.prx"
    executable.parent.mkdir(parents=True)
    executable.write_bytes(library(init=False))
    manifest = invoke(root / "split-libraries", selection=split)
    assert manifest["libraries"] == [
        {"index": 1, "base": base, "entry": base + 1,
         "sha256": hashlib.sha256(executable.read_bytes()).hexdigest()}]
    executable.write_bytes(b"unverified")
    invoke(root / "invalid-source", "unverified_application_library", selection=split)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(sys.argv[1], Path(tmp))
