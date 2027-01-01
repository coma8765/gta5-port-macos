"""Immutable span payloads and the linked static Darwin ARM64 Span table."""
from dataclasses import dataclass
import hashlib
import mmap
from pathlib import Path
import struct

from arm_object import ALIGN, EXTERNAL_POINTER, HEADER, SEGMENT, SECTION, SYMBOL, Object
from fex_regions_aot import valid_text_range


SPAN = struct.Struct('<3Q')


@dataclass(frozen=True)
class Payload:
    directory: Path
    base: int
    size: int
    sha256: str
    count: int

    @property
    def symbol(self):
        return f'ps5_spans_{self.base}'

    @property
    def source(self):
        return self.directory / 'span_data.s'

    @property
    def binary(self):
        return self.directory / 'spans.bin'

    def assembly(self):
        return (f'.section __DATA_CONST,__const\n.private_extern _{self.symbol}\n'
                f'_{self.symbol}:\n.incbin "spans.bin"\n')


def declaration(count):
    # Ask the actual owner compiler for a known std::span representation.
    # The linker discards the debug section, including its probe relocation.
    return f'''#if !defined(__APPLE__) || !defined(__aarch64__) || !defined(_LIBCPP_VERSION)
#error Unsupported linked Span ABI
#endif
static_assert(std::is_standard_layout_v<Span> && std::is_trivially_copyable_v<Span>);
static_assert(sizeof(Span) == {SPAN.size} && alignof(Span) == {1 << ALIGN});
static_assert(offsetof(Span, pc) == 0 && offsetof(Span, bytes) == 8);
static_assert(std::is_same_v<decltype(Span::pc), uint64_t>);
static_assert(std::is_same_v<decltype(Span::bytes), std::span<const uint8_t>>);
extern "C" const uint8_t ps5_span_probe_bytes[8];
[[gnu::used, gnu::section("__DWARF,__ps5_span,regular,debug")]]
static constexpr Span span_probe{{123, {{ps5_span_probe_bytes + 3, 5}}}};
extern "C" const Span spans[{count}] asm("_ps5_spans");'''


def verify_layout(path):
    """Fail closed before linking if the compiler changed either private field."""
    with path.open('rb') as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
        magic, cpu, subtype, kind, commands, size, *_ = HEADER.unpack_from(data)
        if (magic, cpu, subtype, kind) != (0xfeedfacf, 0x100000c, 0, 1):
            return False
        pos = HEADER.size
        probes, tables = [], []
        for _ in range(commands):
            command, length = struct.unpack_from('<II', data, pos)
            if length < 8 or pos + length > HEADER.size + size or HEADER.size + size > len(data):
                return False
            if command == 0x19:  # LC_SEGMENT_64
                count = SEGMENT.unpack_from(data, pos)[-2]
                if length != SEGMENT.size + count * SECTION.size:
                    return False
                for i in range(count):
                    section = SECTION.unpack_from(data, pos + SEGMENT.size + i * SECTION.size)
                    if section[0].rstrip(b'\0') == b'__ps5_span':
                        probes.append(section)
            elif command == 2:  # LC_SYMTAB
                if length != 24:
                    return False
                tables.append(struct.unpack_from('<4I', data, pos + 8))
            pos += length
        if pos != HEADER.size + size or len(probes) != 1 or len(tables) != 1:
            return False
        _, segment, _, extent, offset, alignment, reloc, count, flags, *_ = probes[0]
        if (segment.rstrip(b'\0') != b'__DWARF' or not flags & 0x02000000 or
                (extent, alignment, count) != (SPAN.size, ALIGN, 1) or
                SPAN.unpack_from(data, offset) != (123, 3, 5)):
            return False
        slot, info = struct.unpack_from('<II', data, reloc)
        index = info & 0xffffff
        symbols, total, strings, length = tables[0]
        if slot != 8 or info != (EXTERNAL_POINTER | index) or index >= total:
            return False
        name, kind, section, _, _ = SYMBOL.unpack_from(data, symbols + index * SYMBOL.size)
        target = b'_ps5_span_probe_bytes\0'
        return ((kind, section) == (1, 0) and name + len(target) <= length and
                data[strings + name:strings + name + len(target)] == target)


class Table:
    def __init__(self):
        self.payloads = []
        self.rows = {}
        self.count = 0

    def add(self, directory, base, size, spans):
        if not valid_text_range(base, size) or not spans or base in self.rows:
            raise ValueError('invalid span image')
        # Keep packed descriptors only. No second copy of the instruction bytes.
        digest = hashlib.sha256()
        rows = bytearray()
        end, offset = base, 0
        with (directory / 'spans.bin').open('xb') as stream:
            for pc, data in spans:
                if not end <= pc < pc + len(data) <= base + size:
                    raise ValueError('invalid span extent')
                rows.extend(SPAN.pack(pc, offset, len(data)))
                stream.write(data)
                digest.update(data)
                offset += len(data)
                end = pc + len(data)
        payload = Payload(directory, base, offset, digest.hexdigest(), len(spans))
        with payload.source.open('x') as source:
            source.write(payload.assembly())
        self.payloads.append(payload)
        self.rows[base] = (base + size, rows)
        self.count += payload.count
        return payload

    def write(self, path):
        obj = Object(b'_ps5_spans')
        images = sorted(self.payloads, key=lambda p: p.base)
        # Rows ascend by PC. Darwin consumes pointer relocations in reverse.
        offset = self.count * SPAN.size
        limit = 1 << 47
        for payload in reversed(images):
            if self.rows[payload.base][0] > limit:
                raise ValueError('overlapping span images')
            limit = payload.base
            target = obj.target(('_' + payload.symbol).encode('ascii'))
            for _ in range(payload.count):
                offset -= SPAN.size
                obj.relocations.extend(struct.pack('<II', offset + 8, EXTERNAL_POINTER | target))
        digest = obj.write(path, self.count, SPAN.size, (self.rows[p.base][1] for p in images))
        self.rows.clear()  # Release descriptors before building the larger entry relocation list.
        return digest
