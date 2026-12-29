"""Synthetic static scalar forms for the checked differential harness."""


def forms():
    # Partial-register ROL including AH, extended words and masked counts.
    for count in (0, 1, 8, 16, 31, 32, 255):
        for form in ('c0c4', '41c0c3', '66c1c0', '6641c1c1'):
            yield f'{form}{count:02x}'
    # BMI controls aliasing the destination and disp32 / indexed inputs.
    yield from ('c4e2e8f7c1', 'c4e2e8f7d1', 'c4e268f707', 'c4e268f787f0ffffff',
                'c4e268f5c1', 'c4e268f5d1', 'c4a268f5444701')
    # MULX outputs distinct, aliased with implicit RDX or each other.
    yield from ('c4e2f3f6c3', 'c4e2f3f6d3', 'c4e2fbf6c1', 'c4e2ebf6ca')
    yield from ('66f7f1', '6641f7f2', '66f7f0', '0faf05', '0fbbd0', '0fbbd2',
                '420fba24471f', '480fba27ff')
    # Both RIP-relative and ordinary memory, with a register/address alias.
    yield from ('f00fb10d', '870d', 'f00fb10f', '873f')
