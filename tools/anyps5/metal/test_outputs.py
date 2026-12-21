"""Depth, eight sample planes and isolated storage image readback on Metal."""
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

from sample_layers import convert, lower
from test_draw import assemble, vertex

DEPTH = """OpCapability Shader
OpMemoryModel Logical GLSL450
OpEntryPoint Fragment %main "main" %depth
OpExecutionMode %main OriginUpperLeft
OpExecutionMode %main DepthReplacing
OpDecorate %depth BuiltIn FragDepth
OpDecorate %image Binding 0
OpDecorate %image DescriptorSet 0
%void = OpTypeVoid
%fn = OpTypeFunction %void
%float = OpTypeFloat 32
%uint = OpTypeInt 32 0
%vec = OpTypeVector %float 4
%pair = OpTypeVector %uint 2
%tex = OpTypeImage %float 2D 0 0 1 1 Unknown
%ptex = OpTypePointer UniformConstant %tex
%image = OpVariable %ptex UniformConstant
%out = OpTypePointer Output %float
%depth = OpVariable %out Output
%one = OpConstant %uint 1
%last = OpConstant %uint 7
%main = OpFunction %void None %fn
%entry = OpLabel
%loaded = OpLoad %tex %image
%xy = OpCompositeConstruct %pair %one %one
%value = OpImageFetch %vec %loaded %xy Sample %last
%red = OpCompositeExtract %float %value 0
OpStore %depth %red
OpReturn
OpFunctionEnd
"""

STORE = """OpCapability Shader
OpMemoryModel Logical GLSL450
OpEntryPoint Fragment %main "main" %pos
OpExecutionMode %main OriginUpperLeft
OpDecorate %pos BuiltIn FragCoord
OpDecorate %image Binding 0
OpDecorate %image DescriptorSet 0
OpDecorate %image NonReadable
%void = OpTypeVoid
%fn = OpTypeFunction %void
%float = OpTypeFloat 32
%uint = OpTypeInt 32 0
%vec = OpTypeVector %float 4
%pair = OpTypeVector %float 2
%coords = OpTypeVector %uint 2
%tex = OpTypeImage %float 2D 0 0 0 2 Rgba32f
%ptex = OpTypePointer UniformConstant %tex
%image = OpVariable %ptex UniformConstant
%in = OpTypePointer Input %vec
%pos = OpVariable %in Input
%main = OpFunction %void None %fn
%entry = OpLabel
%loaded = OpLoad %tex %image
%p = OpLoad %vec %pos
%xy = OpVectorShuffle %pair %p %p 0 1
%coord = OpConvertFToU %coords %xy
OpImageWrite %loaded %coord %p
OpReturn
OpFunctionEnd
"""


def main(exe, tools):
    tools = Path(tools)
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        vs, ps = root/"v.spv", root/"p.spv"
        out = root/"layers"
        out.mkdir()

        def build(path, source):
            assemble(tools/"spirv-as", source, path)
            subprocess.run([tools/"spirv-val", "--target-env", "vulkan1.1", path], check=True)

        def draw(path):
            r = subprocess.run([exe, vs, path, root], capture_output=True)
            if r.returncode == 77:
                sys.exit(77)
            if r.returncode:
                raise RuntimeError(r.stderr)
            return r.stdout

        build(vs, vertex(0))
        build(ps, DEPTH)
        convert(ps, out, tools)
        texture = root/"fragment.texture.0"
        for red in [0, 255]:
            texture.write_bytes(bytes([255-red, 0, 0, 255])*512)
            with texture.open("r+b") as f:
                f.seek((7*64+9)*4)
                f.write(bytes([red]))
            values = struct.unpack("<64f", draw(out/ps.name))
            assert all(v == (red/255 if i%8+i//8 < 7 else 1) for i, v in enumerate(values))
        for source in [DEPTH.replace("%uint 7", "%uint 8"), STORE]:
            try:
                lower(source)
            except ValueError:
                continue
            raise AssertionError("unexpected sample lowering")
        build(ps, STORE)
        values = list(struct.iter_unpack("<4f", draw(ps)))
        assert len(values) == 64
        for i, value in enumerate(values):
            x, y = i%8, i//8
            assert value == ((x+0.5, y+0.5, 0., 1.) if x+y < 7 else (0.,)*4), (i,value)


if __name__ == "__main__":
    main(*sys.argv[1:])
