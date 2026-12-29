"""Synthetic VEX arithmetic, comparison, conversion and narrowing cases."""


def forms():
    # Distinct operands and an aliased RHS, across both banks and precisions.
    for opcode in ('c5f358', 'c5f35c', 'c5f35e', 'c5f458', 'c5f459', 'c5f45c',
                   'c5f15c', 'c5f55c', 'c5f05e', 'c4e271ab', 'c4e2f1ab',
                   'c4e271b9', 'c4e2f1a8', 'c4e271b8', 'c4e275a8'):
        yield opcode + 'c2'
        yield opcode + 'c0'
    yield from ('c5f35e07', 'c5f1584701', 'c4e2f1a807', 'c44229abd3')

    # Scalar UCOMI changes flags only. Compare masks retain the VEX merge source.
    yield from ('c5f92ec2', 'c5f92e07', 'c5f92ec0', 'c5f35dc2', 'c5f3c2c201',
                'c5f05dc2', 'c5f45fc0', 'c5f15dc2', 'c5f0c2c205', 'c5f1c2c205',
                'c5f0c2c201', 'c5f1c2c200', 'c5f2c20701')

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
    # Address and segment overrides, X bit without memory, L=1 scalar,
    # and unsupported compare predicates.
    yield from ('67c5f35e07', '64c5f92e07', 'c4a271abc2',
                'c5f75ec2', 'c5f1c2c203')
