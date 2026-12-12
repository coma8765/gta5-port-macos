"""Generate only original freestanding tests. No SDK or host startup objects."""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
VERSIONS = {"clang": "Apple clang version 21.0.0 (clang-2100.1.1.101)",
            "ld.lld": "LLD 12.0.8 ", "llvm-readobj": "LLVM version 12.0.8git",
            "llvm-objcopy": "LLVM version 12.0.8git"}


def generate(root, tools):
    def run(name, *args):
        return subprocess.check_output([tools[name], *args], cwd=root, text=True)

    for name in ("A", "B", "C", "service"):
        run("clang", "-target", "x86_64-unknown-none-elf", "-c", HERE / (name + ".S"),
            "-o", name + ".o")
    run("ld.lld", "-Ttext=0x400000", "-o", "A.elf", "A.o")
    (root / "B").mkdir(exist_ok=True)
    run("ld.lld", "-shared", "-soname", "libfixture.so", "-o", "B/libfixture.so", "service.o")
    run("ld.lld", "-pie", "-o", "B.elf", "B.o", "B/libfixture.so")
    run("ld.lld", "-shared", "-e", "_start", "-o", "C.elf", "C.o")
    run("llvm-objcopy", "-O", "binary", "-j", ".text", "B/libfixture.so", "service.bin")
    # Same implementation and SONAME, different dynamic export. Keep service.bin intact.
    run("clang", "-target", "x86_64-unknown-none-elf", "-Dfixture_error=wrong_export",
        "-c", HERE / "service.S", "-o", "wrong.o")
    run("ld.lld", "-shared", "-soname", "libfixture.so", "-o", "wrong.so", "wrong.o")
    expected = json.loads((HERE / "expected.json").read_text())
    # C checks its own results and runs only through the mapped session.
    expected["C"] = {"entry": 0x1280, "calls": ["test.read"]}
    outputs = ["service.bin", "B/libfixture.so", "wrong.so"]
    for name, spec in expected.items():
        elf = name + ".elf"
        info = run("llvm-readobj", "--file-headers", "--program-headers", "--relocations",
                   "--needed-libs", "--dyn-symbols", elf)
        checks = ["Format: elf64-x86-64", f"Entry: 0x{spec['entry']:X}\n", "Type: PT_LOAD"]
        if name == "B":
            checks.extend(["R_X86_64_RELATIVE", "Type: PT_TLS", "libfixture.so"])
        if name == "C":
            checks.append("R_X86_64_GLOB_DAT fixture_read 0x0")
            if info.count("R_X86_64_") != 1:
                raise ValueError(info)
            symbols = info.partition("DynamicSymbols [")[2].split("Symbol {")[1:]
            records = [symbol.partition("}")[0] for symbol in symbols]
            imports = [record for record in records if "Name: fixture_read (" in record]
            if (len(imports) != 1 or "Type: Function (" not in imports[0]
                    or "Section: Undefined (" not in imports[0]):
                raise ValueError("expected fixture_read to be an undefined function")
        if not all(item in info for item in checks):
            raise ValueError(info)
        run("llvm-objcopy", "-O", "binary", "-j", ".text", elf, name + ".bin")
        app = root / name
        (app / "sce_sys").mkdir(parents=True, exist_ok=True)
        if name == "C":
            (app / "input.bin").write_bytes(b"ABCDEVWXYZ")
            outputs.append("C/input.bin")
        (app / "sce_sys/param.json").write_text(json.dumps({"entry": "eboot.bin",
                                                            "test_nids": spec["calls"]}))
        data = (root / elf).read_bytes()
        if name == "B":
            header = struct.pack("<8sQQ", b"TESTWR01", 256, len(data))
            data = (header + b"test.error\0").ljust(256, b"\0") + data
        (app / "eboot.bin").write_bytes(data)
        outputs.extend([elf, name + ".bin", name + "/eboot.bin", name + "/sce_sys/param.json"])
    (root / "bad").mkdir(exist_ok=True)
    (root / "bad/eboot.bin").write_bytes((root / "B/eboot.bin").read_bytes()[:-1])
    return {p: hashlib.sha256((root / p).read_bytes()).hexdigest()
            for p in outputs + ["bad/eboot.bin"]}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("output", type=Path)
    parser.add_argument("llvm", type=Path)
    parser.add_argument("--compare", action="store_true")
    args = parser.parse_args()
    tools = {t: Path("/usr/bin/clang") if t == "clang" else args.llvm.resolve() / t for t in VERSIONS}
    for t, version in VERSIONS.items():
        if version not in subprocess.check_output([tools[t], "--version"], text=True):
            raise RuntimeError(f"{tools[t]} requires {version}")
    args.output.mkdir(parents=True, exist_ok=True)
    if args.compare:
        with tempfile.TemporaryDirectory() as tmp:
            hashes = generate(Path(tmp), tools)
            if hashes != json.loads((args.output / "hashes.json").read_text()) or any(
                    hashlib.sha256((args.output / p).read_bytes()).hexdigest() != h
                    for p, h in hashes.items()):
                raise RuntimeError("fixture digest mismatch")
    else:
        hashes = generate(args.output, tools)
        (args.output / "hashes.json").write_text(json.dumps(hashes, indent=2, sort_keys=True))
    print(json.dumps(dict(schema_version=1, track="fixtures", status="pass", reason="ok",
                          last_stage="compared" if args.compare else "generated", versions=VERSIONS)))


if __name__ == "__main__":
    main()
