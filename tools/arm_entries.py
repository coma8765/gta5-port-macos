"""Emit one private, linker-bound Entry array for the static macOS ARM64 owner."""
from array import array
import hashlib
import struct

from fex_regions_aot import valid_text_range


# mach-o/loader.h, nlist.h and reloc.h. One S_REGULAR section, one private
# definition, and an external ARM64_RELOC_UNSIGNED at every Block slot.
HEADER = struct.Struct('<8I')
SEGMENT = struct.Struct('<II16s4Q4I')
SECTION = struct.Struct('<16s16sQQ8I')
SYMBOL = struct.Struct('<IBBHQ')
ENTRY = struct.Struct('<Q8x')
RUN = 8
ALIGN = 3
EXTERNAL_POINTER = (1 << 27) | (3 << 25)


def declaration(count):
    return f'''static_assert(std::is_standard_layout_v<Entry> && sizeof(Entry) == {ENTRY.size});
static_assert(alignof(Entry) == {1 << ALIGN} && offsetof(Entry, pc) == 0 && offsetof(Entry, run) == {RUN});
static_assert(std::is_same_v<decltype(Entry::pc), uint64_t>);
static_assert(std::is_same_v<decltype(Entry::run), Block> && sizeof(Block) == 8);
static_assert(std::is_same_v<Block, void (PS5_ARM_BLOCK *)(Machine&)>);
extern "C" const Entry entries[{count}] asm("_ps5_entries");'''


def prefix(count, symbols, strings):
    # LC_SEGMENT_64, LC_BUILD_VERSION (first macOS arm64), LC_SYMTAB, LC_DYSYMTAB.
    commands = SEGMENT.size + SECTION.size + 24 + 24 + 80
    offset = HEADER.size + commands
    size = count * ENTRY.size
    symoff = offset + size + count * 8
    stroff = symoff + symbols * SYMBOL.size
    if not count or size > 1 << 31 or stroff + strings >= 1 << 32:
        raise ValueError('invalid entry object extent')
    return b''.join((
        HEADER.pack(0xfeedfacf, 0x100000c, 0, 1, 4, commands, 0, 0),
        SEGMENT.pack(0x19, SEGMENT.size + SECTION.size, b'', 0, size, offset, size, 7, 7, 1, 0),
        SECTION.pack(b'__const', b'__DATA_CONST', 0, size, offset, ALIGN, offset + size, count, 0, 0, 0, 0),
        struct.pack('<6I', 0x32, 24, 1, 11 << 16, 0, 0),
        struct.pack('<6I', 2, 24, symoff, symbols, stroff, strings),
        struct.pack('<20I', 0xb, 80, 0, 0, 0, 1, 1, symbols - 1, *([0] * 12)),
    ))


class Table:
    def __init__(self):
        self.images = []
        self.count = 0

    def add(self, base, size, blocks, compact):
        # Static inventories are ordered and include every lowered start.
        # Keep only one signed word per site across images. A negative word
        # selects the image's resume body, never a caller-provided address.
        if not valid_text_range(base, size) or not compact <= blocks.keys():
            raise ValueError('invalid entry image')
        sites = array('q')
        end = base
        for head, seq in blocks.items():
            if not seq or head != seq[0][0].address:
                raise ValueError('invalid entry head')
            dedicated = head not in compact
            for insn, *_ in seq:
                pc = insn.address
                if not end <= pc < pc + insn.size <= base + size:
                    raise ValueError('invalid entry instruction')
                end = pc + insn.size
                sites.append(pc if dedicated else -pc)
                dedicated = False
        self.images.append((base, size, sites))
        self.count += len(sites)

    def write(self, path):
        strings = bytearray(b'\0_ps5_entries\0')
        symbols = bytearray(SYMBOL.pack(1, 0x1f, 1, 0, 0))  # N_PEXT | N_SECT | N_EXT

        def target(name):
            # Darwin Itanium ABI for ps5::cpu::arm_native::<name>(Machine&).
            index = len(symbols) // SYMBOL.size
            if index >= 1 << 24:
                raise ValueError('entry relocation symbol overflow')
            symbols.extend(SYMBOL.pack(len(strings), 1, 0, 0, 0))  # N_UNDF | N_EXT
            strings.extend(f'__ZN3ps53cpu10arm_native{len(name)}{name}ERNS1_7MachineE\0'.encode('ascii'))
            return index

        # The linker consumes relocations in descending section offset order.
        # Assign symbols in the same pass, sharing one r{base} per image.
        relocations = bytearray()
        offset = self.count * ENTRY.size
        images = sorted(self.images)
        limit = 1 << 47
        for base, size, sites in reversed(images):
            if base + size > limit:
                raise ValueError('overlapping entry images')
            limit = base
            resume = None
            for site in reversed(sites):
                if site < 0 and resume is None:
                    resume = target(f'r{base}')
                index = resume if site < 0 else target(f'b{site}')
                offset -= ENTRY.size
                relocations.extend(struct.pack('<II', offset + RUN, EXTERNAL_POINTER | index))
        strings.extend(bytes(-len(strings) % 8))
        header = prefix(self.count, len(symbols) // SYMBOL.size, len(strings))
        digest = hashlib.sha256()
        with path.open('xb') as stream:
            def put(data):
                stream.write(data)
                digest.update(data)
            put(header)
            for _, _, sites in images:
                for start in range(0, len(sites), 4096):
                    put(b''.join(ENTRY.pack(abs(pc)) for pc in sites[start:start+4096]))
            put(relocations)
            put(symbols)
            put(strings)
        return digest.hexdigest()
