"""Disassemble a bounded RDNA code prefix for the uniform reference."""
import argparse
from pathlib import Path
import re
import subprocess


def sdwa_move(d):
    # GFX10 VOP1 SDWA, full DWORD on both sides, no clamp/scale.
    if (len(d) != 8 or d[:2] != b'\xf9\x02' or d[2] & 1 or d[3] != 0x7e or
            d[5] != 6 or d[6] not in (0x16, 0x26, 0x96) or d[7]):
        raise ValueError('unknown omitted instruction')
    if d[6] & 128 and d[4] >= 102:
        raise ValueError('unsupported scalar source')
    src = ('s' if d[6] & 128 else 'v') + str(d[4])
    src = f'|{src}|' if d[6] & 32 else '-' + src
    raw = ','.join(f'0x{x:02x}' for x in d)
    return (f'\tv_mov_b32_sdwa v{d[2]//2}, {src} dst_sel:DWORD dst_unused:UNUSED_PAD '
            f'src0_sel:DWORD ; encoding: [{raw}]')


def complete(binary, lines, gaps):
    # LLVM canonicalizes some operand encodings, so use the original
    # instruction boundaries reported by diagnostics and the encoded sizes.
    output = []
    offset = 0
    for line in [*lines, None]:
        while offset in gaps:
            if offset+4 not in gaps:
                raise ValueError('partial SDWA gap')
            output.append(sdwa_move(binary[offset:offset+8]))
            gaps.difference_update((offset,offset+4))
            offset += 8
        if line is not None:
            size = line.partition('; encoding:')[2].count('0x')
            if not size or size % 4:
                raise ValueError('missing LLVM encoding')
            offset += size
            output.append(line)
    if gaps or offset != len(binary):
        raise ValueError('disassembly size mismatch')
    return output


def disassemble(binary, llvm='llvm-mc'):
    if not binary or len(binary) % 4:
        raise ValueError('expected whole dwords')
    source = ' '.join(f'0x{x:02x}' for x in binary)
    result = subprocess.run([llvm, '-triple=amdgcn', '-mcpu=gfx1010',
                             '-mattr=+wavefrontsize64,-wavefrontsize32',
                             '-disassemble', '--show-encoding'], input=source,
                            text=True, capture_output=True, check=True)
    columns = re.findall(r'^<stdin>:1:(\d+): warning: invalid instruction encoding$',
                         result.stderr, re.MULTILINE)
    if result.stderr.count('warning:') != len(columns):
        raise ValueError('unexpected LLVM diagnostic')
    gaps = set()
    for column in columns:
        index, rem = divmod(int(column)-1, 5)
        if rem or index % 4:
            raise ValueError('unaligned LLVM diagnostic')
        gaps.add(index)
    return complete(binary, result.stdout.splitlines(), gaps)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('module', type=Path)
    parser.add_argument('--llvm', default='llvm-mc')
    parser.add_argument('--bytes', type=int, required=True,
                        help='verified instruction length excluding S_ENDPGM and padding')
    args = parser.parse_args()
    code = args.module.read_bytes()
    if args.bytes <= 0 or code[args.bytes:args.bytes+4] != bytes.fromhex('000081bf'):
        parser.error('expected S_ENDPGM at supplied boundary')
    print(*disassemble(code[:args.bytes], args.llvm), sep='\n')
