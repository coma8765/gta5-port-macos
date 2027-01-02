"""Generated offline controls for the strict translator and the optional dependency scan."""
import argparse
import csv
import json
import re
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib

import shader_progress as progress
from test_analyze_gpu_submission import scratch as scratch_packets
from test_analyze_shaders import raw, shader_header, snapshot
from test_shader_1660 import mov, program, sop
from test_shader_1663 import request


def graph():
    def at(pc, op, reads='', writes='', jump=None):
        return progress.Step(pc, 4, 'SOP2', op, True, tuple(reads.split()),
                             tuple(writes.split()), jump, '', '')
    # One path kills s1. Both paths reach the join. A back edge then feeds s2 to s3.
    sequence = [at(0, 'a', '', 's1'), at(4, 'SCbranchScc0', 'scc', '', 12),
                at(8, 'b', '', 's1'), at(12, 'c', 's1 s2', 's3'),
                at(16, 'd', 's3', 's2'), at(20, 'SCbranchScc1', 'scc', '', 12),
                at(24, 'e', '', 's3'), at(28, 'f', 's3', 's5'), at(32, 'SEndpgm')]
    uses, gaps = progress.dependencies({s.pc:s for s in sequence}, {0,16})
    assert uses[12] == {0,16} and uses[16] == {0,16} and not uses[28] and not gaps
    uses, gaps = progress.dependencies({0:at(0, 'SBranch', jump=12)}, {0})
    assert gaps == {0}
    before = dict(direct_msl='failed', pc_bytes='4', opcode='a')
    assert progress.compare(before, 'failed', '8', 'b', {('8', 'b')}) == 'predicted_later'
    assert progress.compare(before, 'failed', '8', 'b', {('8', 'a')}) == 'later'
    assert progress.compare(before, 'failed', '0', 'b', set()) == 'earlier'
    assert progress.compare(dict(direct_msl='ok'), 'failed', '0', 'b', set()) == 'regression'
    assert progress.compare(before, 'ok', '', '', set()) == 'translated'
    item = progress.Step(0, 8, 'MUBUF', 'BufferLoadFormatX', True, (), (), None, '',
                         'src2=ScalarRegister, idxen')
    assert progress.risks(item) == ['scalar_buffer_offset']
    # The linear scan keeps supporting evidence distinct from the real stop.
    def mem(pc, family, op, reads=(), writes=(), form=''):
        return progress.Step(pc, 4, family, op, True, reads, writes, None, '', form)
    seq = [at(0, 'SCbranchExecz', 'exec', '', 24),
           mem(4, 'SMEM', 'SLoadDwordx4', writes=('s0','s1','s2','s3')),
           at(8, 'SCselectB32', 'scc', 's3'),
           mem(12, 'MUBUF', 'BufferLoadFormatXy', writes=('v1','v2'), form='buffer=s0'),
           mem(16, 'MIMG', 'ImageSample', writes=('v4',), form='sampler=s0'),
           mem(20, 'SOPP', 'SWaitcnt', form='vmcnt=1'),
           at(24, 'VMulF32', 'v1', 'v5'), mem(28, 'SOPP', 'SWaitcnt', form='vmcnt=0'),
           at(32, 'VMulF32', 'v1', 'v5'), at(36, 'SEndpgm')]
    steps = {s.pc:s for s in seq}
    hints = {s.pc:h for s,h,_,_ in progress.contexts(steps)}
    assert 'conditional_scalar_read' in hints[4] and 'buffer_descriptor_rewritten' in hints[12]
    assert 'sampler_descriptor_rewritten' in hints[16]
    assert not hints[24] and not hints[32]  # vmcnt(1) retires the older buffer load
    for a, b in [('ImageLoad', 'ImageSample'), ('ImageSample', 'ImageLoad')]:
        images = [mem(0, 'MIMG', a, writes=('v0',)), mem(8, 'MIMG', b, writes=('v1',)),
                  mem(16, 'SOPP', 'SWaitcnt', form='vmcnt=1'),
                  at(20, 'VMulF32', 'v0', 'v2'), at(24, 'VMulF32', 'v1', 'v2')]
        waits = {s.pc:h for s,h,_,_ in progress.contexts({s.pc:s for s in images})}
        assert not waits[20] and waits[24] == ['pending_vm_read']
    checks = {'direct_msl': [('failed', '4', 'SLoadDwordx4', 'unproven pixel scalar read path')]}
    stops, events, skipped, context = progress.scan(steps, checks)
    assert len(stops) == 1 and stops[0][3] == 'wave_activity' and skipped == 0
    assert context[0][3] == 'SCbranchExecz@0->24'
    assert context[0][6:] == ('local', 'SCbranchExecz@0:fallthrough->4', '0:exec=entry')

    def path(site, *nodes):
        return progress.required_branches({s.pc:s for s in nodes}, site)

    # The untaken path jumps over the read. A textual interval ending
    # at byte 12 would lose the outer decision. Both conditions matter.
    nested = [at(0, 'SCbranchVccz', 's106 s107', jump=12), at(4, 'SBranch', jump=24),
              at(12, 'cmp', writes='scc'), at(16, 'SCbranchScc0', 'scc', jump=24),
              at(20, 'read'), at(24, 'SEndpgm')]
    assert path(20, *nested) == ('local', 'SCbranchVccz@0:taken->12 SCbranchScc0@16:fallthrough->20',
                                 '0:s106=entry 0:s107=entry 16:scc=cmp@12')
    assert path(24, *nested) == ('local', '', '')
    # The optional write may replace the incoming condition. Neither
    # edge of the first branch is mandatory after the join.
    joined = [at(0, 'SCbranchScc0', 'scc', jump=8), at(4, 'cmp', writes='scc'),
              at(8, 'SCbranchScc1', 'scc', jump=16), at(12, 'read'), at(16, 'SEndpgm')]
    assert path(12, *joined) == ('local', 'SCbranchScc1@8:fallthrough->12', '8:scc=ambiguous')
    assert path(12, *joined, at(4, 'write', writes='unknown'))[2] == '8:scc=unknown'
    loop = [at(0, 'cmp', writes='scc'), at(4, 'SCbranchScc1', 'scc', jump=12),
            at(8, 'SBranch', jump=0), at(12, 'read'), at(16, 'SSetpcB64')]
    assert path(12, *loop) == ('local', 'SCbranchScc1@4:taken->12', '4:scc=cmp@0')
    assert path(12, at(0, 'SBranch', jump=0), at(12, 'read')) == ('unreachable', '', '')
    assert path(4, at(0, 'SCbranchVccnz', jump=4), at(4, 'read')) == ('local', '', '')
    chain = [at(n, 'SCbranchExecz', jump=520) for n in range(0, 516, 4)]
    assert path(516, *chain, at(516, 'read'), at(520, 'SEndpgm')) == ('limit', '', '')
    for bad in (at(0, 'SSetpcB64'), at(0, 'SSwappcB64'), at(0, 'SRfeB64'),
                at(0, 'SCbranchExecz', jump=8), at(0, 'SCbranchVccz'), at(0, 'SBranch')):
        assert path(4, bad, at(4, 'read')) == ('incomplete', '', '')
    assert any(row[0] == 12 and row[3] == 'buffer_descriptor_rewritten' for row in events)
    for bad in ('', 'END\tx\n', 'END\ty', 'T\t4\t4\tEXP\tExp\t1\t\t\t\t\t'):
        try:
            list(progress.parse_stream(bad, ['x']))
        except ValueError:
            continue
        raise AssertionError('accepted incomplete trace')


def arithmetic():
    # Compile the device-independent emitted expression as constant C++ expressions.
    # The oracle extracts a Python integer field directly, including edge counts.
    header = Path(__file__).parent / 'anyps5/archive_vertex.hpp'
    body = header.read_text().split('inline uint vertex_extract64', 1)[1].split('\n}', 1)[0]
    source = ['#include <algorithm>', 'using uint = unsigned; using std::min;',
              'constexpr uint vertex_extract64' + body + '\n}']
    for vector in (0x83fe00a5dc710fca, 0xffffffffffffffff):
        for offset in (0, 1, 31, 32, 33, 63):
            for count in (0, 1, 31, 32, 33, 63, 64, 127):
                expected = (vector >> offset) & ((1 << count) - 1)
                for upper in (0, 1):
                    part = (expected >> (32 * upper)) & 0xffffffff
                    source.append(f'static_assert(vertex_extract64({vector & 0xffffffff}u, '
                                  f'{vector >> 32}u, {offset | count << 16}u, {upper}) == {part}u);')
    subprocess.run(['c++', '-std=c++20', '-fsyntax-only', '-xc++', '-'],
                   input='\n'.join(source), text=True, check=True)


