"""Synthetic VEX arithmetic, comparison, conversion and narrowing cases."""


def forms():
    # Exercise the product mask independently of the broadcast mask.
    for mask in ('00', '0f', '10', '11', '23', '55', '7f', 'a5', 'f0', 'f1', 'ff'):
        for modrm in ('c2', 'c0', 'ca', '07'):
            yield 'c4e37140' + modrm + mask
    # Unaligned [rdi + r8*2 + 1] sources for dot, both VMULPD widths and VHADDPS.
    yield from ('c4a37140444701f3', 'c4a17159444701', 'c4a17559444701', 'c4a1737c444701')
    for opcode in ('c5f159', 'c5f559', 'c5f15e', 'c5f55e', 'c5f37c', 'c5f77c', 'c5f37d', 'c5f77d',
                   'c5f3d0', 'c5f7d0', 'c5f1d0', 'c5f5d0'):
        for modrm in ('c2', 'c0', 'ca', '07'):
            yield opcode + modrm

    # Distinct operands and an aliased RHS, across both banks and precisions.
    for opcode in ('c5f358', 'c5f35c', 'c5f35e', 'c5f458', 'c5f459', 'c5f45c',
                   'c5f15c', 'c5f55c', 'c5f05e'):
        yield opcode + 'c2'
        yield opcode + 'c0'
    yield from ('c5f35e07', 'c5f1584701')

    # Flag-only compares, extrema, and overlapping scalar merge operands.
    yield from ('c5f92ec2', 'c5f92e07', 'c5f92ec0', 'c5f82fc2', 'c5f82f07',
                'c5f82fc0', 'c4a1782f444701', 'c5f35dc2', 'c5f05dc2', 'c5f45fc0',
                'c5f15dc2', 'c5f35fc2', 'c5f35f07', 'c4a1735f444701', 'c5f15fc2',
                'c5f15f07', 'c5f55fc2', 'c5f55fc0', 'c5f55fca', 'c5f2c2c004', 'c5f3c2c103')
    # All VCMP relations and signaling modes. Exercise the common predicates
    # on PS, PD, SS, SD, YMM PS and YMM PD, including unaligned memory.
    for mode in range(6):
        for predicate in range(32 if mode == 0 else 8):
            yield f'c5{0xf0 + mode:02x}c2c2{predicate:02x}'
            if predicate < 8 or (mode == 0 and predicate == 12):
                yield f'c5{0xf0 + mode:02x}c207{predicate:02x}'
    for ctrl in ('70', '72', '73', '74'):
        yield f'c4a1{ctrl}c244470104'
    for ctrl in ('70', '72', '74'):
        yield f'c4a1{ctrl}c244470100'
    yield from ('c5f4c2c211', 'c5f4c2c20c', 'c5f2c2c20c',
                'c4a170c244470102', 'c4a174c244470102', 'c4a170c244470106')

    # Widen, narrow, and truncate with nonzero old destination lanes.
    for opcode in ('c5fa5b', 'c5fe5b', 'c5f9e6', 'c5fde6', 'c5f85a', 'c5fc5a',
                   'c5f95a', 'c5fd5a', 'c5fc5b', 'c4e27932', 'c4e27931',
                   'c4e27935', 'c4e27925'):
        yield opcode + 'c2'
        yield opcode + 'c0'
    yield from ('c5f95a07', 'c5fd5a07', 'c4e2793107', 'c4e2793207', 'c5f85a07')
    # Immediate overrides, MXCSR rounding, precision suppression and aliasing.
    for opcode in ('08', '09'):
        for mode in (0, 1, 2, 3, 4, 9, 12):
            yield f'c4e379{opcode}c0{mode:02x}'


def excluded():
    yield from ('67c4e3714007ff', '64c5f15907', 'c4a37140c2ff', 'c4e37540c2ff')
    # Address and segment overrides, X bit without memory, L=1 scalar,
    # and reserved high bits of the compare immediate.
    yield from ('67c5f35e07', '64c5f92e07', 'c4a271abc2',
                'c5f75ec2', 'c5f6c2c202', 'c5fc2fc2', '67c5f0c20703',
                '64c5f82f07', 'c5f1c2c220')
