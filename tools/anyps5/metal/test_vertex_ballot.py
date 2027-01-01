"""Exercise per-invocation ballot reads through the raster vertex translator."""
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile

from test_draw import assemble


def own_bit(tag):
    return f"""
%id{tag} = OpLoad %u %lane
%lower{tag} = OpULessThan %b %id{tag} %width
%word{tag} = OpSelect %u %lower{tag} %lo{tag} %hi{tag}
%shift{tag} = OpBitwiseAnd %u %id{tag} %mask
%bits{tag} = OpShiftRightLogical %u %word{tag} %shift{tag}
%bit{tag} = OpBitwiseAnd %u %bits{tag} %one
%self{tag} = OpINotEqual %b %bit{tag} %zero
"""


# With a mixed vote, a false lane runs the body but must export exactly
# the same value as it would have if the whole wave had skipped the body.
GATE = """
%inverse = OpLogicalNot %b %selfP
%again = OpLogicalNot %b %inverse
%votes = OpGroupNonUniformBallot %v4u %scope %again
%a = OpCompositeExtract %u %votes 0
%b_hi = OpCompositeExtract %u %votes 1
%both = OpBitwiseOr %u %a %b_hi
%any = OpINotEqual %b %both %zero
%skip = OpLogicalNot %b %any
OpSelectionMerge %merge None
OpBranchConditional %skip %merge %body
%body = OpLabel
%active = OpSelect %u %selfP %one %zero
OpBranch %merge
%merge = OpLabel
%result = OpPhi %u %zero %entry %active %body
"""

NESTED = GATE.replace("%active = OpSelect %u %selfP %one %zero", """
%first = OpIEqual %b %idx %one
OpSelectionMerge %join None
OpBranchConditional %first %left %right
%left = OpLabel
%l = OpSelect %u %selfP %one %zero
OpBranch %join
%right = OpLabel
%r = OpSelect %u %selfP %scope %zero
OpBranch %join
%join = OpLabel
%active = OpPhi %u %l %left %r %right""").replace("%active %body", "%active %join")


def module(body):
    return f"""OpCapability Shader
OpCapability GroupNonUniform
OpCapability GroupNonUniformBallot
OpMemoryModel Logical GLSL450
OpEntryPoint Vertex %main "main" %index %position %lane
OpDecorate %index BuiltIn VertexIndex
OpDecorate %position BuiltIn Position
OpDecorate %lane BuiltIn SubgroupLocalInvocationId
%void = OpTypeVoid
%fn = OpTypeFunction %void
%u = OpTypeInt 32 0
%b = OpTypeBool
%f = OpTypeFloat 32
%v4u = OpTypeVector %u 4
%v4 = OpTypeVector %f 4
%in = OpTypePointer Input %u
%out = OpTypePointer Output %v4
%index = OpVariable %in Input
%position = OpVariable %out Output
%lane = OpVariable %in Input
%scope = OpConstant %u 3
%zero = OpConstant %u 0
%one = OpConstant %u 1
%threshold = OpConstant %u 19
%mask = OpConstant %u 31
%width = OpConstant %u 32
%true = OpConstantTrue %b
%z = OpConstant %f 0
%w = OpConstant %f 1
%main = OpFunction %void None %fn
%entry = OpLabel
%idx = OpLoad %u %index
%p = OpULessThan %b %idx %threshold
%vote = OpGroupNonUniformBallot %v4u %scope %p
%loP = OpCompositeExtract %u %vote 0
%hiP = OpCompositeExtract %u %vote 1
%all = OpGroupNonUniformBallot %v4u %scope %true
%loT = OpCompositeExtract %u %all 0
%hiT = OpCompositeExtract %u %all 1
{own_bit("P")}
{body}
{own_bit("T")}
%value = OpSelect %u %selfT %result %zero
%x = OpConvertUToF %f %value
%pos = OpCompositeConstruct %v4 %x %z %z %w
OpStore %position %pos
OpReturn
OpFunctionEnd
"""


