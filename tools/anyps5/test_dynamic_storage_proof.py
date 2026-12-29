import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from archive_fixture import submission
from frame_manifest import capture_draws, sha
from prove_dynamic_storage import module_bounds, prepare_proof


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


class LiveProofTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.capture = root / "frame.ps5s"
        self.manifest = root / "frame.json"
        self.pack = root / "pack.json"
        data = submission(bytes(4), bytes(4), bytes(32), origin=2)
        self.capture.write_bytes(data)
        _, [(offset, count, first, _, entry, _)] = capture_draws(data)
        draw = dict(packet_word_offset=offset, first_vertex=first, vertex_count=count)
        module = bytes(4)
        (root / "fragment.spv").write_bytes(module)
        binding = dict(set=0, binding=65, role=0, kind=1, count=2,
                       guest_descriptor=[0x60000, 16 << 16, 1, 0, 0x50000, 16 << 16, 2, 0],
                       buffer_read=[True, True], buffer_read_bound=[4, 0], buffer_extent=[4, 16],
                       buffer_written=[False, False], buffer_atomic=[False, False])
        reflection = dict(version=2, stage="fragment", entry_point="main", guest_entry=entry,
                          spirv_sha256=sha(module), spirv_words=1, capture_sha256=sha(data),
                          draw=dict(queue=1, sequence=1, **draw), bindings=[binding],
                          bda_abi_version=0, runtime_abi_version=14, memory_offset_dword=0,
                          push_constants=[0] * 4, push_constant_offset_bytes=0)
        sidecar = json.dumps(reflection).encode()
        (root / "fragment.json").write_bytes(sidecar)
        diagnostic = dict(stage="fragment_static_buffer", reason="unbounded_buffer_read",
                          guest_address=0x50000, bytes=0)
        fragment = dict(guest_entry=entry, module="fragment.spv", module_sha256=sha(module),
                        reflection="fragment.json")
        row = dict(**draw, ordinal=1, fragment=fragment, status="blocked_inputs",
                   missing_or_unsupported_inputs=[diagnostic])
        self.frame = dict(version=1, compiler_revision="7251c7a862859da6026950850db2287ae027ba14",
                          spirv_target="vulkan1.1", capture_sha256=sha(data), queue=1, sequence=1, draws=[row])
        remap = dict(resources=[dict(set=0, binding=65, needs_byte_size=True, element_indices=[1, 2])],
                     buffer_size_table=dict(metal_index=25, uint_indices=[1, 2]))
        self.fragment = dict(module_sha256=sha(module), reflection_sha256=sha(sidecar), binding_remap=remap)
        self.packed = dict(capture_sha256=sha(data), source_frame_sha256=sha(json.dumps(self.frame).encode()),
                           queue=1, sequence=1, draws=[dict(**draw, fragment=self.fragment)])

    def prepare(self, projected=False):
        self.manifest.write_text(json.dumps(self.frame))
        self.pack.write_text(json.dumps(self.packed))
        with patch("prove_dynamic_storage.subprocess.run") as run:
            run.return_value.stdout = GUARDED.encode()
            return prepare_proof(self.capture, self.manifest, self.pack, "spirv-val", "spirv-dis",
                                 projected=projected)

    def test_full_proof_uses_current_packet_only(self):
        proof = self.prepare()
        self.assertEqual(proof["draw"]["packet_word_offset"], self.frame["draws"][0]["packet_word_offset"])
        self.assertEqual((proof["array_element"], proof["range_bytes"], proof["guarded_loads"]), (1, 32, 1))
        with self.assertRaisesRegex(ValueError, "projection_requires_full_capture"):
            self.prepare(projected=True)
        self.frame["draws"] *= 2
        with self.assertRaisesRegex(ValueError, "multiple_blocked_draws"):
            self.prepare()

    def test_rejects_descriptor_not_active_in_draw(self):
        data = submission(bytes(4), bytes(4), bytes(32), origin=2, control=0)
        self.capture.write_bytes(data)
        self.frame["capture_sha256"] = sha(data)
        path = self.capture.parent / "fragment.json"
        path.write_text(json.dumps(json.loads(path.read_bytes()) | {"capture_sha256": sha(data)}))
        with self.assertRaisesRegex(ValueError, "live_storage_descriptor_mismatch"):
            self.prepare()

    def test_an_unrelated_diagnostic_cannot_be_proved(self):
        self.frame["draws"][0]["missing_or_unsupported_inputs"][0]["stage"] = "vertex_payload"
        with self.assertRaisesRegex(ValueError, "unsupported_draw_diagnostic"):
            self.prepare()

    def test_rejects_foreign_or_rewritten_fragment_and_missing_size_binding(self):
        for change, reason in (({"reflection_sha256": "0" * 64}, "storage_proof_pack_mismatch"),
                               ({"translated_spirv_path": "other.spv"}, "requires_original_module"),
                               ({"binding_remap": {"buffer_size_table": None}}, "size_binding_mismatch")):
            with self.subTest(reason=reason), patch.dict(self.fragment, change):
                with self.assertRaisesRegex(ValueError, reason):
                    self.prepare()


if __name__ == "__main__":
    unittest.main()
