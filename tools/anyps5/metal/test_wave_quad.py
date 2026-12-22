"""Verify guest low and high ballots on full and partially covered quads."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from test_draw import assemble, vertex

FRAGMENT = """OpCapability Shader
OpCapability GroupNonUniform
OpCapability GroupNonUniformBallot
OpCapability GroupNonUniformShuffle
OpMemoryModel Logical GLSL450
OpEntryPoint Fragment %main "main" %lane %helper %color
OpExecutionMode %main OriginUpperLeft
OpDecorate %lane BuiltIn SubgroupLocalInvocationId
OpDecorate %lane Flat
OpDecorate %helper BuiltIn HelperInvocation
OpDecorate %color Location 0
%void = OpTypeVoid
%fn = OpTypeFunction %void
%uint = OpTypeInt 32 0
%bool = OpTypeBool
%float = OpTypeFloat 32
%v4 = OpTypeVector %float 4
%mask = OpTypeVector %uint 4
%in = OpTypePointer Input %uint
%flag = OpTypePointer Input %bool
%out = OpTypePointer Output %v4
%lane = OpVariable %in Input
%helper = OpVariable %flag Input
%color = OpVariable %out Output
%scope = OpConstant %uint 3
%one = OpConstant %uint 1
%zero = OpConstant %uint 0
%align = OpConstant %uint 4294967292
%two = OpConstant %uint 2
%pattern = OpConstant %uint 24
%true = OpConstantTrue %bool
%main = OpFunction %void None %fn
%entry = OpLabel
%id = OpLoad %uint %lane
%bit = OpBitwiseAnd %uint %id %one
%even = OpIEqual %bool %bit %zero
%all = OpGroupNonUniformBallot %mask %scope %true
%voted = OpGroupNonUniformBallot %mask %scope %even
%lo = OpCompositeExtract %uint %all 0
%hi = OpCompositeExtract %uint %all 1
%x = OpCompositeExtract %uint %voted 0
%y = OpCompositeExtract %uint %voted 1
%either = OpBitwiseOr %uint %x %y
%pair = OpBitwiseOr %uint %lo %hi
%valid = OpINotEqual %bool %pair %zero
%first = OpGroupNonUniformBallotFindLSB %uint %scope %all
%source = OpSelect %uint %valid %first %zero
%leader = OpGroupNonUniformShuffle %uint %scope %id %source
%group = OpBitwiseAnd %uint %id %align
%local = OpBitwiseAnd %uint %id %scope
%shift = OpIMul %uint %local %two
%packed = OpShiftRightLogical %uint %pattern %shift
%slot = OpBitwiseAnd %uint %packed %scope
%target = OpBitwiseOr %uint %group %slot
%other = OpGroupNonUniformShuffle %uint %scope %id %target
%weighted = OpIMul %uint %other %pattern
%a0 = OpIAdd %uint %leader %weighted
%r = OpConvertUToF %float %lo
%g = OpConvertUToF %float %hi
%b = OpConvertUToF %float %either
%a = OpConvertUToF %float %a0
%rgba = OpCompositeConstruct %v4 %r %g %b %a
OpStore %color %rgba
OpReturn
OpFunctionEnd
"""


def depth_compare():
    # Retain the vote and use its upper word to restrict coverage to
    # fully covered quads, then compare against layer seven.
    text = FRAGMENT.split("%lo =")[0]
    text = text.replace("%helper %color","%helper").replace("OpDecorate %color Location 0", """
OpDecorate %image DescriptorSet 1
OpDecorate %image Binding 1
OpDecorate %sampler DescriptorSet 1
OpDecorate %sampler Binding 2""").replace("%color = OpVariable %out Output","""
%img = OpTypeImage %float 2D 1 1 0 1 Unknown
%samp = OpTypeSampler
%combined = OpTypeSampledImage %img
%imgptr = OpTypePointer UniformConstant %img
%sampptr = OpTypePointer UniformConstant %samp
%image = OpVariable %imgptr UniformConstant
%sampler = OpVariable %sampptr UniformConstant
%v3 = OpTypeVector %float 3
%half = OpConstant %float 0.5
%lod = OpConstant %float 0
%layer = OpConstant %float 7
%full = OpConstant %uint 15
%uvw = OpConstantComposite %v3 %half %half %layer""")
    return text + """
%hi = OpCompositeExtract %uint %all 1
%whole = OpIEqual %bool %hi %full
%tex = OpLoad %img %image
%s = OpLoad %samp %sampler
%source = OpSampledImage %combined %tex %s
%depth = OpImageSampleDrefExplicitLod %float %source %uvw %half Lod %lod
%pass = OpFOrdGreaterThan %bool %depth %half
%both = OpLogicalAnd %bool %whole %pass
OpSelectionMerge %done None
OpBranchConditional %both %done %discard
%discard = OpLabel
OpKill
%done = OpLabel
OpReturn
OpFunctionEnd
"""


def main(exe, tool):
    with tempfile.TemporaryDirectory() as tmp:
        vs, ps = Path(tmp)/"v.spv", Path(tmp)/"p.spv"
        assemble(tool, vertex(0), vs)
        assemble(tool, FRAGMENT, ps)
        for base in (0, 28, 32, 60, 3, 64):
            result = subprocess.run([exe, "--wave-quad", str(base), "--measure-preparation", vs, ps, tmp], capture_output=True)
            if result.returncode == 77:
                sys.exit(77)
            if base in (3, 64):
                assert result.returncode != 0
                continue
            if result.returncode:
                raise RuntimeError(result.stderr)
            reference = subprocess.run([exe, "--wave-quad-reference", str(base), vs, ps, tmp],
                                       capture_output=True, check=True)
            assert result.stdout == reference.stdout
            assert b"cached_ms=" in result.stderr
            assert len(result.stdout) == 1024
            for i, value in enumerate(struct.iter_unpack("<4f", result.stdout)):
                x, y = i % 8, i // 8
                expected = (0,)*4
                if x+y < 7:
                    mask = 1 if (x & ~1)+(y & ~1) == 6 else 15
                    shift = base % 32
                    expected = (mask << shift if base < 32 else 0, mask << shift if base >= 32 else 0,
                                (mask & 5) << shift, base+24*(base+(0, 2, 1, 0)[x%2+2*(y%2)]))
                assert value == expected, (base, x, y, value, expected)
        assemble(tool, depth_compare(), ps)
        for depth in (0., .5, 1.):
            tex = Path(tmp)/"fragment.texture.0"
            tex.write_bytes(struct.pack("<f", 1-depth)*448+struct.pack("<f", depth)*64)
            result = subprocess.run([exe, "--wave-quad", "32", vs, ps, tmp], capture_output=True)
            if result.returncode:
                raise RuntimeError(result.stderr)
            reference = subprocess.run([exe, "--wave-quad-reference", "32", vs, ps, tmp],
                                       capture_output=True, check=True)
            assert result.stdout == reference.stdout
            for i,z in enumerate(struct.unpack("<64f", result.stdout)):
                covered = (i%8 & ~1)+(i//8 & ~1) < 6
                assert z == (0 if covered and depth>=.5 else 1), (i,z,depth)

        assemble(tool, FRAGMENT.replace("%id %target", "%id %scope"), ps)
        result = subprocess.run([exe, "--wave-quad", "32", "--plans", ps], capture_output=True)
        assert result.returncode == 1 and b"unsupported wave quad profile" in result.stdout


if __name__ == "__main__":
    main(*sys.argv[1:])
