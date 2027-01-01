"""Generated stage checks for the offline shader graph. No device or capture needed."""
import argparse

from test_shader_1660 import EXPORT_WAIT, PARAM, POSITION, LOAD_WAIT, bfe, mov, program, sop
from test_shader_1662 import END, VCC, compare, restore, save, sdwa, select, sop2
from test_shader_1689 import check


def run(probe):
    def pixel(name, words, *args, **kwargs):
        check(probe, name, [*words, *END], *args, **kwargs)

    def vertex(name, words, *args, exports=None, **kwargs):
        check(probe, name, program(list(words), exports=exports), *args, primitive=True, **kwargs)

    # Two independent transfers. The first partial wait releases v5 but
    # keeps v9 pending. Position and parameter exports see distinct values.
    xy = [0xE0042000, 0x80030505]
    xyz = [0xE0082000, 0x80030908]
    vm = 0xBF8C3F70
    after = [*POSITION, EXPORT_WAIT, vm, 0x7E0A0309, *PARAM]
    vertex('late-param', xy + xyz + [vm | 1], exports=after,
           contains=['word56_0', 'word64_2', 'uint r0 = word64_0;'], absent=['word64_3'])
    vertex('early-param', xy + xyz + [vm | 1], 'VMovB32', exports=POSITION + [0x7E0A0309] + PARAM)
    # An EXECZ-local pair can use bytes already covered by a mandatory
    # direct buffer binding. Neither VCC word survives the restore.
    prior = [0xF424000E, 0xFA000000, LOAD_WAIT]
    cover = [0xF424000E, 0xFA000018, LOAD_WAIT]
    pair = [0xF4241A8E, 0xFA000010]
    uses = [0x7E0A026A, 0x7E10026B]

    def pair_arm(body, mask=VCC):
        return [compare(1, 128, 5), save(20, mask), 0xBF880000 | len(body), *body, restore(20)]

    live = pair_arm(pair + [LOAD_WAIT] + uses)
    vertex('pair-guard', prior + live + cover,
           contains=[') ? b20[4] : 0u;', ') ? b20[5] : 0u;'])
    vertex('pair-empty', pair_arm(pair + [LOAD_WAIT] + uses, 128), absent=['[[buffer('])
    vertex('pair-full', pair_arm(pair + [LOAD_WAIT] + uses, 126), contains=['b20[4]', 'b20[5]'])
    vertex('pair-no-slot', live + cover, 'SBufferLoadDwordx2')
    vertex('pair-short', prior + live + prior, 'SBufferLoadDwordx2')
    vertex('pair-other-slot', prior + live + [0xF424000C, *cover[1:]], 'SBufferLoadDwordx2')
    vertex('pair-clobber', prior + [mov(31, 128)] + live + cover, 'SBufferLoadDwordx2')
    vertex('pair-pending', prior[:-1] + live + cover, 'SBufferLoadDwordx2')
    vertex('pair-early', prior + pair_arm(pair + uses + [LOAD_WAIT]) + cover, 'VMovB32')
    vertex('pair-no-wait', prior + pair_arm(pair) + cover, 'SMovB64')
    vertex('pair-partial', prior + pair_arm(pair + [LOAD_WAIT | 256]) + cover, 'SWaitcnt')
    vertex('pair-vm', prior + xyz + live + cover + [vm])
    vertex('pair-vm-early', prior + xyz + live + [0x7E0A0309, vm] + cover, 'VMovB32')
    for use in uses:
        vertex('pair-stale', prior + live + [use] + cover, 'VMovB32')

    # A live descriptor control selected from two valid definitions.
    load = [0xF4080304, 0xFA000000, LOAD_WAIT]
    choose = [0xBF06800C, sop(0x85000000, 15, 15, 255), 0x4DFAC]
    offset = bfe(20, 12, 0, 8)
    vertex('offset', load + offset + choose + [0xE0042000, 0x14030505, vm],
           contains=['word', 'shape0.y'])
    vertex('unready-offset', load[:-1] + offset, 'SBfeU32')
    # A subword move must read the old source before overwriting it.
    vertex('plain', [0x7E0A0305], contains=['uint r0 = id;'])
    vertex('neg-zero', [0x7E0A0280, 0x7E0A02F9, 0x00160605],
           contains=['uint r0 = 0u;', 'r0 ^ 0x80000000u'])
    vertex('pending-move', xy + [0x7E0A02F9, 0x00050605, vm], 'VMovB32')
    vertex('pending-unrelated', xy + [0x7E100308, vm], contains=['uint r0 = inst;'])
    vertex('bad-pair-source', sdwa(0xC6, 33, 5, 0x06060000, 24), 'VCmpGeU32')
    vertex('half-pair', [*sdwa(0xC6, 5, 8, 0x06060000, 24), mov(25, 128), *select(24)],
           'VCndmaskB32')
    vertex('modified-uint', sdwa(0xC6, 5, 8, 0x06260000, 24), 'VCmpGeU32')
    vertex('upper-bit', [0x7E0A02FF, 0x80000000, 0x7E1002FF, 0x7FFFFFFF,
                         *sdwa(0xC6, 5, 8, 0x06060000, 24), *select(24)],
           contains=['2147483648u', '2147483647u', 'r0 >= r1'])
    vertex('equal', [*sdwa(0xC6, 5, 5, 0x06060000, 24), *select(24)], contains=['id >= id'])
    pixel('fp-zero', [0x7E0202FF, 0x80000000, *sdwa(6, 1, 128, 0x86260000), *select(VCC)],
          contains=['rdna_compare((r0 & 0x7fffffffu), 0u, 6u)'])
    pixel('fp-reserved-dst', [0x7E020280, *sdwa(6, 1, 128, 0x86260100)], 'VCmpGeF32')
    # All four sampler words have checked producers.
    sampler = [0xB0280092, 0x92298C8C, 0x8F2A9885, mov(43, 128)]
    tex = [0x7E0802F0, 0x7E0A02F0, 0xF09C0108, 0x01400004, vm]
    pixel('sampler', sampler + tex, contains=['image0.sample(state0'])
    pixel('missing-sampler-word', sampler[:-1] + tex, 'ImageSample')

    # MIMG loads and samples share an issue-ordered counter. Each
    # destination remains pending until its own issue has retired.
    coords = [0x7E0802F0, 0x7E0A02F0]
    sample = [0xF09C0108, 0x00400804]
    image = [0xF0000108, 0x00000904]
    for first, second, a, b in ((sample, image, 8, 9), (image, sample, 9, 8)):
        copy_a, copy_b = 0x7E000300 | a, 0x7E000300 | b
        seq = coords + first + second
        pixel('mimg-partial', seq + [vm | 1, copy_a, vm, copy_b])
        pixel('mimg-full', seq + [vm, copy_b, copy_a])
        pixel('mimg-newest', seq + [vm | 1, copy_b, vm], 'VMovB32')
        pixel('mimg-early', seq + [copy_a, vm], 'VMovB32')
    pixel('repeat', coords + sample + [image[0], 0x00000804, vm], 'ImageLoad')
    # Branching around a VM wait never publishes the retired queue at
    # the join. Nesting a second skip must preserve the outer pending set.
    cmp = 0xBF060180
    nested = [cmp, 0xBF840003, cmp, 0xBF840001, vm]
    pixel('nested-wait', coords + sample + nested + [vm, 0x7E000308])
    pixel('nested-early', coords + sample + nested + [0x7E000308, vm], 'VMovB32')
    pixel('straddle', coords + sample + nested + image + [vm | 1, 0x7E000308, vm])
    pixel('skipped-vm', coords + sample + [0xBF820001, vm, 0x7E000308], 'VMovB32')

    # s20 -> v4 -> VCC. Uniformity belongs to this exact converted value.
    convert, test, init, replace = 0x7E081014, 0x7D0A0881, 0x7E000280, 0x7E000281
    vote = [test, 0xBF860001, replace]
    pixel('scalar-convert-vote', [init, convert, *vote], contains=['join'])
    pixel('scalar-convert-nz', [init, convert, test, 0xBF870001, replace], contains=['join'])
    pixel('scalar-convert-arm', [init, cmp, 0xBF840004, convert, *vote], contains=['join'])
    pixel('overwritten-vote', [init, convert, 0x7E080302, *vote], 'SCbranchVccz')
    pixel('varying-vote', [init, 0x7E081102, *vote], 'SCbranchVccz')
    pixel('joined-vote', [init, convert, cmp, 0xBF840001, 0x7E080302, *vote], 'SCbranchVccz')
    pixel('wqm-vote', [init, convert, 0xBE98047E, 0xBEFE0A7E, *vote, restore(24)], 'SCbranchVccz')
    pixel('narrowed-vote', [init, compare(0xC2, 128, 2), save(12, VCC), convert,
                            *vote, restore(12)], 'SCbranchVccz')

    pixel('unsigned-vote', [init, 0x7E080C01, 0x7E0A0C02, 0x08080B04, *vote], contains=['join'])
    pixel('varying-sub', [init, 0x7E080C01, 0x08080504, *vote], 'SCbranchVccz')
    pixel('sdwa-vote', [init, 0x7E0802F9, 0x00960601, *vote], contains=['join'])
    pixel('sdwa-preserve', [init, 0x7E080302, 0x7E0802F9, 0x00861001, *vote], 'SCbranchVccz')

    # A VM-only drain must neither reject nor release an outstanding
    # scalar read, even if the scalar wait is nested two levels deep.
    read = [0xF4080100, 0xFA000010]
    # The sample can be skipped by an inner branch. Its only immediate
    # successor is a jump to a full wait, shared with the outer alternate.
    edge = [*coords, 0x7E100280, cmp, 0xBF840005, cmp, 0xBF840002, *sample]
    other = [image[0], 0x00000804, vm]
    arms = edge + [0xBF820003, *other]
    pixel('edge-drain', arms + [vm, 0x7E000308], contains=['join', 'image0.sample'])
    pixel('edge-partial', arms + [vm | 1, vm, 0x7E000308], 'SBranch')
    pixel('edge-consume', arms + [0x7E000308, vm], 'SBranch')
    pixel('edge-bypass', edge + [0xBF820004, *other, vm, 0x7E000308], 'SBranch')
    pixel('edge-missing', edge + [0xBF82007F, *other, vm, 0x7E000308], decode_error='branch target')
    pixel('edge-incoming', coords + image + arms + [vm, 0x7E000309])
    pixel('edge-other-pending', coords + image + edge + [0xBF820001, 0x7E000309, vm], 'VMovB32')
    scalar = [0xF4080400, 0xFA000010]
    pixel('edge-scalar-pending', scalar + arms + [vm, 0x7E000210], 'VMovB32')
    pixel('nested-lgkm', read + nested + [LOAD_WAIT, 0x7E000204])
    pixel('nested-lgkm-pending', read + nested + [0x7E000204], 'VMovB32')
    pixel('nested-lgkm-conditional', read + nested[:-1] + [LOAD_WAIT, 0x7E000204], 'SWaitcnt')
    pixel('nested-skipped', coords + sample + [0xBF068180, *nested[1:], 0x7E000308], 'VMovB32')

    # EXECZ may target the first common scalar instruction. An actual
    # lane-dependent scalar load on the taken path is still unresolved.
    varying = compare(0xC2, 128, 2)
    suffix = [*read, mov(22, 128), restore(12), LOAD_WAIT, 0x7E000204]
    for mask in (VCC, 128, 126):
        pixel('common', [varying, save(12, mask), 0xBF880001, 0x7E000281, *suffix],
              contains=['b0[0]'])
    arm = [0x7E000280, varying, save(12, VCC)]
    pixel('pending-arm', [*arm, 0xBF880002, *read, *suffix], 'SLoadDwordx4')
    pixel('no-restore', [*arm, 0xBF880001, 0x7E000281, *read], 'SCbranchExecz')
    pixel('bad-pair', [*arm, 0xBF880001, 0x7E000281, *read, restore(14)], 'SCbranchExecz')
    pixel('middle', [*arm, 0xBF880001, *read, restore(12)], 'SCbranchExecz')
    pixel('damage', [*arm, 0xBF880001, 0x7E000281, mov(13, 129), *suffix], 'SCbranchExecz')
    pixel('nested-common', [*arm, save(14, VCC), 0xBF880001, 0x7E000281,
                            mov(22, 129), restore(14), restore(12)])
    # A guarded literal or comparison replaces VCC inside this arm.
    # At the join neither the old nor the new definition is reliable.
    private_word = [mov(106, 255), 0x3E800000]
    literal_arm = [0xBF068180, 0xBF840003, *private_word, 0x7E0A026A]
    vertex('literal-guard', literal_arm, contains=['1048576000u', '? r'])
    vertex('literal-guard-stale', [*literal_arm, 0x7E0A026A], 'VMovB32')
    vertex('literal-guard-pair', [mov(107, 128), *literal_arm, 0x7E0A026B], 'VMovB32')
    vertex('literal-guard-replaced', [*literal_arm, mov(106, 129), 0x7E0A026A], contains=['= 1u;'])
    vertex('conditional-cmp', [0xBF068180, 0xBF840001, compare(0xC2, 128, 5), *select(VCC)],
           'VCndmaskB32')
    vertex('literal-guard-nested', [0xBF068180, 0xBF840004, *literal_arm[1:]], 'SMovB32')
    vertex('literal-guard-masked', [compare(0xC2, 128, 5), save(24, VCC), *private_word], 'SMovB32')
    vertex('literal-guard-descriptor', [0xBF068180, 0xBF840002, mov(16, 255), 0], 'SMovB32')
    for op, ins, sign in ((0x7E0A6B05, 'VSinF32', 'false'), (0x7E0A6D05, 'VCosF32', 'true')):
        vertex('turn', [op], contains=[f'rdna_turn(id, {sign})'])
        vertex('turn-unready', [*xy, op], ins)
        vertex('turn-missing', [op + 4], ins)
        vertex('turn-sdwa', [(op & ~511) | 249, 0x00060605], ins)

    primitive_arm = [compare(0xC2, 128, 5), save(24, VCC), 0xBF880001, 0x7E0A0308]
    vertex('vertex-common', [*primitive_arm, *load[:2], restore(24), LOAD_WAIT, 0x7E0A020C],
           contains=['b0[0]', '? r'])
    vertex('vertex-common-damage', [*primitive_arm, mov(25, 129), restore(24)], 'SCbranchExecz')
    vertex('vertex-common-mismatch', [*primitive_arm, *load[:2], restore(26)], 'SCbranchExecz')
    vertex('vertex-common-early', [*primitive_arm, *load[:2], restore(24), 0x7E0A020C], 'VMovB32')
    # The mask controls the actual texture access as well as the final
    # destination. Interpolation halves must have the same region identity.
    initial = [*coords, 0x7E100280, 0x7E120280, *arm]
    typed = [0xE8B02000, 0x80050804]
    pixel('typed', [*initial, 0xBF880003, *typed, vm, restore(12), 0x7E000308],
          contains=['&& r', '< shape0.y ? data0[', 'join'])
    pixel('typed-early', [*coords, *typed, 0x7E000308, vm], 'VMovB32')
    pixel('typed-alias', [*coords, typed[0], 0x80050404, vm, 0x7E000304],
          contains=['< shape0.y ? data0['])
    pixel('typed-format', [*coords, typed[0] ^ (1 << 19), typed[1]], 'TbufferLoadFormatX')
    pixel('typed-unaligned', [*coords, typed[0] | 1, typed[1]], 'TbufferLoadFormatX')
    pixel('typed-offset', [*coords, typed[0], typed[1] | (1 << 24)], 'TbufferLoadFormatX')
    pixel('typed-clobber', [*coords, mov(20, 129), *typed, vm], 'TbufferLoadFormatX')
    pixel('explicit-sample', [*initial, 0xBF880003, *sample, vm, restore(12), 0x7E000308],
          contains=['? image0.sample(', 'level(0.0f)', 'join'])
    pixel('nested-load', [*initial, save(14, VCC), *image, vm, restore(14), restore(12), 0x7E000309],
          contains=['&& (p', '&& all(', 'join'])
    pixel('skipped-sample', [*coords, save(12, 128), 0xBF880002, *sample, restore(12), 0x7E000280],
          absent=['texture2d'])
    pixel('undrained', [*initial, *image, restore(12), vm], 'SWaitcnt')
    pixel('unresolved-image', [mov(1, 129), *initial, *sample, vm, restore(12)], 'ImageSample')
    pixel('divergent-derivatives', [0xBE98047E, 0xBEFE0A7E, *initial, 0xF0800108, sample[1],
          vm, restore(12), restore(24)], 'ImageSample')
    pixel('guarded-pair', [0xBEFC0300, *arm[1:], 0xC8140500, 0xC8150501, restore(12), 0x7E000280],
          contains=['attr1'])
    pixel('split-pair', [0xBEFC0300, *arm[1:], 0xC8140500, restore(12), 0xC8150501], 'VInterpP2F32')

    # An inner drain on both alternatives can supply a consumer after
    # a join. A local drain cannot free words on the other path.
    def arms(a, b, pair=12):
        return [save(pair, VCC), 0xBF880000 | len(a), *a, sop2(21, 126, pair, 126),
                0xBF880000 | len(b), *b, restore(pair)]
    left, right, consume = [LOAD_WAIT, 0x7E0E0204], [LOAD_WAIT], 0x7E000204
    prefix = [*read, varying]
    pixel('split-wait', [*prefix, *arms(left, right), consume])
    pixel('split-conflict', [*prefix, *arms(left, [0x7E000280]), consume], 'VMovB32')
    pixel('split-before', [*prefix, *arms(left, [consume, LOAD_WAIT]), consume], 'VMovB32')
    pixel('split-later', [*prefix, *arms(left, [0x7E000280]), LOAD_WAIT, consume])
    pixel('split-clobber', [*prefix, *arms([LOAD_WAIT, mov(4, 128)], right), consume], 'SAndn2B64')
    pixel('split-nested', [*prefix, *arms(arms(left, right, 14), right), consume], 'SWaitcnt')
    initial = [*coords, *sample, varying]
    pixel('split-vm', [*initial, *arms([vm], [vm]), 0x7E000308])
    pixel('split-vm-one', [*initial, *arms([vm], [LOAD_WAIT]), 0x7E000308], 'VMovB32')
    pixel('split-vm-nested', [*initial, *arms(arms([vm], [vm], 14), [vm]), 0x7E000308])
    pixel('split-vm-nested-skip', [*initial, *arms(arms([vm], [LOAD_WAIT], 14), [vm]),
                                  0x7E000308], 'VMovB32')
    pixel('split-vm-partial', [*coords, *sample, *image, varying, *arms([vm | 1], [vm]),
                               0x7E000308, vm])
    pixel('split-vm-latest', [*coords, *sample, *image, varying, *arms([vm], [vm | 1]),
                              0x7E000309, vm], 'VMovB32')

    # A filtered final EXEC can feed a pure export, including the
    # original coverage save around WQM. Never export the disabled arm.
    disabled = [0xBEFE0480, 0xF8001C00, 0, 0xBF810000]
    zero = 0x7E000280
    def terminal(prelude, mask, live, tail=disabled, restore_word=None):
        word = restore(mask) if restore_word is None else restore_word
        return [*prelude, 0xBF840000 | (len(live)+1), word, *live, *tail]
    filtered = [varying, sop2(21, VCC, 126, VCC)]
    final = [zero, *END]
    check(probe, 'discard', terminal(filtered, VCC, final), contains=['discard_fragment();', '!(p0)'])
    saved = [0xBE98047E, varying, sop2(21, 24, 24, VCC)]
    check(probe, 'saved', terminal(saved, 24, final), contains=['discard_fragment();', '!(p4)'])
    quad = [0xBE98047E, 0xBEFE0A7E, varying, sop2(21, 24, 24, VCC)]
    check(probe, 'quad-filter', terminal(quad, 24, [zero, restore(24), *END],
          restore_word=0xBEFE0A18), contains=['discard_fragment();', '!(p8)'])

    def quad_twice(name, *args, between=(), after=(), first_delta=0, second_delta=0,
                   expand=0xBEFE0A18, final_pair=24, **kwargs):
        live = [*after, zero, restore(final_pair), *END]
        second = [varying, *between, saved[-1], 0xBF840000 | (len(live)+1+second_delta),
                  expand, *live]
        check(probe, name, [*quad, 0xBF840000 | (len(second)+1+first_delta),
                            0xBEFE0A18, *second, *disabled], *args, **kwargs)

    quad_twice('quad-repeat', contains=['bool p12 = !(p8);', 'bool p28 = p12 && !(p24);',
                                       'if (!p28) discard_fragment();'])
    quad_twice('quad-disjoint', between=(compare(0xC4, 128, 2),),
               contains=['bool p32 = p12 && !(p28);', 'if (!p32) discard_fragment();'])
    quad_twice('quad-third', 'SAndn2B64', after=(varying, saved[-1], 0xBF840006, 0xBEFE0A18))
    quad_twice('quad-first-exit', 'SAndn2B64', first_delta=1)
    quad_twice('quad-second-exit', 'SAndn2B64', second_delta=1)
    quad_twice('quad-expand-pair', 'SAndn2B64', expand=0xBEFE0A16)
    quad_twice('quad-restore-pair', 'SMovB64', final_pair=22)
    for half in (0, 1):
        quad_twice('quad-stale', 'SAndn2B64', between=(mov(VCC + half, 128),))
        quad_twice('quad-save', 'SMovB32', between=(mov(24 + half, 128),))
    quad_twice('quad-first-read', 'SLoadDwordx4', between=read)
    quad_twice('quad-second-read', 'SLoadDwordx4', after=read)
    quad_twice('quad-vcc-read', 'SBufferLoadDword', after=(0xF4201A8E, 0xFA000010, LOAD_WAIT))
    quad_twice('quad-incomplete', 'ImageLoad', after=image)
    quad_twice('quad-derivatives', 'ImageSample', after=(*coords, 0xF0800108, sample[1], vm))

    # WQM sets SCC on each live edge. Select either no rejections or
    # all of EXEC. A varying vote in either position is insufficient.
    none = sop2(11, VCC, 128, 126)
    all_lanes = sop2(11, VCC, 126, 128)
    def filtered_read(name, *args, first=none, second=none, before=(), wait=LOAD_WAIT,
                      load=0xF4201A80, guard=(), **kwargs):
        body = [*guard, load, 0xFA000000, wait, 0x7E00026A, restore(24), *END]
        suffix = [second, *before, saved[-1], 0xBF840000 | (len(body)+1), 0xBEFE0A18, *body]
        check(probe, name, [*quad[:2], zero, first, saved[-1], 0xBF840000 | (len(suffix)+1),
                            0xBEFE0A18, *suffix, *disabled], *args, **kwargs)

    filtered_read('both-live', contains=['b0[0]', 'discard_fragment();'])
    filtered_read('both-live-pending', 'VMovB32', wait=LOAD_WAIT | 0x100)
    filtered_read('conditional-read', 'SBufferLoadDword', guard=(0xBF068002, 0xBF840004))
    filtered_read('first-unknown', 'SBufferLoadDword', first=varying)
    filtered_read('second-unknown', 'SBufferLoadDword', second=varying)
    filtered_read('both-unknown', 'SBufferLoadDword', first=varying, second=varying)
    filtered_read('conditional-rejection', 'SAndn2B64', before=(0xBF068002, 0xBF840001, varying))
    filtered_read('symbolic-rejection', 'SBufferLoadDword', before=(0xBF068002, none))
    for half in (0, 1):
        filtered_read('stale-rejection', 'SAndn2B64', before=(mov(VCC + half, 128),))
    for first, second in ((all_lanes, none), (none, all_lanes), (varying, all_lanes)):
        filtered_read('empty-filter', first=first, second=second, load=0xF4201A94,
                      contains=['discard_fragment();'], absent=['[[buffer('])
    filtered_read('bad-live-descriptor', 'SBufferLoadDword', load=0xF4201A94)

    # Exhaust one quad, including helper-only rejections and either empty exit.
    for entry in range(16):
        for first in range(16):
            remaining = entry & ~first
            helpers = 15 if remaining else 0
            for second in range(16):
                restored = remaining & ~(second & helpers)
                kept = sum(bit for bit in (1, 2, 4, 8)
                           if entry & bit and not first & bit and not second & bit)
                assert restored == kept

    def after_restore(name, steps, *args, **kwargs):
        live = [zero, restore(24), *steps, *END]
        check(probe, name, terminal(quad, 24, live, restore_word=0xBEFE0A18), *args, **kwargs)

    after_restore('setup-value', [zero], contains=['discard_fragment();'])
    after_restore('setup-copy', [0x7E020300, 0x7E000301], contains=['discard_fragment();'])
    after_restore('setup-undefined', [0x7E00032F], 'VMovB32')
    after_restore('setup-permute', [0x7E0002FA, 0xFF00E400], 'VMovB32')
    after_restore('setup-control', [0xBF820000], 'SBranch')
    after_restore('setup-read', read, 'SLoadDwordx4')
    all_off = [0xBE8C047E, sop2(21, 12, 12, 12)]
    check(probe, 'discard-all', terminal(all_off, 12, final), contains=['!(true)'])
    all_on = [0xBE8C0480, sop2(21, VCC, 126, 12)]
    check(probe, 'keep-all', terminal(all_on, VCC, final), contains=['!(false)'])
    check(probe, 'no-mask', terminal(filtered[1:], VCC, final), 'SAndn2B64')
    check(probe, 'stale-mask', terminal([varying, mov(107, 128), filtered[1]], VCC, final), 'SAndn2B64')
    check(probe, 'clobbered', terminal([saved[0], mov(25, 128), *saved[1:]], 24, final), 'SMovB32')
    check(probe, 'wrong-restore', terminal(filtered, 12, final), 'SCbranchScc0')
    check(probe, 'real-export', terminal(filtered, VCC, final, [disabled[0], *END]), 'SCbranchScc0')
    check(probe, 'side-effect', terminal(filtered, VCC, final, [*read, *disabled]), 'SCbranchScc0')
    check(probe, 'load-after-filter', terminal(filtered, VCC, [*read, *final]), 'SLoadDwordx4')
    check(probe, 'typed-filter', terminal(filtered, VCC, [*coords, *typed, vm, *final]), 'TbufferLoadFormatX')
    check(probe, 'derivative', terminal(quad, 24, [*coords, 0xF0800108, sample[1], vm, zero,
          restore(24), *END], restore_word=0xBEFE0A18), 'ImageSample')
    check(probe, 'stale-quad', terminal([varying, *quad[:2], quad[3]], 24, final,
          restore_word=0xBEFE0A18), 'SAndn2B64')
    check(probe, 'filtered-save', terminal(quad, 24, [mov(25, 129), zero, restore(24), *END],
          restore_word=0xBEFE0A18), 'SMovB32')
    # EXECZ bypasses the kill when its arm is empty. SCC0 skips the
    # whole wave only when the updated original coverage is empty.
    def guarded_kill(name, *args, alternate=False, before=(), after=(), suffix=(),
                     mask=VCC, outer=24, tail=disabled, first=(zero,), common=(), helpers=(), **kwargs):
        kill = sop2(21, 24, 24, 126)
        branch = 0xBF840000 | (len(after) + len(common) + len(suffix) + 2 + len(END))
        body = [*before, kill, branch, *after]
        region = (arms(first, body) if alternate else
                  [save(12, mask), 0xBF880000 | len(body), *body, restore(12)])
        region[-1:-1] = common
        check(probe, name, [saved[0], *helpers, zero, varying, *region, *suffix, restore(outer), *END, *tail],
              *args, **kwargs)

    guarded_kill('kill-first', contains=['bool p20 = !(p8);', 'if (!p20) discard_fragment();'])
    guarded_kill('kill-complement', alternate=True,
                 contains=['bool p32 = !(!p8);', 'if (!p32) discard_fragment();'])
    guarded_kill('kill-live-source', alternate=True, first=[0x7E080281], suffix=[0x7E000304],
                 contains=['uint r44 = r20;'])
    guarded_kill('kill-dead-source', before=[0x7E080281], suffix=[0x7E000304], stop='VMovB32')
    guarded_kill('kill-wave', mask=24, contains=['!(true)', 'discard_fragment();'])
    guarded_kill('kill-before-high', 'SMovB32', before=[mov(25, 128)])
    guarded_kill('kill-after-low', 'SMovB32', suffix=[mov(24, 128)])
    guarded_kill('kill-early-restore', 'SMovB64', after=[restore(12)])
    guarded_kill('kill-wrong-outer', 'SMovB64', outer=12)
    guarded_kill('kill-invalid-tail', 'SAndn2B64', tail=[disabled[0], *END])
    guarded_kill('kill-image', 'ImageSample', after=sample)
    guarded_kill('kill-read', 'SLoadDwordx4', suffix=read)
    guarded_kill('kill-common-read', 'SLoadDwordx4', common=read)
    guarded_kill('kill-helpers', 'SAndn2B64', helpers=[0xBEFE0A7E])
    guarded_kill('kill-twice', 'SAndn2B64', suffix=[sop2(21, 24, 24, VCC), 0xBF840004])
    guarded_kill('kill-scc', 'SCbranchScc0', suffix=[0xBF840000])

    # The branch sees a uniform VCC, the update a different, varying VCC.
    def bypass_kill(name, *args, vote=test, body=(varying,), delta=0, exit_delta=0,
                    live=END, tail=disabled, **kwargs):
        branch = 0xBF860000 | (len(body) + 2 + delta)
        words = [zero, convert, vote, saved[0], branch, *body, saved[-1]]
        check(probe, name, [*words, 0xBF840004 + exit_delta, restore(24), *live, *tail],
              *args, **kwargs)

    bypass_kill('vote-kill', contains=['bool p24 = !(p8 && p20);', 'if (!p24) discard_fragment();'])
    bypass_kill('vote-alias', body=(), contains=['bool p20 = !(p8 && p8);'])
    null = [0xF8001890, 0, 0xBF810000]
    bypass_kill('vote-null', 'Exp', live=null, tail=[disabled[0], *null])
    bypass_kill('vote-null-mismatch', 'SAndn2B64', tail=[disabled[0], *null])
    bypass_kill('vote-lane', 'SCbranchVccz', vote=varying)
    bypass_kill('vote-target', 'SAndn2B64', delta=1)
    bypass_kill('vote-exit', 'SAndn2B64', exit_delta=1)
    bypass_kill('vote-read', 'SLoadDwordx4', body=(*read, varying))
    for half in (0, 1):
        bypass_kill('vote-stale', 'SAndn2B64', body=(varying, mov(VCC + half, 128)))
        bypass_kill('vote-save', 'SMovB32', body=(mov(24 + half, 128), varying))
    for entry in range(16):
        for vote_taken in (False, True):
            for rejected in range(16):
                expected = entry if not vote_taken else entry & ~rejected
                kept = sum(bit for bit in (1, 2, 4, 8)
                           if entry & bit and not (vote_taken and rejected & bit))
                assert kept == expected

    # A shared target must restore the enclosing pair exactly. A bypassed
    # inner save can be overwritten, but the live outer save is protected.
    nested = [*arm, 0xBF880004, save(14, VCC), 0xBF880002, 0x7E000281]
    pixel('same-restore', [*nested, mov(14, 129), restore(12)], contains=['join32_0_16', 'join32_0 ='])
    pixel('live-pair', [*nested, mov(13, 129), restore(12)], 'SMovB32')
    pixel('wrong-outer', [*nested, mov(14, 129), restore(18)], 'SCbranchExecz')
    pixel('shared-alt', [*arm, 0xBF880005, save(14, VCC), 0xBF880001, 0x7E000281,
                         sop2(21, 126, 14, 126), 0xBF880000, restore(12)])
    pixel('guarded-scalar', [*arm, 0xBF880004, save(14, VCC), 0xBF880002, *read,
                             restore(12)], 'SLoadDwordx4')

    # Shared image binding with three coordinates, including NSA padding.
    xyz_regs = [0x7E080280, 0x7E0A0281, 0x7E0C0281]
    check(probe, 'volume', [*xyz_regs, 0xF0000510, 4, vm, 0xF800180F, 0x01000100, 0xBF810000],
          contains=['uint3(r0, r4, r8)', 'get_depth()', 'texel12.x', 'texel12.z'],
          absent=['texel12.y', 'sampler state'])
    vertex('volume', [*xyz_regs, 0xF0000F10, 0x00020504, vm],
           contains=['texture3d<float>', 'uint3(', '.get_depth()', '.read('])
    vertex('volume-early', [*xyz_regs, 0xF0000F10, 0x00020504], 'Exp')
    vertex('missing-z', [*xyz_regs[:2], 0xF0000F10, 0x00020504, vm], 'ImageLoad')
    wqm = [0xBE98047E, 0xBEFE0A7E]
    nsa = [0xF0800F12, 0x00400004, 0x0605]
    pixel('nsa', [*xyz_regs, *wqm, *nsa, vm, restore(24)],
          contains=['image0.sample(state0, float3(', 'as_type<float>(r8)'])
    pixel('nsa-reserved', [*xyz_regs, *wqm, *nsa[:2], 0x01000605], 'ImageSample')
    pixel('nsa-missing', [*xyz_regs[:2], *wqm, *nsa], 'ImageSample')
    pixel('nsa-overlap', [*xyz_regs, *wqm, nsa[0], 4, nsa[2]], 'ImageSample')
    pixel('nsa-width', [*xyz_regs, *wqm, nsa[0], nsa[1] | 255 << 8, nsa[2]], decode_error='data register range overflow')
    pixel('nsa-no-wqm', [*xyz_regs, *nsa], 'ImageSample')
    pixel('nsa-pending', [*xyz_regs, *wqm, *nsa, 0x7E0A0300], 'VMovB32')
    vs_sample = 0x00A20504
    vertex('vertex-lz', [*xyz_regs, 0xF09C0F08, vs_sample, vm], contains=['level(0.0f)'])
    vertex('vertex-lod', [*xyz_regs, 0xF0900F08, vs_sample, vm], contains=['level(as_type<float>(r2))'])
    vertex('vertex-implicit', [*xyz_regs, 0xF0800F08, vs_sample, vm], 'ImageSample')
    vertex('vertex-no-level', [*xyz_regs[:2], 0xF0900F08, vs_sample, vm], 'ImageSample')
    vertex('vertex-overlap', [*xyz_regs, 0xF09C0F08, 0x00420504, vm], 'ImageSample')
    vertex('vertex-early', [*xyz_regs, 0xF09C0F08, vs_sample], 'Exp')
    vertex('vertex-stale-image', [*xyz_regs, mov(8, 128), 0xF09C0F08, vs_sample, vm], 'ImageSample')
    vertex('vertex-stale-sampler', [*xyz_regs, mov(20, 128), 0xF09C0F08, vs_sample, vm], 'ImageSample')

    def vop3(op, x=261, y=264, z=261):
        return [op, x | y << 9 | z << 18]

    vertex('log', [0x7E0A4EF9, 0x00260605], contains=['log2(abs(as_type<float>(id)))'])
    vertex('log-partial', [0x7E0A4EF9, 0x00260505], 'VLogF32')
    vertex('sub-sat', [0x080A10F9, 0x0606A605],
           contains=['saturate((as_type<float>(id) - as_type<float>(inst)) * 4.0f)'])
    vertex('sub-neg-zero', [0x7E0A02FF, 0x80000000, 0x080A10F9, 0x06160605],
           contains=['2147483648u', '-as_type<float>(r0) - as_type<float>(inst)'])
    vertex('mad-sat', vop3(0xD5418005), contains=['float p0 =', 'saturate(p0 + as_type<float>(id))'])
    vertex('fma-sat', vop3(0xD54B8005), contains=['saturate(fma('], absent=['float p0 ='])
    vertex('mad-pending', xy + vop3(0xD5418005), 'VMadF32')
    vertex('mad-invalid', vop3(0xD5410805), decode_error='VOP3 source modifiers')
    vertex('mul24-alias', [0x160A1105], contains=['(id & 0xffffffu) * (inst & 0xffffffu)'])
    vertex('mad24', vop3(0xD5430005), contains=['(id & 0xffffffu) * (inst & 0xffffffu) + id'])
    vertex('mad24-pending', xy + vop3(0xD5430005), 'VMadU32U24')
    vertex('mad24-invalid', vop3(0xD5430805), decode_error='VOP3 source modifiers')
    for factor, addend in ((0, 0), (0xFFFFFFFF, 0xFE000000), (0xFFFFFF, 0xFFFFFFFE)):
        vertex('mad24-high', [0x7E0A02FF, factor, 0x7E1002FF, addend, *vop3(0xD5430005, 261, 261, 264)],
               contains=[f'{factor}u', f'{addend}u', '(r0 & 0xffffffu) * (r0 & 0xffffffu) + r1'])

    vertex('exp2', [0x7E0A4B05], contains=['exp2(as_type<float>(id))'])
    vertex('fract', [0x7E0A02FF, 0xBF000000, 0x7E0A4105],
           contains=['!isfinite(', 'floor(', '0x3f7fffffu'])
    vertex('fract-neg-zero', [0x7E0A02FF, 0x80000000, 0x7E0A4105], contains=['2147483648u', 'fmin('])
    vertex('exp2-positive', [0x7E0A4AF2], contains=['exp2('])
    vertex('exp2-pending', xy + [0x7E0A4B05], 'VExpF32')
    vertex('exp2-undefined', [0x7E0A4B09], 'VExpF32')
    vertex('fract-sdwa', [0x7E0A40F9, 0x00260605], 'VFractF32')
    for op in (0xE0042000, 0xE0082000):
        words = [op, 0x80030505]
        start = [*primitive_arm[:2], 0xBF880003]
        vertex('aliased-guard', start + words + [vm, restore(24)], contains=['&& id <', '? word', ': id'])
        vertex('local-register', start + words + [vm, restore(24), 0x7E0A0306], 'VMovB32')
        vertex('partial-wait', start + words + [vm | 1, restore(24)], 'Exp')
        vertex('masked-early', start + words + [0x7E0A0306, restore(24)], 'VMovB32')
    pixel('max-pending', [*coords, *sample, 0x28001108], 'VMaxU32')
    pixel('max-sdwa', [0x7E000280, 0x280000F9, 0x06060500], 'VMaxU32')
    pixel('scc-or', [0xBF068081, sop2(16, 8, 129, 253), 0x7E000208], contains=['1u | ('])
    pixel('scc-undefined', [sop2(16, 8, 129, 253), 0x7E000208], 'SOrB32')
    pixel('save-complement', [0x7E000280, varying, 0xBE8C376A, 0x7E000281, restore(12)],
          contains=['!p4 ? '])
    pixel('save-undefined', [0xBE8C376A, 0x7E000281, restore(12)], 'SAndn1SaveexecB64')

    pixel('broadcast', [0x7E0C0281, 0x7E120506, 0x7E000209], contains=['uint r8 = r0;'])
    pixel('broadcast-scalar', [0x7E0C0201, 0x7E120506, 0x7E000209], contains=['user_data[1]'])
    first = [0x7E120504, 0x7E000209]
    shifted = vop3(0xD7460004, 260, 129, 260)
    pixel('converted-first', [convert, *first], contains=['uint r8 = r0;'])
    pixel('shift-first', [init, convert, *shifted, cmp, 0xBF840002, *first],
          contains=['uint r8 = (r4 << (1u & 31u)) + r4;', 'uint r28 = r8;', 'join'])
    pixel('first-vcc-high', [0xF4241A86, 0xFA000000, LOAD_WAIT, 0x7E08106B, *shifted, *first],
          contains=['uint r28 = r16;'])
    pixel('early-vcc-high', [0xF4241A86, 0xFA000000, 0x7E08106B, *shifted, *first], 'VCvtI32F32')
    pixel('first-after-skip', [convert, cmp, 0xBF840001, first[0], first[1]], 'VMovB32')
    pixel('changed-lanes', [convert, 0xBE98047E, 0xBEFE0A7E, *first, restore(24)], 'VReadfirstlaneB32')
    for operands in ((258, 129, 260), (260, 258, 260), (260, 129, 258)):
        pixel('variable-shift', [convert, *vop3(0xD7460004, *operands), *first], 'VReadfirstlaneB32')
    pixel('varying', [0x7E120502], 'VReadfirstlaneB32')
    pixel('empty', [0x7E0C0281, save(12, 128), 0x7E120506], 'VReadfirstlaneB32')
    pixel('stale-broadcast', [0x7E0C0281, 0x7E0C0302, 0x7E120506], 'VReadfirstlaneB32')
    pixel('pending-lane', [*coords, *sample, 0x7E120508], 'VReadfirstlaneB32')
    pixel('half-undefined', [0x7E001729], 'VCvtF32F16')
    pixel('half-sdwa', [0x7E0016F9, 0x00060602], 'VCvtF32F16')
    pixel('cube-undefined', vop3(0xD5470000), 'VCubemaF32')
    pixel('nor-undefined', [sop2(27, 24, VCC, 128)], 'SNorB64')
    pixel('min-undefined', [0x26000880], 'VMinU32')
    pixel('max-undefined', [0x24000880], 'VMaxI32')
    pixel('and-or-pending', [*coords, *sample, *vop3(0xD7710000, 264, 128, 128)], 'VAndOrB32')
    pixel('shift-or-undefined', vop3(0xD76F0000), 'VLshlOrB32')
    choose_bits = [0x7E0A02FF, 0x80000000, 0x7E1002FF, 0x7FC00001, compare(0xC2, 261, 8)]
    for mods in (1, 2, 3):
        words = vop3(0xD5010005, 261, 264, 106)
        words[1] |= mods << 29
        vertex('condition-neg', [*choose_bits, *words], contains=[
               '(r0 ^ 0x80000000u)' if mods & 1 else ': r0;',
               '(r1 ^ 0x80000000u)' if mods & 2 else '? r1 :'])
    vertex('condition-abs', [*choose_bits, *vop3(0xD5010305, 261, 264, 106)],
           contains=['r0 & 0x7fffffffu', 'r1 & 0x7fffffffu'])
    vertex('condition-stale', [*choose_bits, mov(107,128), *vop3(0xD5010005, 261, 264, 106)], 'VCndmaskB32')
    vertex('condition-pending', [*choose_bits, *xy, *vop3(0xD5010005, 261, 264, 106)], 'VCndmaskB32')
    vertex('condition-reserved', vop3(0xD5010805, 261, 264, 106), decode_error='VOP3')
    for bits in (0x80000000, 0x3F000000, 0x3FC00000, 0x40200000, 0xBFC00000):
        vertex('nearest-even', [0x7E0A02FF, bits, 0x7E0A4705],
               contains=[f'{bits}u', 'rint(as_type<float>(r0))'])
    for opcode, fn in [(0xD5510005, 'fmin'), (0xD5540005, 'fmax')]:
        for mask in (0, 1, 2, 4, 7):
            args = [f'as_type<float>({v})' for v in ('id', 'inst', 'id')]
            x, y, z = [f'abs({v})' if mask & (1 << k) else v for k, v in enumerate(args)]
            vertex(f'{fn}-three-{mask}', vop3(opcode | mask << 8),
                   contains=[f'{fn}({fn}({x}, {y}), {z})'])
    vertex('max3-early', xy + vop3(0xD5540008), 'VMax3F32')
    vertex('min3-dst', xy + vop3(0xD5510005, 264, 264, 264), 'VMin3F32')
    vertex('max3-missing', vop3(0xD5540005, z=273), 'VMax3F32')
    vertex('max3-selection', vop3(0xD5540805), decode_error='VOP3')
    scaled = vop3(0xD5540005)
    scaled[1] |= 1 << 27
    vertex('max3-scale', scaled, 'VMax3F32')
    vertex('nearest-early', xy + [0x7E0A4705], 'VRndneF32')
    vertex('nearest-dst', xy + [0x7E0A4708], 'VRndneF32')
    vertex('nearest-unknown', [0x7E0A4709], 'VRndneF32')
    vertex('nearest-sdwa', [0x7E0A46F9, 0x00260605], 'VRndneF32')
    vertex('reverse', [0x0A0A1105], contains=['as_type<float>(inst) - as_type<float>(id)'])
    vertex('madak', [0x420A1105, 0x3F800000], contains=['float p0 =', 'p0 + as_type<float>(1065353216u)'])
    vertex('fmaak', [0x5A0A1105, 0x3F800000], contains=['fma('])
    vertex('lt', [*sdwa(1, 5, 8, 0x06060000, 24), *select(24)], contains=['rdna_compare(id, inst, 1u)'])
    vertex('gt', [compare(4, 261, 8), *select(VCC)], contains=['rdna_compare(id, inst, 4u)'])
    vertex('lt-mod', sdwa(1, 5, 8, 0x06260000, 24), 'VCmpLtF32')
    sub = sop(0x81800000, 106, 128, 255)
    for bits in (0, 7, 0xFFFFFFFF, 0x80000000):
        vertex('subtract', [sub, bits, sop(0x85000000, 22, 129, 128), 0x7E0A0216],
               contains=[f'0u - {bits}u', '0x80000000u) != 0u'])
    vertex('sub-undefined', [sop(0x81800000, 106, 128, 80)], 'SSubI32')
    vertex('bit-mask', [0x926A8090, 0x7E0A026A], contains=['65535u'])
    vertex('scc-preserved', load + offset + [choose[0], 0x7E0E0D05, *choose[1:], 0xE0042000, 0x14030505, vm])
    vertex('scc-clobber', load + offset + [choose[0], sop(0x87000000, 21, 12, 129),
           *choose[1:], 0xE0042000, 0x14030505, vm], 'BufferLoadFormatXy')
    vertex('broadcast', [0x7E0C0281, 0x7E120506, 0x7E0A0209], contains=['uint r1 = r0;'])
    vertex('varying-first-lane', [0x7E120505], 'VReadfirstlaneB32')
    vertex('stale-broadcast', [0x7E0C0281, 0x7E0C0305, 0x7E120506], 'VReadfirstlaneB32')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--probe', required=True)
    run(parser.parse_args().probe)
