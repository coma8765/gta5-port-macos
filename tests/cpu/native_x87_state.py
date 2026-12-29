"""Synthetic x87 instructions, with ST(1), [RDI] and [RDI + RCX*2 + 4]."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_native import decoder, emit, inventory, lower, Unsupported
from native_region import FLAGS, modified

# Independent encodings for stack transfers, arithmetic, flags and controls.
FORMS = """
    db2f db3f ddd9 d9c9 d9c1 d9ee d9e8 d907 dd07 db6c4f04 dd1f df2f dd0f
    d91f db0f db07 db7c4f04 dd17 df07 df3f dd444f04 d9444f04 d917

    dec1 d8c9 dec9 d9e0 dc07 dee1 d8c1 dee9 d8e1 def1 dcc1 d807 dcc9 dc0f
    d9e1 def9 d80f dce1 dc3f dce9 dcf1 da27 d9f5 d8e9 d837 d83f d9fa d9fd
    d8f1 de07 d9fc d9f4

    dfe9 dbe9 dbc9 dbd1 dac9 dac1 dad9 dad1 dbc1

    c5f8ae17 c5f8ae1f 0fae1f 0fae17 d93f d937 9b d92f d927 dfe0 dd3f dbe2
    0f77 0fae0f 0fae07
""".split()


def generate(header, image):
    rows = [dict(pc=0x100000 + 16*j, hex=form + '0f0b', retired=1)
            for j, form in enumerate(FORMS)]
    blocks, spans, observed = inventory(rows, len(rows))
    entries = []
    for row in rows:
        pc = row['pc']
        (i, body, edges, _), = blocks[pc]
        if edges != [pc + i.size] or i.size + 2 != len(bytes.fromhex(row['hex'])):
            raise ValueError('wrong x87 retirement boundary')
        effects = modified(i, body)
        if i.mnemonic in ('fucomi', 'fucompi') and not effects & FLAGS:
            raise ValueError('missing EFLAGS publication')
        if i.op_str == 'ax' and not effects & 1:
            raise ValueError('missing AX publication')
        width = 0
        if '[' in i.op_str:
            width = 512 if i.mnemonic in ('fxsave', 'fxrstor') else i.operands[0].size
        raw = ','.join(map(str, i.bytes))
        entries.append(f'{{"{i.mnemonic}", {pc}, {i.size}, {width}, {{{raw}}}}},')
    for encoded in ('66d937', '67db2f', '64dd1f', '480fae07', 'c5fcae17', 'd9fe', 'db1f', 'ddd1'):
        i = next(decoder.disasm(bytes.fromhex(encoded), 0x100000), None)
        if i:
            try:
                lower(i)
            except Unsupported:
                continue
            raise ValueError('unexpected x87 acceptance ' + encoded)
    header.write_text('\n'.join(emit(blocks, spans, observed)) + '\n')
    image.write_text('\n'.join(entries) + '\n')


if __name__ == '__main__':
    generate(Path(sys.argv[1]), Path(sys.argv[2]))
