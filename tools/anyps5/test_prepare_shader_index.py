import json
from pathlib import Path
import tempfile
import unittest

from prepare_shader_index import json_bytes, prepare, sha


class PreparedIndexTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.base = Path(temp.name).resolve()
        self.store = self.base / "store"
        self.store.mkdir(mode=0o700)
        self.first = self.source("first")
        self.second = self.source("second")
        original = dict(version=2, sources=[dict(frame_directory=str(self.first), keys=["a" * 64])])
        (self.base / "index.json").write_text(json.dumps(original))
        self.record = self.store / ("b" * 64)
        self.record.write_text(sha((self.second / "pack/pack.json").read_bytes()) + "\n" + str(self.second))

    def source(self, name):
        directory = self.base / name
        (directory / "pack").mkdir(parents=True)
        toolchain = {"compiler": name}
        pack = dict(toolchain=toolchain, toolchain_sha256=sha(json_bytes(toolchain)))
        (directory / "pack/pack.json").write_bytes(json_bytes(pack))
        return directory

    def test_exact_priority_and_compiler_scope(self):
        (self.store / ("alias-" + "d" * 64)).write_text("not a source")
        (self.store / ("a" * 64)).write_text(self.record.read_text())
        doc = prepare(self.base, [self.store], self.second)
        self.assertEqual([s["keys"] for s in doc["sources"]], [["a" * 64], ["b" * 64]])
        self.assertEqual([s["share_ranges"] for s in doc["sources"]], [False, True])
        self.assertEqual(doc["sources"][1]["pack_sha256"], self.record.read_text()[:64])

    def test_changed_pack(self):
        self.record.write_text("0" * 64 + "\n" + str(self.second))
        with self.assertRaisesRegex(ValueError, "changed shader pack"):
            prepare(self.base, [self.store], self.second)

    def test_invalid_toolchain(self):
        (self.first / "pack/pack.json").write_text('{"toolchain": {}, "toolchain_sha256": "bad"}')
        with self.assertRaisesRegex(ValueError, "toolchain identity"):
            prepare(self.base, [self.store], self.second)

    def test_private_store_only(self):
        self.store.chmod(0o755)
        with self.assertRaisesRegex(ValueError, "private shader store"):
            prepare(self.base, [self.store], self.second)
