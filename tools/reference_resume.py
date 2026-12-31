"""Offline reader for the static owner's packed continuation plan."""
from contextlib import contextmanager
from copy import copy
from hashlib import sha256
import re
from struct import Struct


_SITE = Struct('<IIII')
_ARG = re.compile(r'(heads\[)?args\[(\d+)\]')


class _Retained:
    """Read-only destination for the emitter. Compare each write in place."""
    def __init__(self, path):
        self.path = path

    def __truediv__(self, name):
        return _Retained(self.path / name)

    @contextmanager
    def open(self, mode):
        if mode not in ('x', 'xb') or self.path.is_symlink() or not self.path.is_file():
            raise ValueError('missing or unsafe retained resume file')
        with self.path.open('rb') as self.source:
            yield self
            if self.source.read(1):
                raise ValueError('trailing retained resume data')

    def write(self, data):
        if isinstance(data, str):
            data = data.encode()
        for start in range(0, len(data), 1 << 20):
            chunk = data[start:start + (1 << 20)]
            if self.source.read(len(chunk)) != chunk:
                raise ValueError(f'retained resume mismatch in {self.path.name}')


def _pin(plan, packed, directory, image_base):
    # This is a same-revision cross-check only. Comparisons across builds
    # use the normalized records, never filenames or byte layout.
    if not directory.is_dir() or image_base is None:
        raise ValueError('missing retained image directory or base')
    if not packed[1]:
        names = ('resumes.hpp', 'resume_data.s', 'sites.bin', 'values.bin', 'pages.bin', 'chunks.bin')
        if any((directory / name).exists() for name in names):
            raise ValueError('unexpected retained resume files')
        return
    probe = copy(plan)
    probe._plan = lambda: packed
    retained = _Retained(directory)
    # The first image unit ends with the complete ordinal table. Skip
    # only the independently generated code preceding its definition.
    with (retained / 'image0.hpp').open('x') as image:
        start = next((line for line in image.source if line.startswith(b'extern constexpr Block ')), None)
        if start != f'extern constexpr Block ps5_r{image_base}_heads[] = {{\n'.encode():
            raise ValueError('missing retained resume heads')
        for pc in plan.ordinals:
            target = f'r{image_base}' if pc in plan.compact else f'b{pc}'
            image.write(f'  {target},\n')
        image.write('};\n')
    with (retained / 'image1.hpp').open('x') as steps, (retained / 'resumes.hpp').open('x') as header:
        # Compare every declaration and pointer in ordinal order from the
        # start of the generated namespace through the end of the image.
        start = next((line for line in steps.source if line.startswith(b'namespace ps5_')), None)
        if not start:
            raise ValueError('missing retained resume steps')
        steps.source.seek(-len(start), 1)
        header.write('#define PS5_ARM_IMAGE_UNIT 1\n#include "shared.hpp"\n')
        for line in probe.emit(f'r{image_base}', directory=retained, step_unit=steps):
            header.write(line + '\n')


def _dispatch(plan):
    # start/advance are shared by all sites. Emit just the shared template
    # with a single synthetic site, never materializing the full C++ header.
    probe = copy(plan)
    probe.ordinals = {1: 0}
    probe._plan = lambda: (1, _SITE.pack(0, 1, 0, 0), b'', {'return nullptr;': 0})
    text = ' '.join('\n'.join(probe.emit('probe')).split())
    if ('if (base + row.offset != m.pc || !m.enter(m.pc, row.bytes, 1)) return nullptr; '
            'return steps[row.body](m, pos);' not in text or
            'm.commit(base + row.offset, m.left - 1); if (!m.left) return nullptr; '
            '[[clang::musttail]] return steps[row.body](m, pos);' not in text):
        raise ValueError('unknown resume admission or short-budget contract')


def _handler(body):
    slots, links = [], []

    def argument(match):
        if match[1]:
            links.append(len(slots))
        slots.append(int(match[2]))
        return (match[1] or '') + '@arg'

    # Keep widths, operations, guard ordering, branch order and service
    # behavior. The locations of the bound arguments are not semantic.
    text = _ARG.sub(argument, ' '.join(body.split()))
    if text.count('heads[') != len(links) or 'args[' in text:
        raise ValueError('unknown resume operand')
    if text.count('m.refuse(') != text.count('m.refuse(m.pc, m.left)'):
        raise ValueError('unknown resume fault prefix')
    digest = sha256(text.encode()).hexdigest()
    size = max(slots, default=-1) + 1
    layout = Struct(f'<{size}Q')
    order = slots if slots != list(range(size)) else ()
    return digest, layout, order, links, 'advance(m, pos + 1)' in text, 'm.refuse(' in text


def records(plan, counts, *, directory=None, image_base=None):
    """Yield (pc, guard bytes, body, bound operands, short stop, fault prefix).

    Admission requires one charge and checks the entire remaining byte span
    against stop, service and cancellation. A successful linear step commits
    the next PC even when that exhausts the budget. On refusal the instruction
    remains live. Subtract the entry's index from the recorded block prefix
    to get the charge for a slice that began at an interior site.
    """
    packed = plan._plan()
    base, sites, values, functions = packed
    if len(sites) % _SITE.size or len(set(functions.values())) != len(functions):
        raise ValueError('invalid resume table')
    if sites:
        _dispatch(plan)
    if directory is not None:
        _pin(plan, packed, directory, image_base)
    # The emitted heads[] and steps[] use iteration order. A step's C++
    # suffix names a function, whereas the packed body indexes a pointer.
    heads = tuple(plan.ordinals)
    handlers = tuple(map(_handler, functions))
    counts.update(sites=len(sites) // _SITE.size, bodies=len({h[0] for h in handlers}))
    rows = _SITE.iter_unpack(sites)
    used = set()
    for start in sorted(plan.blocks):
        block = plan.blocks[start]
        if len(block) == 1 and start not in plan.compact:
            continue
        last = block[-1][0]
        end = last.address + last.size
        for index, entry in enumerate(block):
            insn = entry[0]
            row = next(rows, None)
            if row is None or base + row[0] != insn.address or row[1] != end - insn.address:
                raise ValueError('missing resume site or incorrect remaining span')
            _, remaining, number, offset = row
            if number >= len(handlers):
                raise ValueError('unbound resume body')
            used.add(number)
            digest, layout, order, links, linear, refuses = handlers[number]
            if linear != (index + 1 < len(block)):
                raise ValueError('invalid resume successor')
            if offset + layout.size > len(values):
                raise ValueError('truncated resume operands')
            args = layout.unpack_from(values, offset)
            if order:
                args = tuple(args[i] for i in order)
            if links:
                args = list(args)
                for i in links:
                    if args[i] >= len(heads):
                        raise ValueError('unbound resume head')
                    args[i] = heads[args[i]]
                args = tuple(args)
            yield (insn.address, remaining, digest, args,
                   insn.address + insn.size if linear else None, index if refuses else None)
    if next(rows, None) is not None or len(used) != len(handlers):
        raise ValueError('extra resume sites or unbound handlers')
