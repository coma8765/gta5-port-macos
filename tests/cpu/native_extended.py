"""Build native entries with a restart boundary and an uncompiled UD2 trap."""
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from arm_native import X86_OP_MEM, emit, inventory, writes_memory
from native_masked import MASKED

# Packed operations, then integer operations. Include overlapping destinations,
# cross-lane permutations, both extract lanes and shifts at/above word width.
FORMS = """
    c4e3fd00c11b c4e3fd00c0aa c4e2753bc2 c4e2753bc1
    c5f82f07 c5f2c20704 c5f35f07 c5f0c2070c c5f4c20704 c5f1c20703
    c4e2790e0f c4e2790f0f c4e279170f c4e27d170f c4e2753707 c4e2753e07 c5f57507
    c4e37961ca00 c4e37962ca40 c4e37963ca0c c5fdd7c2
    c4e27d21c1 c4e27d21c0 c4e27d2107 c4e27d2007
    c5f56bc2 c5f56bc0 c5f563c2 c5f563c9
    c5f16707 c5f16b07 c5f1e407 c4e2710807 c4e2710407 c4e2710107 c4e2710607
    c5fd71f100 c5fd71f10f c5fd71f010 c5fd71f1ff c5f16407
    c4e27959c1 c4e27959c0 c4e37d39c801 c4e37d39c000 c5f16207 c5f96f07
    c4e37914c800 c4e37914c8ff c5f163d2 c4e2713eca c5f167ca
    c5f1d40f c5f15c0f c5f164d2 c5f175d2 c5f171f100 c5f171f10f
    c5f171f110 c5f171f1ff c5f9d7c1 c4e2753ed2 c5f575ca c5f17cd2
    c5fc2807 c5fc2907 c5fd2807 c5f92807 c5f92907 c5f928c2
    c5fd6f07 c5fd7f07 c5f97f07 c5fd6fc2 c5f96fc2 c5f96fc0 c5f91007
    c4e27d5907 c4e2795907 c4e27d1907 c4e2797807 c4e3712007ff c5f1c407ff
    c4e3791717ff c4e379161702 c5f5f207 c5f5d207 c5f5fe07 c4e2714707
    c5f5d407 c4e2714007 c5f1d507 c4e2791e07 c5f5d907 c5f5dc07 c5f5e307 c4e2794107
    c4e2792207 c4e27d2207 c4e2792307 c4e27d3307 c5f567c2
    c4e2f14507 c4e2714607 c5f5d307
    c4e271dc07 c4e271dd07 c4e271de07 c4e271df07 c4e279db07
    c4e2793107 c4e2793207 c5f95a07 c5fd5a07
    c5f82b17 c5f9e717 c4e2792a17 c5fc2b17 c5fde717 c4e27d2a17
    c4e2712c17 c4e2712e17 c4e2752c17 c4e2752e17
    c4a2752d5447fc c4a2752f5447fc
    c4e2718c17 c4e2718e17 c4e2758c17 c4e2758e17
    c4e26d2c17 c4e26d8c17 c4e22d2c17 c4e22d8c17
    c4e2f18c17 c4e2f18e17 c4e2f58c17 c4e2f58e17
    c4e3714007ff c4e371400700 c5f15907 c5f55907 c5f15e07 c5f3d007 c5f37c07
    c4e2719907 c4e2f1b907 c4e2719807 c4e3791d1704 c4e2791307 c5fae607 c5fee607 c5fb2dc2
    c5fc51c2 c5f853c2 c5f852c2 c5f85b07
    c5f85107 c5f35107 c5f85307 c5fc5307 c5f85207 c5f25207 c5f25307
    c5f25a07 c4a1725a4447fc c4e3710a0704 c4a3710a4447fc01 c4e3710b0708
    c4e271b707 c4a2f5a64447fc c5f37d07
    c5fa2dc2 c5fa2d07 c5fd5bc2 c5fd5b07 c5fd51c2 c5fc5107 c5fc53c2 c5fc52c2
    c4e270f3d9 c4e278f3da d3c1 d3c0 48f7e2 48f7e0
    ff07 66ff07 ff0f 66ff0f f0480fb10f f0480fb107 f00fb10f 870f
    f0480fc70f f00fb00f f0660fb10f f00fc00f f0660fc10f f00fc10f f0480fc10f
    f0ff07 f0ff0f f066ff07 f048ff0f 48870f 860f 66870f f048830780 f0830fff f0832780 f0812f00000080
    f0fe07 f0fe0f f0090f 420f184447fc
    660f38f007 0f38f007 480f38f007 660f38f107 0f38f107 480f38f107
    81d801000080 4819c8 4819c0 48f7f1 48f737
    c4e2e8f5c1 c4e2e8f5d1 f3480fbcc1 f3480fbcc9 480fc8 480fabd0 480fabd2
    5c 64488b042520000000 8827 3837 f5 fe07 fe0f f617 f71f 48f71f
    481307 488317ff 831f01 66f737 c4e2f3f607 f30fb807
""".split()