def indexed_history(run, start, graphics_barrier, successor):
    # Generated from tests/gpu/indexed_vertex.s (V# 1) and interpolation.s
    # (M0 in S16). The selected three indices start one element past base.
    vs = raw(0x93ebff03, 0x80008, 0x8f6a8c6b, 0x8700ff03, 0xff, 0x887c6a00,
             0xbf900009, 0x81ea6bc0, 0x90fe6ac1, 0xf8000941, 0, 0x81ea00c0, 0xbf8cff0f, 0x90fe6ac1,
             0xf4080406, 0xfa000010, 0xbf8cc07f, 0xe0342018, 0x80040605, 0xe0382000, 0x80040805,
             0x7e040280, 0x7e0602f2, 0xbf8c3f70, 0xf80008cf, 0x03020706, 0xf800023f, 0x0b0a0908,
             0xf800020f, 0x03030303, 0xbf810000, 0)
    ps = raw(0xbfa00001, 0xbefc0310, 0xbeea047e, 0xbefe0a7e,
             0xc8200400, 0xc8240500, 0xc8300200, 0xc8280000, 0xc8250501, 0xc8210401,
             0xf0800f08, 0x00400408, 0xc82c0100, 0xc8000300, 0xc8290001, 0xc8310201,
             0xc82d0101, 0xc8010301, 0xbf8c3f70, 0x1008090a, 0x100a1705, 0x100c1906,
             0x100e0f00, 0x5e120f06, 0x5e100b04, 0xbefe046a, 0xf8001c0f, 0x908, 0xbf810000, 0, 0, 0)

    def header(base, code, slot, size=128):
        data = shader_header(1 if slot == 8 else 2, slot)
        struct.pack_into('<Q', data, 16, code)
        struct.pack_into('<Q', data, 32, base+96)
        struct.pack_into('<I', data, 68, size)
        struct.pack_into('<I', data, 100, code >> 8)
        return data

    cx = {0x318: 0x1100, 0x390: 0, 0x31b: 0, 0x31c: 0xa828, 0x31d: 0, 0x31e: 0x48,
          0x31f: 0x1200, 0x398: 0, 0x321: 0x1100, 0x3a0: 0, 0x323: 0, 0x324: 0,
          0x325: 0, 0x3a8: 0, 0x3b8: 0x4dc6c000, 0x3b0: (15 << 14) | 15,
          0x1e0: 0x65010504, 0x8e: 15, 0x8f: 15, 0x1c5: 4, 0x2d5: 0x02002000,
          0x200: 0, 0x201: 0, 0x203: 0x10, 0x204: 0x1080000, 0x205: 0x240, 0x292: 2,
          0x1b6: 2, 0x1b3: 2, 0x1b4: 2, 0x1b8: 0x1000000}
    sh = {0xc8: 0x810, 0xc9: 0, 8: 0x820, 9: 0, 0x8b: 0x30010, 0xb: 0x20}
    uc = {0x242: 4, 0x24a: 0}
    inputs = {0x110000: bytes(65536), 0x120000: bytes(4096),
              0x81000: vs, 0x82000: ps, 0x81100: header(0x81100, 0x81000, 0xc8),
              0x82100: header(0x82100, 0x82000, 8), 0x83004: raw(0, 2, 1), 0x84000: bytes(120),
              0x85000: bytes(64), 0x86010: raw(0x84000, 40 << 16, 3, 0x5204),
              0x87000: raw(0x26e1, 0x42021, 0x62021, 0x81c61),
              0x88000: bytes(256), 0x89000: bytes(16)}
    vertex = [0xc0087600, 0x8c, 0x85000, 16 << 16, 4, 0x4dfac, 0x86000, 0, 0x87000, 0]
    pixel = [0xc0107600, 12, 0x880, 0x03800000, 0, 0x90100fac, 0, 0x700000, 0, 0,
             0x92, 0xfff000, 0x6500000, 0, 0x89000, 16 << 16, 1, 0x4dfac]
    index = [0xc0002f00, 1, 0xc0012600, 0x83000, 0, 0xc0001300, 8, 0xc0017a00, 0x20000243, 0x401]
    packet = [0xc0033500, 3, 1, 3, 0]

    def attempt(want=None, after=(), context=cx, shaders=sh, config=uc, data=inputs,
                bank=vertex+pixel, setup=index, draw=packet, **kwargs):
        assets = dict(data)
        prefix = []
        for op, address, regs in [(0x9f, 0x80000, context), (0x63, 0x80100, shaders), (0x64, 0x80200, config)]:
            assets[address] = raw(*(v for item in regs.items() for v in item))
            prefix += [0xc0030000 | (op << 8), address, 0, 0x80000000, len(regs)]
        prefix += bank + setup
        run(want or f'blocked\t{start+len(prefix)}\tunproven_launch_writes',
            prefix + draw + list(after), assets, **kwargs)

    attempt('reduced\t1')
    end = start + 15 + len(vertex + pixel + index + packet)
    table = [0xc0036300, 0x80100, 0, 0x80000000, len(sh)]
    attempt('reduced\t1', table)
    attempt(f'blocked\t{end+len(table)}\tunproven_launch_writes', table + packet)
    attempt(f'blocked\t{end+len(table)}\tunproven_setup_owner', table * 2)
    for base, size in [(0x120000, 4096), (0x110000, 65536), (0x23000, 8), (0x80100, len(sh)*8)]:
        attempt(f'blocked\t{end}\tunproven_setup_owner', [0xc0039f00, base, 0, 0x80000000, size//8])
    attempt(after=[0xc0017600, 9, 0], shaders={k: v for k, v in sh.items() if k != 9})
    attempt(shaders={**sh, 0xc9: 1})
    attempt(shaders={**sh, 0xb: 0x21})
    attempt(shaders={**sh, 0x48: 1})
    attempt(shaders={8: 0x820, **sh})  # Nonadjacent LO and HI.
    attempt(config={**uc, 0x24a: 0xffffffff})
    attempt(config={**uc, 0x242: 17})
    attempt(setup=index[:-1] + [0x441])
    attempt(setup=index[2:])
    attempt(draw=packet[:-1] + [0x20])
    attempt(draw=[0xc0042700, 3, 0x83004, 0, 3, 0])
    attempt(bank=vertex + pixel[:-4] + [0x87000] + pixel[-3:])  # Aliased metadata and uniform.
    attempt(bank=vertex + pixel[:2] + [0x1200] + pixel[3:])
    for reg, value in [(0x318, 0x1000), (0x390, 0x100), (0x31f, 0x1100), (0x31f, 0x1201),
                       (0x321, 0), (0x325, 1), (0x3a8, 1), (0x3b0, 0), (0x31c, 0x8028),
                       (0x200, 1), (0x201, 1), (0x202, 1), (0x2e5, 1), (0x2e6, 1), (0x8e, 0xff),
                       (0x1c5, 0x44), (0x2d5, 0)]:
        attempt(context={**cx, reg: value})
    for address in inputs.keys() - {0x110000}:
        attempt(data={**inputs, address: inputs[address][:-1]})
    for address, replacement in [
            (0x81000, vs[:68] + raw(0xe01c2000) + vs[72:]),  # Buffer store.
            (0x82000, ps[:40] + raw(0xf0200f10) + ps[44:]),  # Image store.
            (0x82000, raw(0xffffffff) + ps[4:]), (0x81100, inputs[0x81100][:-4] + raw(1)),
            (0x82200, header(0x82200, 0x82000, 8)), (0x83004, raw(0, 3, 1)),
            (0x86010, raw(0x84000, 40 << 16, 2, 0x5204)), (0x87000, bytes(16))]:
        attempt(data={**inputs, address: replacement})
    attempt(data={k: v for k, v in inputs.items() if k != 0x120000})
    # Even an unselected registration cannot own either writable plane.
    for base in (0x120000, 0x110000):
        size = len(inputs[base])
        attempt(data={**inputs, base: ps + bytes(size-len(ps)), 0x82200: header(0x82200, base, 8, size)})
    attempt(data={**inputs, 0x82200: header(0x82200, 0x120100, 8)})
    attempt(shared={0x120000: bytes(4096)})
    attempt('blocked\t0\tconflicting_mixed_history', shared={0x88000: bytes([1])*256})
    attempt('reduced\t1', shared={0x88000: bytes(256)})
    # The second child can leave a different stage bound across retirement.
    attempt(child=[0xc0017600, 0x48, 1])

    # Rebind the same programs and texture, with a different index buffer,
    # base vertex, stream, metadata and both uniforms. The selected vertex
    # interval now begins one stride into a four-record stream.
    more = {**inputs, 0x8a004: raw(2, 0, 1), 0x8b028: bytes(120), 0x8c000: bytes(64),
            0x8d010: raw(0x8b000, 40 << 16, 4, 0x5204), 0x8e000: inputs[0x87000],
            0x8f000: bytes(16), 0x80300: raw(0x24a, 1)}
    context = [0xc0039f00, 0x80000, 0, 0x80000000, len(cx)]
    config = [0xc0036400, 0x80200, 0, 0x80000000, len(uc)]
    offset = [0xc0036400, 0x80300, 0, 0x80000000, 1]
    vs_users = vertex[:2] + [0x8c000] + vertex[3:6] + [0x8d000, 0, 0x8e000, 0]
    ps_users = pixel[:-4] + [0x8f000] + pixel[-3:]
    setup = index[:3] + [0x8a000] + index[4:]
    updates = [context, table, config, vs_users, ps_users, offset,
               setup[:2], setup[2:5], setup[5:7], setup[7:]]
    prefix = sum(updates, [])
    before_pixel = context + table + config + vs_users
    second_at = end + len(prefix)
    after = second_at + len(packet)

    def second(words=prefix, data=more, draw=packet, want=None, **kwargs):
        attempt(want or f'blocked\t{end+len(words)}\tunproven_launch_writes',
                words + draw, data=data, **kwargs)

    for i in range(len(updates)+1):
        second(sum(updates[:i], []), draw=[], want='reduced\t1')
    second(want='reduced\t2')
    second(prefix[len(context):], want='reduced\t2')  # Retain the checked CX state.
    second(draw=packet[:-1], want=f'blocked\t{second_at}\ttruncated_packet')
    second(draw=packet * 2, want=f'blocked\t{after}\tunproven_launch_writes')
    restore = [context[0], 0x80600, 0, context[3], 1]
    restored = {**more, 0x80600: raw(0xc, 0)}
    second(data=restored, draw=packet + restore, want='reduced\t2')
    second(data=restored, draw=packet + restore + [0xc0022000, 0x1100, 0, 0],
           want=f'blocked\t{after+len(restore)}\tunsupported_operation')
    for i in range(1, len(updates)):
        second(sum(updates[:i] + updates[i+1:], []))  # No stale setup from draw one.
    # The missing final user word has the right value on draw one. A write
    # after draw two cannot complete this draw's descriptor either.
    partial = [ps_users[0] - (1 << 16)] + ps_users[1:-1]
    second(before_pixel + partial + offset + setup, draw=packet + [0xc0017600, 0x1b, ps_users[-1]])
    second(context + config + vs_users + ps_users + offset + setup, draw=packet + table)
    second(prefix[:-1] + [0x441])
    second(draw=[packet[0], 3, 6, 3, 0], want=f'blocked\t{second_at}\tinvalid_index_extent')
    second(draw=packet[:-1] + [0x20])
    for address in more.keys() - inputs.keys() - {0x80300}:
        second(data={**more, address: more[address][:-1]})
    for address, value in [(0x8a004, raw(0, 3, 1)), (0x8e000, bytes(16)),
                           (0x8d010, raw(0x8b000, 40 << 16, 3, 0x5204)),
                           (0x80300, raw(0x24a, 0xffffffff))]:
        second(data={**more, address: value})
    second(want='blocked\t0\tconflicting_mixed_history', shared={0x8f000: bytes([1])*16})

    # A new SH table must resolve both whole registrations and decode the
    # selected code again, even when draw one used a valid pixel program.
    alternate = {**more, 0x91000: ps, 0x91100: header(0x91100, 0x91000, 8)}
    for regs, valid in [({**sh, 8: 0x910}, True), ({**sh, 8: 0x920}, False),
                        ({**sh, 9: 1}, False), ({k: v for k, v in sh.items() if k != 9}, False)]:
        new_sh = [table[0], 0x80400, 0, table[3], len(regs)]
        changed = context + new_sh + sum(updates[2:], [])
        assets = {**alternate, 0x80400: raw(*(v for item in regs.items() for v in item))}
        second(changed, assets, want='reduced\t2' if valid else None)
        if valid:
            second(changed, {**assets, 0x91000: ps[:40] + raw(0xf0200f10) + ps[44:]})
            second(changed, {**assets, 0x91100: assets[0x91100][:-4] + raw(1)})

    # A replacement mask with its own allocation is still a different
    # destination. Neither previous plane is an input or a setup table.
    for reg, value in [(0x31f, 0x1300), (0x31f, 0x1100), (0x318, 0x1200), (0x321, 0x1000),
                       (0x398, 1), (0x201, 1), (0x8e, 0xff), (0x325, 1)]:
        second(prefix + [context[0], 0x80500, 0, context[3], 1],
               {**more, 0x80500: raw(reg, value), 0x130000: bytes(4096)})
    for base in (0x110000, 0x120000):
        second(draw=packet + [context[0], base, 0, context[3], len(inputs[base])//8],
               want=f'blocked\t{after}\tunproven_setup_owner')
        second(data={**more, 0x8d010: raw(base-40, 40 << 16, 4, 0x5204)})
        second(before_pixel + ps_users[:2] + [base >> 8] + ps_users[3:] + offset + setup)
    for base in (0x87000, 0x89000, 0x8e000, 0x23000):
        second(before_pixel + ps_users[:-4] + [base] + ps_users[-3:] + offset + setup)
    for base in (0x87000, 0x88000, 0x89000, 0x81000, 0x81100):
        second([context[0], base, 0, context[3], len(inputs[base])//8] + prefix,
               want=f'blocked\t{end}\tunproven_setup_owner')

    # The same parent offsets must hold for either branch and every child
    # length. The child may update SH, UC and instances, but CX is local.
    enable = [0xc0022000, 0x31100, 0x92000, 0]
    disable = [0xc0022000, 0x1100, 0, 0]
    jump = [0xc0023f01, 0x93000, 0, 0x0f200002]
    short = [0xc0002f00, 2]
    push = [0xc0031068, 3, 0, 0, 0]
    pop = [0xc0011068, 2, 0]
    local = [0xc0039f00, 0x94000, 0, 0x80000000, 1]
    child = push + local + [0xc0017600, 8, 0] + short + pop
    set_at = after + len(restore)
    call_at = set_at + len(enable)
    flip_at = call_at + len(jump + disable)
    def blocked(at):
        return f'blocked\t{at}\tunsupported_operation'

    rejected = blocked(call_at)
    success = 'reduced\t2'

    def guarded(want, body=short, value=0, change=None, suffix=(), samples=3, **kwargs):
        words = enable + jump[:3] + [0x0f200000 | len(body)] + disable
        assets = {**restored, 0x92000: struct.pack('<Q', value), 0x93000: raw(*body),
                  0x95000: bytes(8), 0x96000: bytes(8)}
        if change:
            change(words, assets)
        second(data=assets, draw=packet + restore + words + list(suffix),
               want=want, samples=samples, **kwargs)

    def supply(words, assets):
        assets[0x94000] = raw(0x318, 0)

    guarded(success)
    guarded(success, child)  # A skipped child never looks up its missing table.
    guarded(rejected, child, 1 << 32)
    guarded(success, child, 1 << 32, supply)
    guarded(success, [0xc0036400, *local[1:]], 1, supply)
    guarded(success, [0xc0036300, *local[1:]], 1, supply)
    for bad in (push, pop, push + push + pop + pop, local, short[:-1],
                push + [0xc0004600, 0x2e] + pop,
                jump, [jump[0], 0x90000, 0, jump[3]], enable + jump + disable, packet,
                [0xc0031500, 1, 1, 1, 0x41], [0xc000ff00, 0], [0xc0001000, 1]):
        guarded(rejected, bad, 1, supply)
    guarded(f'blocked\t{call_at}\tinvalid_instances', [0xc0002f00, 0], 1)
    guarded(f'blocked\t{call_at}\tunproven_depth_shader_state',
            push + [0xc0004600, 0x2c, 0xc0012d00, 3, 2] + pop, 1)
    guarded(rejected, suffix=enable + jump + disable)  # Two IBs claim the same child.
    for extra in (enable + [jump[0], 0x98000, *jump[2:]] + disable, packet, restore, disable, short):
        guarded(blocked(flip_at), suffix=extra)
    # No call before draw two, without the CX table, or after a gap.
    attempt(blocked(end + len(restore)), restore + enable + jump + disable, data=restored)
    second(draw=packet + enable + jump + disable, want=blocked(after))
    second(data=restored, draw=packet + restore + short + enable + jump + disable,
           want=blocked(set_at + len(short)))
    guarded(blocked(set_at), change=lambda p, m: p.__delitem__(slice(4, 12)))
    guarded(rejected, change=lambda p, m: p.__delitem__(slice(8, 12)))
    for pos, bit in [(0, 1), (1, 1), (4, 1)]:
        guarded(blocked(set_at), change=lambda p, m: p.__setitem__(pos, p[pos] ^ bit))
    for pos, bit in [(2, 4), (3, 1 << 16)]:
        guarded(f'blocked\t{set_at}\tinvalid_predicate', change=lambda p, m: p.__setitem__(pos, p[pos] ^ bit))
    for pos, bit in [(5, 2), (6, 1 << 16), (7, 2), (7, 1 << 20), (8, 1), (9, 1), (10, 16), (11, 1)]:
        guarded(rejected, change=lambda p, m: p.__setitem__(pos, p[pos] ^ bit))
    # An exact predicate, IB and (only when taken) table must each have
    # their own fresh allocation. Contiguous partial snapshots don't count.
    for addr, body, value in [(0x92000, short, 0), (0x93000, short, 0), (0x94000, child, 1)]:
        for size in (0, 7, 9):
            def resize(words, assets):
                if size:
                    assets[addr] = bytes(size)
                else:
                    assets.pop(addr, None)
            guarded(rejected, body, value, resize)
        guarded(rejected, body, value, lambda p, m: m.update({addr: bytes(4), addr+4: bytes(4)}))
    guarded(rejected, change=lambda p, m: p.__setitem__(5, 0x92000))
    for addr in (0x21000, 0x22000, 0x23000, 0x80300, 0x80600, 0x90000):
        for pos in (2, 5):
            guarded(rejected, change=lambda p, m: p.__setitem__(pos, addr))
        guarded(rejected, push + [local[0], addr, *local[2:]] + pop, 1)
    for addr in (0x92000, 0x93000):
        guarded(rejected, push + [local[0], addr, *local[2:]] + pop, 1)
    for addr in (0x110000, 0x120000, 0x81000, 0x88000, 0x89000, 0x8f000):
        # Match the full extent, including the planes. Even a skipped IB
        # must not be assigned one of the existing draw owners.
        size = len(more[addr])
        guarded(rejected, change=lambda p, m: p.__setitem__(slice(5, 8), [addr, 0, 0x0f200000 | (size//4)]))
    guarded(rejected, shared={0x92000: bytes(8)})
    guarded('blocked\t0\tconflicting_mixed_history', shared={0x92000: raw(1, 0)})
    # A third slot is neither the previous flip nor the waited surface.
    # Its interior still cannot supply a predicate, IB or register table.
    for pos in (2, 5):
        def in_slot(words, assets):
            assets[0x130010] = assets.pop(words[pos])
            words[pos] = 0x130010
        guarded(rejected, change=in_slot, extra_slot=True)
    guarded(rejected, push + [local[0], 0x130010, *local[2:]] + pop, 1,
            lambda p, m: m.update({0x130010: raw(0x318, 0)}), extra_slot=True)
    for addr in (0x4000, 0x1c000, 0x20000, 0x50000):
        def stale(words, assets):
            words[5] = addr - 4
            assets[addr-4] = assets.pop(0x93000)
        reason = 'stale_call_history' if addr == 0x4000 else 'stale_mixed_history'
        guarded('blocked\t0\t' + reason, change=stale)

    def conflict(addr):
        def change(words, assets):
            supply(words, assets)
            assets[0x97000] = header(0x97000, addr+4, 8)
        return change

    for addr in (0x92000, 0x93000, 0x94000):
        guarded(rejected, child, 1, conflict(addr))

    # Derive the two scratch addresses from the parent, without counting
    # child words. Both closing labels must still be unclaimed.
    request = [0xc004105c, 7, 4, 1, 0, 1]
    ending = request.copy()
    for gcr in (0x103e0, 0x1c3e1):
        at = flip_at + len(ending)
        ending += graphics_barrier(at, (0x90000 + 4*(at+9) + 7) & ~7, gcr)
    close_at = flip_at + len(ending)
    ending += [0xc0064900, 0x06000528, 0x60000000, 0x95000, 0, 0, 0, 0,
               0xc0064900, 0x06000528, 0x42000000, 0x96000, 0, 0, 0, 0]
    guarded(success, child, suffix=ending, samples=4)
    guarded(success, child, 1 << 32, supply, ending, 4)
    guarded(blocked(flip_at+len(ending)), suffix=ending + request, samples=4)
    for pos in (0, 1, 2, 3):
        bad = ending.copy()
        bad[pos] ^= 1
        guarded(blocked(flip_at), suffix=bad, samples=4)
    cursor = len(request)
    while cursor < len(ending):
        at = flip_at + cursor
        guarded(f'blocked\t{at}\tincomplete_sync', suffix=ending[:cursor], samples=3 + int(at > close_at))
        bad = ending.copy()
        bad[cursor+1] ^= 1
        guarded(f'blocked\t{at}\tunsupported_sync', suffix=bad, samples=4)
        cursor += 2 + ((ending[cursor] >> 16) & 0x3fff)
    assert cursor == len(ending)
    for at in (close_at, close_at+8):
        for addr in (0x23000, 0x80600, 0x92000, 0x94000, 0x110000, 0x120000):
            bad = ending.copy()
            bad[at-flip_at+3] = addr
            guarded(f'blocked\t{at}\tunsupported_sync', child, 1, supply, bad, 4)
    guarded(f'blocked\t{close_at}\tunsupported_sync', change=conflict(0x95000), suffix=ending, samples=4)
    guarded(f'blocked\t{close_at}\tunsupported_sync', shared={0x95000: bytes(8)}, suffix=ending, samples=4)
    guarded(f'blocked\t{close_at+8}\tunsupported_sync', suffix=ending[:-5] + [0x95000] + ending[-4:], samples=4)
    guarded('blocked\t0\ttarget_clock_mismatch', suffix=ending)

    # Retire both graphics submissions before restoring queue user data.
    # Deliberately vary bank widths and use distinct nonzero label owners.
    banks = [0xc0027600, 0x240, 8, 7, 0xc0017600, 0xc, 6, 0xc0037600, 0x8c, 5, 4, 3]

    def queue_restore(n=0, bank=banks, first=None, base=None, change=None, clocks=2):
        labels = [0xa8000 + 0x100*n + 8*i for i in range(3)]
        if first is not None:
            labels[0] = first
        words = bank.copy()
        assets = {addr: bytes(8) for addr in labels}
        for addr, kind in zip(labels, (3, 3, 2)):
            words += [0xc0064900, 0x06000528, kind << 29, addr, 0, 0, 0, 0]
        if change:
            change(words, assets)
        return successor(words, assets, base or 0xa0000 + n*0x1000), 1, 7+n*2, clocks

    def replay(want, *records, taken=True, modify=supply, **kwargs):
        guarded(want, child, int(taken), modify, ending, 4, restores=records, **kwargs)

    zero = 'reduced\t0'
    first, middle, last = (queue_restore(i) for i in range(3))
    replay(zero, first)
    replay(zero, first, middle, taken=False, modify=None)
    replay(zero, first, middle, last)
    replay(rejected, first, modify=None)
    replay(f'blocked\t{end-len(packet)}\tunproven_launch_writes', first, child=[0xc0017600, 0x48, 1])
    replay(f'blocked\t{second_at}\tunproven_launch_writes', first,
           modify=lambda p, m: m.update({0x8a004: raw(0, 3, 1)}))
    guarded('blocked\t0\tunproven_queue_history', restores=(first,))  # No indexed flip.
    guarded(f'blocked\t{close_at+8}\tincomplete_sync', suffix=ending[:-8], samples=4, restores=(first,))
    replay('blocked\t0\tcapture_target_mismatch', first, stale=True)
    replay('blocked\t0\tqueue_sequence_gap', first, last)
    replay('blocked\t0\tqueue_sequence_gap', first, replace=('suspend 1 6\n', ''))
    replay('blocked\t0\tsuspend_before_retirement', first, replace=('retire 4\n', ''))
    replay('blocked\t0\tunproven_queue_history', (first[0], 2, 2, 2), first)
    for index in (4, 5, 6):
        replay('blocked\t0\tstale_display_registration', first, middle, omit_display=index)
        replay('blocked\t0\ttarget_clock_mismatch', first, middle,
               replace=(f'retire {index}\n', f'clock 1\nretire {index}\n'))

    # The target carries no shader registrations. Extra journal ranges may
    # hold storage but cannot substitute for a missing indexed header.
    extra = struct.pack('<QQQQ', 1, 0, 0x81100, len(inputs[0x81100])) + inputs[0x81100]
    replay(f'blocked\t{end-len(packet)}\tunproven_launch_writes', first,
           modify=lambda p, m: m.pop(0x81100), following_ranges=extra)
    replay('blocked\t0\tcapture_resource_checksum', first,
           alter=lambda d: (d.parent/'4'/'ranges.bin').write_bytes(extra))
    replay('blocked\t0\tcapture_submission_checksum', first,
           alter=lambda d: (d.parent/'4'/'frame.ps5s').write_bytes(first[0]))

    # No reads or label reuse through either parent, either child, a plane,
    # an unsnapshotted store, a table, a prior label or a program declaration.
    stale = f'blocked\t{len(banks)}\tstale_graphics_history'
    for addr in (0xb000, 0x14000, 0x19000, 0x1d000, 0x30000, 0x5fff8, 0x23000, 0x80100,
                 0x81008, 0x82100, 0x8b028, 0x90008, 0x92000, 0x93000, 0x94000,
                 0x95000, 0x96000, 0x120ff8):
        replay(stale, queue_restore(first=addr))
    replay(stale, queue_restore(first=0xa7078), modify=conflict(0xa7000))
    replay(stale, queue_restore(first=0xa7078), shared={0x97000: header(0x97000, 0xa7000, 8)})
    replay(f'blocked\t{after}\tunproven_setup_owner', first, modify=conflict(0x80600))
    replay('blocked\t0\tstale_mixed_history', first, shared={0x97000: header(0x97000, 0x120100, 8)})
    replay('blocked\t0\tconflicting_mixed_history', first, shared={0x97000: header(0x97000, 0x1d000, 8)})
    replay('blocked\t0\tstale_mixed_history', first, modify=conflict(0x1d000))
    replay('blocked\t0\tunproven_setup_owner', first, modify=conflict(0x90000))
    replay('blocked\t0\tactive_display_write', first, modify=conflict(0x130000), extra_slot=True)
    replay(stale, first, queue_restore(1, first=0xa8008), last)
    replay(stale, first, middle, queue_restore(2, first=0xa0008))
    replay('blocked\t0\tstale_graphics_history', first, queue_restore(1, base=0xa8008))
    replay('blocked\t0\tstale_graphics_history', queue_restore(base=0x7fffc))
    replay(f'blocked\t{len(banks)}\tstale_call_history', queue_restore(first=0x4000))
    for addr in (0x100008, 0x11fff8, 0x130008):
        replay(f'blocked\t{len(banks)}\tactive_display_write', queue_restore(first=addr), extra_slot=True)
    replay(zero, queue_restore(first=0x121000))  # First byte beyond the mask.
    replay(blocked(0), queue_restore(bank=[0xc0027600, 0x24f] + banks[2:]))
    replay(blocked(4), queue_restore(bank=banks[:4] + [0xc0017600, 8, 1] + banks[7:]))
    replay(blocked(7), queue_restore(bank=banks[:7] + packet), middle)
    replay(blocked(len(banks)), queue_restore(change=lambda p, m: p.__setitem__(-23, 0x52d)))
    replay(blocked(len(banks)+16), queue_restore(change=lambda p, m: p.__setitem__(-6, 0x42000000)))
    replay(f'blocked\t{len(banks)+16}\tincomplete_sync',
           queue_restore(change=lambda p, m: p.__delitem__(slice(-8, None))), middle)
    replay(f'blocked\t{len(banks)}\tmissing_range',
           queue_restore(change=lambda p, m: m.update({0xa8000: bytes(4), 0xa8004: bytes(4)})))
    replay(f'blocked\t{len(banks)}\tmissing_range', queue_restore(change=lambda p, m: m.pop(0xa8000)))
    replay(f'blocked\t{len(banks)+16}\tunproven_setup_owner',
           queue_restore(change=lambda p, m: m.update({0xa8010: bytes(16)})))
    replay(f'blocked\t{len(banks)+8}\tstale_graphics_history',
           queue_restore(change=lambda p, m: p.__setitem__(-13, 0xa8000)))
    replay(blocked(len(banks)+24), first, queue_restore(1, change=lambda p, m: p.extend(packet)), last)

    # A different queue publishes two clocks and a zero, with no graphics
    # register writes. Use independent serials, storage and cache policies.
    def releases(n=0, queue=41, clocks=2, base=None, label=None, change=None):
        start = 0xb0000 + n*0x1000
        labels = [label if label is not None else start, start+16, start+32]
        words = []
        assets = {addr: raw(17, 23) for addr in labels}
        for addr, policy, kind in zip(labels, (0, 1, 2), (3, 3, 2)):
            words += [0xc0064900, 0x528 | (policy << 25), kind << 29, addr, 0, 0, 0, 0]
        if change:
            change(words, assets)
        return successor(words, assets, base or start+128), queue, n+1, clocks

    def across(want, sync, *later, **kwargs):
        replay(want, first, middle, last, sync, *later, **kwargs)

    sync, again = releases(), releases(1)
    fourth, fifth, sixth = (queue_restore(i) for i in range(3, 6))
    across(zero, sync, fourth)
    across(zero, sync, fourth, fifth, taken=False, modify=None)
    across(zero, sync, fourth, fifth, again, sixth)
    # Move only the first synchronization buffer away from the mixed
    # parent. Its last qword stays reserved even after both flips.
    early = successor([0xc0064900, 0x528, 3 << 29, 0x4000, 0, 0, 0, 0], {0x4000: bytes(8)}, 0xb3000)
    across('blocked\t0\tstale_graphics_history', releases(label=0xb3018), fourth, first=early)
    across(zero, releases(label=0xb3020), fourth, first=early)
    across('blocked\t0\tmissing_queue_prefix', again, fourth)
    across('blocked\t0\tqueue_sequence_gap', sync, fourth, sync, fifth)
    across('blocked\t0\tqueue_sequence_gap', sync, fourth, replace=('suspend 1 12\n', ''))
    across('blocked\t0\tinvalid_capture_order', sync, fourth, replace=('retire 8\n', ''))
    across('blocked\t0\tcapture_position_mismatch', sync, fourth, replace=('submit 8 41 ', 'submit 8 42 '))
    across('blocked\t0\tstale_display_registration', sync, fourth, omit_display=8)
    across('blocked\t0\tcapture_submission_checksum', sync, fourth,
           alter=lambda d: (d.parent/'8'/'frame.ps5s').write_bytes(again[0]))
    across('blocked\t0\tmissing_capture_file', sync, fourth,
           alter=lambda d: (d.parent/'8'/'ranges.bin').unlink())
    for queue in (32, 90):
        across('blocked\t0\tunproven_queue_history', releases(queue=queue), fourth)
    for clocks in (1, 3):
        across('blocked\t0\ttarget_clock_mismatch', releases(clocks=clocks), fourth)
    across('blocked\t0\tunproven_setup_owner', releases(label=0, clocks=1), fourth)
    across('blocked\t0\tunproven_setup_owner', releases(label=0xb0004), fourth)
    across(blocked(0), (fourth[0], 41, 1, 2), fourth)
    across(blocked(24), releases(change=lambda p, m: p.extend(packet)), fourth)
    across('blocked\t16\tincomplete_sync', releases(change=lambda p, m: p.__delitem__(slice(16, None))), fourth)
    for pos, value in [(1, 0x52d), (2, 0x62000000), (13, 1), (15, 1), (18, 0x42000000), (22, 1)]:
        across(blocked(pos//8*8), releases(change=lambda p, m: p.__setitem__(pos, value)), fourth)
    across(blocked(8), releases(change=lambda p, m: p.__setitem__(slice(8, 24), p[16:]+p[8:16])), fourth)
    across('blocked\t0\tmissing_range', releases(change=lambda p, m: m.pop(0xb0000)), fourth)
    across('blocked\t0\tmissing_range',
           releases(change=lambda p, m: m.update({0xb0000: bytes(4), 0xb0004: bytes(4)})), fourth)
    across('blocked\t8\tunproven_setup_owner', releases(change=lambda p, m: m.update({0xb0010: bytes(9)})), fourth)
    across('blocked\t0\tunproven_setup_owner', releases(change=lambda p, m: m.update({0xb0040: bytes(8)})), fourth)
    across('blocked\t16\tstale_graphics_history', releases(change=lambda p, m: p.__setitem__(19, 0xb0000)), fourth)
    for addr in (0x3008, 0x1c000, 0x80108, 0x92000, 0x95000, 0xa0008, 0xa8210, 0x120ff8):
        across('blocked\t0\tstale_graphics_history', releases(label=addr), fourth)
    for addr in (0x100008, 0x11fff8):
        across('blocked\t0\tactive_display_write', releases(label=addr), fourth)
    across('blocked\t0\tstale_call_history', releases(label=0x4000), fourth)
    across('blocked\t0\tstale_graphics_history', releases(base=0xa7ffc), fourth)
    across('blocked\t0\tstale_graphics_history', sync, queue_restore(3, base=0xb0024))
    for addr in (0xb0000, 0xb0010, 0xb0020, 0xb00d8):
        across(stale, sync, queue_restore(3, first=addr))
    across('blocked\t0\tstale_graphics_history', sync, fourth, releases(1, label=0xb0010), fifth)
    across('blocked\t0\tstale_graphics_history', sync, fourth, releases(1, base=0xa8300), fifth)

    # Two fresh timestamps surround a CX table. Neither queue retirement
    # nor an unchanged snapshot establishes availability of a flipped slot.
    table_at = len(banks) + 8
    wait_at = table_at + 5 + 8
    wait = [0xc0021018, 7, 3, 0]

    def next_setup(want, table=0xc1000, suffix=wait, change=None, clocks=2,
                   surfaces=None, later=(), **kwargs):
        words = banks + [0xc0064900, 0x528, 3 << 29, 0xc2000, 0, 0, 0, 0,
                         0xc0039f00, table, 0, 0x80000000, 2,
                         0xc0064900, 0x528, 3 << 29, 0xc2010, 0, 0, 0, 0] + suffix
        assets = {0xc2000: bytes(8), 0xc2010: bytes(8), table: raw(1, 0, 2, 3)}
        assets.update({0x100000: bytes(65536)} if surfaces is None else surfaces)
        if change:
            change(words, assets)
        target = (successor(words, assets, 0xc0000), 1, 17, clocks)
        across(want, sync, fourth, fifth, again, target, *later, **kwargs)

    # The same two intervening queues permit a fresh restore. Neither
    # outstanding flip has a scan-out completion, even with a full snapshot.
    across(zero, sync, fourth, fifth, again, sixth, extra_slot=True)
    pending = f'blocked\t{wait_at}\tunproven_rendering_wait'
    missing = f'blocked\t{wait_at}\tunproven_wait_surface'
    next_setup(pending)
    next_setup(pending, surfaces={0x100000: bytes([1])*65536})
    next_setup(pending, suffix=[wait[0], 7, 4, 0], surfaces={0x110000: bytes(65536)})
    # Check the port before looking for a surface on the wrong registration.
    next_setup(pending, suffix=[wait[0], 8, 3, 0], surfaces={})
    next_setup(pending, suffix=[wait[0], 7, 0xffffffff, 0])
    # Neither a later flip packet nor a valid subsequent submission can
    # complete an earlier wait retroactively.
    next_setup(pending, suffix=wait + request)
    next_setup(pending, later=(queue_restore(6),))
    next_setup('blocked\t0\tstale_display_registration', omit_display=11)
    next_setup('blocked\t0\tqueue_sequence_gap', replace=('suspend 1 16\n', ''))
    for surfaces in ({}, {0x110000: bytes(65536)}, {0x100000: bytes(65535)},
                     {0x100000: bytes(65532), 0x10fffc: bytes(4)}):
        next_setup(missing, surfaces=surfaces)
    # A code declaration can alias the surface even when its own header
    # has distinct storage. Check the far end and the disjoint boundary.
    for address, want in [(0x10ff00, missing), (0xffe00, pending)]:
        next_setup(want, change=lambda p, m: m.update({0xc3000: header(0xc3000, address, 8, 512)}))
    # An unused third slot is outside the supported post-flip grammar.
    next_setup(blocked(wait_at), suffix=[wait[0], 7, 5, 0], surfaces={0x130000: bytes(65536)},
               extra_slot=True)
    next_setup(f'blocked\t{wait_at}\tincomplete_sync', suffix=[])
    next_setup(blocked(wait_at), suffix=packet)
    next_setup(blocked(wait_at), suffix=wait[:-1] + [1])
    next_setup(blocked(wait_at-8), change=lambda p, m: p.__setitem__(wait_at-6, 2 << 29), clocks=1)
    next_setup(f'blocked\t{table_at}\tunsupported_register',
               change=lambda p, m: m.update({0xc1000: raw(1, 0, 0x400, 1)}))
    next_setup(f'blocked\t{table_at}\tunproven_setup_owner',
               change=lambda p, m: m.update({0xc1000: bytes(8), 0xc1008: bytes(8)}))
    for addr in (0x88000, 0xb0000, 0xb1010, 0xa8408):
        next_setup(f'blocked\t{table_at}\tstale_graphics_history', table=addr)
    next_setup(f'blocked\t{table_at}\tunproven_setup_owner',
               change=lambda p, m: m.update({0xc3000: header(0xc3000, 0xc1008, 8)}))
    next_setup(f'blocked\t{wait_at-8}\tstale_graphics_history',
               change=lambda p, m: p.__setitem__(wait_at-5, 0xc2000))


def fixtures(probe, tmp):
    def shader(name, body):
        code = program(body)
        path = tmp / f'primitive-{name}.bin'
        path.write_bytes(struct.pack(f'<{len(code)}I', *code))
        return path

    def decode(path):
        def invoke(*modes):
            return subprocess.run([probe, '--no-metal', *modes, path],
                                  text=True, capture_output=True, check=True).stdout
        trace = invoke('--steps')
        rows = lambda stream: [s for s in stream.splitlines() if s.startswith('R\t')]
        assert rows(re.sub(r" \[archive_\w+\.hpp:\d+\]", "", trace)) == rows(invoke())
        return next(progress.parse_stream(trace, [path.name]))

    setup = [mov(20,129), mov(21,130), mov(106,129)]
    extract = sop(0x94800000,106,20,106)
    finish = [sop(0x85000000,0,129,128),0x7e0a026a,0x7e10026b]
    for i in range(4):
        add = sop(0x80000000 | ((0x2e+i) << 23),106,106,255)
        good = shader(str(i), setup + [add, 0x200000, extract] + finish)
        steps, checks = decode(good)
        assert all(checks[k][0][0] == 'ok' for k in ('ir32','ir64','direct_msl'))
        x, y = [s for s in steps.values() if s.op in (f'SLshl{i+1}AddU32', 'SBfeU64')]
        assert 's106' in x.writes and set(y.reads) == {'s20','s21','s106'}
        assert set(y.writes) == {'scc','s106','s107'}
        assert x.pc in progress.dependencies(steps, {x.pc})[0][y.pc]
    bad = shader('partial', [mov(20,129), mov(106,129), extract])
    for path in (bad, shader('undefined', [add, 0x200000]),
                 shader('odd', setup + [sop(0x94800000,23,20,106)])):
        assert decode(path)[1]['direct_msl'][0][0] == 'failed'

    def analyze(name, *args, fails=False, status=0):
        out = tmp/name
        previous = (out/"summary.json").read_bytes() if (out/"summary.json").is_file() else None
        cmd = [sys.executable, '-B', progress.__file__, '--probe', probe, '--out', out, *args]
        result = subprocess.run(cmd, text=True, capture_output=True)
        assert result.returncode == (2 if fails else status), result.stderr
        if fails:
            assert ((out/'summary.json').read_bytes() if (out/'summary.json').is_file() else None) == previous
            return result.stderr
        return json.loads((out/'summary.json').read_text())

    assert analyze('first', good, good, bad)['direct_msl'] == {'ok':1, 'failed':1}
    assert analyze('second', bad, good, '--against', tmp/'first')['changes'] == {'same':1,'retained':1}
    assert analyze('lost', bad, '--against', tmp/'first', '--fail-on-regression', status=3)['baseline_only'] == 1
    analyze('first', bad, fails=True)
    with (tmp/'first'/'allocations.csv').open() as f:
        rows = list(csv.DictReader(f))
    assert len(rows) == 2 and rows[1]['opcode'] == 'SBfeU64'
    for kind, payload in (('ps5s', snapshot()), ('ps5c', request())):
        path = tmp / ('sample.' + kind)
        path.write_bytes(payload)
        result = analyze(kind, '--snapshot', path)
        assert result['snapshot']['request_shader_count'] == 1
        assert result['allocations'] == int(kind == 'ps5s')
        if kind == 'ps5s':
            assert result['snapshot']['command_reduction']['status'] == 'blocked'
        assert (tmp/kind/'request/records.csv').is_file()
        analyze(kind+'-mixed', '--snapshot', path, good, fails=True)
        path.write_bytes(payload[:-2] + b'xx')
        analyze(kind+'-corrupt', '--snapshot', path, fails=True)
    # A generic release is valid outside an ordered barrier. Keep the
    # embedded registered program unchanged as we vary the command stream.
    def submission(words, change=None, empty=False, live=False, resources=None, extra=()):
        data = snapshot(change)
        if live:
            struct.pack_into('<I', data, 8, 2)  # Simulate a queue capture for structural checks.
        struct.pack_into('<I', data, 40, len(words))
        data[44:48] = struct.pack(f'<{len(words)}I', *words)
        if empty or resources is not None:
            struct.pack_into('<I', data, 28, 0)
            del data[44+len(words)*4+24:-4]
            extra = resources or ()
        if extra:
            count, = struct.unpack_from('<I', data, 28)
            struct.pack_into('<I', data, 28, count + len(extra))
            for address, body in extra:
                data[-4:-4] = struct.pack('<QI', address, len(body)) + body
        struct.pack_into('<I', data, len(data)-4, zlib.crc32(data[:-4]))
        saved = tmp/'commands.ps5s'
        saved.write_bytes(data)
        return saved

    release = [0xc0064900, 0x0422062f, 0x41030000, 0x56789ab8, 0x1234,
               0x55667788, 0x11223344, 0x01234567]
    acquire = [0xc0065800, 0x40, 0x123, 0x23, 0x3456, 0x12345, 0x3456, 0x5e345]
    draw = [0xc0012d00, 3, 2]
    event = [0xc0004600, 0x410]
    missing = [0xc0039f00, 0x8000, 0, 0x80000000, 1]
    result = analyze('release', '--snapshot', submission(release + acquire + draw))
    assert result['snapshot']['command_reduction'] == dict(status='reduced', draws=1)
    assert result['snapshot']['request_shader_count'] == 1
    for words, reason, at in [
            (release[:-1], 'truncated_packet', 0),
            ([release[0]-0x10000] + release[1:-1], 'invalid_release', 0),
            ([release[0], 0] + release[2:], 'invalid_standalone_release', 0),
            (event, 'incomplete_sync', 2),
            (event + draw, 'sync_order', 2),
            (event + release, 'unsupported_sync', 2),
            (release + missing, 'missing_range', 8)]:
        result = analyze(reason, '--snapshot', submission(words))
        assert result['snapshot']['command_reduction'] == dict(status='blocked', reason=reason, word=at)
        assert result['snapshot']['request_shader_count'] == 1

    # A direct grid with fresh SH state can enclose its flush in a DCB
    # marker. The dispatch and metadata must not count as draws.
    table = [0xc0036300, 0x8000, 0, 0x80000000, 1]
    bank = [0xc0087600, 0x240] + list(range(8))
    grid = [0xc0031500, 4, 1, 1, 0x41]
    launch = table + bank + grid
    push = [0xc001102c, 0x64636261, 0]
    flush = event + [0xc0065800, 0x7fc0, 0xfffffffe, 0xff, 1, 0, 0x19, 0x380]
    pop = [0xc0017904, 0x342, 0xc2000000]
    marked = push + flush + pop
    pairs = [(0x8000, struct.pack('<II', 0x20, 1))]

    def check_marker(name, words, expected, resources=pairs):
        result = analyze('marker-' + name, '--snapshot', submission(words, extra=resources))
        assert result['snapshot']['command_reduction'] == expected, name

    # A fresh fourteen-user image bank permits a two-dimensional group
    # dispatch. Synchronization and subsequent draws still reduce separately.
    image = [0xc00e7600, 0x240] + list(range(14))
    prefix = table + image
    plane = [0xc0031500, 7, 3, 1, 0x41]
    for name, packet in [('unit', grid), ('threads', grid[:-1] + [0x61]),
                         ('plane', plane), ('limit', [plane[0], 0x55555555, 3, 1, 0x41])]:
        check_marker('image-' + name, prefix + packet + acquire + draw,
                     dict(status='reduced', draws=1))
    for name, setup, packet in [
            ('no-table', image, plane), ('no-bank', table, plane),
            ('short', table + bank, plane), ('stale', prefix + grid, plane),
            ('wrong-base', table + [image[0], 0x241] + image[2:], plane),
            ('zero-x', prefix, [plane[0], 0, 3, 1, 0x41]),
            ('zero-y', prefix, [plane[0], 7, 0, 1, 0x41]),
            ('zero-z', prefix, [plane[0], 7, 3, 0, 0x41]),
            ('depth', prefix, [plane[0], 7, 3, 2, 0x41]),
            ('overflow', prefix, [plane[0], 0x55555556, 3, 1, 0x41]),
            ('flags', prefix, plane[:-1] + [0x43]),
            ('threads', prefix, plane[:-1] + [0x61]),
            ('length', prefix, [0xc0021500, 7, 3, 0x41])]:
        check_marker('invalid-image-' + name, setup + packet,
                     dict(status='blocked', reason='unsupported_dispatch', word=len(setup)))
    check_marker('image-missing', prefix + plane, dict(status='blocked', reason='missing_range', word=0), [])
    check_marker('image-truncated', prefix + plane[:-1],
                 dict(status='blocked', reason='truncated_packet', word=len(prefix)))
    check_marker('image-sync', prefix + plane + event + draw,
                 dict(status='blocked', reason='sync_order', word=len(prefix + plane + event)))
    check_marker('image-marker', prefix + plane + marked,
                 dict(status='blocked', reason='unsupported_operation', word=len(prefix + plane)))

    check_marker('draw', launch + marked + draw, dict(status='reduced', draws=1))
    check_marker('short', launch + [0xc000102c, 0x747374] + flush + pop,
                 dict(status='reduced', draws=0))
    check_marker('missing', launch + marked, dict(status='blocked', reason='missing_range', word=0), [])
    check_marker('truncated', launch + push[:-1],
                 dict(status='blocked', reason='truncated_packet', word=20))
    for index in (0, 3, 4, 5, 12, 13, 14, 15):
        changed = marked.copy()
        changed[index] ^= 1
        check_marker(str(index), launch + changed,
                     dict(status='blocked', reason='unsupported_operation', word=20))
    for name, prefix, body in [
            ('no-table', bank + grid, marked),
            ('wrong-bank', table + [bank[0], 0x241] + bank[2:] + grid, marked),
            ('dimensions', launch[:-1] + [0x61], marked),
            ('barrier', launch + event, marked),
            ('length', launch, [0xc002102c] + push[1:] + [0] + flush + pop),
            ('unterminated', launch, [0xc000102c, 0x64636261] + flush + pop),
            ('padding', launch, push[:-1] + [0x100] + flush + pop),
            ('order', launch, push + pop + flush),
            ('unclosed', launch, push + flush)]:
        check_marker(name, prefix + body,
                     dict(status='blocked', reason='unsupported_operation', word=len(prefix)))

    # Two complete twelve-word user banks share one SH table.
    first = [0xc00c7600, 0x240] + list(range(12))
    second = [0xc00c7600, 0x240] + list(range(12, 24))
    pair = table + first + grid + second + grid
    partial = [0xc0004600, 0x407]
    both = push + partial + flush + pop
    # Each image flush requires both events. A subsequent full replacement
    # can inherit the same table only across consecutive checked markers.
    run = table + image + plane
    repeat = image[:2] + list(range(14, 28)) + plane
    check_marker('image-full', run + both, dict(status='reduced', draws=0))
    check_marker('image-repeat', run + both + both + repeat + both + draw,
                 dict(status='reduced', draws=1))
    check_marker('image-resource', run + both, dict(status='blocked', reason='missing_range', word=0), [])
    for name, before, after in [
            ('order', run, push + event + partial + flush[2:] + pop),
            ('unterminated', run, push[:-1] + [0x61626364] + both[len(push):]),
            ('stale', run + draw, both), ('partial', run + both, marked),
            ('unclosed', run + both + repeat, both[:-len(pop)])]:
        check_marker('image-marker-' + name, before + after,
                     dict(status='blocked', reason='unsupported_operation', word=len(before)))
    for index in (0, *range(len(push), len(both))):
        changed = both.copy()
        changed[index] ^= 1
        check_marker('image-field-' + str(index), run + changed,
                     dict(status='blocked', reason='unsupported_operation', word=len(run)))
    for name, between, tail in [('gap', draw + image, both), ('short', bank, both),
                                ('missing', image, draw), ('stale', [], both)]:
        before = run + both + between
        check_marker('image-reuse-' + name, before + plane + tail,
                     dict(status='blocked', reason='unsupported_dispatch', word=len(before)))

    # The four unaddressed events require a complete in-command scratch
    # barrier. Recompute the aligned scratch address for each packet position.
    def graphics_barrier(at, label=None, gcr=0x103c0):
        if label is None:
            label = (0x3000 + 4 * (at + 8) + 11) & ~7
        return ([0xc0004600, 0x407] + event + [0xc0004600, 46, 0xc0004600, 44] +
                [0xc0081000] + [0] * 9 +
                [0xc0055000, 0xc0000000, 0, 0, label, 0, 4,
                 0xc0064900, 0x06000514, 0x20000000, label, 0, 1, 0, 0,
                 0xc0027904, 0x342, 0xc8010000, label,
                 0xc0053c00, 0x06000013, label, 0, 1, 0xffffffff, 25,
                 0xc0017904, 0x342, 0xc8000000] + flush[2:-1] + [gcr])

    barrier = graphics_barrier(0)
    check_marker('graphics-alone', barrier, dict(status='reduced', draws=0))
    check_marker('graphics-draw', release + graphics_barrier(len(release)) + draw,
                 dict(status='reduced', draws=1))
    check_marker('graphics-repeat', barrier + graphics_barrier(len(barrier)) + draw,
                 dict(status='reduced', draws=1))
    check_marker('graphics-resource', barrier + missing,
                 dict(status='blocked', reason='missing_range', word=len(barrier)), [])
    check_marker('graphics-delayed', run[:-len(plane)] + graphics_barrier(len(run)-len(plane)) + plane,
                 dict(status='blocked', reason='unsupported_dispatch', word=len(run)-len(plane)+len(barrier)))
    check_marker('graphics-truncated', barrier[:-1],
                 dict(status='blocked', reason='truncated_packet', word=len(barrier)-8))
    for name, bad in [('short', barrier[:8]), ('no-acquire', barrier[:-8]),
                      ('order', barrier[:2] + barrier[4:6] + event + barrier[6:]),
                      ('interrupted', barrier[:8] + draw + barrier[8:]),
                      ('alias', graphics_barrier(0, 0x3000)),
                      ('external', graphics_barrier(0, 0x8000))]:
        check_marker('graphics-' + name, bad, dict(status='blocked', reason='unsupported_sync', word=0))
    for index in (1, 2, 5, 7, 9, 10, 18, 19, 20, 22, 24, 26, 27, 28, 30, 35, 38, 39, 41,
                  42, 43, 45, 48, 49, 54):
        bad = barrier.copy()
        bad[index] ^= 1
        check_marker('graphics-field-' + str(index), bad,
                     dict(status='blocked', reason='unsupported_sync', word=0))

    # After a three-word draw the NOP starts at 0x302c. Its first
    # payload dword is already aligned and owns the entire 32-byte label.
    alternate = graphics_barrier(len(draw), 0x3030, 0x103e0)
    check_marker('dma-alternate', draw + alternate + draw, dict(status='reduced', draws=2))
    rejected = dict(status='blocked', reason='unsupported_sync', word=len(draw))
    for gcr in (0x320, 0xc3a1, 0x1c3e1, 0x103e1):
        check_marker(f'dma-control-{gcr}', draw + alternate[:-1] + [gcr], rejected)
    for index in (1, 9, 19, 22, 26, 28, 30, 35, 38, 39, 41, 42, 48, 49, 50, 51, 52, 53):
        bad = alternate.copy()
        bad[index] ^= 1
        check_marker(f'dma-field-{index}', draw + bad, rejected)
    check_marker('dma-other-label', draw + graphics_barrier(len(draw), 0x3038, 0x103e0), rejected)
    check_marker('dma-incomplete', draw + alternate[:-8], rejected)
    check_marker('dma-interrupted', draw + alternate[:-8] + draw + alternate[-8:], rejected)
    overlap = submission(draw + alternate, extra=[(0x3030, bytes(4))])
    assert 'Overlap' in analyze('dma-snapshot', '--snapshot', overlap, fails=True)
    conflict = release[:3] + [0x3030, 0] + release[5:]
    check_marker('dma-prior-release', conflict + graphics_barrier(len(conflict), gcr=0x103e0),
                 dict(status='blocked', reason='unsupported_sync', word=len(conflict)))
    check_marker('dma-later-release', draw + alternate + conflict,
                 dict(status='blocked', reason='sync_label', word=len(draw + alternate)))

    # Unlike graphics-delayed's unrelated register, this table supplies
    # fold_indexed_compute's program pair, resources and all three axes.
    compute = [(0x20c, 11), (0x20d, 0), (0x212, 1), (0x213, 0xb9c),
               (0x207, 8), (0x208, 8), (0x209, 1)]

    def delayed(name, regs=compute, users=image, before=(), gap=(), after=(), packet=plane,
                tail=(), expected=None):
        setup = list(before) + table[:-1] + [len(regs)] + users + list(gap)
        prefix = setup + graphics_barrier(len(setup)) + list(after)
        data = b''.join(struct.pack('<II', *pair) for pair in regs)
        check_marker('delayed-' + name, prefix + packet + list(tail),
                     expected or dict(status='blocked', reason='unsupported_dispatch', word=len(prefix)),
                     [(0x8000, data)])

    delayed('draw', tail=draw, expected=dict(status='reduced', draws=1))
    delayed('repeat-checksum', regs=compute + [(0x228, 0), (0x22a, 2), (0x22a, 3)],
            packet=[plane[0], 0x55555555, 3, 1, 0x41], expected=dict(status='reduced', draws=0))
    for j, (reg, _) in enumerate(compute):
        delayed('missing-' + str(j), regs=compute[:j] + compute[j+1:],
                before=[0xc0017600, reg, 1])
        delayed('duplicate-' + str(j), regs=compute + [(reg, 2)])
    delayed('split', regs=compute[:1] + compute[2:] + compute[1:2])
    delayed('null', regs=[(0x20c, 0)] + compute[1:])
    delayed('count', regs=compute[:3] + [(0x213, 0xb98)] + compute[4:])
    delayed('axis', regs=compute[:-1] + [(0x209, 0)])
    delayed('origin', before=[0xc0017600, 0x204, 1])
    delayed('unknown', regs=compute + [(0x220, 1)])
    delayed('short', users=bank)
    delayed('wide', users=[0xc0107600, 0x240] + list(range(16)))
    delayed('base', users=[image[0], 0x241] + image[2:])
    delayed('overwrite', gap=[0xc0017600, 0x240, 1])
    delayed('replace', after=image)
    delayed('interrupt', after=draw)
    delayed('reused', after=plane)
    delayed('threads', packet=plane[:-1] + [0x61])
    delayed('overflow', packet=[plane[0], 0x55555556, 3, 1, 0x41])
    delayed('table-write', before=release[:3] + [0x8000, 0] + release[5:])
    alias = release[:3] + [0x3000, 0] + release[5:]
    delayed('command-write', before=alias,
            expected=dict(status='blocked', reason='unsupported_sync', word=len(alias + table + image)))
    delayed('later-write', tail=alias,
            expected=dict(status='blocked', reason='sync_label', word=len(run + barrier)))

    check_marker('pair', pair + both, dict(status='reduced', draws=0))
    check_marker('pair-draw', pair + both + draw, dict(status='reduced', draws=1))
    check_marker('pair-missing', pair + both, dict(status='blocked', reason='missing_range', word=0), [])
    check_marker('pair-truncated', pair + both[:-1],
                 dict(status='blocked', reason='truncated_packet', word=58))
    check_marker('bare-partial', partial, dict(status='blocked', reason='unsupported_sync', word=0))
    for name, prefix, body in [
            ('one', table + first + grid, both),
            ('short-first', launch + second + grid, both),
            ('short-second', table + first + grid + bank + grid, both),
            ('wrong-bank', table + first + grid + [second[0], 0x241] + second[2:] + grid, both),
            ('no-table', pair[len(table):], both),
            ('rebind', table + first + grid + table + second + grid, both),
            ('first-flags', table + first + grid[:-1] + [0x61] + second + grid, both),
            ('second-flags', pair[:-1] + [0x61], both),
            ('single', launch, both),
            ('missing-partial', pair, marked),
            ('reversed', pair, push + event + partial + flush[2:] + pop),
            ('extra', pair, push + partial + partial + flush + pop),
            ('padding', pair, push[:-1] + [0x100] + partial + flush + pop),
            ('unclosed', pair, push + partial + flush)]:
        check_marker('pair-' + name, prefix + body,
                     dict(status='blocked', reason='unsupported_operation', word=len(prefix)))
    for index in (0, *range(3, len(both))):
        changed = both.copy()
        changed[index] ^= 1
        check_marker('pair-' + str(index), pair + changed,
                     dict(status='blocked', reason='unsupported_operation', word=43))

    # Use a live-origin fixture only to exercise the indexed planner. The
    # shader registration alone cannot establish the program at either draw.
    wait = [0xc0021018, 1, 0, 0]
    flip = [0xc004105c, 1, 0, 1, 0, 0]
    irq = [0xc0064900, 0x528, 0x42000000, 0x8000, 0, 0, 0, 0]
    indexed = [0xc0042700, 3, 0x9000, 0, 3, 0]
    # Construct the label from the first aligned payload dword. The last
    # byte of the reserved region independently determines the page count.
    setup = [0xc0017a00, 0x20000243, 0x400] + indexed

    def write_barrier(at, target=None, gcr=0x300):
        events = [0xc0004600, 0x407] + event + [0xc0004600, 46]
        first = 0x3000 + 4 * (at + len(push + events) + 1)
        label = target if target is not None else first + (-first % 8)
        page = label // 256
        pages = (label + 31) // 256 - page + 1
        return (push + events + [0xc0081000] + [0] * 9 +
                [0xc0033700, 0x100200, label, 0, 0,
                 0xc0064900, 0x52d, 0x20010000, label, 0, 1, 0, 0,
                 0xc0027904, 0x342, 0xc8010000, label,
                 0xc0053c00, 0x13, label, 0, 1, 0xffffffff, 25,
                 0xc0017904, 0x342, 0xc8000000,
                 0xc0065800, 0x80000000, pages, 0, page, 0, 25, 0x9000] +
                flush[2:-1] + [gcr] + pop)

    # Empty CX has no backing memory. Only a subsequent indexed packet
    # qualifies, and both probe modes must report original command words.
    cx = [0xc0039f00, 0, 0, 0x80000000, 0]

    def pixel_result(words):
        return subprocess.run([probe, '--no-metal', '--pixel-draws', '-p'],
                              input=submission(words).read_bytes(), capture_output=True)

    bind = [0xc0027600, 8, 0x20, 0]
    # The two outcomes differ only in the high predicate dword. A taken
    # child binds the pixel program. Its words never shift the parent draw.
    def call(child, value=1, before=(), after=(), resources=(), change=None, expected=None):
        packet = [0xc0022000, 0x31100, 0xb000, 0, 0xc0023f01, 0xc000, 0,
                  0x0f200000 | len(child), 0xc0022000, 0x1100, 0, 0]
        memory = [(0xb000, struct.pack('<Q', value)), (0xc000, raw(*child)), *resources]
        if change:
            change(packet, memory)
        data = submission(list(before) + packet + list(after), extra=memory).read_bytes()
        result = subprocess.check_output([probe, '--no-metal', '--steps-submission'], input=data)
        want = expected or f'blocked\t{len(before)+4}\tunsupported_operation'
        assert result.decode().splitlines()[0] == want, (result, want)
        return data

    push_cx = [0xc0031068, 3, 0, 0, 0]
    pop_cx = [0xc0011068, 2, 0]
    inner = push_cx + [0xc0039f00, 0xd000, 0, 0x80000000, 1] + bind + pop_cx
    for value, line in [(0, b'UNMATCHED\t28'), (1 << 32, b'END\tpixel-1-28')]:
        data = call(inner, value, cx, acquire + setup, [(0xd000, raw(0x1b6, 1))],
                    expected='reduced\t1')
        pixel = subprocess.run([probe, '--no-metal', '--pixel-draws', '-p---'],
                               input=data, capture_output=True)
        assert pixel.returncode == 0 and line in pixel.stdout.splitlines(), pixel
    call(bind, after=[0xc000ff00, 0], expected='blocked\t12\tunsupported_operation')
    call(inner, before=release[:3] + [0xd000, 0] + release[5:], resources=[(0xd000, raw(0, 0))])
    call(inner, value=0, expected='reduced\t0')  # The skipped table is absent.
    call(bind, before=draw)
    call(bind, before=release[:3] + [0xb000, 0] + release[5:])
    call(bind, before=release[:3] + [0xc008, 0] + release[5:])
    for index, bit in [(5, 1), (7, 1 << 20), (7, 1), (9, 1)]:
        call(bind, change=lambda p, m: p.__setitem__(index, p[index] ^ bit))
    for index in (0, 1):
        call(bind, change=lambda p, m: m.pop(index))
        call(bind, change=lambda p, m: m.__setitem__(index, (m[index][0], m[index][1][:-1])))
    for invalid in [bind[:-1], push_cx, pop_cx, push_cx + push_cx + pop_cx + pop_cx,
                    [0xc0023f01, 0xc000, 0, 0x0f200004], [0xc0023f00, 0xe000, 0, 0x0f200004],
                    [0xc0001000, 1], [0xc000ff00, 0], inner]:
        call(invalid)
    # Even with no explicit pixel setter, a cleared CX bank says nothing
    # about inherited SH registers on a standalone queue snapshot.
    depth = push_cx + [0xc0004600, 0x2c] + draw + pop_cx
    call(depth, expected='blocked\t4\tunproven_depth_shader_state')
    call(depth, value=0, expected='reduced\t0')

    def history_controls():
        # An ordered graphics prefix can carry an intervening compute queue
        # and a suspension. Every record is independently checksummed.
        history = tmp/'history'
        history.mkdir()
        stamp = [0xc0064900, 0x528, 3 << 29, 0x4000, 0, 0, 0, 0]
        prior = submission(stamp, resources=[(0x4000, bytes(8))]).read_bytes()
        controls = raw(0, 0x60, 0x200, 0, 0x202, 0, 2, 0, 0x10, 0x183, 0x11, 0x181,
                       0x12, 0x4000, 0x14, 0x4000, 0x13, 0x6000, 0x15, 0x6000,
                       0x1a, 1, 0x1b, 1, 0x1c, 1, 0x1d, 1)
        tables = [(0xd000, controls), (0xe000, raw(0xc8, 0x300, 0xc9, 0)), (0xf000, raw(0x242, 17))]
        full = (push_cx + [0xc0004600, 0x2c, 0xc0039f00, 0xd000, 0, 0x80000000, 14,
                           0xc0036300, 0xe000, 0, 0x80000000, 2, 0xc0036400, 0xf000, 0, 0x80000000, 1,
                           0xc0002f00, 1] + draw + pop_cx)

        def depth_target(child=full, before=(), resources=tables):
            return call(child, before=before, after=draw, resources=resources,
                        expected=f'blocked\t{len(before)+4}\tunproven_depth_shader_state')

        def position(data, queue, serial):
            body = data[:12] + raw(queue, serial) + data[20:-4]
            return body + raw(zlib.crc32(body))

        def check_history(target, want, first=prior, replace=None, ranges=bytes(16), stale=False, clocks=0,
                          displays=(), following=None, following_clocks=2, alter=None,
                          restores=(), omit_display=None, following_ranges=None):
            journal = 'PS5GPU 1\n'
            records = [(first, 1, 1, 1), (prior, 2, 1, 1), (target, 1, 3, clocks)]
            if following:
                records.append((following, 1, 5, following_clocks))
                records.extend(restores)
            for i, (data, queue, serial, samples) in enumerate(records, 1):
                path = history/str(i)
                path.mkdir(exist_ok=True)
                data = position(data, queue, serial)
                (path/'frame.ps5s').write_bytes(data)
                extra = following_ranges if i == 4 and following_ranges is not None else ranges
                (path/'ranges.bin').write_bytes(extra)
                journal += f'submit {i} {queue} {serial} {zlib.crc32(data[:-4])} {zlib.crc32(extra)}\n'
                if displays and i != omit_display:
                    journal += displays[i-1]
                journal += 'clock 1\n' * samples
                journal += f'retire {i}\n'
                if queue == 1 and i < len(records):
                    journal += f'suspend 1 {serial+1}\n'
            if replace:
                assert replace[0] in journal
                journal = journal.replace(*replace, 1)
            journal += f'end {len(records)} {zlib.crc32(journal.encode())}\n'
            (history/'stream.ps5gpu').write_text(journal)
            if alter:
                alter(history/'3')
            result = subprocess.check_output([probe, '--no-metal', '--steps-submission', '--history', history],
                                             input=position(prior, 1, serial) if stale else data)
            assert result.decode().strip() == want, (result, want)

        target = depth_target()
        check_history(target, 'reduced\t1')
        # The parent count would exceed the vertex budget unless the child
        # leaves NUM_INSTANCES at one. UC vertex base must survive the pop too.
        check_history(depth_target(before=[0xc0002f00, 1 << 24]), 'reduced\t1')
        base = full.copy()
        base[21] = 2
        overflow = tables[:2] + [(0xf000, raw(0x242, 17, 0x24a, 0xffffffff))]
        check_history(depth_target(base, resources=overflow), 'blocked\t12\tunsupported_draw')
        check_history(depth_target(before=bind), 'blocked\t8\tunproven_depth_shader_state')
        check_history(depth_target(full[:-3]), 'blocked\t4\tincomplete_depth_pass')
        check_history(depth_target(full + draw), 'blocked\t4\ttrailing_depth_packet')
        check_history(depth_target(resources=[(0xd000, controls[:4] + raw(0x61) + controls[8:]), *tables[1:]]),
                      'blocked\t4\tunsupported_depth_control')
        for words in [bind, push_cx]:
            check_history(target, 'blocked\t0\tunproven_queue_history', first=submission(words).read_bytes())
        check_history(target, 'blocked\t0\tmissing_range', first=submission(stamp).read_bytes())
        check_history(target, 'blocked\t0\tcapture_target_mismatch', stale=True)
        check_history(target, 'blocked\t0\tincomplete_capture_ranges', ranges=struct.pack('<QQQQ', 0, 1, 1, 8))
        alias = struct.pack('<QQQQQ', 1, 0, 0x4000, 8, 0)
        check_history(target, 'blocked\t0\toverlapping_capture_ranges', ranges=alias)
        check_history(target, 'blocked\t9\tunknown_capture_record',
                      replace=('PS5GPU 1\n', 'PS5GPU 1\nmissing_prefix\n'))
        for old, new, reason in [
                ('suspend 1 2\n', '', 'queue_sequence_gap'),
                ('retire 1\n', '', 'suspend_before_retirement'),
                ('clock 1\n', '', 'capture_clock_mismatch'),
                ('submit 1 1 1 ', 'submit 1 1 2 ', 'missing_queue_prefix'),
                ('submit 2 2 1 ', 'submit 2 3 1 ', 'capture_position_mismatch'),
                ('retire 3\n', '', 'unretired_submission'),
                ('retire 3', 'clock 2\nretire 3', 'target_clock_mismatch')]:
            check_history(target, 'blocked\t0\t' + reason, replace=(old, new))

        # Assemble the synthetic XYZ store from tests/runtime/generated_volume.hpp.
        # Each lane loads four bytes and writes one RGBA texel.
        def volume_program():
            wait = 0xbf8cc07f

            def load(width, dst, offset):
                return [0xf4200006 | width << 18 | dst << 6, 125 << 25 | offset, wait]

            def mul(dst, scalar, lane):
                return [0xd5690000 | dst, scalar | (256 + lane) << 9]

            code = [0xbfa00003, 0xd7460001, 0x04050611, 0xd7460003, 0x04010610,
                    *load(2, 20, 32), 0xbf0a1612, 0x7d880215, 0x7d8806f9, 0x06869014,
                    0x8594807e, 0x87ea146a, 0x87ea6a10, 0xbeea246a, 0xbf880022,
                    *load(1, 106, 0), *mul(0, 106, 1), *mul(2, 107, 3), *load(0, 106, 8),
                    0x936a126a, *load(2, 20, 16), 0x4a080614, 0xd76d0000, 0x0402046a,
                    0x4a0a0215, 0x4a0c2cf9, 0x86860612]
            code.extend(0x4a000080 | lane << 17 | lane for lane in range(1, 4))
            for lane in range(4):
                code.extend([0xe0002000, 0x80020000 | lane << 8 | lane])
            return raw(*code, 0xbf8c3f70, 0xf0200f10, 4, 0xbf810000)

        def registration(base, code):
            record = shader_header(0, 0x20c)
            struct.pack_into('<Q', record, 16, base + 256)
            struct.pack_into('<Q', record, 32, base + 96)
            struct.pack_into('<I', record, 68, len(code))
            struct.pack_into('<I', record, 100, (base + 256) >> 8)
            return [(base, record), (base + 256, code)]

        image = raw(0xd7460000, 0x0401060c, 0xf4201a84, 0xfa000000, 0xbf8cc07f,
                    0x7e06026a, 0xd7460001, 0x0405060d, 0x7e04020e, 0xf0200128,
                    0x300, 0xbf810000) + bytes(16)
        memory = tables + registration(0x10000, image) + registration(0x11000, volume_program())
        memory += [(0x12000, bytes(4)), (0x13000, bytes(8)), (0x14000, raw(1, 0))]
        tail = graphics_barrier(12) + [0xc0039f00, 0x14000, 0, 0x80000000, 1]

        def setup(slot, volume):
            regs = raw(0x20c, 0x111 if volume else 0x101, 0x20d, 0,
                       0x212, 0x402c00c1 if volume else 0x402c0080, 0x213, 0xba0 if volume else 0xb98,
                       0x207, 8, 0x208, 8, 0x209, 1, 0x228, 0)
            memory.append((slot, regs))
            tail.extend([0xc0036300, slot, 0, 0x80000000, 8])

        one = [0xc0031500, 1, 1, 1, 0x41]
        for j in range(2):
            if j:
                tail += graphics_barrier(12 + len(tail))
            setup(0x15000 + 256*j, False)
            tail += [0xc00c7600, 0x240, 0x200 + 256*j, 5 << 20, 0, 0xd1800204, 0, 0, 0, 0,
                     0x12000, 16 << 16, 1, 0x4dfac] + one
            tail += [0xc0004600, 0x407, 0xc0065800, 0, 0xffffffff, 255, 0, 0, 25, 0x103c0]

        for side, dst, source, cb in [(1, 0x40000, 0x60000, 0x16000), (16, 0x50000, 0x70000, 0x16100)]:
            setup(cb + 0x1000, True)
            last = side - 1
            memory += [(dst, bytes(65536)), (source, bytes(4*side**3)),
                       (cb, raw(4*side, 4, 4*side**2, 0, 0, 0, 0, 0, side, side, side, 0))]
            tail += [0xc0107600, 0x240, dst >> 8, 60 << 20 | (last & 3) << 30,
                     last >> 2 | last << 14, 0xa1b00fac if side == 1 else 0xa0000fac, last, 0, 0, 0,
                     source, 1 << 16, 4*side**3, 0x5004, cb, 16 << 16, 3, 0x4dfac]
            if side == 1:
                tail += graphics_barrier(12 + len(tail)) + one
        at = len(tail)
        tail += [0xc0031500, 2, 2, 16, 0x41, 0xc0064900, 0x06000528, 3 << 29, 0x13000, 0, 0, 0, 0]

        def volume(words, want, assets=memory, clocks=1, before=(), **kwargs):
            if before:
                # Rebuild the three in-command scratch labels at their new offsets.
                for j in range(len(tail)):
                    if words[j:j+8] == barrier[:8]:
                        words[j:j+len(barrier)] = graphics_barrier(len(before) + 12 + j)
            data = call(full, before=before, after=words, resources=assets,
                        expected=f'blocked\t{len(before)+4}\tunproven_depth_shader_state')
            check_history(data, want, clocks=clocks, **kwargs)

        volume(tail, 'reduced\t0')
        volume(tail + [0xc0021018, 1, 0, 0], f'blocked\t{len(tail)+12}\tunsupported_operation')
        # A nonzero slot range belongs to this submission. Both timestamps
        # have separate exact owners, independent of the display allocation.
        display = 'display_range 7 16 16 3 1 1048576 1 16 0\n'
        wait = [0xc0021018, 7, 3, 0]
        second = [0xc0064900, 0x06000528, 3 << 29, 0x18000, 0, 0, 0, 0]
        wait_at = len(tail) + 12
        missing = f'blocked\t{wait_at}\tunproven_rendering_wait'
        bad_release = f'blocked\t{wait_at+4}\tinvalid_wait_release'
        stopped = f'blocked\t{wait_at+12}\tunsupported_operation'

        def interior(want, suffix=wait+second, displays=(display,)*3, **kwargs):
            volume(tail + suffix, want, memory + [(0x18000, bytes(8))], clocks=2,
                   displays=displays, **kwargs)

        interior('reduced\t0')
        interior('reduced\t0', displays=('', '', display))
        volume(tail + wait, f'blocked\t{wait_at}\tunsupported_operation', displays=(display,)*3)
        volume(tail + [0xc0011018, 7, 3], f'blocked\t{at+12}\tunsupported_dispatch', displays=(display,)*3)
        interior(missing, displays=())
        prior_stamp = stamp.copy()
        prior_stamp[3] = 0x100000
        interior(missing, first=submission(prior_stamp, resources=[(0x100000, bytes(8))]).read_bytes())
        interior(missing, displays=(display, display, ''))
        interior(missing, displays=(display, '', display))
        interior(missing, displays=(display, display, display.replace('1048576', '1114112')))
        interior(f'blocked\t{wait_at}\tactive_display_write',
                 displays=(display.replace('1048576', '327680'),)*3)
        interior('blocked\t0\tcapture_target_mismatch', stale=True)
        interior('blocked\t0\tunproven_queue_history', first=submission(draw).read_bytes())
        for index, value in [(1, 8), (2, 2), (2, 4), (3, 1)]:
            changed = wait.copy()
            changed[index] = value
            interior(missing if index != 3 else f'blocked\t{wait_at}\tunsupported_operation', changed + second)
        for index, value in [(1, 0x528), (3, 0x13000), (3, 0x14000), (3, 0x50000), (5, 1)]:
            changed = second.copy()
            changed[index] = value
            interior(bad_release, wait + changed)
        interior(bad_release, wait + wait + second)
        for extra in [wait, draw, [0xc004105c, 7, 3, 1, 0, 0], [0xc0017600, 0x240, 0]]:
            interior(stopped, wait + second + extra)
        predicate = [0xc0022000, 0x31100, 0xb000, 0]
        jump = [0xc0023f01, 0x19000, 0, 0x0f200000 | len(full)]
        interior(f'blocked\t{wait_at+16}\tunsupported_operation', wait + second + predicate + jump)

        # A second call may follow only the checked wait and its timestamp.
        # Derive the parent positions from the assembled packets, independent
        # of how many words the taken child contains.
        enable = [0xc0022000, 0x31100, 0x1a000, 0]
        disable = [0xc0022000, 0x1100, 0, 0]
        call_at = wait_at + len(wait + second + enable)
        return_at = call_at + len(jump + disable)
        blocked = f'blocked\t{call_at}\tunsupported_operation'
        returned = f'blocked\t{return_at}\tunsupported_operation'

        def repeat(want, child=full, value=1 << 32, after=(), change=None, clocks=2,
                   displays=(display,)*3, **kwargs):
            words = enable + jump[:-1] + [0x0f200000 | len(child)] + disable
            assets = dict(memory)
            assets.update({0x18000: bytes(8), 0x19000: raw(*child), 0x1a000: struct.pack('<Q', value)})
            if change:
                change(words, assets)
            volume(tail + wait + second + words + list(after), want, list(assets.items()),
                   clocks=clocks, displays=displays, **kwargs)

        repeat('reduced\t0')
        repeat('reduced\t0', push_cx + bind + pop_cx)
        repeat(blocked, inner)  # Its one-pair CX table aliases a larger depth table.
        repeat(returned, after=[0xc004105c, 7, 3, 1, 0, 0])
        repeat(returned, after=enable + [jump[0], 0x1c000, *jump[2:]] + disable)
        repeat(returned, after=[0xc0017600, 0x240, 0])
        # A skipped child needs its own exact extent, but never reads a
        # table. Changing only the upper predicate word makes it required.
        unbound = [0xc0036300, 0x1b000, 0, 0x80000000, 1]
        repeat('reduced\t0', unbound, value=0)
        repeat(blocked, unbound)
        repeat(returned, unbound, value=0, after=wait)
        repeat(blocked, change=lambda p, m: p.__delitem__(slice(8, 12)))
        for pos, bit in [(5, 2), (7, 1), (7, 1 << 20), (9, 1), (10, 16), (11, 1)]:
            repeat(blocked, value=0, change=lambda p, m: p.__setitem__(pos, p[pos] ^ bit))
        for address in (0x19000, 0x1a000):
            repeat(blocked, value=0, change=lambda p, m: m.pop(address))
            for delta in (-1, 1):
                repeat(blocked, value=0, change=lambda p, m: m.__setitem__(
                    address, bytes(len(m[address]) + delta)))
        for child in (bind[:-1], push_cx, pop_cx, push_cx + push_cx + pop_cx + pop_cx,
                      [0xc0023f01, 0x19000, 0, 0x0f200004], enable + jump + disable,
                      [0xc0023f00, 0xc000, 0, 0x0f200004], stamp, one, draw, [0xc000ff00, 0]):
            repeat(blocked, child)
        repeat(f'blocked\t{call_at}\tincomplete_depth_pass', full[:-3])
        repeat(f'blocked\t{call_at}\ttrailing_depth_packet', full + draw)
        repeat('blocked\t0\tcapture_target_mismatch', stale=True)

        # The image stores each write one byte. An overlap in the middle
        # of the IB or table invalidates the entire pre-execution owner.
        def move(index, dest):
            def change(words, assets):
                data = assets.pop(words[index])
                words[index] = dest
                if dest not in assets:
                    assets[dest] = data
            return change

        for address in (0x13000, 0x18000, 0x20000, 0x30000, 0x40000, 0x50000):
            repeat(blocked, value=0, change=move(2, address))
        repeat('reduced\t0', change=lambda p, m: p.__setitem__(2, 0xb000))  # Unchanged first predicate.
        repeat(blocked, value=0, change=move(5, 0x1fffc))
        repeat(blocked, bind, change=move(5, 0x2fffc))
        for address in (0xb000, 0x13000, 0x18000, 0x1a000, 0x19000):
            repeat(blocked, [unbound[0], address, *unbound[2:]])
        table_child = [unbound[0], 0x2fffc, *unbound[2:]]
        repeat(blocked, table_child, change=lambda p, m: m.update({0x2fffc: raw(8, 1)}))
        repeat('reduced\t0', unbound, change=lambda p, m: m.update({0x1b000: raw(8, 1)}))
        for size in (7, 9):
            repeat(blocked, unbound, change=lambda p, m: m.update({0x1b000: bytes(size)}))

        # A generic standalone release can precede the first call. Only
        # its known qword form with a distinct, exact owner is admissible.
        label = [0xc0064900, 0x528, 2 << 29, 0x1c000, 0, 1, 0, 0]
        released = f'blocked\t{call_at+len(label)}\tunsupported_operation'
        repeat('reduced\t0', before=label, change=lambda p, m: m.update({0x1c000: bytes(8)}))
        repeat(released, before=label, change=lambda p, m: m.update({0x1c000: bytes(16)}))
        repeat(released, before=label[:2] + [1 << 29] + label[3:],
               change=lambda p, m: m.update({0x1c000: bytes(8)}))
        repeat(released, value=0, before=label[:3] + [0x1a000] + label[4:])

        # The first dispatch's write must survive both the depth return
        # and the later grids. Give it its own table and a one-byte output.
        initial = [0xc0036300, 0x1d000, 0, 0x80000000, 8,
                   0xc00c7600, 0x240, 0x800, 5 << 20, 0, 0xd1800204, 0, 0, 0, 0,
                   0x12000, 16 << 16, 1, 0x4dfac] + one

        def initial_store(words, assets):
            assets[0x1d000] = assets[0x15000]
            move(2, 0x80000)(words, assets)

        repeat(f'blocked\t{call_at+len(initial)}\tunsupported_operation', value=0,
               before=initial, change=initial_store)
        repeat('reduced\t0', value=0, before=initial[:7] + [0x900] + initial[8:], change=initial_store)
        for address in (0x19008, 0x1a000, 0xe000):
            previous = stamp[:3] + [address] + stamp[4:]
            prior_write = submission(previous, resources=[(address, bytes(8))]).read_bytes()
            repeat(f'blocked\t{call_at}\tstale_call_history', first=prior_write)
        scratch = submission(stamp + graphics_barrier(len(stamp)), resources=[(0x4000, bytes(8))])
        repeat(f'blocked\t{call_at}\tstale_call_history', first=scratch.read_bytes())

        # One flip matches the earlier wait. Its argument is opaque, including
        # the high word. Both scratch labels are local to their physical NOP.
        request = [0xc004105c, 7, 3, 1, 0x89abcdef, 0x12345678]
        first_at = return_at + len(request)
        last_at = first_at + len(barrier)
        close_at = last_at + len(barrier)
        first = graphics_barrier(first_at, gcr=0x103e0)
        last = graphics_barrier(last_at, gcr=0x1c3e1)
        close = [0xc0064900, 0x06000528, 3 << 29, 0x1c000, 0, 0, 0, 0]
        interrupt = [0xc0064900, 0x06000528, 0x42000000, 0x1d000, 0, 0, 0, 0]
        ending = request + first + last + close + interrupt

        def finish(want, suffix=ending, change=None, clocks=3, **kwargs):
            def attach(words, assets):
                # A qword allocation overlaps the one-byte image store. Its
                # size alone would otherwise qualify it as a release target.
                assets.update({0x100000: bytes(16*16*4), 0x1c000: bytes(8), 0x1d000: bytes(8),
                               0x20000: bytes(8), 0x1e004: bytes(8)})
                if change:
                    change(words, assets)
            repeat(want, after=suffix, change=attach, clocks=clocks, **kwargs)

        finish('reduced\t0')
        finish('reduced\t0', child=unbound, value=0)
        finish('reduced\t0', request[:4] + [0, 0] + ending[len(request):])
        pair_display = ('display_range 7 16 16 3 2 1048576 1114112 1 16 0\n',)*3
        finish('reduced\t0', displays=pair_display)
        finish(returned, request[:2] + [4] + ending[3:], displays=pair_display)
        # The other registered slot cannot double as a synchronization label.
        finish(f'blocked\t{close_at+len(close)}\tactive_display_write',
               ending[:-5] + [0x110000] + interrupt[4:], displays=pair_display,
               change=lambda p, m: m.update({0x110000: bytes(8)}))
        finish(blocked, child=unbound)
        finish(blocked, change=lambda p, m: p.__setitem__(9, 0))
        finish(missing, displays=())
        finish(missing, displays=(display, '', display))
        finish('blocked\t0\tcapture_target_mismatch', stale=True)
        finish('blocked\t0\ttarget_clock_mismatch', clocks=2)
        finish(returned, wait + ending)
        for pos, value in [(0, 0xc004105d), (1, 8), (2, 4), (2, 0xffffffff), (3, 2)]:
            changed = ending.copy()
            changed[pos] = value
            finish(returned, changed)
        for size in [0, 1023, 1025]:
            finish(returned, change=lambda p, m: m.update({0x100000: bytes(size)}) if size else m.pop(0x100000))
        # Even an exact surface extent cannot also supply a predicate.
        def slot_predicate(words, assets):
            assets[0x100000] = assets.pop(0x1a000)
            words[2] = 0x100000
        finish(returned, change=slot_predicate, displays=('display_range 7 2 1 3 1 1048576 1 2 0\n',)*3)

        def invalid_sync(at):
            return f'blocked\t{at}\tunsupported_sync'

        for extra in [wait, request, draw, enable, [0xc0017600, 0x240, 0]]:
            finish(invalid_sync(first_at), request + extra + ending[len(request):])
            finish(f'blocked\t{return_at+len(ending)}\tunsupported_operation', ending + extra)
        # Derive every packet boundary independently from the generated
        # stream. Every proper prefix after the flip must remain incomplete.
        cursor = len(request)
        while cursor < len(ending):
            at_word = return_at + cursor
            finish(f'blocked\t{at_word}\tincomplete_sync', ending[:cursor],
                   clocks=2 + int(at_word > close_at))
            cursor += 2 + ((ending[cursor] >> 16) & 0x3fff)
        assert cursor == len(ending)
        for start in [first_at, last_at]:
            for packet, field in [(0, 1), (2, 1), (4, 1), (6, 1), (8, 1), (18, 4), (25, 5),
                                  (33, 3), (37, 5), (44, 2), (47, 7)]:
                changed = ending.copy()
                changed[start-return_at+packet+field] ^= 1
                finish(invalid_sync(start+packet), changed)
        # All label references agree, but they belong to a different NOP.
        stolen = graphics_barrier(last_at, first[22], 0x1c3e1)
        finish(invalid_sync(last_at+18), request + first + stolen + close + interrupt)
        for at_word in (close_at, close_at+len(close)):
            for pos, value in [(1, 0x528), (3, 0xb000), (3, 0xc000), (3, 0x13000), (3, 0x18000),
                               (3, 0x19000), (3, 0x1a000), (3, 0x1e004),
                               (3, 0x14000), (3, 0x20000), (3, 0x50000), (3, 0x100000),
                               (5, 1), (6, 1), (7, 1)]:
                changed = ending.copy()
                changed[at_word-return_at+pos] = value
                finish(invalid_sync(at_word), changed)
        finish(invalid_sync(close_at), request + first + last + interrupt + close)
        finish(invalid_sync(close_at+len(close)), ending[:-5] + [0x1c000] + interrupt[4:])
        for address, start in [(0x1c000, close_at), (0x1d000, close_at+len(close))]:
            finish(invalid_sync(start), change=lambda p, m: m.update({address: bytes(16)}))
            finish(f'blocked\t{start}\tmissing_range', change=lambda p, m: m.pop(address))

        # Reuse the complete mixed submission as history for one subsequent
        # graphics configuration. Its command storage and two timestamps are new.
        # The exact immutable CX allocation can be shared across retirement.
        users = [0xc0107600, 0x240] + list(range(16))
        leading = close[:3] + [0x21000] + close[4:]
        restore = [0xc0039f00, 0x14000, 0, 0x80000000, 1]
        trailing = close[:3] + [0x22000] + close[4:]
        next_setup = users + leading + restore + trailing
        owners = {0x21000: bytes(8), 0x22000: bytes(8), 0x14000: raw(1, 0)}
        boundary = f'blocked\t{len(next_setup)}\tunsupported_operation'

        def successor(words, assets=owners, base=0x90000):
            data = bytearray(submission(words, resources=list(assets.items())).read_bytes())
            struct.pack_into('<Q', data, 32, base)
            return position(data, 1, 5)

        next_wait = successor(next_setup + wait)
        detached = subprocess.check_output([probe, '--no-metal', '--steps-submission'], input=next_wait)
        assert detached.decode().strip() == boundary

        def history_after_flip(want, following=next_wait, registration=display, **kwargs):
            finish(want, following=following, displays=(display,)*3 + (registration,), **kwargs)

        history_after_flip('reduced\t0', successor(next_setup))
        history_after_flip(boundary)
        history_after_flip(boundary, child=unbound, value=0)
        history_after_flip(blocked, child=unbound)
        history_after_flip('blocked\t0\tcapture_target_mismatch', stale=True)
        history_after_flip('blocked\t0\ttarget_clock_mismatch', clocks=2)
        history_after_flip('blocked\t0\tstale_display_registration', registration='')
        history_after_flip('blocked\t0\tstale_display_registration',
                           registration=display.replace('1048576', '1114112'))
        history_after_flip(f'blocked\t{close_at+len(close)}\tincomplete_sync',
                           suffix=ending[:-len(interrupt)])
        history_after_flip('blocked\t0\tunproven_queue_history', suffix=(), clocks=2)
        history_after_flip(f'blocked\t{12+len(barrier)}\tunproven_queue_history',
                           change=lambda p, m: m.update({0x14000: raw(1, 0, 2, 0)}))
        for old, new, reason in [
                ('retire 3\n', '', 'suspend_before_retirement'),
                ('suspend 1 4\n', '', 'queue_sequence_gap'),
                ('retire 4\n', '', 'unretired_submission'),
                ('submit 3 1 3 ', 'submit 3 2 2 ', 'queue_sequence_gap')]:
            history_after_flip('blocked\t0\t' + reason, replace=(old, new))
        for name, reason in [('frame.ps5s', 'capture_submission_checksum'),
                             ('ranges.bin', 'capture_resource_checksum')]:
            def truncate(path):
                file = path/name
                file.write_bytes(file.read_bytes()[:-1])
            history_after_flip('blocked\t0\t' + reason, alter=truncate)
        # Cross the boundary with both partial and complete aliases of
        # scratch, timestamps, image and volume stores, and the active slot.
        for address in (first[22], 0x13004, 0x18000, 0x1c004, 0x1d000, 0x1fffc,
                        0x30000, 0x4fffc, 0x5fffc, 0x100000):
            history_after_flip('blocked\t0\tstale_mixed_history',
                               successor(next_setup, {**owners, address: bytes(8)}))
        history_after_flip('blocked\t0\tstale_mixed_history', successor(next_setup, base=0x50000))
        history_after_flip('blocked\t0\tstale_call_history', successor(next_setup, {**owners, 0x4004: bytes(8)}))
        history_after_flip('blocked\t0\tconflicting_mixed_history',
                           successor(next_setup, {**owners, 0x14000: raw(2, 0)}))
        history_after_flip('blocked\t0\tconflicting_mixed_history',
                           successor(next_setup, {**owners, 0xe004: bytes(4)}))
        history_after_flip(f'blocked\t{len(users)}\tunproven_setup_owner',
                           successor(next_setup, {**owners, 0x21000: bytes(16)}))
        history_after_flip(f'blocked\t{len(users)}\tunproven_setup_release',
                           successor(users + [leading[0], 0x528] + leading[2:] + restore + trailing))
        history_after_flip(f'blocked\t{len(next_setup)-len(trailing)}\tunproven_setup_owner',
                           successor(users + leading + restore + leading))
        for address, reason in [(0x14000, 'unproven_setup_owner'), (0xb000, 'unproven_setup_release')]:
            alias = users + leading + restore + trailing[:3] + [address] + trailing[4:]
            history_after_flip(f'blocked\t{len(users+leading+restore)}\t' + reason,
                               successor(alias, {**owners, address: raw(1, 0)}))
        other = users + leading[:3] + [0x110000] + leading[4:] + restore + trailing
        finish(f'blocked\t{len(users)}\tactive_display_write', displays=pair_display + pair_display[:1],
               following=successor(other, {**owners, 0x110000: bytes(8)}))
        history_after_flip('blocked\t0\tunsupported_operation', successor(draw + next_setup))
        history_after_flip(boundary)

        # The previous flip still owns slot 3. The next wait can name slot
        # 4 only with its own complete allocation and a third timestamp.
        other_wait = [0xc0021018, 7, 4, 0]
        after_wait = close[:3] + [0x23000] + close[4:]
        next_memory = {**owners, 0x23000: bytes(8), 0x110000: bytes(16*16*4)}
        next_at = len(next_setup)
        stamp_at = next_at + len(other_wait)
        barrier_at = stamp_at + len(after_wait)
        scratch_at = 0x90000 + 4 * (barrier_at + 8 + 1)
        sync = graphics_barrier(barrier_at, scratch_at + (-scratch_at % 8))
        restored_at = barrier_at + len(sync)

        def adjacent(want, bank=next_setup, request=other_wait, stamp=after_wait, after=(),
                     assets=next_memory, registration=pair_display[0], samples=3, **kwargs):
            data = successor(bank + request + stamp + list(after), assets)
            finish(want, following=data, following_clocks=samples,
                   displays=pair_display + (registration,), **kwargs)

        adjacent('reduced\t0')
        adjacent('reduced\t0', after=sync, child=unbound, value=0)
        detached = subprocess.check_output([probe, '--no-metal', '--steps-submission'],
                                           input=successor(next_setup + other_wait + after_wait + sync, next_memory))
        assert detached.decode().strip() == boundary
        for field, value in [(1, 8), (2, 3), (2, 2), (2, 5), (2, 0xffffffff)]:
            bad = other_wait.copy()
            bad[field] = value
            adjacent(f'blocked\t{next_at}\tunproven_rendering_wait', request=bad)
        adjacent(boundary, request=other_wait[:-1] + [1])
        adjacent(boundary, bank=users + restore + leading + trailing)
        adjacent(boundary, bank=leading + users + restore + trailing)
        adjacent(boundary, stamp=[], samples=2)
        adjacent(f'blocked\t{stamp_at}\tinvalid_wait_release', stamp=other_wait + after_wait)
        adjacent(f'blocked\t{barrier_at}\tunsupported_operation', after=other_wait)
        adjacent('blocked\t0\tstale_display_registration', registration='')
        adjacent('blocked\t0\tstale_display_registration', registration=pair_display[0].replace('16 0\n', '17 0\n'))
        adjacent('blocked\t0\tqueue_sequence_gap', replace=('suspend 1 4\n', ''))
        adjacent('blocked\t0\tsuspend_before_retirement', replace=('retire 3\n', ''))
        adjacent('blocked\t0\tunproven_queue_history', first=submission(draw).read_bytes())
        adjacent('blocked\t0\ttarget_clock_mismatch', samples=2)
        adjacent('blocked\t0\ttarget_clock_mismatch', samples=4)
        for size in (0, 1023, 1025):
            changed = next_memory.copy()
            if size:
                changed[0x110000] = bytes(size)
            else:
                del changed[0x110000]
            adjacent(f'blocked\t{next_at}\tunproven_wait_surface', assets=changed)
        stale = stamp[:3] + [0x110008] + stamp[4:]
        adjacent('blocked\t0\tstale_call_history',
                 first=submission(stale, resources=[(0x110008, bytes(8))]).read_bytes())
        adjacent('blocked\t0\tstale_mixed_history', assets={**next_memory, 0x100004: bytes(4)})
        adjacent('blocked\t0\tconflicting_mixed_history', assets={**next_memory, 0x14000: raw(2, 0)})
        for address in (0x21000, 0x22000, 0x14000, 0x110008):
            adjacent(f'blocked\t{stamp_at}\tunproven_setup_owner',
                     stamp=after_wait[:3] + [address] + after_wait[4:])
        adjacent(f'blocked\t{stamp_at}\tunproven_setup_release',
                 stamp=after_wait[:3] + [0xb000] + after_wait[4:], assets={**next_memory, 0xb000: raw(1, 0)})
        adjacent(f'blocked\t{stamp_at}\tunproven_setup_release', stamp=after_wait[:-1] + [1])
        adjacent(f'blocked\t{restored_at-8}\ttruncated_packet', after=sync[:-1])
        adjacent(f'blocked\t{barrier_at}\tunsupported_sync', after=sync[:-8])
        adjacent(f'blocked\t{barrier_at}\tunsupported_sync', after=graphics_barrier(barrier_at, first[22]))
        # After the barrier, a table cannot consume a timestamp or smuggle
        # queue tags through the UC bank. A draw still has unknown writes.
        table = [0xc0036400, 0x24000, 0, 0x80000000, 1]
        adjacent('reduced\t0', after=sync + table, assets={**next_memory, 0x24000: raw(0x242, 9)})
        adjacent(f'blocked\t{restored_at}\tunsupported_register', after=sync + table,
                 assets={**next_memory, 0x24000: raw(0x342, 0)})
        # Old label bytes are not evidence about the new table contents.
        adjacent(f'blocked\t{restored_at}\tunproven_setup_owner', after=sync + [table[0], 0x23000] + table[2:],
                 assets={**next_memory, 0x23000: raw(0x342, 0)})
        for extra in (other_wait, request, [0xc0031500, 1, 1, 1, 0x41], enable):
            adjacent(f'blocked\t{restored_at}\tunsupported_operation', after=sync + extra)
        adjacent(f'blocked\t{restored_at}\tunproven_launch_writes', after=sync + draw)
        index_setup = [0xc0002f00, 1, 0xc0012600, 0x9000, 0, 0xc0001300, 3,
                       0xc0017a00, 0x20000243, 0x400]
        offset_draw = [0xc0033500, 3, 0, 3, 0]
        draw_at = restored_at + len(index_setup)
        adjacent(f'blocked\t{draw_at}\tunproven_launch_writes', after=sync + index_setup + offset_draw * 2)
        adjacent(f'blocked\t{draw_at}\tinvalid_index_extent',
                 after=sync + index_setup + [offset_draw[0], 3, 1, 3, 0])
        # NUM_INSTANCES survives a CX pop and retirement. An empty reducer
        # would instead see a legal three-vertex draw, as in the case above.
        many = push_cx + [0xc0002f00, 1 << 24] + pop_cx
        adjacent(f'blocked\t{restored_at}\tunsupported_draw', after=sync + draw, child=many)

        def tiled_draw(want, words, resources, shared=None, samples=3, extra_slot=False, restores=(), **kwargs):
            slots = '3 1048576 1114112 1245184' if extra_slot else '2 1048576 1114112'
            tiled = f'display_range 7 16 16 3 {slots} 0 0 0\n'
            data = successor(next_setup + other_wait + after_wait + sync + words, {**next_memory, **resources})
            finish(want, following=data, following_clocks=samples, displays=(tiled,)*(4+len(restores)),
                   restores=restores,
                   change=lambda p, m: m.update({0x100000: bytes(65536), **(shared or {})}), **kwargs)

        indexed_history(tiled_draw, restored_at, graphics_barrier, successor)

        volume(tail, 'blocked\t0\tcapture_target_mismatch', stale=True)
        rejected = f'blocked\t{12+at}\tunsupported_dispatch'
        for pos, value in [(1, 0), (2, 1), (3, 1), (3, 0xffffffff), (4, 0x61),
                           (-27, 2), (-17, 0x241), (-16, 0x400), (-6, 4), (6, 0x528), (8, 0xb000)]:
            bad = tail.copy()
            bad[at+pos] = value
            volume(bad, rejected)
        # Even a byte-identical table cannot stand in for a fresh allocation.
        shared = tail.copy()
        shared[at-22] = 0x17000
        volume(shared, rejected)
        volume(tail[:at+5], rejected, clocks=0)
        volume(tail + draw, rejected)
        volume(tail, 'blocked\t0\ttarget_clock_mismatch', clocks=0)
        volume(tail, 'blocked\t0\tunproven_queue_history', first=submission(draw).read_bytes())
        # The scratch barrier starts immediately before the singleton grid.
        broken = tail.copy()
        barrier_at = at - 23 - len(one) - len(barrier)
        broken[barrier_at+22] ^= 8
        volume(broken, f'blocked\t{12+barrier_at}\tunsupported_sync')
        # Matching dimensions cannot prove the terminal store, source pitch,
        # or a required register inherited from the singleton dispatch.
        for addr, offset in [(0x11100, -4), (0x16100, 8), (0x17100, 12*4)]:
            changed = dict(memory)
            data = bytearray(changed[addr])
            data[offset] ^= 1
            changed[addr] = data
            volume(tail, rejected, list(changed.items()))
        for addr in (0x11100, 0x16100, 0x70000, 0x50000):
            volume(tail, rejected, [(a, b) for a, b in memory if a != addr])

    history_controls()

    # Independent scalar broadcast fixture. The read ends exactly at the
    # end of a larger allocation. A one-byte gap or a stale load must fail.
    header = shader_header(0, 0x20c)
    struct.pack_into('<Q', header, 16, 0x11000)
    struct.pack_into('<Q', header, 32, 0x10060)
    struct.pack_into('<I', header, 68, 64)
    struct.pack_into('<I', header, 100, 0x110)
    kernel = raw(0xd7460000, 0x04010c08, 0xf4201a82, 0xfa000000, 0xbf8cc07f,
                 0x7e02026a, 0xe0102000, 0x80000100, 0xbf810000) + bytes(28)
    regs = raw(0x20c, 0x110, 0x20d, 0, 0x212, 0x402c0040, 0x213, 0x90,
               0x207, 64, 0x208, 1, 0x209, 1)
    assets = [(0x8000, regs), (0x10000, header), (0x11000, kernel), (0x12000, bytes(12))]

    def broadcast(dest):
        return (table[:-1] + [7] + bank[:2] + [dest, 4 << 16, 64, 0x14204, 0x12008,
                16 << 16, 1, 0x4dfac] + [grid[0], 1, 1, 1, 0x41])

    run_store = broadcast(0x14000)
    call(bind, before=run_store, resources=assets, expected='reduced\t0')
    for index in (1, 2, 3):
        expected = "blocked\t24\tmissing_range" if index == 3 else None
        call(bind, before=run_store, resources=assets[:index] + assets[index+1:], expected=expected)
        addr, block = assets[index]
        short = assets[:index] + [(addr, block[:-1])] + assets[index+1:]
        call(bind, before=run_store, resources=short, expected=expected)
    for dest in (0xaffc, 0xb000, 0xbff8, 0xc008):
        call(bind, before=broadcast(dest), resources=assets)
    for addr in (0x8000, 0x10000, 0x11000, 0x12008):
        call(bind, before=release[:3] + [addr, 0] + release[5:] + run_store, resources=assets)
    bad = assets[:2] + [(0x11000, raw(0) + kernel[4:])] + assets[3:]
    call(bind, before=run_store, resources=bad)
    duplicate = header.copy()
    struct.pack_into('<Q', duplicate, 32, 0x15060)
    call(bind, before=run_store, resources=assets + [(0x15000, duplicate)])

    check_marker('cx', cx + bind + setup, dict(status='reduced', draws=1))
    pixel = pixel_result(cx + bind + setup)
    assert pixel.returncode == 0 and b'END\tpixel-1-12' in pixel.stdout.splitlines(), pixel
    assert pixel_result(cx + setup).stdout == b'UNMATCHED\t8\n'
    offset_draw = [0xc0012600, 0x9000, 0, 0xc0001300, 3, 0xc0033500, 3, 0, 3, 0]
    check_marker('cx-offset', cx + setup[:3] + offset_draw, dict(status='reduced', draws=1))
    check_marker('cx-scratch', cx + setup + write_barrier(14), dict(status='reduced', draws=1))
    check_marker('cx-index-alias', cx + setup[:5] + [0x3000] + setup[6:] + write_barrier(14),
                 dict(status='blocked', reason='sync_label', word=8))
    prefix_release = [0xc0064900, 0x52d, 0x20010000, 0x3008, 0, 1, 0, 0]
    check_marker('cx-release-alias', cx + prefix_release + setup + write_barrier(22),
                 dict(status='blocked', reason='sync_label', word=5))
    # A release neither binds a program nor changes a previous binding.
    # Original draw words include the five-word CX and the eight-word release.
    pixel = pixel_result(cx + setup + bind + release + indexed)
    assert pixel.returncode == 0, pixel
    assert [line for line in pixel.stdout.splitlines() if line.startswith((b'UNMATCHED', b'END'))] == [
        b'UNMATCHED\t8', b'END\tpixel-1-26'], pixel
    pixel = pixel_result(cx + release + setup)
    assert pixel.returncode == 0 and pixel.stdout == b'UNMATCHED\t16\n', pixel
    pixel = pixel_result(cx + bind + release + bind[:2] + [0x21, 0] + setup)
    assert pixel.returncode == 0 and pixel.stdout == b'UNMATCHED\t24\n', pixel
    assert pixel_result(cx + release + bind + setup + write_barrier(26)).returncode == 0
    for words, reason in [
            (cx + setup + release[:-1], b'truncated_packet'),
            (cx + [release[0]-0x10000] + release[1:-1] + setup, b'invalid_release'),
            (cx + [release[0], release[1] | 0x80000000] + release[2:] + setup,
             b'invalid_standalone_release'),
            (cx + setup + event, b'incomplete_sync'),
            (cx + event + release + setup, b'unsupported_sync'),
            (cx + prefix_release + setup + write_barrier(22), b'sync_label'),
            (cx + release + missing + setup, b'missing_range'),
            (cx + release + [0xc0031500, 1, 2, 1, 0x41] + setup, b'unsupported_dispatch'),
            (cx + release + setup[:5] + [0x3000] + setup[6:] + write_barrier(22), b'sync_label')]:
        pixel = pixel_result(words)
        assert pixel.returncode == 2 and not pixel.stdout and pixel.stderr.strip() == reason, pixel
    for address in (0x1000, 0x1ffc, 0x3008, 0x3030, 0x9000):
        write = prefix_release[:3] + [address] + prefix_release[4:]
        pixel = pixel_result(cx + write + bind + setup)
        assert pixel.returncode == 2 and not pixel.stdout and pixel.stderr.strip() == b'sync_label', pixel
    check_marker('cx-missing', cx + missing + setup,
                 dict(status='blocked', reason='missing_range', word=5), [])
    for tag, words, at in [
            ('mode', cx[:3] + [0, 0] + setup, 0),
            ('flags', [cx[0] | 1] + cx[1:] + setup, 0),
            ('low', [cx[0], 4] + cx[2:] + setup, 0),
            ('high', cx[:2] + [1] + cx[3:] + setup, 0),
            ('sh', [0xc0036300] + cx[1:] + setup, 0),
            ('uc', [0xc0036400] + cx[1:] + setup, 0),
            ('repeat', cx + cx + setup, 5),
            ('later', bind + cx + setup, 4),
            ('auto', cx + draw, 0),
            ('payload', cx + [0xc0067600, 0] + indexed + draw, 0)]:
        check_marker('cx-' + tag, words, dict(status='blocked', reason='unsupported_table', word=at))
        pixel = pixel_result(words)
        assert pixel.returncode == 2 and pixel.stderr.strip() == b'unsupported_table', tag

    scratch = write_barrier(len(setup))
    check_marker('write', setup + scratch + draw, dict(status='reduced', draws=2))
    crossing = draw * 13 + setup
    wide = write_barrier(len(crossing), gcr=0x320)
    assert wide[-17] == 2 and scratch[-17] == 1
    check_marker('write-crossing', crossing + wide, dict(status='reduced', draws=14))
    check_marker('write-missing', setup + scratch + missing,
                 dict(status='blocked', reason='missing_range', word=len(setup + scratch)), [])
    check_marker('write-truncated', setup + scratch[:-1],
                 dict(status='blocked', reason='truncated_packet', word=len(setup + scratch) - 3))

    def reject_write(name, before, body):
        check_marker('write-' + name, before + body,
                     dict(status='blocked', reason='unsupported_operation', word=len(before)))

    for name, before in [('orphan', []), ('auto', draw), ('stale', setup + table),
                         ('index-alias', setup[:5] + [0x3050] + setup[6:])]:
        reject_write(name, before, write_barrier(len(before)))
    alias_release = [0xc0064900, 0x52d, 0x20010000, 0x3070, 0, 1, 0, 0]
    reject_write('release-alias', alias_release + setup, write_barrier(len(alias_release + setup)))
    for name, bad in [('external', write_barrier(len(setup), 0x8000)),
                      ('wrong-nop', write_barrier(len(setup), 0x3058)),
                      ('order', push + event + scratch[3:5] + scratch[7:]),
                      ('no-pop', scratch[:-3]), ('no-global', scratch[:-11] + pop),
                      ('no-range', scratch[:-19] + scratch[-11:])]:
        reject_write(name, setup, bad)
    for index in (1, 2, 4, 6, 8, 10, 11, 20, 21, 22, 23, 25, 26, 27, 28, 29, 30, 31,
                  33, 34, 35, 37, 38, 39, 40, 41, 42, 44, 45, 47, 48, 49, 50, 51, 52,
                  53, 55, 56, 57, 58, 59, 60, 61, 63, 64):
        bad = scratch.copy()
        bad[index] ^= {1: 0x61, 2: 0x01000000}.get(index, 1)
        reject_write(str(index), setup, bad)

    # The indexed planner's nine-user launch owns an unmarked pair of
    # events and a different acquire policy from the marked image runs.
    nine = [0xc0097600, 0x240] + list(range(9))
    controls = compute[:3] + [(0x213, 9 << 1)] + compute[4:]
    paired = [0xc0004600, 0x407, 0xc0004600, 0x410,
              0xc0065800, 0x02007fc0, 0xfffffffe, 0xff, 1, 0, 25, 0x8000]

    def post_draw(name, regs=controls, before=setup, users=nine, packet=plane, tail=paired,
                  expected=None):
        prefix = before + table[:-1] + [len(regs)] + users
        data = b''.join(struct.pack('<II', *pair) for pair in regs)
        check_marker('nine-' + name, prefix + packet + tail,
                     expected or dict(status='blocked', reason='unsupported_dispatch', word=len(prefix)),
                     [(0x8000, data)])

    post_draw('complete', tail=paired + draw, expected=dict(status='reduced', draws=2))
    post_draw('scratch', before=setup + scratch, regs=controls + [(0x228, 0), (0x22a, 3), (0x22a, 4)],
              expected=dict(status='reduced', draws=1))
    post_draw('orphan', before=draw)
    post_draw('alias', before=setup + alias_release[:3] + [0x8000] + alias_release[4:])
    post_draw('command-alias', before=setup + alias_release)
    post_draw('count', regs=compute)
    post_draw('conflict', regs=controls + [(0x213, 12 << 1)])
    post_draw('origin', before=setup + [0xc0017600, 0x205, 1])
    post_draw('axis', regs=controls[:-1] + [(0x209, 0)])
    post_draw('stale', before=setup + [0xc0017600, 0x209, 1], regs=controls[:-1])
    post_draw('short', users=bank)
    post_draw('twelve', users=[0xc00c7600, 0x240] + list(range(12)))
    post_draw('base', users=[nine[0], 0x241] + nine[2:])
    post_draw('gap', users=draw + nine)
    post_draw('overwrite', users=nine + [0xc0017600, 0x240, 1])
    post_draw('flags', packet=plane[:-1] + [0x61])
    post_draw('overflow', packet=[plane[0], 0x80000000, 2, 1, 0x41])
    for j in (1, 2, 3):
        post_draw('zero-' + str(j), packet=plane[:j] + [0] + plane[j+1:])
    post_draw('missing', tail=[])
    post_draw('no-acquire', tail=paired[:4])
    post_draw('reversed', tail=paired[2:4] + paired[:2] + paired[4:])
    post_draw('interrupted', tail=paired[:4] + draw + paired[4:])
    for j in (1, 3, 5, 6, 7, 8, 9, 10, 11):
        post_draw('field-' + str(j), tail=paired[:j] + [paired[j] ^ 1] + paired[j+1:])

    # A single unmarked twelve-user grid owns one partial flush and an
    # ordinary global acquire. Neither a marked pair nor a buffer flush.
    twelve = [0xc00c7600, 0x240] + list(range(12))
    direct = compute[:3] + [(0x213, 12 << 1)] + compute[4:]
    global_flush = partial + [0xc0065800, 0, 0xffffffff, 0xff, 0, 0, 25, 0x103c0]

    def immediate(name, regs=direct, before=(), users=twelve, packet=plane,
                  tail=global_flush, expected=None):
        prefix = list(before) + table[:-1] + [len(regs)] + users
        data = b''.join(struct.pack('<II', *pair) for pair in regs)
        check_marker('twelve-' + name, prefix + packet + tail,
                     expected or dict(status='blocked', reason='unsupported_dispatch', word=len(prefix)),
                     [(0x8000, data)])

    immediate('complete', expected=dict(status='reduced', draws=0))
    immediate('ordered', before=setup, regs=direct + [(0x228, 0), (0x22a, 2), (0x22a, 3)],
              packet=[plane[0], 0x55555555, 3, 1, 0x41], tail=global_flush + draw,
              expected=dict(status='reduced', draws=2))
    immediate('table-alias', before=release[:3] + [0x8000, 0] + release[5:])
    immediate('command-alias', before=alias)
    immediate('origin', before=[0xc0017600, 0x206, 1])
    immediate('stale', before=[0xc0017600, 0x209, 1], regs=direct[:-1])
    immediate('split', regs=direct[:1] + direct[2:] + direct[1:2])
    immediate('count', regs=controls)
    immediate('conflict', regs=direct + [(0x213, 14 << 1)])
    immediate('axis', regs=direct[:-1] + [(0x209, 0)])
    immediate('unknown', regs=direct + [(0x228, 1)])
    immediate('short', users=[0xc00b7600] + twelve[1:-1])
    immediate('wide', users=[0xc00d7600] + twelve[1:] + [12])
    immediate('base', users=[twelve[0], 0x241] + twelve[2:])
    immediate('interrupted', users=draw + twelve)
    immediate('overwrite', users=twelve + [0xc0017600, 0x240, 1])
    immediate('flags', packet=plane[:-1] + [0x61])
    immediate('overflow', packet=[plane[0], 0x55555556, 3, 1, 0x41])
    for j in (1, 2, 3):
        immediate('zero-' + str(j), packet=plane[:j] + [0] + plane[j+1:])
    immediate('depth', packet=plane[:3] + [2, 0x41])
    immediate('missing', tail=[])
    immediate('no-acquire', tail=partial)
    immediate('reversed', tail=global_flush[2:] + partial)
    immediate('gap', tail=partial + draw + global_flush[2:])
    immediate('full', tail=paired)
    immediate('buffer', tail=global_flush[:-1] + [0x103e0])
    for j in (1, 3, 4, 5, 6, 7, 8, 9):
        immediate('field-' + str(j), tail=global_flush[:j] + [global_flush[j] ^ 1] + global_flush[j+1:])

    # A one-dimensional dispatch is legal on its own. Without the exact
    # adjacent binding and acquire, its partial flush must still stop there.
    immediate('linear', packet=grid, tail=global_flush + draw,
              expected=dict(status='reduced', draws=1))
    immediate('linear-alone', packet=grid, tail=[], expected=dict(status='reduced', draws=0))
    load_direct = table[:-1] + [len(direct)]
    binding = load_direct + twelve

    def reject_linear(name, prefix=binding, packet=grid, tail=global_flush, regs=direct):
        data = b''.join(struct.pack('<II', *pair) for pair in regs)
        check_marker('linear-' + name, prefix + packet + tail,
                     dict(status='blocked', reason='unsupported_sync', word=len(prefix) + len(packet)),
                     [(0x8000, data)])

    reject_linear('absent', twelve)
    reject_linear('stale', [0xc0017600, 0x209, 1] + table[:-1] + [len(direct)-1] + twelve,
                  regs=direct[:-1])
    reject_linear('conflict', table[:-1] + [len(direct)+1] + twelve, regs=direct + [(0x213, 14 << 1)])
    reject_linear('alias', release[:3] + [0x8000, 0] + release[5:] + binding)
    reject_linear('command-alias', alias + binding)
    reject_linear('short', load_direct + bank)
    reject_linear('interrupted', load_direct + draw + twelve)
    reject_linear('overwrite', binding + [0xc0017600, 0x240, 1])
    reject_linear('threads', packet=grid[:-1] + [0x61])
    reject_linear('no-acquire', tail=partial)
    reject_linear('gap', tail=partial + draw + global_flush[2:])
    reject_linear('buffer', tail=global_flush[:-1] + [0x103e0])
    for j in (1, 3, 4, 5, 6, 7, 8, 9):
        reject_linear('field-' + str(j), tail=global_flush[:j] + [global_flush[j] ^ 1] + global_flush[j+1:])
    for j in (1, 2, 3, 4):
        immediate('linear-invalid-' + str(j), packet=grid[:j] + [0] + grid[j+1:])
    check_marker('linear-missing', binding + grid + global_flush,
                 dict(status='blocked', reason='missing_range', word=0), [])

    # A completed graphics barrier precedes a fresh table. The cache
    # event and whole-range acquire must both precede the eight users.
    stores = compute[:3] + [(0x213, 8 << 1)] + compute[4:]
    cache = [0xc0004600, 44, 0xc0065800, 0x4000, 0xfffffffe, 0xff, 1, 0, 25, 0]

    def prelaunch(name, regs=stores, before=(), gap=(), sync=cache, users=bank,
                  packet=grid, tail=(), expected=None):
        prefix = list(before) + graphics_barrier(len(before)) + table[:-1] + [len(regs)] + list(gap)
        data = b''.join(struct.pack('<II', *pair) for pair in regs)
        check_marker('prelaunch-' + name, prefix + sync + users + packet + list(tail),
                     expected or dict(status='blocked', reason='sync_order', word=len(prefix)),
                     [(0x8000, data)])

    prelaunch('draw', tail=draw, expected=dict(status='reduced', draws=1))
    prelaunch('unowned-flush', tail=global_flush,
              expected=dict(status='blocked', reason='unsupported_sync',
                            word=len(barrier)+5+len(cache + bank + grid)))
    prelaunch('adjacent', before=release[:3] + [0x7ff8, 0] + release[5:],
              expected=dict(status='reduced', draws=0))
    prelaunch('alias', before=release[:3] + [0x8000, 0] + release[5:])
    prelaunch('stale', before=[0xc0017600, 0x209, 1], regs=stores[:-1])
    prelaunch('duplicate', regs=stores + stores[-1:])
    prelaunch('count', regs=direct)
    prelaunch('start', before=[0xc0017600, 0x204, 1])
    prelaunch('gap', gap=acquire)
    prelaunch('event', sync=[cache[0], 46] + cache[2:])
    prelaunch('flags', sync=[cache[0] | 1] + cache[1:],
              expected=dict(status='blocked', reason='unsupported_operation', word=len(barrier)+5))
    prelaunch('missing', sync=cache[:2])
    prelaunch('interrupted', sync=cache[:2] + draw + cache[2:])
    prelaunch('reordered', sync=cache[2:] + cache[:2],
              expected=dict(status='blocked', reason='sync_order', word=len(barrier)+5+8))
    prelaunch('late', sync=bank + cache, users=[],
              expected=dict(status='blocked', reason='sync_order', word=len(barrier)+5+len(bank)))
    prelaunch('bank', users=[bank[0], 0x241] + bank[2:])
    prelaunch('short', users=[0xc0077600] + bank[1:-1])
    prelaunch('incomplete', packet=[])
    prelaunch('zero', packet=[grid[0], 0] + grid[2:])
    prelaunch('plane', packet=plane)
    prelaunch('threads', packet=grid[:-1] + [0x61])
    for j in range(2, len(cache)):
        prelaunch('field-' + str(j), sync=cache[:j] + [cache[j] ^ 1] + cache[j+1:])

    # Two one-dimensional buffer stores, one CX restore and one shared flush.
    restore = [0xc0039f00, 0x8200, 0, 0x80000000, 2]
    strong = global_flush[:-1] + [0x103e0]
    first = table[:-1] + [len(stores)] + bank + grid
    second = [table[0], 0x8100, *table[2:4], len(stores)] + bank + grid

    def pair_resources(left, right, cx):
        return [(addr, b''.join(struct.pack('<II', *pair) for pair in regs))
                for addr, regs in [(0x8000, left), (0x8100, right), (0x8200, cx)]]

    def buffer_pair(name, run=first + second, load=restore, tail=strong, before=(),
                    left=stores, right=stores, cx=((4, 7), (4, 7)), expected=None):
        prefix = list(before) + run + load
        resources = pair_resources(left, right, cx)
        check_marker('stores-' + name, prefix + tail,
                     expected or dict(status='blocked', reason='unsupported_sync', word=len(prefix)),
                     resources)

    buffer_pair('complete', expected=dict(status='reduced', draws=0))
    buffer_pair('draw', before=draw, tail=strong + draw, cx=((4, 7), (5, 8)),
                expected=dict(status='reduced', draws=2))
    buffer_pair('stale', right=stores[:-1] + [(0x22a, 0)])
    buffer_pair('conflict', left=stores[:-1] + [(0x213, 18)])
    buffer_pair('count', right=direct)
    buffer_pair('origin', before=[0xc0017600, 0x205, 1])
    buffer_pair('one', run=first)
    buffer_pair('three', run=first + first + second)
    buffer_pair('interrupted', run=first + draw + second)
    buffer_pair('flags', run=first[:-1] + [0x61] + second)
    buffer_pair('base', run=first + second[:6] + [0x241] + second[7:])
    buffer_pair('missing-cx', load=[0xc0016900, 4, 7])
    buffer_pair('double', load=restore * 2)
    buffer_pair('uc', load=[0xc0036400] + restore[1:])
    buffer_pair('cx-conflict', cx=((4, 1), (4, 2)))
    buffer_pair('overlap', load=[restore[0], 0x8000, *restore[2:]])
    buffer_pair('command', before=alias)
    for address in (0x8000, 0x8100, 0x8200):
        buffer_pair('release-' + str(address), before=release[:3] + [address, 0] + release[5:])
    buffer_pair('gap', tail=partial + draw + strong[2:])
    buffer_pair('short', tail=partial)
    buffer_pair('ordinary', tail=global_flush)
    for j in (1, 3, 4, 5, 6, 7, 8, 9):
        buffer_pair('field-' + str(j), tail=strong[:j] + [strong[j] ^ 1] + strong[j+1:])

    # The immediate form consumes exactly two fresh launches. Vary the
    # program, user data and group count independently on the second grid.
    different = second[:7] + list(range(8, 16)) + [grid[0], 9, *grid[2:]]
    # Complete color-0 records may replace addresses in packet order.
    # Exercise distinct frozen banks and programs on either side of the pair.
    def target(base):
        return [(0x318, base), (0x31b, 0), (0x31c, 0x10008024), (0x31d, 0),
                (0x31e, 0x180028), (0x31f, 0), (0x321, base), (0x323, 0),
                (0x324, 0), (0x325, base + 256), (0x390, 0), (0x398, 0),
                (0x3a0, 0), (0x3a8, 0), (0x3b0, 63 << 14 | 63), (0x3b8, 0x4dc6c000)]

    def replacement(name, records, **kwargs):
        buffer_pair('replace-' + name, load=restore[:-1] + [len(records)], cx=records, **kwargs)

    old, new = target(512), target(1024)
    records = old + [(4, 9)] + old + new
    replacement('ordered', records, run=first + different, right=[(0x20c, 12)] + stores[1:],
                before=draw, tail=strong + draw, expected=dict(status='reduced', draws=2))
    replacement('frame', records, before=flip)
    replacement('reverse', new + old, expected=dict(status='reduced', draws=0))
    replacement('partial-first', old[1:] + new)
    replacement('partial-last', old + new[:-1])
    replacement('interleaved', old + new[:1] + [(4, 7)] + new[1:])
    replacement('swapped', old + new[:1] + new[2:0:-1] + new[3:])
    replacement('stray', records + [(0x318, 512)])
    replacement('layout', old + new[:-1] + [(0x3b8, 0)])
    replacement('unrelated', [(4, 8)] + records)
    replacement('extension', [((reg, 256) if reg == 0x390 else (reg, value))
                              for reg, value in records])
    replacement('release', records, before=release[:3] + [0x8208, 0] + release[5:])
    replacement('stale', records, left=stores[:-1] + [(0x22a, 0)])
    replacement('interference', records, run=first + draw + second)
    replacement('acquire', records, tail=strong[:-1] + [0x103c0])

    # One linear grid can restore complete color records with a new INFO
    # before the ordinary acquire. The paired buffer path cannot.
    changed = new[:2] + [(0x31c, 0x8828)] + new[3:]
    restored = old + [(4, 9)] + changed
    replacement('info', restored)

    def restored_grid(name, cx=restored, before=(), regs=direct, users=twelve, packet=grid,
                      gap=(), tail=global_flush, load=None, expected=None):
        launch = list(before) + table[:-1] + [len(regs)] + users + packet
        if load is None:
            load = restore[:-1] + [len(cx)]
        prefix = launch + load + list(gap)
        check_marker('restored-' + name, prefix + tail,
                     expected or dict(status='blocked', reason='unsupported_sync', word=len(prefix)),
                     pair_resources(regs, stores, cx))

    restored_grid('complete', expected=dict(status='reduced', draws=0))
    restored_grid('draw', cx=new, before=draw, tail=global_flush + draw,
                  expected=dict(status='reduced', draws=2))
    restored_grid('extra', before=binding + grid)
    restored_grid('stale', before=[0xc0017600, 0x209, 1], regs=direct[:-1])
    restored_grid('duplicate', regs=direct + [(0x213, 8 << 1)])
    restored_grid('short', users=bank)
    restored_grid('threads', packet=grid[:-1] + [0x61])
    restored_grid('zero', packet=[grid[0], 0, *grid[2:]],
                  expected=dict(status='blocked', reason='unsupported_dispatch', word=len(binding)))
    restored_grid('command', before=alias)
    for address in (0x8000, 0x8200, 0x8200 + 8*(len(restored)-1)):
        restored_grid('release-' + str(address), before=release[:3] + [address, 0] + release[5:])
    restored_grid('missing', load=restore[:1] + [0x8400] + restore[2:],
                  expected=dict(status='blocked', reason='missing_range', word=len(binding + grid)))
    restored_grid('mode', load=restore[:3] + [0, 2],
                  expected=dict(status='blocked', reason='unsupported_table', word=len(binding + grid)))
    restored_grid('incomplete', cx=old + changed[:-1])
    restored_grid('stray', cx=restored + [(0x31c, 0x8828)])
    restored_grid('interleaved', cx=old[:2] + [(4, 9)] + old[2:] + changed)
    restored_grid('conflict', cx=restored + [(4, 8)])
    restored_grid('layout', cx=restored[:-1] + [(0x3b8, 0)])
    restored_grid('interrupted', gap=[0xc0017600, 0x240, 1])
    restored_grid('double', gap=restore)
    restored_grid('strong', tail=strong)
    restored_grid('short-acquire', tail=partial)
    restored_grid('gap', tail=partial + draw + global_flush[2:])
    for j in (1, 3, 4, 5, 6, 7, 8, 9):
        restored_grid('field-' + str(j), tail=global_flush[:j] + [global_flush[j] ^ 1] + global_flush[j+1:])

    # Supply every byte, even for the invalid ranges. A shared final SH
    # pair is also a legal CX write, so only disjointness rules it out.
    sh_data, _, cx_data = pair_resources(direct, stores, restored)
    end = (1 << 48) - len(cx_data[1])
    for name, address, count, resources, valid in [
            ('boundary', end, len(restored), [sh_data, (end, cx_data[1])], True),
            ('overflow', end+4, len(restored), [sh_data, (end+4, cx_data[1])], False),
            ('overlap', 0x8000 + len(sh_data[1])-8, len(restored)+1,
             [(0x8000, sh_data[1] + cx_data[1])], False)]:
        load = [restore[0], address & 0xffffffff, address >> 32, restore[3], count]
        prefix = binding + grid + load
        check_marker('restored-' + name, prefix + global_flush,
                     dict(status='reduced', draws=0) if valid else
                     dict(status='blocked', reason='unsupported_sync', word=len(prefix)), resources)

    # The first dispatch owns the prelaunch cache pair. Give the second
    # different program, user values and dimensions to expose stale snapshots.
    context = [(reg, i + 1) for i, reg in enumerate(
        [16, 17, 18, 19, 20, 21, 26, 27, 28, 29, 30, 2, 5, 7, 11, 10])]
    other = [(0x20c, 37)] + direct[1:]
    users12 = twelve[:2] + list(range(20, 32))
    linear = [grid[0], 9, 1, 1, 0x41]

    def mixed_run(name, before=(), gap=(), right=other, users=users12, packet=linear,
                  cx=context, load=restore, after=(), tail=global_flush, expected=None):
        prefix = (list(before) + graphics_barrier(len(before)) + first[:5] + cache +
                  bank + grid + list(gap) + second[:4] + [len(right)] + users + packet)
        if load:
            prefix += load[:-1] + [len(cx)]
        prefix += list(after)
        check_marker('mixed-' + name, prefix + tail,
                     expected or dict(status='blocked', reason='unsupported_sync', word=len(prefix)),
                     pair_resources(stores, right, cx))

    mixed_run('complete', expected=dict(status='reduced', draws=0))
    mixed_run('draw', before=draw, tail=global_flush + draw,
              expected=dict(status='reduced', draws=2))
    # Without a restore the existing immediate twelve-user rule still applies.
    mixed_run('immediate', load=[], expected=dict(status='reduced', draws=0))
    mixed_run('stale', right=other[:-1])
    mixed_run('duplicate', right=other + other[-1:])
    mixed_run('width', right=stores)
    mixed_run('base', users=[users12[0], 0x241] + users12[2:])
    mixed_run('short', users=bank)
    mixed_run('threads', packet=linear[:-1] + [0x61])
    for axis in (2, 3):
        mixed_run('axis-' + str(axis), packet=linear[:axis] + [2] + linear[axis+1:],
                  expected=dict(status='blocked', reason='unsupported_dispatch',
                                word=len(barrier + first + cache + second[:5] + users12)))
    for name, gap in [('draw', draw), ('acquire', acquire), ('write', [0xc0017600, 0x240, 1]),
                      ('extra', second)]:
        mixed_run('gap-' + name, gap=gap)
    mixed_run('late', after=acquire)
    mixed_run('partial', cx=context[:-1])
    mixed_run('duplicate-field', cx=context[:-1] + context[:1])
    mixed_run('reordered', cx=context[::-1])
    mixed_run('extra-field', cx=context + [(4, 0)])
    mixed_run('color', cx=restored)
    mixed_run('strong', tail=strong)
    mixed_run('interrupted', tail=partial + draw + global_flush[2:])
    mixed_run('missing-acquire', tail=partial)
    for addr in (0x8100, 0x8208):
        mixed_run('release-' + str(addr), before=release[:3] + [addr, 0] + release[5:])

    load_context = restore[:-1] + [len(context)]
    # Two different scalar kernels use disjoint slices of one allocation.
    # Reject a first store that reaches only the second scalar input.
    image_header = header.copy()
    struct.pack_into('<Q', image_header, 16, 0x17000)
    struct.pack_into('<Q', image_header, 32, 0x16060)
    struct.pack_into('<I', image_header, 100, 0x170)
    image_code = raw(0xd7460000, 0x0401060c, 0xf4201a84, 0xfa000000, 0xbf8cc07f,
                     0x7e06026a, 0xd7460001, 0x0405060d, 0x7e04020e, 0xf0200128,
                     0x300, 0xbf810000) + bytes(16)
    image_regs = [(0x20c, 0x170), (0x20d, 0), (0x212, 0x402c0080), (0x213, 0xb98),
                  (0x207, 8), (0x208, 8), (0x209, 1)]
    image_bank = twelve[:2] + [0x200, 5 << 20, 0, 0xd1800204, 0, 0, 0, 0,
                               0x12000, 16 << 16, 1, 0x4dfac]
    mixed_assets = assets + pair_resources([], image_regs, context)[1:] + [
        (0x16000, image_header), (0x17000, image_code)]

    def before_call(dest):
        return (barrier + run_store[:5] + cache + broadcast(dest)[5:] + second[:5] +
                image_bank + run_store[-5:] + load_context + global_flush)

    call(bind, before=before_call(0x14000), resources=mixed_assets, expected='reduced\t0')
    call(depth, before=before_call(0x14000), resources=mixed_assets,
         expected=f'blocked\t{len(before_call(0x14000))+4}\tunproven_depth_shader_state')
    call(bind, before=before_call(0x11f04), resources=mixed_assets)
    call(bind, before=before_call(0x14000), resources=mixed_assets[:-1])

    for value, marker in [(0, b'UNMATCHED\t'), (1, b'END\tpixel-1-')]:
        before = cx + graphics_barrier(len(cx)) + before_call(0x14000)[len(barrier):]
        data = call(bind, value, before, setup, mixed_assets, expected='reduced\t1')
        pixel = subprocess.run([probe, '--no-metal', '--pixel-draws', '-p' + '-' * (2 + len(mixed_assets))],
                               input=data, capture_output=True)
        assert pixel.returncode == 0 and marker + str(len(before)+15).encode() in pixel.stdout.splitlines(), pixel

    uncached = first + second[:5] + users12 + linear + load_context
    check_marker('mixed-no-cache', uncached + global_flush,
                 dict(status='blocked', reason='unsupported_sync', word=len(uncached)),
                 pair_resources(stores, other, context))

    # Both SH lists are individually valid but share one checksum pair.
    checksum = [(0x22a, 3)]
    shared, _, context_data = pair_resources(stores + checksum + other, [], context)
    alias = [table[0], shared[0] + 8 * len(stores), *table[2:4], len(other) + 1]
    overlap = (barrier + table[:-1] + [len(stores) + 1] + cache + bank + grid +
               alias + users12 + linear + load_context)
    check_marker('mixed-overlap', overlap + global_flush,
                 dict(status='blocked', reason='unsupported_sync', word=len(overlap)),
                 [shared, context_data])

    buffer_pair('adjacent', run=first + different, load=[], right=[(0x20c, 12)] + stores[1:],
                expected=dict(status='reduced', draws=0))
    buffer_pair('adjacent-draw', before=draw, load=[], tail=strong + draw,
                expected=dict(status='reduced', draws=2))
    write = [0xc0017600, 0x240, 1]
    short = [0xc0077600, 0x240] + list(range(7))
    for name, run in [
            ('single', first), ('alias', first + first), ('extra', first + first + second),
            ('extra-write', grid + write + first + second),
            ('between', first + write + second), ('after', first + second + write),
            ('short-left', first[:5] + short + grid + second),
            ('short-right', first + second[:5] + short + grid),
            ('order', bank + first[:5] + grid + second),
            ('flags', first + second[:-1] + [0x61])]:
        buffer_pair('adjacent-' + name, run=run, load=[])
    buffer_pair('adjacent-stale', load=[], right=stores[:-1] + [(0x22a, 0)])
    buffer_pair('adjacent-conflict', load=[], left=stores[:-1] + [(0x213, 18)])
    buffer_pair('adjacent-release', load=[], before=release[:3] + [0x8100, 0] + release[5:])
    buffer_pair('adjacent-gap', load=[], tail=partial + write + strong[2:])
    buffer_pair('adjacent-short', load=[], tail=partial)
    for j in (1, 3, 4, 5, 6, 7, 8, 9):
        buffer_pair('adjacent-field-' + str(j), load=[],
                    tail=strong[:j] + [strong[j] ^ 1] + strong[j+1:])

    prefix = [0xc0002f00, 1] + wait + [0xc0017a00, 0x20000243, 0x400] + indexed + indexed
    # The indexed planner journals the event and acquire before the wait.
    # Generic reduction must reach that wait but cannot consume it.
    pair = first + second + restore[:-1] + [len(records)]
    extra = pair_resources(stores, stores, records)
    for tag, flush_words in [('valid', strong), ('invalid', strong[:-1] + [0])]:
        words = pair + flush_words + prefix + flip + irq
        report = analyze('indexed-restore-' + tag, '--snapshot',
                         submission(words, live=True, extra=extra))['snapshot']
        plan = report['indexed_display_plan']
        if tag == 'valid':
            assert plan == dict(status='planned', render_wait_word=57, effects=3,
                                draw_words=[64, 70], program_pairs=None), plan
            assert report['command_reduction'] == dict(status='blocked', reason='unsupported_operation', word=57)
        else:
            assert plan['status'] == 'rejected'
            assert report['command_reduction'] == dict(status='blocked', reason='unsupported_sync', word=45)

    result = analyze('indexed', '--snapshot', submission(prefix + flip + irq, live=True))['snapshot']
    assert result['command_reduction'] == dict(status='blocked', reason='unsupported_operation', word=2)
    assert result['indexed_display_plan'] == dict(status='planned', render_wait_word=2,
                                                   effects=1, draw_words=[9, 15], program_pairs=None), result
    for tag, words in [('no-flip', prefix + irq), ('bad-pair', prefix + [flip[0], 2] + flip[2:] + irq),
                       ('bad-end', prefix + flip + irq[:-1] + [1]),
                       ('bad-irq', prefix + flip + irq[:-1]), ('no-terminal', prefix + flip)]:
        result = analyze(tag, '--snapshot', submission(words, live=True))['snapshot']
        assert result['indexed_display_plan']['status'] == 'rejected', result
        assert result['request_shader_count'] == 1
    result = analyze('ordinary', '--snapshot', submission([0xc0017600, 0, wait[0]] + draw, live=True))['snapshot']
    assert 'indexed_display_plan' not in result and result['command_reduction']['draws'] == 1
    # Close an independent indexed draw with a complete barrier. The flip
    # itself must be the first rejection when there is no rendering wait.
    def independent_draw(packet):
        independent = [0xc0002f00, 1, 0xc0017a00, 0x20000243, 0x400] + packet
        for event_id in (0x407, 0x410, 0x2e, 0x2c):
            independent += [0xc0004600, event_id]
        return independent + scratch_packets(0x3000 + 4 * (len(independent) + 1))

    independent = independent_draw(indexed)
    offset = independent_draw([0xc0012600, 0x9000, 0, 0xc0001300, 3, 0xc0033500, 3, 0, 3, 0])
    for tag, stream in [('no-wait', independent), ('no-wait-offset', offset)]:
        result = analyze(tag, '--snapshot', submission(stream + flip + irq, live=True))['snapshot']
        assert result['indexed_display_plan'] == dict(status='rejected', word=len(stream)), result
    for tag, words, live in [('offline', independent + flip + irq, False),
                             ('independent', independent + irq, True),
                             ('blank', independent + [flip[0], 1, 0xffffffff, 1, 0, 0] + irq, True),
                             ('short-flip', independent + flip[:-1], True),
                             ('payload', independent + [0xc0017600, 0, flip[0]] + irq, True),
                             ('draw-payload', [0xc0017600, 0, indexed[0]] + flip + irq, True),
                             ('plain-flip', draw + flip + irq, True)]:
        result = analyze(tag, '--snapshot', submission(words, live=live))['snapshot']
        assert 'indexed_display_plan' not in result, result
    # Both draws share pixel state. The second updates just the primitive
    # program, so neither the final bank nor a list of codes is sufficient.
    def registered(base, slot, first):
        header = shader_header(stage=1 if slot == 8 else 2, reg=slot)
        struct.pack_into('<Q', header, 16, base)
        struct.pack_into('<Q', header, 32, base+0x800+96)
        struct.pack_into('<I', header, 100, base >> 8)
        return [(base+0x800, header), (base, raw(first, 0xbf810000, 0, 0))]

    assets = (registered(0x4000, 8, 0x7e000280) + registered(0x5000, 0xc8, 0x7e000280)
              + registered(0x6000, 0xc8, 0x7e000281))
    first = [0xc0036300, 0x7000, 0, 0x80000000, 4]
    second = [0xc0036300, 0x7100, 0, 0x80000000, 2]
    registers = [(0x7000, raw(8, 0x40, 9, 0, 0xc8, 0x50, 0xc9, 0))]
    stream = prefix[:9] + first + indexed + second + indexed + flip + irq

    def pairs(tag, extra, start=(), inputs=assets):
        path = submission([*start, *stream], live=True, resources=inputs + registers + extra)
        report = analyze(tag, '--snapshot', path)['snapshot']
        assert report['command_reduction']['status'] == 'blocked'
        plan = report['indexed_display_plan']
        assert plan['status'] == 'planned'
        return plan['program_pairs']

    update = [(0x7100, raw(0xc8, 0x60, 0xc9, 0))]
    match = pairs('ordered-pair', update)
    assert match == [dict(word=14, pixel='pixel-000001', primitive='primitive-000002'),
                     dict(word=25, pixel='pixel-000001', primitive='primitive-000003')], match
    assert pairs('cx-pairs', update, cx) == [dict(row, word=row['word'] + 5) for row in match]
    assert pairs('cx-absent', [], cx) is None
    assert pairs('cx-conflict', [(0x7100, raw(0xc8, 0x60, 0xc9, 0x10000))], cx) is None
    assert pairs('stale-hi', [(0x7100, raw(0xc8, 0x60, 0xc9, 0x10000))]) is None
    assert pairs('absent-table', []) is None
    assert pairs('no-program', update, inputs=assets[:-2]) is None
    # A stage mismatch in the separate registration inventory must not
    # produce a partial pair even when all resource indices are in range.
    assert progress.indexed_program_pairs('pairs\t0\t1\t2\t3', [14],
           [(0, 1, k) for k in range(4)], [(None, None, 'p', 'pixel', 0, None, 'submission', 0, 1)]) is None
    for addr in (0x7000, 0x5800, 0x6008):
        alias = [0xc0064900, 0x528, 0x60000000, addr, 0, 0, 0, 0]
        assert pairs(f'alias-{addr}', update, alias) is None

    for tag, words, options, expected in [
            ('empty', missing, {'empty': True}, 'resources=0 registrations=0 blocked=missing_range word=0'),
            ('invalid', release + draw, {'change': 16}, 'resources=2 registrations=0 reduced_draws=1')]:
        error = analyze(tag, '--snapshot', submission(words, **options), fails=True)
        assert error.strip() == f'missing or invalid shader registration in snapshot ({expected})', error
        assert not (tmp/tag).exists()

    path.write_bytes(request(sequence=2))
    analyze('mismatch', '--snapshot', path, '--against', tmp/'ps5c', fails=True)


if __name__ == '__main__':
    cli = argparse.ArgumentParser()
    cli.add_argument('--probe', type=Path, required=True)
    args = cli.parse_args()
    graph()
    arithmetic()
    with tempfile.TemporaryDirectory() as tmp:
        fixtures(args.probe.resolve(), Path(tmp))
