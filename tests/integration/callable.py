"""Use the same provider substitution for real ELF calls and fixture B's dispatcher."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "loader"))
from plan import assemble, make_calls

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "content"))
from parity import pack


def report(app):
    return json.loads(subprocess.check_output([sys.argv[1], "check", app, "--json"], timeout=5))


def check(app, expected):
    doc = report(app)
    call, = [b for b in doc["bindings"] if b["symbol"] == "work" and b["type"] == 7]
    if call["reason"] != expected or call["deferred"]:
        raise ValueError(call)
    if call["required"]["identifier"] != "work" or call["required"]["kind"] != "function":
        raise ValueError(call)
    if expected:
        if call["decision"] != "rejected" or call["selected"] is not None:
            raise ValueError(call)
        if expected not in doc["reason"] or call["provider"]:
            raise ValueError(doc["blockers"])
    elif doc["blockers"] != ["backend_unqualified"] or call["provider"] != "libfixture.so":
        raise ValueError(doc["blockers"])
    else:
        selected = call["selected"]
        if (call["decision"] != "bound" or selected["source"] != "guest"
                or selected["address"] != call["value"] or call["missing_evidence"]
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
            or lazy["required"]["kind"] != "function" or not lazy["deferred"]
            or lazy["reason"] != "unresolved_symbol" or lazy["selected"] is not None):
        raise ValueError(lazy)
    weak, = [b for b in writes if b["symbol"] == "absent"]
    if (weak["decision"] != "weak_zero" or weak["addend"] != -3
            or weak["value"] != 0xfffffffffffffffd or weak["missing_evidence"]):
        raise ValueError(weak)
    first, second = sorted((b for b in writes if b["symbol"] == "missing"), key=lambda b: b["target"])
    if second["target"] != first["target"] + 8 or [first["addend"], second["addend"]] != [-3, 5]:
        raise ValueError(writes)
    for b in (first, second):
        if (b["decision"] != "rejected" or b["reason"] != "unresolved_symbol"
                or b["selected"] is not None or b["required"]["identifier"] != "missing"
                or b["required"]["kind"] is not None or "kind" not in b["missing_evidence"]
                or "provider" not in b["missing_evidence"]):
            raise ValueError(b)
