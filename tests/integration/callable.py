"""Use the same provider substitution for real ELF calls and fixture B's dispatcher."""
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "loader"))
from plan import assemble, make_calls, make_typed
from preflight import check as check_preflight

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "content"))
from parity import pack


def report(app):
    raw = subprocess.check_output([sys.argv[1], "check", app, "--json"], timeout=10)
    if len(raw) > (16 << 20) + 1:
        raise ValueError("oversized report")
    return json.loads(raw)


def check(app, expected):
    doc = report(app)
    call, = [b for b in doc["bindings"] if b["symbol"] == "work" and b["type"] == 7]
    if call["reason"] != expected or call["deferred"]:
        raise ValueError(call)
    required = doc["required_identities"][call["required"]]
    if required["identifier"] != "work" or required["kind"] != "function":
        raise ValueError(call)
    if expected:
        if call["decision"] != "rejected" or call["selected"] is not None:
            raise ValueError(call)
        if expected not in doc["reason"] or call["provider"]:
            raise ValueError(doc["blockers"])
    elif doc["blockers"] != ["backend_unqualified"] or call["provider"] != "libfixture.so":
        raise ValueError(doc["blockers"])
    else:
        selected = doc["selected_providers"][call["selected"]]
        if (call["decision"] != "bound" or selected["source"] != "guest"
                or selected["address"] != call["value"] or call["missing_evidence"] is not None
                or selected["identity"] != dict(identifier="work", module="libfixture.so",
                                                abi=0, version=None, kind="function")):
            raise ValueError(call)


with tempfile.TemporaryDirectory() as scratch:
    app = Path(scratch)
    make_calls(app, Path(sys.argv[2]))
    (app / "sce_sys").mkdir()
    (app / "sce_sys/param.json").write_text("{}")
    check(app, "")
    shutil.copyfile(app / "object.so", app / "libfixture.so")
    check(app, "incompatible_callable")
    if len(sys.argv) == 5:
        subprocess.run([sys.argv[3], sys.argv[4], app], check=True, timeout=5)


# The same unresolved lookup needs two startup decisions. The lazy call
# and the absent weak symbol follow different paths in the same image.
with tempfile.TemporaryDirectory() as scratch:
    app = Path(scratch) / "app"
    (app / "sce_sys").mkdir(parents=True)
    (app / "sce_sys/param.json").write_text("{}")
    assemble(app, Path(sys.argv[2]), "eboot.bin", """
        .text
        .global _start
        _start:
            call lazy@PLT
            ret
        .data
        .weak absent
        .quad absent - 3
        .quad missing - 3
        .quad missing + 5
    """, "-shared", "-e", "_start")
    image = Path(scratch) / "application.dat"
    image.write_bytes(pack(app, reverse=True))
    doc = report(app)
    if report(image) != doc:
        raise ValueError("relocation reports differ by source")
    writes = [doc["bindings"][i] for i in doc["startup_writes"]]
    lazy, = [doc["bindings"][i] for i in doc["deferred_calls"]]
    if (lazy["symbol"] != "lazy" or lazy["decision"] != "deferred"
            or doc["required_identities"][lazy["required"]]["kind"] != "function" or not lazy["deferred"]
            or lazy["reason"] != "unresolved_symbol" or lazy["selected"] is not None):
        raise ValueError(lazy)
    weak, = [b for b in writes if b["symbol"] == "absent"]
    if (weak["decision"] != "weak_zero" or weak["addend"] != -3
            or weak["value"] != 0xfffffffffffffffd or weak["missing_evidence"] is not None):
        raise ValueError(weak)
    first, second = sorted((b for b in writes if b["symbol"] == "missing"), key=lambda b: b["target"])
    if second["target"] != first["target"] + 8 or [first["addend"], second["addend"]] != [-3, 5]:
        raise ValueError(writes)
    if first["required"] != second["required"]:
        raise ValueError("duplicate required identity")
    required = doc["required_identities"][first["required"]]
    for b in (first, second):
        evidence = doc["evidence_sets"][b["missing_evidence"]]
        if (b["decision"] != "rejected" or b["reason"] != "unresolved_symbol"
                or b["selected"] is not None or required["identifier"] != "missing"
                or required["kind"] is not None or "kind" not in evidence
                or "provider" not in evidence):
            raise ValueError(b)

    # Locate the sole JUMP_SLOT by its ELF64 r_offset and low r_info word.
    elf = app / "eboot.bin"
    data = bytearray(elf.read_bytes())
    key = struct.pack("<QI", lazy["target"] - doc["modules"][0]["bias"], 7)
    if data.count(key) != 1:
        raise ValueError("ambiguous JUMP_SLOT fixture")
    offset = (1 << 64) - 1
    struct.pack_into("<Q", data, data.index(key), offset)
    elf.write_bytes(data)
    overflow, = [b for b in report(app)["bindings"] if b["symbol"] == "lazy"]
    if (overflow["reason"] != "relocation_target_overflow" or overflow["decision"] != "rejected"
            or overflow["target"] is not None or overflow["offset"] != offset):
        raise ValueError(overflow)


