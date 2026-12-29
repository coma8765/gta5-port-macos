"""Package trusted arm_native.py owner headers. Never ingest a guest file here."""
import hashlib
from pathlib import Path
import re
import struct
import sys


def numbers(text):
    return [int(n.strip().removesuffix('ULL'), 0) for n in text.split(',') if n.strip()]


def extract(path, *, bindings=None):
    # Parse only the emitter's small, literal-only metadata tables. Keep
    # every native function in the ordinary signed build. No dynamic linker.
    fields, tables, raw = {}, {}, {}
    pages = table = None
    for line in path.read_text().splitlines():
        if line.startswith('#define PS5_ARM_'):
            key, value = line[16:].split(' ', 1)
            fields[key] = value
        elif line.startswith('static constexpr std::array<uint64_t, ') and ' fixed_read_pages{' in line:
            pages = numbers(line.split('{')[1].removesuffix('};'))
        elif line.startswith('static constexpr uint8_t '):
            name, body = line[25:].split('[] = {')
            raw[name] = bytes(numbers(body.removesuffix('};')))
        elif line.endswith('[] = {') and line.startswith('static constexpr '):
            name = line.split()[3].removesuffix('[]')
            if name in ('spans', 'entries', 'bridge_spans', 'bridge_entries', 'warm_sites'):
                table = tables[name] = []
        elif table is not None:
            if line == '};':
                table = None
            else:
                table.append(line.strip().removesuffix(',').strip('{}'))
    if fields.get('OWNER_GRAPHS') != '2' or pages is None or 'DATA_OFFSETS' not in fields:
        raise ValueError('Warm packages require a current combined graph owner with fixed pages')
    base, size = numbers(fields['IMAGE_RANGE'])
    digest = bytes(numbers(fields['IMAGE_SHA256'].strip('{}')))
    if len(digest) != 32:
        raise ValueError('Invalid image digest')
    # Little-endian C2 descriptor followed by required features (checked
    # service resume and fixed-page reads). All table PCs are image-relative.
    data = bytearray(struct.pack('<8sIIQIIQQ32sI', b'P5ARM001', int(fields['PROGRAM_ABI']),
                                 int(fields['GENERATOR_VERSION']), 3, 2, 1, base, size, digest, 3))
    for prefix in ('', 'bridge_'):
        spans = tables.get(prefix + 'spans', [])
        entries = tables.get(prefix + 'entries', [])
        if (not prefix or spans or entries) and not (spans and entries):
            raise ValueError('Incomplete ARM entry table')
        data.extend(struct.pack('<II', len(spans), len(entries)))
        for row in spans:
            pc, name = row.split(', ')
            code = raw.pop(name)
            data.extend(struct.pack('<II', numbers(pc)[0] - base, len(code)))
            data.extend(code)
        for ordinal, row in enumerate(entries):
            pc, target = row.split(', ')
            if not re.fullmatch('[br][0-9]+', target):
                raise ValueError('Unknown ARM binding')
            address = numbers(pc)[0]
            if bindings is not None and not prefix:
                bindings.append((address, target))
            data.extend(struct.pack('<II', address - base, ordinal))
    hints = [numbers(pc)[0] for pc in tables.get('warm_sites', [])]
    data.extend(struct.pack('<I', len(hints)))
    for pc in hints:
        data.extend(struct.pack('<Q', pc))
    if raw or len(data) > 128 << 20:
        raise ValueError('Invalid ARM package size or unused text')
    return data, pages, 'PAGE_BRIDGES' in fields


def package(output, headers):
    records, pages = [], {}
    body = ['#define PS5_ARM_NATIVE_REGISTRY 1', 'static constexpr std::array<Program, 0> programs{};']
    for i, header in enumerate(headers):
        if not header.is_absolute() or any(c in str(header) for c in '"\r\n'):
            raise ValueError('Expected an absolute trusted native header')
        data, fixed, bridges = extract(header)
        pages.update(dict.fromkeys(fixed))
        name = f'{output.stem}-{i}.bin'
        (output.parent / name).write_bytes(data)
        digest = ','.join(map(str, hashlib.sha256(data).digest()))
        ns = f'warm_{i}'
        body += [f'namespace {ns} {{', f'#include "{header}"',
                 'static constexpr auto descriptor = owner_descriptor(PS5_ARM_PROGRAM_ABI,',
                 '    PS5_ARM_GENERATOR_VERSION, PS5_ARM_IMAGE_RANGE, PS5_ARM_IMAGE_SHA256);', '}']
        body.extend('#undef PS5_ARM_' + macro for macro in
                    ('PROGRAM_ABI', 'GENERATOR_VERSION', 'IMAGE_RANGE', 'IMAGE_SHA256',
                     'OWNER_GRAPHS', 'PAGE_BRIDGES', 'WARM_SITES'))
        bridge_bank = f'{ns}::bridge_entries' if bridges else '{}'
        records.append(f'    {{{ns}::descriptor, {ns}::entries, {bridge_bank}, "{name}", '
                       f'{len(data)}, {{{digest}}}}},')
    if not records or len(pages) > 8:
        raise ValueError('Warm build requires at least one package and at most eight distinct fixed pages')
    addresses = ', '.join(map(str, pages))
    body += [f'static constexpr std::array<uint64_t, {len(pages)}> fixed_read_pages{{{addresses}}};',
             'static constexpr module::Binding bindings[] = {', *records, '};']
    output.write_text('\n'.join(body) + '\n')


if __name__ == '__main__':
    package(Path(sys.argv[1]), [Path(p) for p in sys.argv[2:]])
