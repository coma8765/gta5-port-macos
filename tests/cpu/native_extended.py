"""Build native entries with a restart boundary and an uncompiled UD2 trap."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_native import X86_OP_MEM, emit, inventory

# Packed operations, then integer operations. Include overlapping destinations,
# cross-lane permutations, both extract lanes and shifts at/above word width.
FORMS = """
    c4e3fd00c11b c4e3fd00c0aa c4e2753bc2 c4e2753bc1
    c4e27d21c1 c4e27d21c0 c4e27d2107 c4e27d2007
    c5f56bc2 c5f56bc0 c5f563c2 c5f563c9
    c5fd71f100 c5fd71f10f c5fd71f010 c5fd71f1ff c5f16407
    c4e27959c1 c4e27959c0 c4e37d39c801 c4e37d39c000 c5f16207 c5f96f07
    ff07 66ff07 ff0f 66ff0f f0480fb10f f0480fb107
    81d801000080 4819c8 4819c0 48f7f1 48f737
    c4e2e8f5c1 c4e2e8f5d1 f3480fbcc1 f3480fbcc9 480fc8 480fabd0 480fabd2
""".split()


def generate(header, image):
    rows = [dict(pc=0x100000 + 16*j, hex=form+'0f0b', retired=1)
            for j, form in enumerate(FORMS)]
    # BSWAP RBX makes duplicate retirement on a memory retry observable.
    chunks = [dict(pc=r['pc'], hex='480fcb'+r['hex'], retired=1) for r in rows]
    blocks, spans, observed = inventory(chunks, len(chunks))
    entries = []
    for row in rows:
        pc = row['pc']
        prefix, (i, _, edges, _) = blocks[pc]
        pc = i.address
        observed.add(pc)
        raw = bytes.fromhex(row['hex'])
        if bytes(i.bytes) != raw[:-2] or edges != [pc+i.size] or pc+i.size in blocks:
            raise ValueError('incorrect instruction or trap boundary')
        width = next((a.size for a in i.operands if a.type == X86_OP_MEM), 0)
        raw = bytes(prefix[0].bytes) + raw
        entries.append(f'{{"{i.mnemonic}", {pc}, {width}, {i.size}, {{{",".join(map(str, raw))}}}}},')
    header.write_text('\n'.join(emit(blocks, spans, observed)) + '\n')
    image.write_text('\n'.join(entries) + '\n')


if __name__ == '__main__':
    generate(Path(sys.argv[1]), Path(sys.argv[2]))