def main(translator, assembler):
    validator = Path(assembler).with_name("spirv-val")

    def check(case, source, accept=False, mode="indexed-vertex"):
        with tempfile.TemporaryDirectory() as tmp:
            spv = Path(tmp) / (case + ".spv")
            msl, abi = spv.with_suffix(".metal"), spv.with_suffix(".json")
            assemble(assembler, source, spv)
            if validator.exists():
                subprocess.run([validator, "--target-env", "vulkan1.1", spv], check=True)
            original = spv.read_bytes()
            r = subprocess.run([translator, spv, mode, msl, abi, "--inline-precise", "--scalar-regions"],
                               capture_output=True)
            assert spv.read_bytes() == original, case
            if not accept:
                assert r.returncode == 1 and not msl.exists() and not abi.exists(), case
                if mode == "indexed-vertex":
                    assert b"unsupported_vertex_" in r.stderr, (case, r.stderr)
                return
            assert r.returncode == 0, (case, r.stderr)
            assert json.loads(abi.read_bytes())["entry_point"] == "vertex_main", case
            code = msl.read_text()
            assert all(s in code for s in ("vertex ", "vertex_main(", "[[position]]", "[[vertex_id]]", "< 19u")), code
            assert not any(s in code.lower() for s in ("kernel ", "simd_", "simdgroup", "subgroup", "ballot")), code
            return code[code.index("vertex vertex_main_out "):]

    direct = module("%result = OpSelect %u %selfP %one %zero")
    gated = module(GATE)
    # Reuse both original masks after intersecting them. The second
    # intersection is interleaved with extraction of a new ballot.
    combined = module("""
%loA = OpBitwiseAnd %u %loP %loT
%hiA = OpBitwiseAnd %u %hiP %hiT
%other = OpGroupNonUniformBallot %v4u %scope %selfP
%loB = OpCompositeExtract %u %other 0
%loC = OpBitwiseAnd %u %loA %loB
%hiB = OpCompositeExtract %u %other 1
%hiC = OpBitwiseAnd %u %hiA %hiB
""" + own_bit("C") + "%result = OpSelect %u %selfC %one %zero")
    check("intersection", combined, True)
    check("wrong_pair", combined.replace("%hiP %hiT", "%hiT %hiP"))
    check("wrong_half", combined.replace("%hiA %hiB", "%loA %hiB"))
    check("mask_escape", combined.replace("%f %value", "%f %loC"))
    check("mixed_op", combined.replace("OpBitwiseAnd %u %hiA", "OpBitwiseOr %u %hiA"))

    # A mixed wave can run the inner body for an inactive invocation. Its
    # result is safe only if every outer exit still selects the bypass.
    inner = re.sub(r"%(inverse|again|votes|a|b_hi|both|any|skip|merge|body|active|result|entry)\b",
                   r"%inner_\1", GATE).replace("%inner_entry", "%body").replace("%selfP", "%subset")
    inner = inner.replace("%inner_active = OpSelect %u %subset %one %zero",
                          "%inner_active = OpIAdd %u %one %one")
    nested = GATE.replace("%active = OpSelect %u %selfP %one %zero", """
%varying = OpIEqual %b %idx %one
%subset = OpLogicalAnd %b %selfP %true
""" + inner + """
%active = OpSelect %u %selfP %inner_result %zero""").replace("%active %body", "%active %inner_merge")
    check("nested_active", module(nested), True)
    check("nested_varying", module(nested.replace("%selfP %true", "%selfP %varying")))
    check("nested_escape", module(nested.replace("%selfP %inner_result", "%true %inner_result")))
    check("nested_write", module(nested.replace("%inner_active =",
          "%temp = OpCompositeConstruct %v4 %z %z %z %w\nOpStore %position %temp\n%inner_active =")))
    # A draw-wide bound controls both arms. Either all active lanes
    # read the same immutable element or all select the fallback.
    bounded = module(nested).replace("OpDecorate %index", """OpDecorate %arr ArrayStride 4
OpDecorate %block Block
OpMemberDecorate %block 0 Offset 0
OpDecorate %storage DescriptorSet 0
OpDecorate %storage Binding 0
OpDecorate %index""").replace("%index = OpVariable", """%arr = OpTypeRuntimeArray %u
%block = OpTypeStruct %arr
%buf = OpTypePointer StorageBuffer %block
%word_ptr = OpTypePointer StorageBuffer %u
%storage = OpVariable %buf StorageBuffer
%index = OpVariable""").replace("%subset = OpLogicalAnd %b %selfP %true", """
%len = OpArrayLength %u %storage 0
%in_range = OpULessThan %b %zero %len
OpSelectionMerge %end None
OpBranchConditional %in_range %read %empty
%read = OpLabel
%ptr = OpAccessChain %word_ptr %storage %zero %zero
%scalar = OpLoad %u %ptr
OpBranch %end
%empty = OpLabel
OpBranch %end
%end = OpLabel
%bound = OpPhi %u %scalar %read %zero %empty
%enabled = OpSGreaterThan %b %bound %zero
%subset = OpLogicalAnd %b %selfP %enabled""")
    bounded = bounded.replace("%zero %body %inner_active", "%zero %end %inner_active")
    check("nested_bound", bounded, True)
    check("varying_index", bounded.replace("%storage %zero %zero", "%storage %zero %idx"))
    check("varying_branch", bounded.replace("%in_range %read", "%varying %read"))
    check("varying_phi", bounded.replace("%zero %empty", "%idx %empty"))
    check("modified_buffer", bounded.replace("%vote =", """%out_ptr = OpAccessChain %word_ptr %storage %zero %zero
OpStore %out_ptr %idx
%vote ="""))
    # The same fallback must survive both arms of an inner selection.
    chain = GATE.replace("%active = OpSelect %u %selfP %one %zero", """
%sub = OpLogicalAnd %b %selfP %p
%base = OpSelect %u %selfP %one %zero
%active = OpSelect %u %sub %scope %base""")
    check("narrowed", module(chain), True)
    check("narrowed_leak", module(chain.replace("%sub %scope %base", "%sub %scope %one")))

    leaf = gated.replace("%main = OpFunction", """%four = OpConstant %u 4
%helper_type = OpTypeFunction %u
%main = OpFunction""").replace("%active = OpSelect %u %selfP %one", """%read = OpFunctionCall %u %helper
%active = OpSelect %u %selfP %read""") + """
%helper = OpFunction %u None %helper_type
%start = OpLabel
OpBranch %head
%head = OpLabel
%i = OpPhi %u %zero %start %next %latch
%more = OpULessThan %b %i %four
OpLoopMerge %done %latch DontUnroll
OpBranchConditional %more %work %done
%work = OpLabel
OpBranch %latch
%latch = OpLabel
%next = OpIAdd %u %i %one
OpBranch %head
%done = OpLabel
OpReturnValue %i
OpFunctionEnd
"""
    sample = gated.replace("OpDecorate %index", """OpDecorate %tex DescriptorSet 0
OpDecorate %tex Binding 3
OpDecorate %samp DescriptorSet 0
OpDecorate %samp Binding 57
OpDecorate %index""").replace("%main = OpFunction", """%v2 = OpTypeVector %f 2
%uv = OpConstantComposite %v2 %z %z
%image = OpTypeImage %f 2D 0 0 0 1 Unknown
%sampler = OpTypeSampler
%sampled = OpTypeSampledImage %image
%ip = OpTypePointer UniformConstant %image
%sp = OpTypePointer UniformConstant %sampler
%tex = OpVariable %ip UniformConstant
%samp = OpVariable %sp UniformConstant
%reader = OpTypeFunction %f
%main = OpFunction""").replace("%active = OpSelect %u %selfP %one", """
%fetched = OpFunctionCall %f %sample
%div = OpFDiv %f %fetched %w
%pos_test = OpFOrdGreaterThan %b %div %z
%choice = OpSelect %u %pos_test %scope %one
%active = OpSelect %u %selfP %choice""") + """
%sample = OpFunction %f None %reader
%sample_entry = OpLabel
%texture = OpLoad %image %tex
%filter = OpLoad %sampler %samp
%pair = OpSampledImage %sampled %texture %filter
%rgba = OpImageSampleExplicitLod %v4 %pair %uv Lod %z
%channel = OpCompositeExtract %f %rgba 0
OpReturnValue %channel
OpFunctionEnd
"""
    check("explicit_sample", sample, True)
    check("sample_grad", sample.replace("Lod %z", "Grad %uv %uv"))
    check("bounded_leaf", leaf, True)
    check("no_progress", leaf.replace("%i %one", "%i %zero"))
    check("wrong_condition", leaf.replace("%more %work", "%true %work"))
    check("leaf_write", leaf.replace("%work = OpLabel", """%work = OpLabel
%extra = OpCompositeConstruct %v4 %z %z %z %w
OpStore %position %extra"""))
    check("ordinary_vertex", direct, mode="vertex")
    check("extended_vote", direct.replace("OpMemoryModel", 'OpExtension "SPV_AMD_shader_ballot"\n'
                                         '%amd = OpExtInstImport "SPV_AMD_shader_ballot"\nOpMemoryModel'))
    for barrier in ("OpControlBarrier %scope %scope %zero", "OpMemoryBarrier %scope %semantics"):
        source = direct.replace("%main = OpFunction", "%semantics = OpConstant %u 72\n%main = OpFunction")
        check(barrier.split()[0], source.replace("%vote =", barrier + "\n%vote ="))
    # A shuffle from the upper half can have no explicit lane input.
    shuffle = (direct[:direct.index("%vote =")] + "%value = OpGroupNonUniformShuffle %u %scope %idx %threshold\n"
               + direct[direct.index("%x ="):])
    check("shuffle", shuffle.replace("GroupNonUniformBallot", "GroupNonUniformShuffle")
          .replace("%position %lane", "%position").replace("OpDecorate %lane BuiltIn SubgroupLocalInvocationId", "")
          .replace("%lane = OpVariable %in Input", "").replace("%u 19", "%u 40"))
    check("raw_lane", Path(__file__).with_name("vertex_lane.spvasm").read_text())
    check("missing_high", gated.replace("%hiP = OpCompositeExtract %u %vote 1", "")
          .replace("%loP %hiP", "%loP %zero"))
    check("mixed_words", gated.replace("%loP %hiP", "%loP %hiT").replace("%loT %hiT", "%loT %hiP"))
    for case, old, new in (
        ("low_only", "%loP %hiP", "%loP %loP"),
        ("swapped", "%loP %hiP", "%hiP %loP"),
        ("wrong_shift", "%wordP %shiftP", "%wordP %one"),
        ("wrong_mask", "%idT %mask", "%idT %threshold"),
        ("exposed_lane", "%f %value", "%f %idP"),
        ("exposed_word", "%f %value", "%f %hiT"),
        ("exposed_vote", "%selfT %result", "%any %result"),
        ("volatile_load", "%body = OpLabel", "%body = OpLabel\n%unused = OpLoad %u %index Volatile"),
        ("wrong_default", "%zero %entry", "%one %entry"),
        ("unguarded", "%selfP %one %zero", "%true %one %zero"),
    ):
        assert gated.count(old) == 1, case
        check(case, gated.replace(old, new))
    check("side_effect", gated.replace("%position %lane", "%position %lane %extra")
          .replace("%void =", "OpDecorate %extra Location 0\n%void =")
          .replace("%index =", "%extra = OpVariable %out Output\n%index =")
          .replace("OpBranch %merge", "%write = OpCompositeConstruct %v4 %w %w %w %w\n"
                                    "OpStore %extra %write\nOpBranch %merge"))
    check("wrong_arm", module(NESTED.replace("%scope %zero", "%scope %one")))
    for case, source in (("direct", direct), ("masked", gated), ("nested", module(NESTED))):
        # Compare the entire emitted vertex function to a scalar control.
        # Unused placeholders preserve SPIRV-Cross's numbering of local IDs.
        scalar = re.sub(r"OpGroupNonUniformBallot .*", "OpUndef %v4u", source)
        scalar = (scalar.replace("OpLoad %u %lane", "OpUndef %u")
                  .replace("OpINotEqual %b %bitP %zero", "OpCopyObject %b %p")
                  .replace("OpINotEqual %b %bitT %zero", "OpCopyObject %b %true")
                  .replace("OpINotEqual %b %both %zero", "OpCopyObject %b %again"))
        assert check(case, source, True) == check(case + "_scalar", scalar, True, "vertex"), case


if __name__ == "__main__":
    main(*sys.argv[1:])
