"""Emit one private, linker-bound Entry array for the static macOS ARM64 owner."""
from array import array
from bisect import bisect_left
import struct

from arm_object import ALIGN, EXTERNAL_POINTER, Object
from fex_regions_aot import valid_text_range


ENTRY = struct.Struct('<Q8x')
RUN = 8


def declaration(count):
    return f'''static_assert(std::is_standard_layout_v<Entry> && sizeof(Entry) == {ENTRY.size});
static_assert(alignof(Entry) == {1 << ALIGN} && offsetof(Entry, pc) == 0 && offsetof(Entry, run) == {RUN});
static_assert(std::is_same_v<decltype(Entry::pc), uint64_t>);
static_assert(std::is_same_v<decltype(Entry::run), Block> && sizeof(Block) == 8);
static_assert(std::is_same_v<Block, void (PS5_ARM_BLOCK *)(Machine&)>);
extern "C" const Entry entries[{count}] asm("_ps5_entries");'''


class Table:
    def __init__(self, prove=None):
        self.prove = prove
        self.callbacks = {}
        self.images = []
        self.count = 0

    def collect_callbacks(self, base, data, rows):
        from arm_pointers import CALLBACK_REGISTERS
        from arm_static import MAX_PROVIDER_PROPOSALS

        # Only the stable discovery pass supplies evidence. Call sites are
        # provenance, not part of the per-worker key.
        keys = set()
        for row in rows:
            for kind, offset, site in row.get('callbacks', ()):
                if (kind not in CALLBACK_REGISTERS or type(offset) is not int or type(site) is not int or
                        not 0 <= offset < len(data) or not 0 <= site < len(data) or
                        base + offset != row['pc']):
                    raise ValueError('invalid callback evidence')
                keys.add((offset, kind))
                if len(keys) > MAX_PROVIDER_PROPOSALS:
                    raise ValueError('too many callbacks')
        if not keys:
            return
        comparisons = {'qsort', 'bsearch'}
        targets = sorted({offset for offset, kind in keys if kind in comparisons})
        widths = self.prove(data, targets) if targets and self.prove else {}
        self.callbacks[base] = [(offset, kind, widths.get(offset, 0) if kind in comparisons else 0)
                                for offset, kind in sorted(keys)]

    def callback_lines(self):
        if not self.callbacks:
            return
        # Manifest order identifies images, but entries.o concatenates the
        # site arrays in guest address order, including shared resume sites.
        starts = {}
        first = 0
        for base, _, sites in sorted(self.images):
            starts[base] = first
            first += len(sites)
        yield '#define PS5_ARM_CALLBACKS 1'
        yield 'static constexpr Callback callbacks[] = {'
        for index, (base, _, sites) in enumerate(self.images):
            for offset, kind, width in self.callbacks.get(base, ()):
                pc = base + offset
                pos = bisect_left(sites, pc, key=abs)
                entry = starts[base] + pos if pos < len(sites) and abs(sites[pos]) == pc else 'Callback::no_entry'
                yield f'  {{{offset}, {entry}, {index}, Callback::Kind::{kind}, {width}}},'
        yield '};'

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
        obj = Object(b'_ps5_entries')

        def target(name):
            # Darwin Itanium ABI for ps5::cpu::arm_native::<name>(Machine&).
            return obj.target(f'__ZN3ps53cpu10arm_native{len(name)}{name}ERNS1_7MachineE'.encode('ascii'))

        # The linker consumes relocations in descending section offset order.
        # Assign symbols in the same pass, sharing one r{base} per image.
        relocations = obj.relocations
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

        def chunks():
            for _, _, sites in images:
                for start in range(0, len(sites), 4096):
                    yield b''.join(ENTRY.pack(abs(pc)) for pc in sites[start:start+4096])
        return obj.write(path, self.count, ENTRY.size, chunks())
