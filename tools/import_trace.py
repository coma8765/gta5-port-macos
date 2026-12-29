"""Optional offline x86-64 reference hints for analyze_imports.py.

Use segment/relocation bounds from the project loader. Candidate byte patterns can
occur in data. They do not establish control flow, service behavior or admission.
"""

import base64
import hashlib
import re
import struct
from collections import Counter, defaultdict
from pathlib import Path


def nid(name):
    """Encode a public API name in the native import identifier format."""
    suffix = bytes.fromhex("518D64A635DED8C1E6B039B1C3E55230")
    digest = hashlib.sha1(name.encode("ascii") + suffix, usedforsecurity=False).digest()
    return base64.b64encode(digest[:8][::-1], b"+-").decode("ascii").rstrip("=")


def transfers(code, address, slots):
    """Find rel32 calls/jumps to a PLT stub and RIP-relative calls via a slot."""

    def target(pos, size):
        return address + pos + size + struct.unpack_from("<i", code, pos + size - 4)[0]

    stubs = {}
    counts = Counter()
    for m in re.finditer(rb"\xff[\x15\x25]....", code, re.DOTALL):
        symbol = slots.get(target(m.start(), 6))
        if symbol is None:
            continue
        if code[m.start() + 1] == 0x15:
            counts[symbol] += 1
        else:
            stubs[address + m.start()] = symbol
            if m.start() and code[m.start() - 1] in (0xF2, 0x3E):
                stubs[address + m.start() - 1] = symbol
    if stubs:
        for m in re.finditer(rb"[\xe8\xe9]", code):
            if m.start() + 5 <= len(code):
                symbol = stubs.get(target(m.start(), 5))
                if symbol is not None:
                    counts[symbol] += 1
    return counts


# A candidate contains two nearby RIP-relative names and a call. Require an
# actual decoded descriptor with both matching lengths before reporting it.
_LEA = rb"[\x48\x4c]\x8d[\x05\x0d\x15\x1d\x25\x2d\x35\x3d]...."
_PAIR = re.compile(_LEA + rb"(?=.{0,16}" + _LEA + rb".{0,105}\xc6.{1,20}\xe8)", re.DOTALL)


def lookups(code, address, string_at, decoder):
    from capstone.x86_const import X86_OP_IMM, X86_OP_MEM, X86_OP_REG, X86_REG_RIP

    for candidate in _PAIR.finditer(code):
        pos = candidate.start()
        registers, stores = {}, {}
        for ins in decoder.disasm(code[pos : pos + 160], address + pos):
            if ins.mnemonic == "call":
                if ins.operands[0].type != X86_OP_IMM:
                    break
                for (base, offset), lib in stores.items():
                    func = stores.get((base, offset + 16))
                    if (
                        isinstance(lib, str)
                        and isinstance(func, str)
                        and stores.get((base, offset + 8)) == len(lib)
                        and stores.get((base, offset + 24)) == len(func)
                    ):
                        yield lib, func
                        break
                break
            if ins.mnemonic.startswith(("j", "ret")):
                break
            if len(ins.operands) != 2:
                continue
            dst, src = ins.operands
            if dst.type == X86_OP_REG:
                registers.pop(dst.reg, None)
                if (
                    ins.mnemonic == "lea"
                    and src.type == X86_OP_MEM
                    and src.mem.base == X86_REG_RIP
                    and not src.mem.index
                ):
                    name = string_at(ins.address + ins.size + src.mem.disp)
                    if not name:
                        break
                    registers[dst.reg] = name
            elif (
                ins.mnemonic == "mov"
                and dst.type == X86_OP_MEM
                and dst.size == 8
                and dst.mem.base
                and not dst.mem.index
            ):
                key = (dst.mem.base, dst.mem.disp)
                if src.type == X86_OP_IMM:
                    stores[key] = src.imm
                elif src.type == X86_OP_REG:
                    stores[key] = registers.get(src.reg)


def inspect(path, segments, slots, decoder):
    if path.stat().st_size > 256 << 20:
        raise ValueError("module_read_limit")
    data = path.read_bytes()
    if not data.startswith(b"\x7fELF\x02\x01"):
        raise ValueError("trace_requires_plain_elf")

    def string_at(va):
        for offset, base, size, _ in segments:
            if base <= va < base + size:
                pos = offset + va - base
                name, sep, _ = data[pos : pos + min(256, base + size - va)].partition(b"\0")
                if sep and re.fullmatch(rb"[A-Za-z0-9_$@.+/-]+", name):
                    return name.decode("ascii")
        return None

    direct, dynamic = Counter(), Counter()
    for offset, base, size, flags in segments:
        if offset + size > len(data):
            raise ValueError("module_truncated")
        if flags & 1:
            code = data[offset : offset + size]
            direct.update(transfers(code, base, slots))
            dynamic.update(lookups(code, base, string_at, decoder))
    return direct, dynamic


def scan(report, tags, root):
    try:
        import capstone
    except ImportError as exc:
        raise ValueError("--trace requires the Python capstone 5 package") from exc
    decoder = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    decoder.detail = True
    segments, slots = defaultdict(list), defaultdict(dict)
    for name, *segment in tags["segment"]:
        segments[name].append(tuple(map(int, segment)))
    for name, address, index in tags["slot"]:
        slots[name][int(address)] = index
    symbols = {
        (r["importer"], r["symbol_index"]): r for r in report["imports"] + report["additional_imports"]
    }
    exports = defaultdict(set)
    for origin, dep, module, library, identifier, kind, *_ in tags["offer"]:
        if kind == "function":
            exports[identifier].add((Path(dep).stem, dep if origin == "runtime" else origin))
    report["references"], report["lookups"] = [], []
    for image in sorted(segments):
        try:
            path = (root / image).resolve(strict=True)
            if not path.is_relative_to(root) or not path.is_file():
                raise ValueError("invalid_image_path")
            refs, pairs = inspect(path, segments[image], slots[image], decoder)
        except (ValueError, OSError) as exc:
            reason = "trace_file_unavailable" if isinstance(exc, OSError) else str(exc)
            report["scan_warnings"].append(dict(image=image, reason=reason))
            continue
        for index, count in sorted(refs.items()):
            r = symbols.get((image, index))
            if r:
                fields = ("importer", "dependency", "library", "nid", "function", "symbol_index")
                report["references"].append(dict(sites=count, **{k: r[k] for k in fields}))
        for (lib, func), count in sorted(pairs.items()):
            offers = exports.get(nid(func), set())
            matched = any(name == Path(lib).stem for name, _ in offers)
            status = "name_match" if matched else "other_library" if offers else "unmatched"
            report["lookups"].append(
                dict(
                    importer=image,
                    library=lib,
                    function=func,
                    sites=count,
                    resolution=status,
                    candidates=" | ".join(sorted({source for _, source in offers})),
                )
            )
