"""Darwin ARM64 constant arrays with one unsigned pointer relocation per row."""
import hashlib
import struct


# mach-o/loader.h, nlist.h and reloc.h. One S_REGULAR section, one private
# definition, and an external ARM64_RELOC_UNSIGNED at every pointer slot.
HEADER = struct.Struct('<8I')
SEGMENT = struct.Struct('<II16s4Q4I')
SECTION = struct.Struct('<16s16sQQ8I')
SYMBOL = struct.Struct('<IBBHQ')
ALIGN = 3
EXTERNAL_POINTER = (1 << 27) | (3 << 25)


def prefix(count, stride, symbols, strings):
    # LC_SEGMENT_64, LC_BUILD_VERSION (first macOS arm64), LC_SYMTAB, LC_DYSYMTAB.
    commands = SEGMENT.size + SECTION.size + 24 + 24 + 80
    offset = HEADER.size + commands
    size = count * stride
    symoff = offset + size + count * 8
    stroff = symoff + symbols * SYMBOL.size
    if count <= 0 or size > 1 << 31 or stroff + strings >= 1 << 32:
        raise ValueError('invalid table object extent')
    return b''.join((
        HEADER.pack(0xfeedfacf, 0x100000c, 0, 1, 4, commands, 0, 0),
        SEGMENT.pack(0x19, SEGMENT.size + SECTION.size, b'', 0, size, offset, size, 7, 7, 1, 0),
        SECTION.pack(b'__const', b'__DATA_CONST', 0, size, offset, ALIGN, offset + size, count, 0, 0, 0, 0),
        struct.pack('<6I', 0x32, 24, 1, 11 << 16, 0, 0),
        struct.pack('<6I', 2, 24, symoff, symbols, stroff, strings),
        struct.pack('<20I', 0xb, 80, 0, 0, 0, 1, 1, symbols - 1, *([0] * 12)),
    ))


class Object:
    def __init__(self, symbol):
        self.strings = bytearray(b'\0' + symbol + b'\0')
        self.symbols = bytearray(SYMBOL.pack(1, 0x1f, 1, 0, 0))  # N_PEXT | N_SECT | N_EXT
        self.relocations = bytearray()

    def target(self, name):
        index = len(self.symbols) // SYMBOL.size
        if index >= 1 << 24:
            raise ValueError('relocation symbol overflow')
        self.symbols.extend(SYMBOL.pack(len(self.strings), 1, 0, 0, 0))  # N_UNDF | N_EXT
        self.strings.extend(name + b'\0')
        return index

    def write(self, path, count, stride, chunks):
        self.strings.extend(bytes(-len(self.strings) % 8))
        header = prefix(count, stride, len(self.symbols) // SYMBOL.size, len(self.strings))
        digest = hashlib.sha256()
        with path.open('xb') as stream:
            def put(data):
                stream.write(data)
                digest.update(data)
            put(header)
            for chunk in chunks:
                put(chunk)
            if stream.tell() != len(header) + count * stride or len(self.relocations) != count * 8:
                raise ValueError('incomplete table')
            put(self.relocations)
            put(self.symbols)
            put(self.strings)
        return digest.hexdigest()
