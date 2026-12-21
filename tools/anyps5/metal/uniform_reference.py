"""Single-lane gfx1010 reference for generated spatially constant resource probes.

Input is LLVM MC disassembly, independent of the AnyPS5 IR and MSL. All
attributes have the same constant value. Every bound texture has the same
constant RGBA texels at every slice and buffers use the same input layout.
Descriptor-only loads remain opaque. Reject arithmetic on unknown inputs.
"""
import math
import re
import struct


def f32(x):
    return struct.unpack('<f', struct.pack('<f', x))[0]


def bits(x):
    return struct.unpack('<I', struct.pack('<f', x))[0]


def fp(u):
    return struct.unpack('<f', struct.pack('<I', u & 0xffffffff))[0]


def half(x):
    if not math.isfinite(x):
        raise ValueError('nonfinite half')
    if abs(x) >= 65504:
        return 0xfbff if x < 0 else 0x7bff
    raw = struct.pack('<e', x)
    return int.from_bytes(raw, 'little') - int(abs(struct.unpack('<e', raw)[0]) > abs(x))


def registers(dst):
    if dst == 'vcc':
        return ['vcc_lo', 'vcc_hi']
    if '[' not in dst:
        return [dst]
    start, end = map(int, dst[2:-1].split(':'))
    return [dst[0]+str(i) for i in range(start, end+1)]


def signed(v):
    n = bits(v)
    return n if n < 2**31 else n-2**32


