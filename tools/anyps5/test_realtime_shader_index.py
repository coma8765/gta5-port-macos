import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from realtime_shader_index import index


class RealtimeShaderIndexTest(unittest.TestCase):
    @staticmethod
    def source(root, sequence, variant):
        directory = root.resolve() / str(sequence)
        directory.mkdir()
        (directory / "accepted").touch()
        (directory / "frame.ps5s").touch()
        (directory / "export").mkdir()
        (directory / "pack").mkdir()
        manifest = {"draws": [{"packet_word_offset": 7,
                                **{stage: {"request_sha256": stage, "module_sha256": variant}
                                   for stage in ("vertex", "fragment")}}]}
        (directory / "export/frame.json").write_text(json.dumps(manifest))
        pack = {"draws": [{"packet_word_offset": 7, "status": "translated"}]}
        (directory / "pack/pack.json").write_text(json.dumps(pack))
        return directory

    def test_uses_first_source_for_a_repeated_variant(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            first = self.source(root, 1, "a")
            second = self.source(root, 2, "a")
            key = "1" * 64
            stdout = "".join(f"frame {path}/frame.ps5s\n7 {key}\n" for path in (first, second))
            with patch("realtime_shader_index.subprocess.run",
                       return_value=subprocess.CompletedProcess([], 0, stdout)):
                result = index("keys", [first, second])
            self.assertEqual(result["sources"], [{"frame_directory": str(first.resolve()), "keys": [key]}])

    def test_rejects_two_modules_for_one_key(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            first = self.source(root, 1, "a")
            second = self.source(root, 2, "b")
            key = "1" * 64
            stdout = "".join(f"frame {path}/frame.ps5s\n7 {key}\n" for path in (first, second))
            with patch("realtime_shader_index.subprocess.run",
                       return_value=subprocess.CompletedProcess([], 0, stdout)):
                with self.assertRaisesRegex(ValueError, "ambiguous shader variant"):
                    index("keys", [first, second])

    def test_rejects_an_incomplete_capture_scan(self):
        with tempfile.TemporaryDirectory() as directory:
            first = self.source(Path(directory), 1, "a")
            stdout = f"frame {first}/frame.ps5s\n"
            with patch("realtime_shader_index.subprocess.run",
                       return_value=subprocess.CompletedProcess([], 0, stdout)):
                with self.assertRaisesRegex(ValueError, "incomplete shader scan"):
                    index("keys", [first])


if __name__ == "__main__":
    unittest.main()
