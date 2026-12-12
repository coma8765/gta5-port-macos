"""Generate a native-style entry that owns its initializer and calls a PLT slot."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "loader"))
from plan import assemble


def make_native(root, llvm):
    assemble(root, llvm, "eboot.bin", """
        .text
        .global _start, begin
        _start:
            push %rbp
            mov %rsp, %rbp
            push %r15
            push %r14
            push %rbx
            push %rax
            mov (%rdi), %r14d
            mov %rsi, %rbx
            lea 8(%rdi), %r15
            call probe@PLT
            mov %rbx, %rdi
            call check_callback
            lea marker(%rip), %rdi
            call check_marker
            call begin
            mov marker(%rip), %eax
            int3
            ud2
        check_callback:
            cmp $0x70000001, %rdi
            jne fail
            cmp $2, %r14d
            jne fail
            mov (%r15), %rax
            cmpb $'a', (%rax)
            jne fail
            mov %fs:0, %rax
            cmp $0x60000000, %rax
            jne fail
            ret
        check_marker:
            cmpl $0, (%rdi)
            jne fail
            ret
        begin:
            incl marker(%rip)
            ret
        fail:
            ud2
        .data
        marker: .long 0
    """, "-pie", "-Ttext=0x2000", "-init", "begin", "-z", "lazy",
             "--unresolved-symbols=ignore-all")
    path = root / "eboot.bin"
    data = bytearray(path.read_bytes())
    struct.pack_into("<H", data, 7, 0x209)
    struct.pack_into("<H", data, 16, 0xfe10)
    path.write_bytes(data)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as scratch:
        root = Path(scratch)
        make_native(root, Path(sys.argv[2]))
        sys.exit(subprocess.call([sys.argv[1], root / "eboot.bin"]))