def evaluate(lines, buffer, texture, attr=0.5, xy=None, trace=None, typed_f32=None, image_size=(8,8)):
    r = {f'v{i+2}':v for i,v in enumerate(xy or ())}
    r['exec'] = True
    result = {}
    lanes = {}

    def value(k):
        if k == 'src_scc' and scc is not None:
            return fp(int(scc))
        if k in r:
            return r[k]
        if k.startswith('lit('):
            return value(k[4:-1])
        if k.startswith('-') and k[1:].isdigit():
            return fp(int(k))
        if k.startswith('-'):
            return -value(k[1:])
        if k.startswith('|'):
            return abs(value(k[1:-1]))
        if k.startswith('0x'):
            return fp(int(k, 16))
        if k.isdigit():
            return fp(int(k))
        return float(k)

    pc = 0
    code = {}
    for entry in lines:
        line, _, raw = entry.partition('; encoding:')
        n = raw.count('0x') // 4
        if n < 1 or raw.count('0x') % 4:
            raise ValueError('expected llvm-mc --show-encoding')
        code[pc] = (line,n)
        pc += n
    end, pc, scc, steps = pc, 0, None, 0
    while pc != end:
        steps += 1
        if steps>300000:  # Two nested or sequential bounded integration loops
            raise ValueError('loop bound')
        line,n = code[pc]
        pc += n
        name, args = line.strip().split(None, 1)
        op = re.sub('_(sdwa|e32|e64)$', '', name)
        if op.endswith('_dpp'):
            # With no position inputs, all lanes have identical attributes
            # and sample results. A full quad permutation preserves values.
            if (xy and trace is None) or not re.search(r'quad_perm:\[[0-3],[0-3],[0-3],[0-3]\] row_mask:0xf bank_mask:0xf',args):
                raise ValueError('nonuniform quad')
            args = args.split(' quad_perm:')[0]
            op = op[:-4]
            if trace is not None:
                trace.append((pc,bits(value(args.split(', ')[1]))))
        dst, *src = args.split(', ')
        src[-1:] = [s.split()[0] for s in src[-1:]]
        if op in ('s_cbranch_execz','s_cbranch_vccz','s_cbranch_vccnz','s_cbranch_execnz'):
            mask = r['exec' if 'exec' in op else 'vcc']
            if bool(mask)==op.endswith('nz'):
                pc += ((int(args)+32768)%65536)-32768
            continue
        if not r['exec'] and not op.startswith('s_'):
            continue
        if op in ('s_branch','s_cbranch_scc1','s_cbranch_scc0'):
            if op != 's_branch' and scc is None:
                raise ValueError('unknown predicate')
            if op == 's_branch' or int(op[-1])==scc:
                pc += ((int(args)+32768)%65536)-32768
            continue
        if op == 's_cmpk_le_i32':
            immediate = int(src[0], 0) & 65535
            scc = signed(value(dst)) <= (immediate ^ 32768) - 32768
            continue
        if op.startswith('s_cmp_'):
            convert = signed if op.endswith('_i32') else bits
            a, b = convert(value(dst)), convert(value(src[0]))
            scc = {'lg':a!=b,'lt':a<b,'le':a<=b,'eq':a==b,'ge':a>=b,'gt':a>b}[op.split('_')[2]]
            continue
        if op in ('s_inst_prefetch','s_waitcnt','s_nop','s_wqm_b64'):
            continue
        if op in ('s_mov_b64','s_and_saveexec_b64','s_or_b64','s_and_b64','s_andn2_b64','s_nor_b64','s_nand_b64','s_andn1_saveexec_b64'):
            a = value(src[0])
            if op == 's_mov_b64':
                r[dst] = a
                if src[0] == 'exec' and dst.startswith('s['):
                    # Preserve the identity and ordering of both halves.
                    # Never synthesize numeric bits for another lane.
                    token = object()
                    for index, key in enumerate(registers(dst)):
                        r[key] = ('exec', index, token, a)
            elif op == 's_andn1_saveexec_b64':
                scc = r['exec'] and not a
                r[dst], r['exec'] = r['exec'], scc
            elif op == 's_and_saveexec_b64':
                scc = r['exec'] and a
                r[dst], r['exec'] = r['exec'], scc
            else:
                b = value(src[1])
                scc = {'s_nor_b64':not(a or b),'s_nand_b64':not(a and b),'s_or_b64':a or b,'s_and_b64':a and b,'s_andn2_b64':a and not b}[op]
                r[dst] = scc
            continue
        if op in ('s_movk_i32','s_addk_i32'):
            r[dst] = fp(int(src[0],0) + (bits(r[dst]) if op=='s_addk_i32' else 0))
            continue
        if op in ('s_cselect_b32','s_cselect_b64'):
            r[dst] = value(src[0 if scc else 1])
            continue
        if op.startswith('s_load_dword'):
            for key in registers(dst):
                r.pop(key, None)
            continue
        if op.startswith('tbuffer_load'):
            # Full-range 16 KiB descriptor, stride equal to the record size.
            if typed_f32 not in (1,4):
                raise ValueError('typed descriptor required')
            fmt = 'BUF_FMT_' + '32_' * typed_f32 + 'FLOAT'
            if (op != 'tbuffer_load_format_'+'xyzw'[:typed_f32] or len(registers(dst)) != typed_f32
                    or len(src) != 3 or not re.fullmatch(r'v[0-9]+', src[0])
                    or not re.fullmatch(r's\[[0-9]+:[0-9]+\]', src[1])
                    or len(registers(src[1])) != 4 or not args.endswith(', 0 format:['+fmt+'] idxen')):
                raise ValueError('unsupported typed load')
            index = bits(value(src[0]))
            for j, key in enumerate(registers(dst)):
                if index >= 4096 // typed_f32:
                    r[key] = 0.
                else:
                    offset = (index * typed_f32 + j) * 4
                    r[key] = buffer(offset) if callable(buffer) else buffer
            continue
        if op.startswith('s_buffer_load_dword'):
            offset = 0 if src[-1] == 'null' else bits(value(src[-1]))
            if offset + len(registers(dst))*4 > 16384:
                raise ValueError('short buffer')
            for j,key in enumerate(registers(dst)):
                r[key] = buffer(offset+4*j) if callable(buffer) else buffer
            continue
        if op.startswith('v_interp_'):
            r[dst] = attr
            continue
        if op == 'image_load':
            if 'dim:SQ_RSRC_IMG_2D ' not in args+' ':
                raise ValueError('unsupported image load')
            coords = [bits(value(reg)) for reg in registers(src[0])]
            if (len(coords) != 2 or len(image_size) != 2 or
                    any(coord >= size or size > 4096 for coord, size in zip(coords,image_size))):
                raise ValueError('out-of-range load')
        if op == 'image_load' or op.startswith('image_sample') or op.startswith('image_gather4'):
            mask = int(re.search(r'dmask:(0x\w+)', args)[1], 16)
            channels = [c for j,c in enumerate(texture) if mask & (1<<j)]
            if op.startswith('image_gather4'):
                channels *= 4
            if len(registers(dst)) != len(channels):
                raise ValueError('texture channels')
            r.update(zip(registers(dst), channels))
            continue
        if op == 'exp':
            index = int(dst.removeprefix('mrt'))
            data = [(1. if i == 3 else 0.) if s == 'off' else value(s) for i,s in enumerate(src)]
            if 'compr' in args:
                data = list(struct.unpack('<4e', struct.pack('<2f', *data[::2])))
                if src[2]=='off':
                    data[2:]=[0.,1.]
            result[index] = tuple(data)
            continue
        if op == 'v_cmpx_nlt_f32':
            r['exec'] = not value(dst) < value(src[0])
            continue
        if op in ('v_cmpx_ne_u32','v_cmpx_lt_u32'):
            a,b = bits(value(dst)),bits(value(src[0]))
            r['exec'] = a!=b if op=='v_cmpx_ne_u32' else a<b
            continue
        if op in ('v_cmpx_lt_f32','v_cmpx_ge_u32'):
            a,b = value(dst),value(src[0])
            r['exec'] = a<b if op=='v_cmpx_lt_f32' else bits(a)>=bits(b)
            continue
        if op == 's_mov_b32' and dst == 'm0':
            continue
        if op == 'v_readfirstlane_b32' and (not xy or trace is not None):
            if trace is not None:
                trace.append((pc,bits(value(src[0]))))
            r[dst] = value(src[0])
            continue
        if op == 'v_mad_u64_u32' and src[-1] == '0':
            product = bits(value(src[1]))*bits(value(src[2]))
            lo, hi = registers(dst)
            r[lo],r[hi],r[src[0]] = fp(product),fp(product>>32),False
            continue
        if op == 'v_add_co_ci_u32':
            total = bits(value(src[1]))+bits(value(src[2]))+int(bool(value(src[3])))
            r[dst],r[src[0]] = fp(total), total>=2**32
            continue
        if op == 'v_writelane_b32':
            lanes[dst,src[1]] = value(src[0])
            continue
        if op == 'v_readlane_b32':
            saved = lanes[tuple(src)]
            r[dst] = saved
            if isinstance(saved, tuple) and saved[0] == 'exec':
                _, index, token, active = saved
                start = int(dst[1:]) - index
                if start < 0 or start % 2:
                    raise ValueError('misaligned EXEC restoration')
                pair = f's[{start}:{start+1}]'
                r.pop(pair, None)
                if all(r.get(f's{start+i}') == ('exec', i, token, active)
                       for i in (0,1)):
                    r[pair] = active
            continue
        if re.search(r'dst_sel:(?!DWORD)',args):
            raise ValueError('subword destination')
        x = [value(s) for s in src]
        for slot,kind,index in re.findall(r'src([01])_sel:(WORD|BYTE)_([0-3])',args):
            width = 8 if kind=='BYTE' else 16
            x[int(slot)] = fp((bits(x[int(slot)])>>(width*int(index)))&((1<<width)-1))
        a,b,c = (x+[None]*3)[:3]
        if op in ('s_mov_b32','v_mov_b32'): z = a
        elif op == 's_bfm_b32': z = fp(((1<<(bits(a)&31))-1)<<(bits(b)&31))
        elif op == 'v_bfi_b32': z = fp((bits(a)&bits(b))|(~bits(a)&bits(c)))
        elif op == 's_brev_b32': z = fp(int(f'{bits(a):032b}'[::-1],2))
        elif op in ('v_add_nc_u32','s_add_i32'):
            if op=='s_add_i32':
                scc = not -(1<<31)<=signed(a)+signed(b)<(1<<31)
            z = fp(bits(a)+bits(b))
        elif op == 'v_sub_nc_u32': z = fp(bits(a)-bits(b))
        elif op == 'v_max_i32': z = fp(max(signed(a),signed(b)))
        elif op == 'v_ashrrev_i32': z = fp(signed(b)>>(bits(a)&31))
        elif op == 'v_cvt_off_f32_i4': z = (((bits(a)+8)&15)-8)/16
        elif op.startswith('v_cvt_f32_ubyte'): z = (bits(a)>>(8*int(op[-1])))&255
        elif op == 'v_max_u32': z = fp(max(bits(a),bits(b)))
        elif op == 'v_cmp_class_f32':
            if not math.isfinite(a):
                raise ValueError('nonfinite class')
            negative = bool(bits(a)>>31)
            if not a:
                category = 5 if negative else 6
            elif abs(a)<2**-126:
                category = 4 if negative else 7
            else:
                category = 3 if negative else 8
            z = bool(bits(b)&(1<<category))
        elif op == 's_sub_i32':
            diff = signed(a)-signed(b)
            scc = not -(1<<31)<=diff<(1<<31)
            z = fp(diff)
        elif op == 'v_and_or_b32': z = fp((bits(a)&bits(b))|bits(c))
        elif op == 'v_bfrev_b32': z = fp(int(f'{bits(a):032b}'[::-1],2))
        elif op == 'v_cmp_gt_i32': z = signed(a)>signed(b)
        elif op == 'v_cmp_ne_i32': z = bits(a)!=bits(b)
        elif op == 's_or_b32':
            z = fp(bits(a)|bits(b))
            scc = bool(bits(z))
        elif op == 'v_or_b32': z = fp(bits(a)|bits(b))
        elif op.startswith('v_cube'):
            if not all(map(math.isfinite,x)):
                raise ValueError('invalid cube direction')
            axis = max(range(3),key=lambda i:(abs(x[i]),i))
            face = axis*2 + int(x[axis]<0)
            z = {'v_cubeid_f32':face, 'v_cubema_f32':2*x[axis],
                 'v_cubesc_f32':(-c,c,a,a,a,-a)[face],
                 'v_cubetc_f32':(-b,-b,c,-c,-b,-b)[face]}[op]
        elif op == 'v_cvt_f32_i32': z = signed(a)
        elif op == 'v_cvt_f32_u32': z = bits(a)
        elif op == 'v_cvt_i32_f32': z = fp(int(a))
        elif op == 'v_cvt_u32_f32': z = fp(min(0xffffffff,max(0,int(a))))
        elif op == 'v_lshl_add_u32': z = fp((bits(a) << (bits(b)&31))+bits(c))
        elif op == 'v_add3_u32': z = fp(bits(a)+bits(b)+bits(c))
        elif op == 'v_lshrrev_b32': z = fp(bits(b)>>(bits(a)&31))
        elif op == 'v_bfe_u32': z = fp((bits(a)>>(bits(b)&31))&((1<<(bits(c)&31))-1))
        elif op == 's_mul_i32': z = fp(bits(a)*bits(b))
        elif op == 's_ashr_i32': z = fp(signed(a)>>(bits(b)&31))
        elif op == 's_and_b32': z = fp(bits(a)&bits(b))
        elif op == 'v_and_b32': z = fp(bits(a)&bits(b))
        elif op == 'v_cmp_le_f32': z = a<=b
        elif op == 'v_mul_f32': z = a*b
        elif op == 'v_add_f32': z = a+b
        elif op == 'v_sub_f32': z = a-b
        elif op == 'v_subrev_f32': z = b-a
        elif op == 'v_mac_f32': z = f32(a*b)+r[dst]
        elif op in ('v_mad_f32','v_madmk_f32','v_madak_f32'): z = f32(a*b)+c
        elif op == 'v_fma_f32': z = a*b+c
        elif op == 'v_min_f32' or op == 'v_min3_f32': z = min(x)
        elif op == 'v_max_f32' or op == 'v_max3_f32': z = max(x)
        elif op == 'v_med3_f32': z = sorted(x)[1]
        elif op == 'v_fract_f32': z = a-math.floor(a)
        elif op == 'v_ceil_f32': z = math.ceil(a)
        elif op == 'v_cvt_f32_f16': z = struct.unpack('<e', struct.pack('<H',bits(a)&65535))[0]
        elif op == 'v_lshl_or_b32': z = fp((bits(a)<<(bits(b)&31))|bits(c))
        elif op == 'v_max3_u32': z = fp(max(map(bits,x)))
        elif op == 'v_cmp_nle_f32': z = not a<=b
        elif op == 's_lshl1_add_u32':
            total = ((bits(a)<<1) & 0xffffffff) + bits(b)
            scc = total > 0xffffffff
            z = fp(total)
        elif op == 's_lshr_b32':
            z = fp(bits(a)>>(bits(b)&31))
            scc = bool(bits(z))
        elif op == 'v_mul_lo_u32': z = fp(bits(a)*bits(b))
        elif op == 'v_mul_hi_u32': z = fp((bits(a)*bits(b))>>32)
        elif op == 'v_cmp_gt_u32': z = bits(a)>bits(b)
        elif op == 'v_cmp_ngt_f32': z = not a>b
        elif op == 'v_cmp_le_u32': z = bits(a)<=bits(b)
        elif op == 'v_floor_f32': z = math.floor(a)
        elif op == 'v_trunc_f32': z = math.trunc(a)
        elif op == 'v_rndne_f32': z = round(a)
        elif op == 'v_sin_f32': z = math.sin(math.tau*a)
        elif op == 'v_cos_f32': z = math.cos(math.tau*a)
        elif op == 'v_rcp_iflag_f32' and a>0: z = 1/a
        elif op == 'v_rcp_f32': z = 1/a if a else math.copysign(math.inf,a)
        elif op == 'v_exp_f32': z = 2**a
        elif op == 'v_log_f32': z = math.log2(a) if a else -math.inf
        elif op == 'v_sqrt_f32': z = math.sqrt(a)
        elif op == 'v_rsq_f32': z = 1/math.sqrt(a) if a else math.copysign(math.inf,a)
        elif op in ('s_lshl_b32','v_lshlrev_b32'): z = fp(bits(a)<<(bits(b)&31)) if op[0]=='s' else fp(bits(b)<<(bits(a)&31))
        elif op == 'v_cmp_neq_f32': z = a!=b
        elif op == 'v_cmp_nlt_f32': z = not a<b
        elif op == 'v_cmp_ne_u32': z = bits(a)!=bits(b)
        elif op == 'v_cmp_lt_u32': z = bits(a)<bits(b)
        elif op == 'v_cmp_ge_u32': z = bits(a)>=bits(b)
        elif op == 'v_cmp_ge_f32': z = a>=b
        elif op == 'v_cmp_le_i32': z = signed(a)<=signed(b)
        elif op == 'v_cvt_pk_u16_u32': z = fp(min(65535,bits(a))|(min(65535,bits(b))<<16))
        elif op == 'v_cmp_lt_f32': z = a<b
        elif op == 'v_cmp_gt_f32': z = a>b
        elif op in ('v_cmp_eq_i32','v_cmp_eq_u32'): z = bits(a)==bits(b)
        elif op == 'v_cmp_eq_f32': z = a==b
        elif op == 'v_cndmask_b32': z = b if c else a
        elif op == 'v_cvt_pkrtz_f16_f32': z = fp(half(a)|(half(b)<<16))
        else: raise ValueError(op)
        if 'mul:2' in args: z *= 2
        if 'mul:4' in args: z *= 4
        if 'div:2' in args: z *= .5
        if 'clamp' in args: z = min(1.,max(0.,z))
        r[dst] = f32(z)
    if not result:
        raise ValueError('no export')
    return [result[i] for i in range(len(result))]


