"""Indirect calls whose data relocations are valid until instruction fetch."""
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "loader"))
from plan import assemble, library


with tempfile.TemporaryDirectory() as scratch:
    root = Path(scratch)
    llvm = Path(sys.argv[2])
    # LLD copies the provider type into the import. Link against STT_NOTYPE,
    # then substitute the STT_OBJECT dependency before loading.
    library(root, llvm, "work.so", ".data\n.global work\nwork: .quad 1")
    assemble(root, llvm, "got", """
        .text
        .global _start
        _start:
            call *work@GOTPCREL(%rip)
            ud2
    """, "-pie", "work.so")
    library(root, llvm, "work.so", """
        .data
        .global work
        .type work,@object
        work: .quad 1
    """)
    assemble(root, llvm, "pointer", """
        .text
        .global _start
        _start:
            call *pointer(%rip)
            ud2
        .data
        pointer: .quad work
    """, "-shared", "-e", "_start")
    sys.exit(subprocess.run([sys.argv[1], root], timeout=5).returncode)
