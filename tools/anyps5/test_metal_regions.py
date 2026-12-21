"""Compiler regressions use generated scalar operations, no game data."""
import math
import random
import unittest

from metal_ranges import Span, Value, ZERO, binary, bits, expr, f32
from metal_regions import optimize


class RangeTests(unittest.TestCase):
    def test_zero_product_requires_known_finite_sign(self):
        for other in ('_9', '-1.0', 'as_type<float>(2147483648u)',
                      'as_type<float>(2139095040u)', 'as_type<float>(2143289344u)'):
            self.assertIsNone(expr(f'spvFMul(0.0, {other})', {}).span)
        self.assertEqual(expr('spvFMul(0.0, 3.0)', {}).span, ZERO)

    def test_scaled_boundary_and_wrapping(self):
        check = '(_8 - 1u) < 545259519u'
        for exponent in (-149, -126, -63, -62, -61, -5):
            value = Span(0, 1, exponent, True)
            result = expr(check, {'_8': Value('_8', value, raw=True)})
            self.assertEqual(result.truth, False if exponent > -62 else None)
        self.assertFalse(expr(check, {'_8': Value('_8', ZERO, raw=True)}).truth)
        self.assertEqual(bits(2**-62), 545259520)

    def test_signed_flush_preserves_original_for_subnormals(self):
        code = '((_6 & 2139095040u) == 0u) ? (_6 & 2147483648u) : _6'
        for gap in (-149, -127, -126, -25):
            env = {'_6': Value('_6', Span(-1, 1, gap), raw=True)}
            self.assertEqual(expr(code, env).text == '_6', gap >= -126)

    def test_float_comparisons_do_not_use_integer_bit_order(self):
        self.assertIsNone(expr('1.0 < 8388608u', {}).truth)
        self.assertFalse(expr('as_type<uint>(1.0) < 8388608u', {}).truth)

    def test_rounded_interval_includes_cancellation_and_subnormal_results(self):
        rng = random.Random(196)
        for _ in range(1500):
            x = f32(math.ldexp(rng.uniform(1, 2), rng.randrange(-126, 60)))
            y = f32(x + math.ldexp(x, -23)) if rng.randrange(2) else f32(x * rng.random())
            a = Span(x, x, math.frexp(x)[1] - 1, True)
            b = Span(0, y, -149, True)
            for op, result in [('spvFAdd', x+y), ('spvFSub', x-y), ('spvFMul', x*y)]:
                span = binary(op, a, b)
                result = f32(result)
                self.assertTrue(span.lo <= result <= span.hi)
                self.assertTrue(not result or abs(result) >= 2**span.gap)


def fixture(offset):
    n = offset
    lines = ['void generated(thread float4& in_param_3)', '{',
             f'    uint _{n} = as_type<uint>(in_param_3.x);']
    for i in (1, 2):
        lines.append(f'    uint _{n+i} = ((_{n} - 1u) < 545259519u) ? 0u : _{n};')
    lines += [f'    float4 _{n+3} = tex.sample(s, float2(as_type<float>(_{n+1}), as_type<float>(_{n+2})));',
              f'    uint _{n+4} = as_type<uint>(_{n+3}.x);']
    return '\n'.join(lines + ['}', ''])


class RegionTests(unittest.TestCase):
    def test_renaming_and_reconvergence(self):
        for offset in (13, 9002):
            source = fixture(offset)
            output = optimize(source)
            self.assertEqual(output.count('.sample('), 1)
            self.assertLess(output.index('    else'), output.index('.sample('))
            self.assertNotIn('545259519u', output.split('    else')[0])
            self.assertEqual(output.count('545259519u'), 2)
            self.assertEqual(optimize(output), output)

    def test_unknown_branch_and_lane_sensitive_calls_are_untouched(self):
        for line in ['float _7 = dfdx(in_param_3.x);', 'float _7 = simd_sum(in_param_3.x);',
                     'uint _7 = source[2];', 'if (in_param_3.y > 0.0)']:
            source = fixture(32).replace('    uint _32', f'    {line}\n    uint _32')
            self.assertEqual(optimize(source), source)

    def test_zero_guard_keeps_unknown_operations_and_original_path(self):
        lines = ['void main0()', '{', '    float4 _1 = tex.sample(s, float2(u, v));',
                 '    uint4 _2 = uint4(as_type<uint>(_1.x));', '    uint _3 = _2.x;']
        lines.extend(f'    float _{i} = spvFMul(as_type<float>(_3), 2.0);' for i in range(4, 14))
        lines.extend(f'    bool _{i} = (_3 - 1u) < 545259519u;' for i in (14, 15))
        lines += ['    float _16 = spvFMul(_4, unknown);', '}', '']
        source = '\n'.join(lines)
        result = optimize(source)
        self.assertIn('if ((_3) == 0u)', result)
        self.assertEqual(result.count(' = 0.0;'), 10)
        self.assertEqual(result.count('spvFMul(_4, unknown)'), 2)
        self.assertEqual(result.count('spvFMul(as_type<float>(_3), 2.0)'), 10)
        changed = source.replace('    float _4', '    _3 = 1u;\n    float _4')
        self.assertEqual(optimize(changed), changed)