def verify(lines, data, rgba, word, position=0, count_offset=None, sentinel=False, attr=0.5, typed_f32=None, full_coverage=False, image_size=(8,8)):
    """Require an exact, finite, nonclear result over all 8x8 MRT planes."""
    def buffer(offset):
        if offset == count_offset:
            return fp(3)
        return word(offset) if callable(word) else word

    if position not in (0, 2, 3) or len(rgba) != 4:
        raise ValueError('invalid input profile')
    texture = tuple(f32(channel) for channel in rgba) if all(isinstance(x,float) for x in rgba) else tuple(f32(channel / 255) for channel in rgba)
    if not data or len(data) % 1024:
        raise ValueError('invalid readback size')
    clear = struct.pack('<4f',.25,.5,.75,1.) if sentinel else bytes(16)
    expected = bytearray(clear*(len(data)//16))
    # A one-lane reference can model a cross-lane transfer only when
    # its source and execution sequence agree across all participating
    # lanes. Include helper pixels on the triangle edge.
    transfers = position and any('_dpp' in line or 'v_readfirstlane' in line for line in lines)
    reference_trace = None
    for i in range(64):
        x,y = i%8, i//8
        if not full_coverage and x+y >= 7 and not transfers:
            continue
        if i == 0 or position:
            trace = [] if transfers else None
            outputs = evaluate(lines, buffer, texture, attr=attr, xy=(x+.5, y+.5, 0.)[:position],
                               trace=trace, typed_f32=typed_f32, image_size=image_size)
            if reference_trace is not None and trace != reference_trace:
                raise ValueError('nonuniform transfer')
            reference_trace = trace
        if not full_coverage and x+y >= 7:
            continue
        if len(outputs)*1024 != len(data):
            raise ValueError('wrong MRT count')
        for plane, color in enumerate(outputs):
            if not all(map(math.isfinite, color)):
                raise ValueError('nonfinite output')
            struct.pack_into('<4f',expected,plane*1024+i*16,*color)
    if expected == clear*(len(data)//16):
        raise ValueError('only clear')
    if data != expected:
        raise ValueError('readback mismatch')


if __name__ == '__main__':
    import argparse
    from pathlib import Path

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('disassembly', type=Path)
    parser.add_argument('readback', type=Path)
    image = parser.add_mutually_exclusive_group(required=True)
    image.add_argument('--rgba', type=int, nargs=4)
    image.add_argument('--rgba-f32', type=float, nargs=4)
    parser.add_argument('--full-coverage', action='store_true')
    parser.add_argument('--attr', type=float, default=.5)
    resource = parser.add_mutually_exclusive_group(required=True)
    resource.add_argument('--word', type=float)
    resource.add_argument('--buffer', type=Path)
    parser.add_argument('--position', type=int, choices=(0, 2, 3), default=0)
    parser.add_argument('--image-size', type=int, nargs=2, default=(8,8))
    parser.add_argument('--typed-f32', type=int, choices=(1,4),
                        help='tightly packed FLOAT components per record in a 16 KiB typed buffer')
    parser.add_argument('--count-offset', type=int)
    parser.add_argument('--clear-sentinel', action='store_true')
    args = parser.parse_args()
    if args.buffer:
        raw = args.buffer.read_bytes()
        if len(raw) != 16384:
            parser.error('expected exactly 16384 buffer bytes')
        def source(offset):
            return struct.unpack_from('<f', raw, offset)[0]
    else:
        source = f32(args.word)
    rgba = bytes(args.rgba) if args.rgba else args.rgba_f32
    verify(args.disassembly.read_text().splitlines(), args.readback.read_bytes(),
           rgba, source, args.position, args.count_offset, args.clear_sentinel,
           f32(args.attr), args.typed_f32, args.full_coverage, args.image_size)
