"""Read a signed Darwin arm64 worker's linked Program without executing it."""
from bisect import bisect_right
from contextlib import contextmanager
from hashlib import sha256
import mmap
import re
import struct
import subprocess

from cold_audit import require


@contextmanager
def lines(*command):
    with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL) as proc:
        try:
            yield proc.stdout
            require(proc.wait() == 0)
        finally:
            proc.stdout.close()


def symbols(worker):
    # Use the final linker's names, including private and internal definitions.
    prefix = b'__ZN3ps53cpu10arm_native'
    tables = {prefix + b'L8programsE': 'programs', prefix + b'L5spansE': 'spans',
              b'_ps5_spans': 'spans', prefix + b'L7entriesE': 'entries', b'_ps5_entries': 'entries'}
    function = re.compile(prefix + rb'([0-9]+)([br][0-9]+)ERNS1_7MachineE')
    locations, handlers, payloads = {}, {}, {}
    external = False
    with lines('/usr/bin/nm', '-U', '-p', worker) as output:
        for line in output:
            fields = line.split()
            if len(fields) != 3:
                continue
            address, kind, name = fields
            if name in tables:
                require(tables[name] not in locations)
                locations[tables[name]] = int(address, 16)
                if name == b'_ps5_spans':
                    require(kind == b's')
                    external = True
            elif match := re.fullmatch(rb'_ps5_spans_([0-9]+)', name):
                base = int(match[1])
                require(kind == b's' and base not in payloads)
                payloads[base] = int(address, 16)
            elif match := function.fullmatch(name):
                target = match[2]
                address = int(address, 16)
                require(kind.lower() == b't' and len(target) == int(match[1]) and address not in handlers)
                handlers[address] = target
    require(len(locations) == 3 and handlers and (not external or payloads))
    require(len(set(payloads.values())) == len(payloads))
    return locations, handlers, payloads, external


def offsets(data):
    """Map file-backed VM ranges of a thin arm64 MH_EXECUTE."""
    magic, cpu, _, kind, count, size, *_ = struct.unpack_from('<8I', data)
    require((magic, cpu, kind) == (0xfeedfacf, 0x100000c, 2))
    segments = []
    pos = 32
    for _ in range(count):
        command, length = struct.unpack_from('<II', data, pos)
        require(length >= 8 and pos + length <= 32 + size <= len(data))
        if command == 0x19:  # LC_SEGMENT_64
            addr, _, offset, extent = struct.unpack_from('<4Q', data, pos + 24)
            require(length >= 72 and offset + extent <= len(data))
            segments.append((addr, addr + extent, offset))
        pos += length
    require(pos == 32 + size)

    def locate(address, length):
        for start, end, offset in segments:
            if start <= address < address + length <= end:
                return offset + address - start
        raise ValueError('invalid linked range')

    return locate


def inventory(worker):
    """Normalize ASLR and layout only. Hash in table order, with explicit lengths."""
    subprocess.run(['/usr/bin/codesign', '--verify', '--strict', worker], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    addresses, handlers, payloads, external = symbols(worker)
    bases = sorted(payloads)
    consumed = dict.fromkeys(bases, 0)
    program, spans, entries = (addresses[k] for k in ('programs', 'spans', 'entries'))
    text, code = sha256(), sha256()
    with worker.open('rb') as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
        locate = offsets(data)
        _, ntext, _, ncode = struct.unpack_from('<4Q', data, locate(program, 32))
        span_offset = locate(spans, 24 * ntext)
        entry_offset = locate(entries, 16 * ncode)
        bindings = {program: spans, program + 16: entries}
        i = j = end = previous = total = 0
        # Ask dyld_info for actual rebases. A guessed mask on raw pointer
        # words would also accept slots absent from the chained fixups.
        with lines('/usr/bin/xcrun', 'dyld_info', '-fixups', worker) as output:
            for line in output:
                fields = line.split()
                if len(fields) != 5 or fields[3] != b'rebase':
                    continue
                slot, target = int(fields[2], 16), int(fields[4], 16)
                if slot in bindings:
                    require(bindings.pop(slot) == target)
                elif spans <= slot < spans + 24 * ntext:
                    require(fields[:2] == [b'__DATA_CONST', b'__const'] and slot == spans + 24 * i + 8)
                    pc, _, size = struct.unpack_from('<3Q', data, span_offset + 24 * i)
                    require(pc >= end and 0 < pc < pc + size <= 1 << 47)
                    if bases:
                        # Equal bytes in two images cannot hide a misbound relocation.
                        image = bisect_right(bases, pc) - 1
                        require(image >= 0 and (image + 1 == len(bases) or pc + size <= bases[image + 1]))
                        base = bases[image]
                        require(target == payloads[base] + consumed[base])
                        consumed[base] += size
                    start = locate(target, size)
                    text.update(struct.pack('<QQ', pc, size))
                    text.update(data[start:start + size])
                    total += size
                    end = pc + size
                    i += 1
                elif entries <= slot < entries + 16 * ncode:
                    require(slot == entries + 16 * j + 8 and target in handlers)
                    pc, = struct.unpack_from('<Q', data, entry_offset + 16 * j)
                    require(pc > previous)
                    code.update(struct.pack('<Q', pc) + handlers[target] + b'\0')
                    previous = pc
                    j += 1
        require(not bindings and i == ntext and j == ncode and all(consumed.values()))
    return dict(external=external, payloads=consumed, spans=i, span_bytes=total, entries=j,
                text=text.digest(), code=code.digest())


def compare(control, candidate, *, linked_spans=None):
    left, right = inventory(control), inventory(candidate)
    if linked_spans is not None:
        require(not left['external'] and right['external'] == linked_spans)
    if left['payloads']:
        require(left['payloads'] == right['payloads'])
    for key in ('spans', 'span_bytes', 'entries', 'text', 'code'):
        if left[key] != right[key]:
            raise ValueError('linked program differs at ' + key)
    return {k: left[k] for k in ('spans', 'span_bytes', 'entries')}
