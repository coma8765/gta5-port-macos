"""Use the same provider substitution for real ELF calls and fixture B's dispatcher."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "loader"))
from plan import make_calls


def check(app, expected):
    doc = json.loads(subprocess.check_output([sys.argv[1], "check", app, "--json"], timeout=5))
    call, = [b for b in doc["bindings"] if b["symbol"] == "work" and b["type"] == 7]
    if call["reason"] != expected or call["deferred"]:
        raise ValueError(call)
    if expected:
        if expected not in doc["reason"] or call["provider"]:
            raise ValueError(doc["blockers"])
    elif doc["blockers"] != ["backend_unqualified"] or call["provider"] != "libfixture.so":
        raise ValueError(doc["blockers"])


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
