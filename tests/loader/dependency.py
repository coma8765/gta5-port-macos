"""Only a dependency contains an unsupported R_X86_64_64 relocation."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

probe, fixtures, llvm = sys.argv[1:]
with tempfile.TemporaryDirectory() as tmp:
    app = Path(tmp)
    shutil.copyfile(Path(fixtures) / "B/eboot.bin", app / "eboot.bin")
    subprocess.run(["/usr/bin/clang", "-target", "x86_64-unknown-none-elf",
                    "-x", "assembler", "-c", "-", "-o", "child.o"], cwd=app,
                   input=".text\n.global fixture_error\nfixture_error: ret\n.data\n.quad fixture_error\n",
                   text=True, check=True)
    subprocess.run([Path(llvm) / "ld.lld", "-shared", "-soname", "libfixture.so",
                    "child.o", "-o", "libfixture.so"], cwd=app, check=True)
    report = json.loads(subprocess.check_output([probe, app], timeout=5))
    if (report["unresolved"] or report["relocation_counts"] != {"8": 1}
            or report["reason"] != "unsupported_relocation"
            or report["relocation_blocker"] != {"module": "libfixture.so", "type": 1}):
        raise ValueError(report)
