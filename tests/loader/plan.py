"""Build a transitive ELF graph independently of the production parser."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def assemble(root, llvm, name, source, *flags):
    with tempfile.NamedTemporaryFile(suffix=".o") as obj:
        subprocess.run(["/usr/bin/clang", "-target", "x86_64-unknown-none-elf", "-x", "assembler",
                        "-c", "-", "-o", obj.name], cwd=root, input=source, text=True, check=True)
        subprocess.run([Path(llvm) / "ld.lld", "-o", name, obj.name, *flags], cwd=root, check=True)


def strip_sections(root, name):
    # Leave the program headers and dynamic tables as the only layout information.
    data = bytearray((root / name).read_bytes())
    struct.pack_into("<Q", data, 40, 0)
    struct.pack_into("<HHH", data, 58, 0, 0, 0)
    (root / name).write_bytes(data)


def library(root, llvm, name, source, *flags):
    assemble(root, llvm, name, source, "-shared", "-soname", name, *flags)


def make_calls(root, llvm):
    """A callable provider and an object provider with the same SONAME."""
    llvm = Path(llvm).resolve()
    assemble(root, llvm, "object.so", """
        .data
        .global work, fixture_error, optional
        .type work,@object
        .type fixture_error,@object
        .type optional,@object
        work: .quad 1
        fixture_error: .quad 2
        optional: .quad 3
    """, "-shared", "-soname", "libfixture.so")
    library(root, llvm, "libfixture.so", """
        .text
        .global work, fixture_error
        .type work,@function
        .type fixture_error,@function
        work: ret
        fixture_error: ret
    """)
    assemble(root, llvm, "eboot.bin", """
        .text
        .global _start
        _start:
            call work@PLT
            ret
    """, "-pie", "-z", "now", "libfixture.so")


def generate(root, llvm):
    calls = root / "calls"
    calls.mkdir()
    make_calls(calls, llvm)
    # Distinguish symbol kind from backing permissions independently.
    for name, section, kind in (("text-object.so", ".text", "object"),
                                ("data-function.so", ".data", "function")):
        assemble(calls, llvm, name, f"""
            {section}
            .global work
            .type work,@{kind}
            work: .byte 0
        """, "-shared", "-soname", "libfixture.so")
    for name, binding in (("weak", ".weak"), ("strong", ".global")):
        assemble(calls, llvm, name, f"""
            .text
            .global _start
            {binding} optional
            _start:
                mov optional@GOTPCREL(%rip), %rax
                ret
            .data
            .quad optional + 3
        """, "-pie", "object.so")
    library(root, llvm, "child.so", """
        .text
        .global work
        .type work,@function
        work: ret
        .data
        .quad service + 3
        .quad work
        .bss
        .space 128
    """, "--hash-style=gnu")
    library(root, llvm, "libfixture.so", """
        .text
        .global fixture_error
        .type fixture_error,@function
        fixture_error:
            call work@PLT
            call lazy@PLT
            ret
    """, "child.so")
    for name in ("libfixture.so", "child.so"):
        strip_sections(root, name)


if __name__ == "__main__":
    test, fixtures, llvm = sys.argv[1:]
    with tempfile.TemporaryDirectory() as tmp:
        generate(Path(tmp), Path(llvm))
        subprocess.run([test, fixtures, tmp], check=True)