# Legacy XMM2 transfers and packed inputs at [rdi]. Keep the guest widths
# independent of the decoder so an over-read fails at the last legal byte.
LEGACY = {
    2: '660fc417ff',                                  # PINSRW
    4: '660f6e17 660f7e17 f30f1017 f30f1117',         # MOVD, MOVSS
    8: 'f30f7e17 660fd617 0f1617 0f1717 0f1217 0f1317 f20f1017 f20f1117',  # MOVQ, MOVHPS/LPS, MOVSD
    16: '660f6f17 660f7f17 f30f6f17 f30f7f17 '        # MOVDQA, MOVDQU
        '660fd517 660fdb17 660f6017 660f5617',         # PMULLW, PAND, PUNPCKLBW, ORPD
}

# FMA reads from [rdi] or [rdi + r8*2 - 4] into XMM0/YMM0.
FMA = {
    4: 'c4a2719b4447fc',                  # VFMSUB132SS
    8: 'c4e2f1bf07',                      # VFNMSUB231SD
    16: 'c4e271ae07 c4a271ba4447fc',      # VFNMSUB213PS, VFMSUB231PS
    32: 'c4e2f5b807 c4a2f5b84447fc',      # VFMADD231PD
}

# The plain VPMAXUW load is already in FORMS. Indexed cases use the
# same [rdi + r8*2 - 4] address as FMA and target XMM0/YMM0.
COMPARISONS = {
    16: 'c5f16507 c4a170c24447fc00',  # VPCMPGTW, VCMPEQPS
    32: 'c4a2753c4447fc c4a175664447fc c4a175ea4447fc '  # VPMAXSB, VPCMPGTD, VPMINSW
        'c4a174c24447fc00 c5f4c20702',  # VCMPEQPS, VCMPLEPS
}

# Transfers and packed operands targeting YMM2/XMM2. Keep the expected
# memory width independent of the destination register size.
TRANSFERS = {
    2: 'c4a279225447fc',                             # VPMOVSXBQ
    4: 'c4a279245487f8 c4a2793454c7f0',             # VPMOVSXWQ, VPMOVZXWQ
    8: 'c4a1791754c7f0',                             # VMOVHPD [rdi+r8*8-16], xmm2
    16: 'c4a27d1a5407fe c4e37d1917fe c4e37d1917ff',  # VBROADCASTF128, VEXTRACTF128
    32: 'c4a17f705487f84e c5ec1517 '                 # VPSHUFLW, VUNPCKHPS
        'c4a175fc5447fc c4a175fb5487f8 '             # VPADDB, VPSUBQ
        'c4e27d1e17 c4a27d1e54c7f0 '                 # VPABSD, plain and indexed
        'c5f5d517 c4e2f54517 c5f5d817',              # VPMULLW, VPSRLVQ, VPSUBUSB
}


def generate(header, image):
    rows = [dict(pc=0x100000 + 16*j, hex=form+'0f0b', retired=1)
            for j, form in enumerate(FORMS)]
    # RIP-relative reads end at the same page boundary as the RDI cases.
    for opcode, imm in (('c5f1d40d', ''), ('c5f15c0d', ''), ('c4e3714005', 'ff')):
        pc = 0x100000 + 16*len(rows)
        disp = 0x200ff0 - (pc + 3 + len(opcode + imm)//2 + 4)
        rows.append(dict(pc=pc, hex=opcode + disp.to_bytes(4, 'little').hex() + imm + '0f0b', retired=1))
    for table in (LEGACY, FMA, COMPARISONS, TRANSFERS):
        for width, forms in table.items():
            for raw in forms.split():
                rows.append(dict(pc=0x100000 + 16*len(rows), hex=raw+'0f0b', retired=1,
                                 legacy=table is LEGACY, transfer=table is TRANSFERS, width=width))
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
        width = next((a.size for a in i.operands if a.type == X86_OP_MEM), 8 if i.mnemonic == 'pop' else 0)
        legacy = row.get('legacy', False)
        if 'width' in row and width != row['width']:
            raise ValueError(f'incorrect {i.mnemonic} memory width')
        store = any(a.type == X86_OP_MEM and writes_memory(i.mnemonic, k)
                    for k, a in enumerate(i.operands))
        if i.mnemonic == 'prefetchnta' and store:
            raise ValueError('prefetch must not request a write')
        relative = any(a.type == X86_OP_MEM and i.reg_name(a.mem.base) == 'rip' for a in i.operands)
        indexed = next((a.mem for a in i.operands if a.type == X86_OP_MEM and a.mem.index), None)
        scale = indexed.scale if indexed else 0
        if indexed and (i.reg_name(indexed.base), i.reg_name(indexed.index), indexed.disp) != ('rdi', 'r8', -2*scale):
            raise ValueError('expected [rdi + r8*scale - 2*scale]')
        mask = int(i.reg_name(i.operands[1].reg)[3:]) if i.mnemonic in MASKED else -1
        transfer = row.get('transfer', False)
        raw = bytes(prefix[0].bytes) + raw
        entries.append(f'{{"{i.mnemonic}", {pc}, {width}, {i.size}, {int(relative)}, {int(store)}, '
                       f'{int(legacy)}, {int(transfer)}, {scale}, {mask}, {{{",".join(map(str, raw))}}}}},')
    header.write_text('\n'.join(emit(blocks, spans, observed)) + '\n')
    image.write_text('\n'.join(entries) + '\n')


if __name__ == '__main__':
    generate(Path(sys.argv[1]), Path(sys.argv[2]))
