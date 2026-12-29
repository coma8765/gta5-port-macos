"""Synthetic AVX encodings for the native-versus-checked differential harness."""


def forms():
    # Both data widths. VEX.vvvv names the destination of the immediate
    # shifts and the data source of the shared-count forms.
    for prefix, vex3 in (('c5f1', 'c4e271'), ('c5f5', 'c4e275')):
        for n in (0, 1, 31, 32, 33, 255):
            for modrm in ('f1', 'd2', 'e1'):
                yield f'{prefix}72{modrm}{n:02x}'
        for op in ('d2', 'f2', 'e2'):
            for src in ('c2', 'd2', '07'):
                yield prefix + op + src
        for op in ('d1', 'e1', 'f1'):
            yield prefix + op + 'c2'
        for n in (0, 1, 15, 16, 255):
            for op in ('71d2', '73f9', '73da'):
                yield f'{prefix}{op}{n:02x}'
        for op in ('45', '47'):
            yield from (vex3 + op + src for src in ('c2', 'd2', '07'))
        yield from (prefix + op + src for op in ('fe', '62', '6a') for src in ('c2', '07'))
    yield from 'c4e2f14707 c4e2f147c2 c4412d72f21f c4a175f2444701 c4a175fe444701'.split()

    for op in ('f5', 'e5', '6b', 'fd', 'f9', '74', '76', '60', '61', '68', '69', '6c'):
        yield from ('c5f1' + op + src for src in ('c2', 'c0'))
    yield from '''c5f1f507 c5f1f5c9 c5f17407 c5f17607 c4e2712bc2 c4e2712bc0
        c4e2713fc2 c4e2713f07 c4e2753fc2 c4e27529c2 c4e27139c2'''.split()

    # Independent lane selectors, zeroing and ignored nibbles. Blend
    # masks overlap each source and the destination in turn.
    for imm in ('00', '13', '81', '28', 'ff'):
        yield 'c4e37546c0' + imm
        for encoded in ('c4e37102c2', 'c4e3710207', 'c4e3710ec2', 'c5f1c6c2',
                        'c4e3790407', 'c4e3790507', 'c4e3714bc2', 'c4e3714cc2', 'c4e3714c07'):
            yield encoded + imm
    yield from 'c5fa16c2 c5f016c2 c4e27100c2 c4e2710007 c4e2750007'.split()
    yield from '''c5f154c0 c5f054c2 c5f457c0 c5f156c2 c5f155c2 c5f056c0 c5f454c2
        c5f1dfc2 c4e27917ca c4e27917c9 c5f950c2 c5fd50c2 c5f850c2 c4417d50d3'''.split()


def excluded():
    # Address/segment overrides, W=1 on a dword shift, W=1 on mask/test,
    # noncanonical register X bit, a permute with a variable control, SSE.
    yield from '''67c5f5f207 64c5f5d207 c4e1f572f101 c4e1f950c2 c4e2f917ca
        c4a27547c2 c4e2710dc2 660f72f101'''.split()
