"""Build a transitive ELF graph independently of the production parser."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

test, fixtures, llvm = sys.argv[1:]


def library(root, name, source, *flags):
    subprocess.run(["/usr/bin/clang", "-target", "x86_64-unknown-none-elf", "-x", "assembler",
                    "-c", "-", "-o", "source.o"], cwd=root, input=source, text=True, check=True)
    subprocess.run([Path(llvm) / "ld.lld", "-shared", "-soname", name, "-o", name, "source.o",
                    *flags], cwd=root, check=True)
    # Leave the program headers and dynamic tables as the only layout information.
    data = bytearray((root / name).read_bytes())
    struct.pack_into("<Q", data, 40, 0)
    struct.pack_into("<HHH", data, 58, 0, 0, 0)
    (root / name).write_bytes(data)


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    library(root, "child.so", """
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
    library(root, "libfixture.so", """
        .text
        .global fixture_error
        .type fixture_error,@function
        fixture_error:
            call work@PLT
            call lazy@PLT
            ret
    """, "child.so")
    subprocess.run([test, fixtures, tmp], check=True)
