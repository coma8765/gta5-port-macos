"""Generated ELF startup, initializer identity, ordering and layout probes."""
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
    # A dependency DT_INIT writes TLS before the main array. The entry
    # verifies those effects and the shared process ABI before its lazy call.
    assemble(root, llvm, "bounded", """
        .text
        .global _start
        _start:
            cmpq %rsp, %rdi
            jne fail
            cmpq $1, (%rdi)
            jne fail
            call *lookup@GOTPCREL(%rip)
            cmp $42, %eax
            jne fail
            pushq $123
            jmp invoke
        fail: ud2
        second:
            cmpl $5, %fs:4
            jne fail
            movl $42, %fs:4
            ret
        .org 256
        invoke: call work@PLT
            ud2
        .section .init_array,"aw",@init_array
        .quad second
        .section .tdata,"awT",@progbits
        .long 3
        .section .tbss,"awT",@nobits
        .zero 4
    """, "-pie", "-E", "-Ttext=0x2000", "first.so", "-z", "lazy",
        "--unresolved-symbols=ignore-all")
    library(root, llvm, "early.so", """
        .text
        .global first, lookup
        .type first,@function
        first: call early@PLT
            ud2
        .type lookup,@function
        lookup: ret
    """, "-init", "first", "-soname", "first.so", "-z", "lazy")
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
    # A byte encoding RET in an RX segment is still a data export. The
    # earlier INT3 must never run, even when a later slot is invalid.
    for name, kind, slot in (("object", "object", "candidate"),
                             ("interior", "function", "candidate + 1")):
        assemble(root, llvm, name, f"""
            .text
            .global _start, candidate
            .type _start,@function
            _start: int3
            .type candidate,@{kind}
            candidate: nop
                       ret
            .section .init_array,"aw",@init_array
            .quad _start, {slot}
        """, "-shared", "-e", "_start")

    # PIE binds the local array slot with R_X86_64_RELATIVE. Keep the
    # dynamic definition visible for both that path and direct DT_INIT.
    for kind in ("object", "function"):
        source = f"""
            .text
            .global _start, candidate
            _start:
                movl marker(%rip), %eax
                int3
            .type candidate,@{kind}
            candidate:
                incl marker(%rip)
                ret
            .data
            marker: .long 41
        """
        flags = ("-pie", "-E", "-Ttext=0x2000")
        if kind == "object":
            assemble(root, llvm, "direct-alias", source + """
                .global alias
                .set alias, candidate
                .type alias,@function
            """, *flags, "-init", "candidate")
        assemble(root, llvm, "direct-" + kind, source, *flags, "-init", "candidate")
        assemble(root, llvm, "relative-" + kind, source + """
            .section .init_array,"aw",@init_array
            .quad candidate
        """, *flags)

    for name in ("a.so", "c.so"):
        library(root, llvm, name, ".text\nret")
    library(root, llvm, "b.so", """
        .text
        .global finish
        .type finish,@function
        finish:
            movq %fs:0, %rax
            cmpl $7, (%rax)
            jne fail
            movl $42, (%rax)
            ret
        fail: ud2
    """)
    # The main DT_INIT must run before its array. Both follow a relocated
    # pointer in the main TLS template, including in the dependency function.
    assemble(root, llvm, "two", """
        .text
        .global _start, begin
        _start:
            movl value(%rip), %eax
            int3
        begin:
            movq %fs:0, %rax
            addl $4, (%rax)
            ret
        .data
        value: .long 3
        .section .tdata,"awT",@progbits
        .quad value
        .section .init_array,"aw",@init_array
        .quad finish
    """, "-pie", "-init", "begin", "-Ttext=0x2000", "a.so", "b.so")
    # PIE bias places this entry on the usual upper stack page.
    assemble(root, llvm, "three", """
        .text
        .global _start
        _start: int3
    """, "-pie", "-Ttext=0x7f7ef000", "a.so", "b.so", "c.so")
    assemble(root, llvm, "spin", """
        .text
        .global _start, spin
        _start: int3
        spin: jmp spin
    """, "-pie", "-init", "spin")
    sys.exit(subprocess.run([sys.argv[1], root], timeout=5).returncode)