def repeated(app, symbol, count, *, encoding="full", varying=False):
    assemble(app, Path(sys.argv[2]), "eboot.bin", f"""
        .text
        .global _start
        .type _start,@function
        _start: ret
        .data
        .set delta, 0
        .rept {count}
        .quad {symbol} + delta
        .set delta, delta + {int(varying)}
        .endr
    """, "-shared", "-e", "_start")
    doc = check_preflight(app)
    required, = doc["required_identities"]
    writes = doc["bindings"]
    if (required["identifier"] != symbol or len(writes) != count
            or doc["startup_writes"] != list(range(count)) or doc["deferred_calls"]):
        raise ValueError("incomplete repeated binding inventory")
    if encoding != "full":
        diagnostic, = doc["diagnostics"]
        expected = dict(decision="rejected", required=0, selected=None, missing_evidence=0)
        if encoding == "shared_addend":
            expected["addend"] = 0
        if diagnostic != expected:
            raise ValueError(diagnostic)
    elif "diagnostics" in doc:
        raise ValueError("unexpected compact report")
    for i, b in enumerate(writes):
        if encoding != "full" and b["diagnostic"] != 0:
            raise ValueError(b)
        if b["required"] != 0 or b["addend"] != (i if varying else 0):
            raise ValueError(b)
        if (b["module"] != "eboot.bin" or b["deferred"] or b["symbol"] != symbol or b["type"] != 1
                or "offset" in b or b["target"] != writes[0]["target"] + 8 * i):
            raise ValueError(b)
    return doc


with tempfile.TemporaryDirectory() as scratch:
    app = Path(scratch)
    (app / "sce_sys").mkdir()
    (app / "sce_sys/param.json").write_text("{}")
    doc = repeated(app, "_start", 50000)
    selected, = doc["selected_providers"]
    if (selected["identity"]["identifier"] != "_start" or doc["evidence_sets"]
            or doc["blockers"] != ["backend_unqualified"]):
        raise ValueError("unexpected repeated binding metadata")
    for b in doc["bindings"]:
        if (b["decision"] != "bound" or b["selected"] != 0
                or b["value"] != selected["address"] or b["missing_evidence"] is not None):
            raise ValueError(b)

    for symbol, count, encoding, varying in (
        ("missing", 60000, "full", False),
        ("optional_handler", 60000, "compact", False),
        ("optional_handler", 60000, "compact", True),
        ("missing", 65536, "compact", False),
        ("optional_handleroptional_handler", 65536, "shared_addend", False),
    ):
        doc = repeated(app, symbol, count, encoding=encoding, varying=varying)
        evidence, = doc["evidence_sets"]
        blocker = f"eboot.bin:unresolved_symbol:1:{symbol}"
        if (set(evidence) != {"provider", "module", "version", "kind"} or doc["selected_providers"]
                or doc["blockers"] != [blocker] * count + ["backend_unqualified"]):
            raise ValueError("incomplete unresolved binding evidence or blockers")
        for b in doc["bindings"]:
            if (b["decision"] != "rejected" or b["reason"] != "unresolved_symbol"
                    or b["provider"] or b["value"] != 0
                    or b["selected"] is not None or b["missing_evidence"] != 0):
                raise ValueError(b)


with tempfile.TemporaryDirectory() as scratch:
    app = Path(scratch)
    (app / "sce_sys").mkdir()
    (app / "sce_sys/param.json").write_text("{}")
    make_typed(app, Path(sys.argv[2]))
    (app / "hidden-guest").rename(app / "eboot.bin")
    doc = check_preflight(app)
    hidden, = doc["bindings"]
    if (hidden["symbol"] != "_start" or hidden["decision"] != "rejected"
            or hidden["reason"] != "unsupported_local_definition" or hidden["provider"]
            or hidden["selected"] is not None or hidden["missing_evidence"] is not None
            or doc["evidence_sets"]):
        raise ValueError(hidden)


# Distinct imports share provenance and stop policy, but retain their own
# ELF symbol indices and relocation decisions. Read the indices from .rela.plt.
with tempfile.TemporaryDirectory() as scratch:
    app = Path(scratch)
    (app / "sce_sys").mkdir()
    (app / "sce_sys/param.json").write_text("{}")
    count = 41000
    calls = "".join(f"call work{i}@PLT\n" for i in range(count))
    assemble(app, Path(sys.argv[2]), "eboot.bin", ".text\n.global _start\n_start:\n" + calls + "ret\n",
             "-shared", "-e", "_start")
    doc = check_preflight(app)
    if (doc["deferred_calls"] != list(range(count)) or doc["startup_writes"]
            or len(doc["required_identities"]) != count or len(doc["provenance"]) != 1
            or doc["blockers"] != ["backend_unqualified"]):
        raise ValueError("incomplete distinct lazy imports")
    elf = (app / "eboot.bin").read_bytes()
    shoff, = struct.unpack_from("<Q", elf, 40)
    sections, = struct.unpack_from("<H", elf, 60)
    offset, = [struct.unpack_from("<Q", elf, h + 24)[0]
               for h in range(shoff, shoff + sections * 64, 64)
               if struct.unpack_from("<I", elf, h + 4)[0] == 4]  # SHT_RELA
    for i, binding in enumerate(doc["bindings"]):
        target, info, addend = struct.unpack_from("<QQq", elf, offset + i * 24)
        required = doc["required_identities"][binding["required"]]
        if (binding["target"] != target + doc["modules"][0]["bias"] or binding["addend"] != addend
                or required["symbol_index"] != info >> 32 or binding["reason"] != "unresolved_symbol"
                or binding["symbol"] != f"work{i}"):
            raise ValueError("lost distinct lazy import")
