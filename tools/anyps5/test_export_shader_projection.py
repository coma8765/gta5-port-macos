"""Exercise the socket worker and pack verifier without a guest or proprietary tools."""

from collections import Counter
from contextlib import ExitStack
import json
import os
from pathlib import Path
import tempfile
import unittest

from frame_manifest import sha
from live_export_fixture import install, submit, worker
from test_frame_export import submission


class WorkerTest(unittest.TestCase):
    def setUp(self):
        self.context = ExitStack()
        self.addCleanup(self.context.close)
        self.start()

    def start(self):
        self.root = Path(self.context.enter_context(tempfile.TemporaryDirectory())).resolve()
        self.work = self.root / "exporter"
        self.metal = install(self.work)
        self.channel = self.context.enter_context(worker(self.work, self.metal))

    def request(self, seq, *, projected=False, capacity=6, color=0, fault=""):
        data = submission(seq, capacity, color, omit_vertices=fault == "omitted")
        (self.metal / "fault").write_text(fault)
        frame, reply = submit(self.channel, self.root, data, projected, fault)
        log = (frame / "shader-export.log").read_text()
        self.assertEqual(reply, b"N" if fault else b"Y", log)
        if fault:
            for name in ("export", "pack"):
                self.assertFalse(os.path.lexists(frame / name))
            return log
        self.assertRegex(log, r"(?m)^RT_SHADER_TIMING guest_export_us=\d+$")
        self.assertRegex(log, r"(?m)^RT_SHADER_TIMING compile_us=\d+$")
        self.assertFalse((frame / "draw70-storage-proof.json").exists())
        self.assertEqual((frame / "registration.json").exists(), not projected)
        pack = json.loads((frame / "pack/pack.json").read_bytes())
        self.assertEqual(pack["capture_sha256"], sha(data))
        self.assertEqual(pack["translated_pairs"], 2)
        self.assertEqual(pack["unique_linked_libraries"], 1)
        a, b = pack["draws"]
        self.assertEqual(a["pair_id"], b["pair_id"])
        self.assertLess(a["packet_word_offset"], b["packet_word_offset"])
        for row in (a, b):
            reflection = json.loads((frame / "export" / row["vertex"]["reflection_path"]).read_bytes())
            self.assertEqual(reflection["bindings"][0]["guest_descriptor"][2], capacity)
            self.assertEqual(reflection["draw"]["packet_word_offset"], row["packet_word_offset"])
        return pack

    def calls(self):
        return Counter((self.metal / "calls").read_text().splitlines())

    def test_reuse_with_fresh_bindings_and_toolchain_change(self):
        first = self.request(1)
        changed = self.request(2, projected=True, capacity=7)
        self.assertNotEqual(first["draws"][0]["vertex"]["request_sha256"],
                            changed["draws"][0]["vertex"]["request_sha256"])
        self.assertEqual(self.calls()["translate_stage run"], 2)
        self.assertEqual(self.calls()["metallib run"], 1)
        self.request(3, color=1)
        self.assertEqual(self.calls()["headers run"], 1)
        self.assertEqual(self.calls()["translate_stage run"], 3)
        self.assertEqual(self.calls()["metallib run"], 2)
        with (self.work / "metal-build/translate_stage").open("a") as tool:
            tool.write("# updated translator\n")
        updated = self.request(4)
        self.assertNotEqual(first["toolchain_sha256"], updated["toolchain_sha256"])
        self.assertEqual(self.calls()["headers run"], 2)
        self.assertEqual(self.calls()["translate_stage run"], 5)
        self.assertEqual(self.calls()["metallib run"], 3)
        self.start()
        self.assertEqual(changed, self.request(2, projected=True, capacity=7))

    def test_failed_verification_does_not_seed_the_cache(self):
        log = self.request(1, fault="symbols")
        self.assertIn("missing Metal entry point", log)
        self.assertRegex(log, r"(?m)^RT_SHADER_TIMING compile_us=\d+$")
        self.request(2)
        self.assertEqual(self.calls()["translate_stage run"], 4)
        self.assertEqual(self.calls()["metallib run"], 2)

    def test_failures_do_not_publish_or_break_recovery(self):
        self.request(1, projected=True)
        failures = dict(digest="capture_digest_mismatch", receipt="live_registration_mismatch",
                        binding="missing_producer_descriptor", order="draw_packet_mismatch",
                        stage="stage_entry_mismatch", descriptor="invalid_guest_descriptor",
                        range="missing_guest_buffer_range", unbounded="missing_storage_diagnostic",
                        pair="translation_pair_identity_mismatch", reflection="reflection_draw_mismatch",
                        incomplete="input_artifact_not_regular", symbols="missing Metal entry point",
                        foreign="unexpected_existing_output")
        for seq, (fault, reason) in enumerate(failures.items(), 2):
            with self.subTest(fault=fault):
                self.assertIn(reason, self.request(seq, fault=fault))
        for seq, tool in enumerate(("spirv-val", "air-validate"), 15):
            self.assertIn(tool, self.request(seq, fault=tool))
        log = self.request(19, projected=True, fault="sequence")
        self.assertIn("wrong_live_capture_sequence", log)
        self.assertNotIn("RT_SHADER_TIMING", log)
        for seq, fault in enumerate(("proof", "omitted"), 21):
            self.assertIn("projection_requires_full_capture", self.request(seq, projected=True, fault=fault))
            self.request(seq)


if __name__ == "__main__":
    unittest.main()
