"""Opt-in FP32 rewrite for one reviewed, post-transformation MSL layout."""
import re
from string import Template

from frame_manifest import require, sha


INPUT_SHA = "d4b46719dc820bb8652cc2e8d696c427555a367cdd91b16f2e6e5cc78d9bcfa0"
OUTPUT_SHA = "583e76e370831c752ca15a8b7c9fdf9c1d0835d8e406f453f48197f19f315f85"


def literals(line, count):
    values = re.findall(r"\b[0-9]+\.[0-9]+\b", line)
    require(len(values) == count, "unexpected arithmetic literals")
    return values


def cold(code, outputs):
    declarations = ""
    for name in outputs:
        match = re.search(r"    (uint|float) " + name + r" = ", code)
        require(match is not None, "unexpected arithmetic output")
        declarations += f"    {match[1]} {name};\n"
        code = code.replace(match[0], f"    {name} = ", 1)
    return declarations, code


# Coordinates in [2^-16, 2] after the original shifts are positive normals.
# Twice the distance of a binary32 fraction from 0.5 is zero or >= 2^-24.
# The cubic and its square are therefore zero or >= 2^-48 and 2^-96.
# Color samples are +0 or in [2^-16, 1], weights +0 or in [2^-52, 1].
# Products through the first cubic are zero or >= 2^-84. After the add
# of one, a nonzero saturated factor is >= 2^-24. The final nonzero
# sample product is >= 2^-64. No omitted scaled test can underflow.
# The reviewed source digest fixes all constants used by this proof.
HELPERS = Template("""
static inline bool rtCoordinate(uint b) {
    return (b - 0x37800000u) <= (0x40000000u - 0x37800000u);
}
static inline bool rtChannel(uint b) {
    return b == 0u || (b - 0x37800000u) <= (0x3f800000u - 0x37800000u);
}
static inline float rtFraction(float x) {
    return as_type<float>(min(as_type<uint>(fract(abs(x))) & 0x7fffffffu, 0x3f7fffffu));
}
static inline uint rtHorizontal(float position, bool squared) {
#pragma clang fp contract(off)
    float scaled = spvFMul($horizontal, position);
    float base = spvFAdd(spvFMul($xstep, floor(scaled)),
                         $xbias);
    float t = spvFMul(2.0, abs(spvFSub(0.5, rtFraction(scaled))));
    float factor = spvFAdd(spvFMul(-2.0, t), 3.0);
    float w = spvFMul(spvFMul(t,t), factor);
    if (squared) w = spvFMul(w,w);
    return as_type<uint>(spvFAdd(spvFMul(spvFSub(position,base),w),base));
}
static inline uint rtChannelProduct(float sampleValue, float weight, float coefficient) {
#pragma clang fp contract(off)
    float factor = spvFAdd(spvFMul(-2.0, sampleValue),3.0);
    float p = spvFMul(weight, spvFMul(sampleValue,sampleValue));
    float delta = spvFAdd(spvFMul(coefficient, spvFMul(p, factor)),
                          as_type<float>(as_type<uint>(weight) ^ 0x80000000u));
    uint bits = as_type<uint>(spvFAdd(1.0, delta));
    float v = as_type<float>(((bits - 8388608u) <= 2130706432u) ? min(bits,1065353216u) : 0u);
    float vf = spvFAdd(spvFMul(-2.0,v),3.0);
    float weighted = spvFMul(sampleValue, spvFMul(v,v));
    return as_type<uint>(spvFMul(weighted,vf)) & 0x7fffffffu;
}
""")


def specialize(source):
    require(sha(source.encode()) == INPUT_SHA, "unsupported finite-domain source")
    lines = source.splitlines(keepends=True)

    def span(first, last):
        return "".join(lines[first - 1:last])

    # Preserve decimal spellings without round trips through Python floats.
    horizontal, = literals(span(166, 166), 1)
    vertical, = literals(span(171, 171), 1)
    xstep, xbias = literals(span(294, 294), 2)
    ystep, ybias = literals(span(450, 450), 2)
    red, green, blue = literals(span(588, 590), 3)
    helpers = HELPERS.substitute(horizontal=horizontal, xstep=xstep, xbias=xbias)

    # Keep reciprocal handling, the weight calculation, and all sample
    # sites outside the new branches. Retain both original cold paths.
    original = span(161, 172) + span(180, 287) + span(289, 454) + span(456, 457)
    decl, slow = cold(original, ["_1450", "_1455", "_1472", "_1478", "_1483"])
    fast = span(288, 288) + span(173, 179) + decl + Template("""
    if (rtCoordinate(_356) && rtCoordinate(_366) && rtCoordinate(_401) && rtCoordinate(_406)) {
        float sy = spvFMul($vertical, as_type<float>(_366));
        _1450 = as_type<uint>(spvFAdd(spvFMul($ystep, floor(sy)),
                                      $ybias));
        _1472 = rtFraction(sy);
        _1455 = rtHorizontal(as_type<float>(_406), false);
        _1478 = rtHorizontal(as_type<float>(_356), true);
        _1483 = rtHorizontal(as_type<float>(_401), true);
    } else {
""").substitute(vertical=vertical, ystep=ystep, ybias=ybias) + slow + '    }\n' + span(455, 455)

    decl, slow = cold(span(527, 648) + span(663, 663) + span(678, 678), ["_11745", "_11791", "_11828"])
    color = decl + Template("""
    if ((_11102 == 0u || (_11102 - 0x25800000u) <= (0x3f800000u - 0x25800000u))
        && rtChannel(_4888) && rtChannel(_7977) && rtChannel(_11066)) {
        float weight = as_type<float>(_11102);
        _11745 = rtChannelProduct(as_type<float>(_4888), weight, $red);
        _11791 = rtChannelProduct(as_type<float>(_7977), weight, $green);
        _11828 = rtChannelProduct(as_type<float>(_11066), weight, $blue);
    } else {
""").substitute(red=red, green=green, blue=blue) + slow + '    }\n'
    # Restore the original log, exponent, and packing operations verbatim.
    result = (span(1, 107) + helpers + span(108, 160) + fast + span(458, 526) + color
              + span(649, 662) + span(664, 677) + span(679, len(lines)))
    require(sha(result.encode()) == OUTPUT_SHA, "unexpected finite-domain output")
    return result
