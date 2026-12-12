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
    for symbol, nid in ((b"FirstImportXXXX", b"bzQExy189ZI#D#E"),
                        (b"ExitHandlerXXXX", b"8G2LB+A3rzg#D#E"),
                        (b"FillServiceXXXX", b"8zTFvBIAIN8#D#E")):
        data = data.replace(symbol, nid)
    return data


def make_native(root, llvm, libc=False, constructors=False):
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
        .if {int(libc)}
            mov %r14d, %edi
            mov %r15, %rsi
            xor %edx, %edx
            call guest_main
            ud2
        guest_main:
            cmp $1, %edi
            jne bad_args
            test %edx, %edx
            jne bad_args
            mov (%rsi), %rax
            cmpb $'e', (%rax)
            jne bad_args
            cmpq $0, 8(%rsi)
            jne bad_args
        .if {int(constructors)}
            jmp main_fills
        .else
            incl marker(%rip)
            ud2
        .endif
        bad_args:
            int3
            # Keep exit_callback and begin at the same offsets in both variants.
            .org 0x69, 0x90
        .else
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
        .endif
        exit_callback:
            ret
        begin:
        .if {int(constructors)}
            push %rbx
            sub $16, %rsp
            lea ctor_one(%rip), %rax
            lea ctor_two(%rip), %rbx
            jmp invoke
        fail:
            ud2
            .org 0x90, 0x90
        invoke:
            call *%rax
            test %rbx, %rbx
            jz done
            mov %rbx, %rax
            xor %ebx, %ebx
            jmp invoke
        done:
            add $16, %rsp
            pop %rbx
            ret
            .org 0xb0, 0x90
        ctor_one:
            sub $8, %rsp
            mov $0x62000000, %edi
            mov $0x11, %esi
            mov $1, %edx
            call FillServiceXXXX@PLT
            add $8, %rsp
            cmp $0x62000000, %rax
            jne fail
            ret
            .org 0xe0, 0x90
        ctor_two:
            cmpb $0x11, 0x62000000
            jne fail
            movb $0x22, 0x62000001
            ret
            .org 0x100, 0x90
        main_fills:
            sub $8, %rsp
            mov $0x62000011, %edi
            xor %esi, %esi
            mov $3, %edx
            call FillServiceXXXX@PLT
            mov $0x6200001a, %edi
            xor %esi, %esi
            mov $5, %edx
            call FillServiceXXXX@PLT
            add $8, %rsp
            ret
        .else
            incl marker(%rip)
            ret
        fail:
            ud2
        .endif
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
        libc = sys.argv[3:] == ["--libc"]
        make_native(root, Path(sys.argv[2]), libc)
        command = [sys.argv[1], root / "eboot.bin"]
        status = subprocess.call(command)
        if status == 0 and libc:
            make_native(root, Path(sys.argv[2]), libc=True, constructors=True)
            status = subprocess.call([*command, "--constructors"])
        sys.exit(status)
