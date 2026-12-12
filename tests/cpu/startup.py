"""Generated-only process with one dependency and three ordered initializers."""
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "loader"))
from plan import assemble, library


with tempfile.TemporaryDirectory() as scratch:
    root = Path(scratch)
    llvm = Path(sys.argv[2])
    library(root, llvm, "first.so", """
        .text
        .global first, lookup
        .type first,@function
        first:
            cmpl $3, %fs:0
            jne fail
            cmpl $0, %fs:4
            jne fail
            movl $5, %fs:4
            ret
        .type lookup,@function
        lookup:
            movl %fs:4, %eax
            ret
        fail: ud2
    """, "-init", "first")
    assemble(root, llvm, "main", """
        .text
        .global _start
        _start:
            int3
            call *lookup@GOTPCREL(%rip)
            int3
            ud2
        second:
            cmpl $5, %fs:4
            jne fail
            addl $2, %fs:4
            ret
        third:
            cmpl $7, %fs:4
            jne fail
            imull $6, %fs:4, %eax
            movl %eax, %fs:4
            movl $23, %r11d
            movl $11, %edi
            ret
        fail: ud2
        .section .init_array,"aw",@init_array
        .p2align 3
        .quad second, third
        .section .tdata,"awT",@progbits
        .long 3
        .section .tbss,"awT",@nobits
        .zero 4
    """, "-pie", "-Ttext=0x2000", "first.so")
    assemble(root, llvm, "invalid", """
        .text
        .global _start
        _start: int3
        .data
        object: .quad 0
        .section .init_array,"aw",@init_array
        .p2align 3
        .quad object
    """, "-pie")
    library(root, llvm, "trap.so", """
        .text
        .global first, lookup
        .type first,@function
        first: int3
        .type lookup,@function
        lookup: ret
    """, "-init", "first", "-soname", "first.so")
    sys.exit(subprocess.run([sys.argv[1], root], timeout=5).returncode)
