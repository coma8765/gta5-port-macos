"""Exercise only the generated test ABI. Never dispatch a private program."""
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

# Reuse the signed probe's host capability check before Unicorn initializes its JIT.
if len(sys.argv) == 5:
    smoke = subprocess.run([sys.argv[4], "smoke"], timeout=5, stdout=subprocess.DEVNULL)
    if smoke.returncode == 77:
        sys.exit(77)
    smoke.check_returncode()

from unicorn import Uc, UC_ARCH_X86, UC_MODE_64, UC_HOOK_INTR, UC_PROT_READ, UC_PROT_EXEC
from unicorn.x86_const import (UC_X86_REG_RSP, UC_X86_REG_EAX, UC_X86_REG_FS_BASE,
                               UC_X86_REG_RIP, UC_X86_REG_R11, UC_X86_REG_EDI)

probe, root, readobj = sys.argv[1], Path(sys.argv[2]), sys.argv[3]
expected = json.loads((Path(__file__).resolve().parents[2] / "tools/fixtures/expected.json").read_text())


def check(ok, detail):
    if not ok:
        raise ValueError(detail)


class MissingExport(ValueError):
    pass


def bind_error(cpu, library):
    # The pinned LLVM 12 reader exposes GNU text. Accept only the fixture's
    # single defined, global function and a file-backed executable LOAD.
    data = library.read_bytes()
    info = subprocess.check_output([readobj, "--elf-output-style=GNU", "--dyn-symbols",
                                    "--program-headers", "-"], input=data, timeout=5)
    rows = [line.split() for line in info.decode().splitlines()]
    symbols = [row for row in rows if len(row) == 8 and row[3:6] == ["FUNC", "GLOBAL", "DEFAULT"]
               and row[6].isdigit() and row[7] == "fixture_error"]
    if not symbols:
        raise MissingExport("missing fixture_error export")
    check(len(symbols) == 1, "ambiguous fixture_error")
    address, size = int(symbols[0][1], 16), int(symbols[0][2])
    for row in rows:
        if row[:1] != ["LOAD"] or row[6:-1] != ["R", "E"]:
            continue
        offset, vaddr, length = (int(row[i], 16) for i in (1, 2, 4))
        if vaddr <= address and size > 0 and address + size <= vaddr + length:
            check(offset + length <= len(data) and (vaddr & 4095) + length <= 4096,
                  "expected a single page of service text")
            base = 0x50000000
            cpu.mem_map(base + (vaddr & ~4095), 4096, UC_PROT_READ | UC_PROT_EXEC)
            cpu.mem_write(base + vaddr, data[offset:offset + length])
            return base + address
    raise ValueError("unbacked fixture_error")


def execute(name, app):
    spec = expected[name]
    plan = json.loads(subprocess.check_output([probe, app], timeout=5))
    check(plan["entry"] == spec["entry"] and plan["dependencies"] == spec["dependencies"]
          and not plan["unresolved"] and plan["reason"] == "backend_unqualified"
          and not plan["relative_omitted"], plan)
    data = (app / "eboot.bin").read_bytes()
    bias = spec["bias"]
    entry = bias + plan["entry"]
    cpu = Uc(UC_ARCH_X86, UC_MODE_64)
    for s in plan["segments"]:
        start = bias + s["vaddr"]
        page = start & ~4095
        flags = s["flags"]
        prot = (flags & 4) >> 2 | (flags & 2) | (flags & 1) << 2
        cpu.mem_map(page, (start - page + s["memsz"] + 4095) & ~4095, prot)
        cpu.mem_write(start, data[s["offset"]:s["offset"] + s["filesz"]])
    raw = (root / (name + ".bin")).read_bytes()
    check(cpu.mem_read(entry, len(raw)) == raw, "raw and mapped code differ")
    for rel in plan["relative"]:
        cpu.mem_write(bias + rel["vaddr"], struct.pack("<Q", bias + rel["addend"]))
    tls = plan["tls"]
    if tls:
        cpu.mem_map(0x60000000, 4096, 3)
        cpu.mem_write(0x60000000, data[tls["offset"]:tls["offset"] + tls["filesz"]])
        cpu.reg_write(UC_X86_REG_FS_BASE, 0x60000000)
    sp = plan["stack_pointer"]
    check(sp % 16 == 0 and plan["stack_words"] == [0] * 6, "initial stack")
    cpu.mem_map(sp & ~4095, 4096, 3)
    cpu.mem_write(sp, struct.pack("<6Q", *plan["stack_words"]))
    cpu.reg_write(UC_X86_REG_RSP, sp)
    calls = []
    nids = json.loads((app / "sce_sys/param.json").read_text())["test_nids"]
    if plan["module_kind"] == "test_wrapper":
        check(data[24:plan["elf_offset"]].split(b"\0", 1)[0].decode() == nids[0],
              "wrapper identifier mismatch")

    def interrupt(uc, vector, _):
        check(vector == 3 and uc.reg_read(UC_X86_REG_RIP) == entry + spec["trap"] + 1,
              "unexpected service PC or interrupt")
        calls.append(nids[0])
        uc.emu_stop()

    cpu.hook_add(UC_HOOK_INTR, interrupt)
    cpu.emu_start(entry, entry + len(raw), timeout=500000, count=32)
    value = cpu.reg_read(UC_X86_REG_EAX)
    check(calls == spec["calls"] and value == spec["eax"], (name, calls, value))
    report = dict(schema_version=1, track="startup", status="pass", reason="ok",
                  last_stage="service_exit", fixture=name, calls=calls, eax_at_exit=value)
    if "return" in spec:
        library, = plan["dependencies"]
        target = bind_error(cpu, app / library)
        cpu.reg_write(UC_X86_REG_R11, target)
        # Resume at CALL. The guest service executes RET, then B copies EAX to EDI.
        stop = entry + len(raw) - 1
        cpu.emu_start(cpu.reg_read(UC_X86_REG_RIP), stop, timeout=500000, count=16)
        check(cpu.reg_read(UC_X86_REG_RIP) == stop and cpu.reg_read(UC_X86_REG_RSP) == sp,
              "service did not return to caller")
        observed = struct.unpack("<i", struct.pack("<I", cpu.reg_read(UC_X86_REG_EDI)))[0]
        check(observed == spec["return"], "caller observed wrong service result")
        report.update(last_stage="service_return", caller_result=observed)
    print(json.dumps(report))


for guest in ("A", "B", "A"):
    execute(guest, root / guest)

# Replace only the dependency. The original service.bin remains available.
with tempfile.TemporaryDirectory() as tmp:
    app = shutil.copytree(root / "B", Path(tmp) / "B")
    shutil.copyfile(root / "wrong.so", app / "libfixture.so")
    try:
        execute("B", app)
    except MissingExport:
        pass
    else:
        raise ValueError("accepted dependency without fixture_error")
