"""Static checks only. Generate native imports without invoking a guest."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

tests = Path(__file__).resolve().parent
sys.path.insert(0, str(tests / "loader"))
from plan import assemble, library

sys.path.insert(0, str(tests.parent / "tools"))
from inventory_compare import summarize

probe, llvm = sys.argv[1:]
tool = tests.parent / "tools" / "inventory_compare.py"


def compare(source, code=0):
    run = subprocess.run([sys.executable, "-B", tool, "--probe", probe, source],
                         stdout=subprocess.PIPE, timeout=15)
    assert run.returncode == code, run
    doc = json.loads(run.stdout)
    assert doc["executed"] is False
    assert all(doc[key] == "unknown" for key in ("gpu_completion", "presentation", "interaction"))
    return doc


with tempfile.TemporaryDirectory() as scratch:
    root = Path(scratch)
    source = root / "app"
    (source / "sce_sys").mkdir(parents=True)
    failed = compare(source, 1)
    for name in ("bare", "launch"):
        assert failed[name]["status"] == "fail" and failed[name]["counts"] is None
    (source / "sce_sys/param.json").write_text("{}")
    entry = source / "eboot.bin"
    entry.write_bytes(b"invalid")
    blocked = compare(source)
    for name in ("bare", "launch"):
        assert blocked[name]["status"] == "blocked" and blocked[name]["counts"] is None

    # The live profile currently requires an exact dependency set.
    names = ["libSceNgs2", "libSceAgcDriver", "libSceAgc", "libSceUserService",
             "libSceNpUniversalDataSystem", "libSceAudioOut", "libSceSysmodule",
             "libSceSystemService", "libSceVideoOut", "libSceNpGameIntent", "libScePad",
             "libSceCommonDialog", "libSceRtc", "libSceSaveData.native",
             "libSceSaveDataDialog.native", "libkernel", "libc"]
    deps = []
    for i, name in enumerate(names):
        module = {"libSceSaveData.native": "libSceSaveData_native",
                  "libSceSaveDataDialog.native": "libSceSaveDataDialog"}.get(name, name)
        deps.extend([name + ".prx", module, name if name == "libSceSaveDataDialog.native" else f"spare{i}"])
    for dep in deps:
        library(root, llvm, dep, ".text\nret")

    def generate(count):
        assemble(root, llvm, "app/eboot.bin", """
            .text
            .global _start
            _start:
                call FirstImportXXXX@PLT
                call ExitHandlerXXXX@PLT
                ret
        """, "-pie", "-Ttext=0x2000", "-z", "lazy", "--unresolved-symbols=ignore-all",
                 "--no-as-needed", *deps[:3 * count])
        data = bytearray(entry.read_bytes())
        struct.pack_into("<H", data, 7, 0x209)
        struct.pack_into("<H", data, 16, 0xfe10)
        # Repurpose two DT_NEEDED entries per dependency as module/library tags.
        phoff, = struct.unpack_from("<Q", data, 32)
        size, num = struct.unpack_from("<HH", data, 54)
        dynamic, = (struct.unpack_from("<Q", data, h + 8)[0]
                    for h in range(phoff, phoff + size * num, size)
                    if struct.unpack_from("<I", data, h)[0] == 2)
        for i in range(count):
            base = dynamic + i * 48
            module, = struct.unpack_from("<Q", data, base + 24)
            lib, = struct.unpack_from("<Q", data, base + 40)
            if names[i] != "libSceSaveDataDialog.native":
                lib = module
            struct.pack_into("<QQQQ", data, base + 16,
                             0x61000045, i << 48 | 0x101 << 32 | module,
                             0x61000049, i << 48 | 1 << 32 | lib)
        data = data.replace(b"FirstImportXXXX", b"rEh728kXk3w#A#A")
        data = data.replace(b"ExitHandlerXXXX", b"XXXXXXXXXXX#A#A")
        entry.write_bytes(data)
        return data

    generate(1)
    partial = compare(source)["launch"]
    assert partial["reason"] == "unknown_native_dependency" and partial["counts"]["rejected"] == 2
    # Trailing padding crosses the per-read boundary without changing the ELF.
    with entry.open("r+b") as stream:
        stream.truncate((64 << 20) + 1)
    assert compare(source)["launch"] == partial
    with entry.open("r+b") as stream:
        stream.truncate((256 << 20) + 1)
    assert compare(source)["launch"]["reason"] == "eboot.bin:module_read_limit"
    data = generate(len(names))
    doc = compare(source)
    assert doc["bare"]["counts"]["bound"] == 0 and doc["bare"]["counts"]["deferred"] == 2, doc
    assert "missing_dependency" in doc["bare"]["reason"], doc
    assert doc["launch"]["counts"]["bound"] == doc["launch"]["counts"]["deferred"] == 1, doc
    assert doc["launch"]["blockers"] == ["backend_unqualified"], doc
    assert doc["launch"]["status"] == "blocked"
    pinned = json.loads(subprocess.check_output([probe, source]))
    assert pinned["track"] == "check" and len(pinned["deferred_calls"]) == 2
    assert entry.read_bytes() == data

    # Compact reports share diagnostics. Count slots, including repeated decisions.
    pinned["diagnostics"] = [{"decision": "deferred"}]
    pinned["bindings"] = [{"diagnostic": 0}, {"diagnostic": 0}]
    assert summarize(pinned)["counts"]["deferred"] == 2
    pinned["bindings"].pop()
    assert summarize(pinned)["counts"] is None
