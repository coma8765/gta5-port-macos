"""Range propagation for the scalar subset of SPIRV-Cross Metal expressions."""
from dataclasses import dataclass
from typing import Optional
import math
import re
import struct


def f32(x):
    return struct.unpack('f', struct.pack('f', x))[0]


def bits(x):
    if x == 0:
        return 0
    return struct.unpack('I', struct.pack('f', x))[0]


@dataclass(frozen=True)
class Span:
    # Every value is finite. Nonzero magnitudes are at least 2**gap.
    lo: float
    hi: float
    gap: int
    # True only if the sign bit is known clear, even on zero.
    unsigned: bool = False

    def magnitudes(self):
        return Span(max(self.lo, -self.hi, 0), max(-self.lo, self.hi), self.gap, True)


ZERO = Span(0, 0, 0, True)
UNIT = Span(0, 1, -126, True)


def binary(op, a, b):
    if not a or not b:
        return
    if op == 'spvFSub':
        b = Span(-b.hi, -b.lo, b.gap)
    if op == 'spvFMul':
        if a == ZERO or b == ZERO:
            # The generated helper is fma(l, r, +0). Restrict folding to
            # sign-clear operands so it also holds for plain multiplication.
            return ZERO if a.unsigned and b.unsigned else None
        products = [x*y for x in (a.lo, a.hi) for y in (b.lo, b.hi)]
        lo, hi = min(products), max(products)
        gap = a.gap + b.gap
    else:
        lo, hi = a.lo + b.lo, a.hi + b.hi
        # A difference between distinct binary32 values near a nonzero
        # operand is bounded by its adjacent binary32 spacing.
        gap = min(a.gap, b.gap) - 24
        for x in (a, b):
            if x.lo > 0 or x.hi < 0:
                gap = max(gap, x.gap - 24)
    if max(abs(lo), abs(hi)) > 2**126:
        return
    lo, hi = f32(lo), f32(hi)
    if lo > 0 or hi < 0:
        gap = math.frexp(min(abs(lo), abs(hi)))[1] - 1
    if gap < -126:
        gap = -149
        lo, hi = min(0, lo), max(0, hi)
    return Span(lo, hi, gap, lo > 0 or (a.unsigned and b.unsigned))


@dataclass(frozen=True)
class Value:
    text: str
    span: Optional[Span] = None  # FP32 interval, including across bitcasts
    truth: Optional[bool] = None
    raw: bool = False  # uint bit pattern, not a numeric floating-point operand


def evaluate(name, args):
    a = args[0].span
    if name in ('as_type<uint>', 'as_type<float>'):
        return a
    if any(x.raw for x in args):
        return None
    if name in ('spvFMul', 'spvFSub', 'spvFAdd'):
        return binary(name, a, args[1].span)
    if not a:
        return
    if name == 'abs':
        return a.magnitudes()
    if name == 'floor':
        return Span(math.floor(a.lo), math.floor(a.hi), 0, a.unsigned)
    if name == 'fract':
        return Span(0, 1, -149, True)


def split(e):
    # The pinned emitter parenthesizes nested binary operators. Split
    # only at depth zero, preserving all grouping and argument order.
    level = 0
    for i, c in enumerate(e):
        if c == '(':
            level += 1
        elif c == ')':
            level -= 1
            if level < 0:
                raise ValueError('unbalanced expression')
        elif level == 0 and c in ' ,':
            yield i
    if level:
        raise ValueError('unbalanced expression')


