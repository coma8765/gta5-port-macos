"""Synthetic MMX entries for the real ARM dispatcher."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_native import X86_OP_MEM, emit, inventory


def forms():
    # Distinct physical registers, self-aliases and both MOVQ directions.
    for opcode in ('ed', 'fd', 'd5', 'e5', 'f9', '3804', 'ef', '60', '61', '62',
                   '68', '69', '6a', '67', '6f', '7f'):
        yield from ('0f' + opcode + rm for rm in ('f9', 'c0'))
    for opcode in ('ed', 'fd', 'd5', 'e5', '6f', '7f', '6e', '7e'):
        yield '0f' + opcode + '07'
        yield '420f' + opcode + '444701'  # [rdi + 2*r8 + 1]
    for opcode in ('71e1', '73d7'):
        for imm in (0, 1, 15, 16, 17, 63, 64, 65, 255):
            yield f'0f{opcode}{imm:02x}'


def generate(header, image):
    rows = [dict(pc=0x100000 + 16*n, hex=raw+'0f0b', retired=1)
            for n, raw in enumerate(forms())]
    # An aliasing prefix must survive a fault on the second operation.
    rows.append(dict(pc=0x100f00, hex='0fefc00ffd070f0b', retired=1))
    blocks, spans, observed = inventory(rows, len(rows))
    entries = []
    for row in rows:
        pc = row['pc']
        seq = blocks[pc]
        i = seq[-1][0]
        raw = bytes.fromhex(row['hex'])
        assert b''.join(item[0].bytes for item in seq) == raw[:-2]
        mem = next((a for a in i.operands if a.type == X86_OP_MEM), None)
        width = mem.size if mem else 0
        assert not mem or width == (4 if i.mnemonic == 'movd' else 8)
        indexed = int(bool(mem and mem.mem.index))
        store = int(i.operands[0].type == X86_OP_MEM)
        active = int(i.mnemonic == 'pmaddubsw')
        entries.append(f'{{{pc},{len(seq)},{len(raw)-2},{width},{indexed},{store},{active},'
                       '{' + ','.join(map(str, raw)) + '}},')
    header.write_text('\n'.join(emit(blocks, spans, observed)) + '\n')
    image.write_text('\n'.join(entries) + '\n')


if __name__ == '__main__':
    generate(Path(sys.argv[1]), Path(sys.argv[2]))
