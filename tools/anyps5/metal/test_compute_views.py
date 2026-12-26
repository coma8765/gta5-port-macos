"""Exercise two storage array views without a GPU or a game capture."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

module = """
OpCapability Shader
OpCapability StorageBuffer8BitAccess
OpExtension "SPV_KHR_8bit_storage"
OpMemoryModel Logical GLSL450
OpEntryPoint GLCompute %main "main"
OpExecutionMode %main LocalSize 1 1 1
OpDecorate %words ArrayStride 4
OpDecorate %bytes ArrayStride 1
OpMemberDecorate %w 0 Offset 0
OpMemberDecorate %b 0 Offset 0
OpDecorate %w Block
OpDecorate %b Block
OpDecorate %src DescriptorSet 0
OpDecorate %dst DescriptorSet 0
OpDecorate %src Binding 7
OpDecorate %dst Binding 7
%void = OpTypeVoid
%fn = OpTypeFunction %void
%uint = OpTypeInt 32 0
%uchar = OpTypeInt 8 0
%zero = OpConstant %uint 0
%one = OpConstant %uint 1
%two = OpConstant %uint 2
%three = OpConstant %uint 3
%words = OpTypeRuntimeArray %uint
%bytes = OpTypeRuntimeArray %uchar
%w = OpTypeStruct %words
%b = OpTypeStruct %bytes
%wa = OpTypeArray %w %two
%ba = OpTypeArray %b %two
%wt = OpTypePointer StorageBuffer %wa
%bt = OpTypePointer StorageBuffer %ba
%wp = OpTypePointer StorageBuffer %uint
%bp = OpTypePointer StorageBuffer %uchar
%src = OpVariable %bt StorageBuffer
%dst = OpVariable %wt StorageBuffer
%main = OpFunction %void None %fn
%entry = OpLabel
%a = OpAccessChain %bp %src %zero %zero %zero
%x = OpLoad %uchar %a
%y = OpUConvert %uint %x
%z = OpAccessChain %wp %dst %one %zero %zero
OpStore %z %y
OpReturn
OpFunctionEnd
"""


def check(translator, tools, root, source, reason=None):
    spv = root / "grid.spv"
    abi = root / "grid.json"
    msl = root / "grid.metal"
    subprocess.run([tools / "spirv-as", "--target-env", "vulkan1.1", "-o", spv],
                   input=source, text=True, check=True)
    subprocess.run([tools / "spirv-val", "--target-env", "vulkan1.1", spv], check=True)
    result = subprocess.run([translator, spv, "compute", msl, abi], capture_output=True, text=True)
    if reason:
        assert result.returncode and reason in result.stderr, result.stderr
        return
    result.check_returncode()
    reflection = json.loads(abi.read_text())
    if "OpArrayLength" in source:
        assert reflection["buffer_size_table_index"] == 30
    resources = reflection["resources"]
    assert len(resources) == 2
    slots = set()
    for r in resources:
        assert (r["set"], r["binding"], r["count"]) == (0, 7, 2)
        slots.update(range(r["metal_index"], r["metal_index"] + 2))
    assert len(slots) == 4
    assert all(f"[[buffer({i})]]" in msl.read_text() for i in slots)


if __name__ == "__main__":
    sized = module.replace("%wp =", "%block = OpTypePointer StorageBuffer %w\n%wp =").replace(
        "OpStore %z %y", "%ptr = OpAccessChain %block %dst %one\n"
        "%len = OpArrayLength %uint %ptr 0\n%sum = OpIAdd %uint %y %len\nOpStore %z %sum")
    collision = sized.replace("%uint 2", "%uint 15").replace(
        "OpDecorate %words", "OpDecorate %extra DescriptorSet 0\n"
        "OpDecorate %extra Binding 8\nOpDecorate %words").replace(
        "%main = OpFunction", "%extra = OpVariable %block StorageBuffer\n%main = OpFunction").replace(
        "OpStore %z %sum", "OpStore %z %sum\n%last = OpAccessChain %wp %extra %zero %zero\nOpStore %last %sum")
    for source, reason in (
        (module, None),
        (sized, None),
        (collision, "compute_buffer_slot_collision"),
        (module.replace("%b %two", "%b %three"), "unsupported_compute_buffer_alias"),
        (module.replace("%uint 2", "%uint 16"), "compute_buffer_slot_overflow"),
    ):
        with tempfile.TemporaryDirectory() as tmp:
            check(sys.argv[1], Path(sys.argv[2]), Path(tmp), source, reason)