def expr(e, env):
    """Simplify side-effect-free scalar expressions under dominating facts.

    Unknown operands retain their code. The exponent test clears subnormals
    to signed zero, so it is redundant only when all nonzero values are normal.
    """
    if m := re.fullmatch(r'\(\((_\d+) & 2139095040u\) == 0u\) \? \(\1 & 2147483648u\) : \1', e):
        v = env.get(m[1])
        if v and v.raw and v.span and v.span.gap >= -126:
            return v
    if e in env:
        return env[e]
    if re.fullmatch(r'-?\d+\.\d+', e):
        n = f32(float(e))
        if math.isfinite(n) and abs(n) >= 2**-126:
            return Value(e, Span(n, n, math.frexp(abs(n))[1] - 1, n > 0))
        if e == '0.0':
            return Value(e, ZERO)
    if e == '0u':
        return Value(e, ZERO, raw=True)
    # Track a uint as the float represented by its bits, never by a
    # numeric conversion. Subnormal or exceptional literals stay unknown.
    if re.fullmatch(r'\d+u', e) and 0x00800000 <= int(e[:-1]) < 0x7f800000:
        n = struct.unpack('f', struct.pack('I', int(e[:-1])))[0]
        return Value(e, Span(n, n, math.frexp(n)[1]-1, True), raw=True)
    spaces = list(split(e))
    if not spaces:
        if e.startswith('(') and e.endswith(')'):
            return expr(e[1:-1], env)
        if e.endswith(')') and '(' in e:
            name, inner = e[:-1].split('(', 1)
            if name not in ('as_type<uint>', 'as_type<float>', 'spvFMul', 'spvFAdd', 'spvFSub',
                            'floor', 'fract', 'abs', 'min'):
                return Value(e)
            pos = [-1] + [i for i in split(inner) if inner[i] == ','] + [len(inner)]
            args = [expr(inner[i+1:j].strip(), env) for i, j in zip(pos, pos[1:])]
            text = name + '(' + ', '.join(x.text for x in args) + ')'
            return Value(text, evaluate(name, args), raw=name == 'as_type<uint>')
        return Value(e)
    if len(spaces) == 4:
        i, j, k, l = spaces
        if e[i:j+1] == ' ? ' and e[k:l+1] == ' : ':
            cond = expr(e[:i], env)
            yes, no = e[j+1:k], e[l+1:]
            if cond.truth is not None:
                return expr(yes if cond.truth else no, env)
            a, b = expr(yes, env), expr(no, env)
            span = None
            if a.span and b.span and a.raw == b.raw:
                span = Span(min(a.span.lo, b.span.lo), max(a.span.hi, b.span.hi),
                            min(a.span.gap, b.span.gap), a.span.unsigned and b.span.unsigned)
            if match := re.fullmatch(r'\(\((_\d+) - 8388608u\) <= 2130706432u\) \? min\(\1, 1065353216u\) : 0u', e):
                x = expr(match[1], env)
                if x.raw and x.span == ZERO:
                    return Value('0u', ZERO, raw=True)
                if x.raw and x.span and x.span.unsigned and x.span.hi <= 1 and x.span.gap >= -126:
                    return x
                return Value(e, UNIT, raw=True)
            return Value(f'({cond.text} ? {a.text} : {b.text})', span, raw=a.raw and b.raw)
    if len(spaces) != 2:
        return Value('(' + e + ')')
    i, j = spaces
    op = e[i+1:j]
    x, y = expr(e[:i], env), expr(e[j+1:], env)
    a, b = x.span, y.span
    text = f'({x.text} {op} {y.text})'
    if op == '||' and x.truth is False:
        return y
    if op == '&&' and (x.truth is False or y.truth is False):
        return Value('false', truth=False)
    if op == '^' and x.raw and a and x.text == y.text:
        return Value('0u', ZERO, raw=True)
    if op == '|' and x.raw and a == ZERO:
        return y
    if op == '!=' and a and x.text == y.text:
        return Value('false', truth=False)
    if a and not y.raw and op == '/' and x.text == '1.0' and b and b.lo >= 1 and b.hi <= 65536:
        return Value(text, Span(2**-17, 1.5 / b.lo, -17, True))
    if a and x.raw and op == '&' and y.text == '2147483647u':
        return Value(text, a.magnitudes(), raw=True)
    if a and op == '^' and y.text == '2147483648u':
        return Value(text, Span(-a.hi, -a.lo, a.gap), raw=True)
    if op == '<' and y.text == '0.0' and a and a.lo >= 0:
        return Value('false', truth=False)
    if op == '>' and x.text == '0u' and y.raw:
        return Value('false', truth=False)
    if op == '&' and y.text == '2147483648u' and a and a.unsigned:
        return Value('0u', ZERO, raw=True)
    if op == '<' and y.text == '545259519u':
        # The scaled underflow test uses unsigned wraparound on zero.
        if m := re.fullmatch(r'\((_\d+) - 1u\)', e[:i]):
            value = expr(m[1], env)
            s = value.span
            if value.raw and s and s.unsigned and s.gap > -62:
                return Value('false', truth=False)
    if op in ('>', '<', '==') and x.raw and a and a.unsigned and re.fullmatch(r'\d+u', y.text):
        n = int(y.text[:-1])
        outside = n < bits(a.lo) or n > bits(a.hi) or 0 < n < bits(2.0**a.gap)
        if ((op == '>' and bits(a.hi) <= n) or (op == '<' and bits(a.lo) >= n)
                or (op == '==' and outside)):
            return Value('false', truth=False)
    return Value(text)
