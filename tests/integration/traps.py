"""Generate a repeated import and two competing PLT slots."""
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "loader"))
from plan import assemble


with tempfile.TemporaryDirectory() as scratch:
    root = Path(scratch)
    llvm = Path(sys.argv[2])
    flags = ("-pie", "-E", "--unresolved-symbols=ignore-all")
    assemble(root, llvm, "mixed", """
        .text
        .global _start
        _start:
            cmpq $0x70000000, pointer(%rip)
            jne fail
            call work@PLT
        fail: ud2
        .data
        pointer: .quad work
    """, *flags, "-z", "now")
    calls = """
        .text
        .global _start
        _start:
            call work@PLT
            call other@PLT
            ud2
    """
    assemble(root, llvm, "pair", calls, *flags, "-z", "lazy")
    # ET_DYN loads at bias 0x800000. Occupy the first lazy trap page.
    assemble(root, llvm, "occupied", calls, *flags, "-z", "lazy", "--image-base=0x70800000")
    sys.exit(subprocess.run([sys.argv[1], root], timeout=5).returncode)
