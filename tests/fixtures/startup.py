"""Exercise only the generated test ABI. Never dispatch a private program."""
import json
from pathlib import Path
import struct
import subprocess
import sys

from unicorn import Uc, UC_ARCH_X86, UC_MODE_64, UC_HOOK_INTR, UC_PROT_READ, UC_PROT_EXEC
from unicorn.x86_const import UC_X86_REG_RSP, UC_X86_REG_EAX, UC_X86_REG_FS_BASE, UC_X86_REG_RIP

probe, root = sys.argv[1], Path(sys.argv[2])
expected = json.loads((Path(__file__).resolve().parents[2] / "tools/fixtures/expected.json").read_text())


def check(ok, detail):
    if not ok:
        raise ValueError(detail)


def execute(name):
    app = root / name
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
        check(vector == 3 and uc.reg_read(UC_X86_REG_RIP) == entry + len(raw) - 1,
              "unexpected service PC or interrupt")
        calls.append(nids[0])
        uc.emu_stop()

    cpu.hook_add(UC_HOOK_INTR, interrupt)
    cpu.emu_start(entry, entry + len(raw), timeout=500000, count=32)
    value = cpu.reg_read(UC_X86_REG_EAX)
    check(calls == spec["calls"] and value == spec["eax"], (name, calls, value))
    if "return" in spec:
        # Simulated dispatcher runs the dependency's exported test routine up to RET.
        service = (root / "service.bin").read_bytes()
        cpu.mem_map(0x50000000, 4096, UC_PROT_READ | UC_PROT_EXEC)
        cpu.mem_write(0x50000000, service)
        cpu.emu_start(0x50000000, 0x50000000 + len(service) - 1, timeout=500000, count=16)
        check(cpu.reg_read(UC_X86_REG_EAX) == (spec["return"] & 0xffffffff), "error return")
    print(json.dumps(dict(schema_version=1, track="startup", status="pass", reason="ok",
                          last_stage="service_return" if "return" in spec else "service_exit",
                          fixture=name, calls=calls, eax_at_exit=value)))


for guest in ("A", "B", "A"):
    execute(guest)
