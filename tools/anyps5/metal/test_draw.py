"""Generate a triangle with configurable parameter exports and check Metal readback."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def vertex(count):
    names = [f"%attr{i}" for i in range(count)]
    locations = "\n".join(f"OpDecorate {name} Location {i}" for i, name in enumerate(names))
    variables = "\n".join(f"{name} = OpVariable %out Output" for name in names)
    stores = "\n".join(f"OpStore {name} %uv" for name in names)
    return f"""OpCapability Shader
OpMemoryModel Logical GLSL450
OpEntryPoint Vertex %main "main" %index %position {' '.join(names)}
OpDecorate %index BuiltIn VertexIndex
OpDecorate %position BuiltIn Position
{locations}
%void = OpTypeVoid
%fn = OpTypeFunction %void
%uint = OpTypeInt 32 0
%bool = OpTypeBool
%float = OpTypeFloat 32
%v4 = OpTypeVector %float 4
%in = OpTypePointer Input %uint
%out = OpTypePointer Output %v4
%index = OpVariable %in Input
%position = OpVariable %out Output
{variables}
%one = OpConstant %uint 1
%two = OpConstant %uint 2
%lo = OpConstant %float -1
%hi = OpConstant %float 1
%zero = OpConstant %float 0
%uv = OpConstantComposite %v4 %hi %zero %hi %zero
%main = OpFunction %void None %fn
%entry = OpLabel
%id = OpLoad %uint %index
%right = OpIEqual %bool %id %one
%bottom = OpIEqual %bool %id %two
%x = OpSelect %float %right %hi %lo
%y = OpSelect %float %bottom %lo %hi
%pos = OpCompositeConstruct %v4 %x %y %zero %hi
OpStore %position %pos
{stores}
OpReturn
OpFunctionEnd
"""


def assemble(tool, source, output):
    subprocess.run([tool, "--target-env", "vulkan1.1", "-o", output, "-"],
                   input=source.encode(), check=True)


def main(tool, assembler):
    fragment = """OpCapability Shader
OpMemoryModel Logical GLSL450
OpEntryPoint Fragment %main "main" %attr %color
OpExecutionMode %main OriginUpperLeft
OpDecorate %attr Location 0
OpDecorate %color Location 0
OpDecorate %array ArrayStride 4
OpMemberDecorate %push 0 Offset 0
OpDecorate %push Block
%void = OpTypeVoid
%fn = OpTypeFunction %void
%float = OpTypeFloat 32
%uint = OpTypeInt 32 0
%zero = OpConstant %uint 0
%one = OpConstant %uint 1
%array = OpTypeArray %uint %one
%push = OpTypeStruct %array
%ptr = OpTypePointer PushConstant %push
%word = OpTypePointer PushConstant %uint
%v4 = OpTypeVector %float 4
%in = OpTypePointer Input %v4
%out = OpTypePointer Output %v4
%attr = OpVariable %in Input
%color = OpVariable %out Output
%pc = OpVariable %ptr PushConstant
%main = OpFunction %void None %fn
%entry = OpLabel
%p = OpAccessChain %word %pc %zero %zero
%bits = OpLoad %uint %p
%factor = OpBitcast %float %bits
%value = OpLoad %v4 %attr
%product = OpVectorTimesScalar %v4 %value %factor
OpStore %color %product
OpReturn
OpFunctionEnd
"""
    with tempfile.TemporaryDirectory() as tmp:
        vs, ps = Path(tmp)/"v.spv", Path(tmp)/"p.spv"
        assemble(assembler, vertex(1), vs)
        assemble(assembler, fragment, ps)

        def draw(v=vs, p=ps, reject=None, flags=()):
            r = subprocess.run([tool, *flags, v, p, tmp], capture_output=True)
            if r.returncode == 77:
                sys.exit(77)
            if reject:
                assert r.returncode == 1 and not r.stdout and reject in r.stderr, r
            else:
                assert r.returncode == 0, r.stderr
                return list(struct.iter_unpack("<4f", r.stdout))

        draw(reject=b"missing or invalid")
        draw(ps, vs, reject=b"stage or specialization")
        for factor in [0.25, -0.5]:
            ps.with_suffix(".push").write_bytes(struct.pack("<f", factor))
            expected = (factor, 0., factor, 0.)
            assert draw(flags=("--measure-preparation", "--verify-resident")) == [expected if i//8+i%8 < 7 else (0.,)*4 for i in range(64)]
        ps.with_suffix(".push").write_bytes(struct.pack("<f", 0.))
        assert draw(flags=("--clear-sentinel",)) == [
            (0.,)*4 if i//8+i%8 < 7 else (.25,.5,.75,1.) for i in range(64)]
        ps.with_suffix(".push").write_bytes(struct.pack("<f", factor))
        # Two independent outputs must be returned in increasing MRT order.
        dual = (fragment.replace('%attr %color', '%attr %color %other')
                .replace('OpDecorate %color Location 0', 'OpDecorate %color Location 0\nOpDecorate %other Location 1')
                .replace('%color = OpVariable', '%other = OpVariable %out Output\n%color = OpVariable')
                .replace('OpStore %color', 'OpStore %other %value\nOpStore %color'))
        assemble(assembler, dual, ps)
        assert draw() == [color if i//8+i%8 < 7 else (0.,)*4
                          for color in [expected, (1., 0., 1., 0.)] for i in range(64)]
        ps.with_suffix(".push").write_bytes(bytes(8))
        draw(reject=b"missing or invalid")

        # The pinned fragment runtime moves oversized constants to binding 127.
        storage = (fragment.replace('PushConstant', 'StorageBuffer')
                   .replace('%array = OpTypeArray %uint %one', '%array = OpTypeRuntimeArray %uint')
                   .replace('OpDecorate %attr', 'OpName %pc "shader_data"\nOpDecorate %pc DescriptorSet 1\n'
                            'OpDecorate %pc Binding 127\nOpDecorate %attr')
                   .replace('%pc %zero %zero', '%pc %zero %one'))
        assemble(assembler, storage, ps)
        ps.with_suffix(".data").write_bytes(bytes(4))
        draw(reject=b"invalid shared buffer")
        ps.with_suffix(".data").write_bytes(struct.pack("<2f", 1., -0.5))
        assert draw() == [expected if i//8+i%8 < 7 else (0.,)*4 for i in range(64)]
        assemble(assembler, storage.replace('OpStore %color', 'OpStore %p %bits\nOpStore %color'), ps)
        draw(reject=b"unexpected shader_data pointer use")


if __name__ == "__main__":
    main(*sys.argv[1:])
