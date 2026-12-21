"""Checked FP32 rewrite for one reviewed, post-transformation MSL layout."""
import re
from string import Template

from frame_manifest import require, sha


INPUT_SHA = "d4b46719dc820bb8652cc2e8d696c427555a367cdd91b16f2e6e5cc78d9bcfa0"
OUTPUT_SHA = "e69d2da8eaa2f8bde7f124758339a7000139408c93538f6fdc33fdadae333f01"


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
    identity = sha(source.encode())
    if identity == OUTPUT_SHA:
        return source
    require(identity == INPUT_SHA, "unsupported finite-domain source")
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

    # A size in [1, 65536] gives a normal reciprocal and half texel.
    # Both clamp bounds are positive and ordered. The cubic interpolation
    # of positive normal coordinates cannot produce NaN or signed zero.
    # Keep the original arithmetic outside the checked interval. Reconverge
    # before sampling so implicit texture derivatives still see the whole quad.
    shift, = literals(span(159, 159), 1)
    fast = Template("""
    float3 rgbU;
    float sharedV;
    uint _11102;
    uint2 sizes = uint2(_251, _314);
    float2 step = 1.0 / as_type<float2>(sizes);
    float left = spvFAdd(spvFMul($shift, -step.x), in_param_0.x);
    float right = spvFAdd(spvFMul($shift, step.x), in_param_0.x);
    if (all(sizes - 0x3f800000u <= 0x47800000u - 0x3f800000u)
        && rtCoordinate(as_type<uint>(left)) && rtCoordinate(as_type<uint>(right))
        && rtCoordinate(as_type<uint>(in_param_0.x)) && rtCoordinate(as_type<uint>(in_param_0.y))) {
        float sy = spvFMul($vertical, in_param_0.y);
        float y = spvFAdd(spvFMul($ystep, floor(sy)), $ybias);
        float3 u = as_type<float3>(uint3(rtHorizontal(left, false),
            rtHorizontal(in_param_0.x, true), rtHorizontal(right, true)));
        rgbU = clamp(u, float3(0.5 * step.x), float3(spvFAdd(spvFMul(-0.5, step.x), 1.0)));
        sharedV = clamp(y, 0.5 * step.y, spvFAdd(spvFMul(-0.5, step.y), 1.0));
        float t = spvFMul(2.0, abs(spvFSub(0.5, rtFraction(sy))));
        _11102 = as_type<uint>(spvFMul(spvFMul(t, t), spvFAdd(spvFMul(-2.0, t), 3.0)));
    } else {
""").substitute(shift=shift, vertical=vertical, ystep=ystep, ybias=ybias)
    slow = span(134, 508)
    samples = ""
    for component, line, result in zip("xyz", (509, 513, 516), ("_4888", "_7977", "_11066")):
        call, sep, args = span(line, line).partition("float2(")
        u, end, _ = args.partition(", as_type<float>(_1641)")
        require(sep and end, "unexpected sample coordinates")
        slow += f"    rgbU.{component} = {u};\n"
        sample = call.split(" = ")[1] + f"float2(rgbU.{component}, sharedV))"
        samples += f"    uint {result} = as_type<uint>({sample}.{component});\n"
    slow += "    sharedV = as_type<float>(_1641);\n"
    slow += span(519, 526).replace("uint _11102 =", "_11102 =")
    coordinates = fast + slow + "    }\n" + samples

    decl, slow = cold(span(527, 648) + span(663, 663) + span(678, 678), ["_11745", "_11791", "_11828"])
    color = decl + Template("""
    if ((_11102 == 0u || (_11102 - 0x25800000u) <= (0x3f800000u - 0x25800000u))
        && rtChannel(_4888) && rtChannel(_7977) && rtChannel(_11066)) {
        // Each channel product contains the sampled channel as a factor.
        // For +0 the finite product is +0 and exp2(0.75 * log2(+0))
        // and half packing preserve it. Never bypass helper-lane handling.
        if ((_4888 | _7977 | _11066) == 0u && _175) {
            _12907 = float4(as_type<float3>(uint3(_4888, _7977, _11066)), 1.0);
            out_mrt_0 = _12907;
            return;
        }
        float weight = as_type<float>(_11102);
        _11745 = rtChannelProduct(as_type<float>(_4888), weight, $red);
        _11791 = rtChannelProduct(as_type<float>(_7977), weight, $green);
        _11828 = rtChannelProduct(as_type<float>(_11066), weight, $blue);
    } else {
""").substitute(red=red, green=green, blue=blue) + slow + '    }\n'
    # Restore the original log, exponent, and packing operations verbatim.
    result = (span(1, 107) + helpers + span(108, 133) + coordinates + color
              + span(649, 662) + span(664, 677) + span(679, len(lines)))
    require(sha(result.encode()) == OUTPUT_SHA, "unexpected finite-domain output")
    return result
