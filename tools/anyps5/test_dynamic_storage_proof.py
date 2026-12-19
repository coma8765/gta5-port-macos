import unittest

from prove_dynamic_storage import module_bounds


GUARDED = """
OpCapability Shader
OpDecorate %buffers DescriptorSet 0
OpDecorate %buffers Binding 65
OpDecorate %words ArrayStride 4
OpDecorate %view Block
OpMemberDecorate %view 0 Offset 0
%uint = OpTypeInt 32 0
%bool = OpTypeBool
%active = OpConstantTrue %bool
%zero = OpConstant %uint 0
%one = OpConstant %uint 1
%two = OpConstant %uint 2
%index = OpConstant %uint 3
%other_index = OpConstant %uint 4
%words = OpTypeRuntimeArray %uint
%view = OpTypeStruct %words
%views = OpTypeArray %view %two
%views_ptr = OpTypePointer StorageBuffer %views
%view_ptr = OpTypePointer StorageBuffer %view
%word_ptr = OpTypePointer StorageBuffer %uint
%buffers = OpVariable %views_ptr StorageBuffer
%entry = OpLabel
%handle = OpAccessChain %view_ptr %buffers %one
%other = OpAccessChain %view_ptr %buffers %zero
%length = OpArrayLength %uint %handle 0
%other_length = OpArrayLength %uint %other 0
%in_range = OpULessThan %bool %index %length
%guard = OpLogicalAnd %bool %active %in_range
OpBranchConditional %guard %load %skip
%load = OpLabel
%word = OpAccessChain %word_ptr %handle %zero %index
%value = OpLoad %uint %word
OpBranch %skip
%skip = OpLabel
OpReturn
"""


class ModuleBoundsTest(unittest.TestCase):
    def check(self, text):
        return module_bounds(text, 0, 65, 1, 2)

    def test_accepts_same_view_unsigned_guard(self):
        self.assertEqual(self.check(GUARDED), 1)

    def test_rejects_wrong_view_or_index(self):
        for text in (
            GUARDED.replace("%index %length", "%index %other_length"),
            GUARDED.replace("%index %length", "%other_index %length"),
            GUARDED.replace("OpULessThan", "OpSLessThan"),
        ):
            with self.subTest(text=text):
                with self.assertRaisesRegex(ValueError, "matching_true_guard"):
                    self.check(text)

    def test_rejects_false_edge_and_bypass(self):
        for text in (
            GUARDED.replace("%guard %load %skip", "%guard %skip %load"),
            GUARDED + "%bypass = OpLabel\nOpBranch %load\n",
        ):
            with self.subTest(text=text):
                with self.assertRaisesRegex(ValueError, "matching_true_guard"):
                    self.check(text)

    def test_rejects_escaped_word_pointer_and_wrong_stride(self):
        escaped = GUARDED.replace("OpLoad %uint %word", "OpCopyObject %word_ptr %word")
        with self.assertRaisesRegex(ValueError, "storage_word_pointer_escape"):
            self.check(escaped)
        with self.assertRaisesRegex(ValueError, "unsupported_storage_layout"):
            self.check(GUARDED.replace("ArrayStride 4", "ArrayStride 8"))


if __name__ == "__main__":
    unittest.main()
