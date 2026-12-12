"""Generate a native-style entry that owns its initializer and calls a PLT slot."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "loader"))
from plan import assemble, library


def libc_imports(data):
    # Use the two spare DT_NEEDED slots for the native descriptors. Both
    # reference the string "libc" in the dynamically linked string table.
    phoff, = struct.unpack_from("<Q", data, 32)
    count, = struct.unpack_from("<H", data, 56)
    dynamic, = (struct.unpack_from("<Q", data, h + 8)[0]
                for h in range(phoff, phoff + count * 56, 56)
                if struct.unpack_from("<I", data, h)[0] == 2)
    assert all(struct.unpack_from("<Q", data, dynamic + i * 16)[0] == 1 for i in range(3))
    offset, = struct.unpack_from("<Q", data, dynamic + 24)
    struct.pack_into("<QQ", data, dynamic + 16, 0x61000045, 4 << 48 | 0x101 << 32 | offset)
    struct.pack_into("<QQ", data, dynamic + 32, 0x61000049, 3 << 48 | 1 << 32 | offset)
    return data.replace(b"FirstImportXXXX", b"bzQExy189ZI#D#E").replace(
        b"ExitHandlerXXXX", b"8G2LB+A3rzg#D#E")


def make_native(root, llvm, libc=False):
    flags = []
    if libc:
        deps = ("libc.prx", "libc", "spare")
        for dep in deps:
            library(root, llvm, dep, ".text\nret")
        flags = ["--no-as-needed", *deps]
    assemble(root, llvm, "eboot.bin", f"""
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
            call {"FirstImportXXXX" if libc else "probe"}@PLT
            mov %rbx, %rdi
            call {"ExitHandlerXXXX@PLT" if libc else "check_callback"}
            lea {"exit_callback" if libc else "marker"}(%rip), %rdi
            call {"ExitHandlerXXXX@PLT" if libc else "check_marker"}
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
        exit_callback:
            ret
        begin:
            incl marker(%rip)
            ret
        fail:
            ud2
        .data
        marker: .long 0
    """, "-pie", "-Ttext=0x2000", "-init", "begin", "-z", "lazy",
             "--unresolved-symbols=ignore-all", *flags)
    path = root / "eboot.bin"
    data = bytearray(path.read_bytes())
    struct.pack_into("<H", data, 7, 0x209)
    struct.pack_into("<H", data, 16, 0xfe10)
    path.write_bytes(libc_imports(data) if libc else data)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as scratch:
        root = Path(scratch)
        make_native(root, Path(sys.argv[2]), sys.argv[3:] == ['--libc'])
        sys.exit(subprocess.call([sys.argv[1], root / "eboot.bin"]))
