"""Exercise the pinned compiler with a generated two-draw capture only."""

import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zlib

import indexed_pack as exporter


fixture = compiler = translator = validator = None


class WindowReceipt(unittest.TestCase):
    def test_stale_link(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            data = b"frame"
            link = bytes(56)
            args = SimpleNamespace(capture=root/"frame", output=root/"result",
                                   terminal=root/"link", sha256=exporter.sha(data),
                                   terminal_sha256=exporter.sha(link))
            args.capture.write_bytes(data)
            args.terminal.write_bytes(link[:-1]+b"x")
            with self.assertRaisesRegex(ValueError, "invalid_indexed_compiler_tail"):
                exporter.pack(args)
            self.assertFalse(args.output.exists())

    def test_global_selection(self):
        words = [0xc0042700, 3, 0x12000, 0, 3, 0]*257 + [0xc0021018, 1, 0, 0]
        data = struct.pack("<4sIIII12xQI", b"PS5S", 1, 2, 1, 5, 0x4000, len(words))
        data += struct.pack(f"<{len(words)}I", *words)
        data += struct.pack("<I", zlib.crc32(data))
        with self.assertRaisesRegex(ValueError, "invalid_indexed_count"):
            exporter.identities(data)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            wire = struct.pack("<4sII44x", b"ICW1", 256, 1536)
            args = SimpleNamespace(capture=root/"frame", output=root/"result", window=root/"wire",
                                   sha256=exporter.sha(data), window_sha256=exporter.sha(wire),
                                   receipt_fd=3, translate_stage="stage")
            args.capture.write_bytes(data)
            args.window.write_bytes(wire)
            with patch.object(exporter, "run", return_value=exporter.CROSS_REVISION), \
                    patch.object(exporter, "build_pair", return_value=b"x"*32) as compile_pair:
                reply = exporter.pack(args)
                self.assertEqual(reply, struct.pack("<4s32s32sII32s", b"IPW1", bytes.fromhex(args.sha256),
                                 bytes.fromhex(args.window_sha256), 256, 1536, b"x"*32))
                compile_pair.assert_called_once()
                self.assertEqual(compile_pair.call_args.args[3]["ordinal"], 256)
                args.output = root/"rejected"
                args.window.write_bytes(wire[:-1]+b"x")
                with self.assertRaisesRegex(ValueError, "indexed_window_mismatch"):
                    exporter.pack(args)
                self.assertFalse(args.output.exists())


class IndexedPack(unittest.TestCase):
    def setUp(self):
        if not fixture:
            self.skipTest("run with the pinned fixture and compiler binaries through CTest")
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.frame = self.root / "frame.ps5s"
        subprocess.run([fixture, "--write-synthetic", self.frame], check=True)
        self.data = self.frame.read_bytes()
        self.digest = exporter.sha(self.data)
        self.draws = exporter.identities(self.data)
        self.env = dict(os.environ, ANYPS5_SHADER_CACHE_DIR=str(self.root / "cache"))
        self.env.pop("ANYPS5_NO_SHADER_CACHE", None)

    def compile_pair(self, ordinal, name, error=None):
        pair = self.root / name
        result = subprocess.run([compiler, "--indexed-pair", self.frame, str(ordinal), pair],
                                env=self.env, capture_output=True, text=True)
        if error:
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(error, result.stderr)
            self.assertFalse(pair.exists())
        else:
            self.assertEqual(result.returncode, 0, result.stderr)
        return pair

    def test_terminal_restore(self):
        count, = struct.unpack_from("<I", self.data, 40)
        words = list(struct.unpack_from(f"<{count}I", self.data, 44))
        split = count - 47 - 8
        child = 0x1000000
        restore = [0xc00c7600, 0x240] + [0]*12 + [0xc0017600, 12, 3]
        words[split:split] = restore
        for j in (14, 20, 28, 31):
            words[split+len(restore)+j] = child + 4*(len(restore)+1)
        words[-8:-8] = [0xc0064900, 0x528, 0x60000000, 0xe000, 0, 0, 0, 0]
        data = self.data[:40] + struct.pack(f"<I{len(words)}I", len(words), *words)
        data += self.data[44+4*count:-4]
        data += struct.pack("<I", zlib.crc32(data))
        self.frame.write_bytes(data)
        self.assertEqual(exporter.identities(data), self.draws)
        tail = self.root / "terminal.bin"
        for address, valid in [(child+256, False), (child, True)]:
            tail.write_bytes(struct.pack("<14I", 0xc00c3f00, 1, 0, 0, 0, 0, 0, 0,
                                         address, 0, len(words)-split, 0, 0, 0))
            output = self.root / "tail"
            result = subprocess.run([compiler, "--indexed-tail", self.frame, "1", output, tail],
                                    env=self.env, capture_output=True)
            self.assertEqual(result.returncode == 0, valid, result.stderr)
            self.assertEqual(output.exists(), valid)
        if translator and validator:
            args = SimpleNamespace(first_draw=compiler, translate_stage=translator, spirv_val=validator,
                                   terminal=tail, sha256=exporter.sha(data))
            pin = exporter.build_pair(args, self.frame, self.root / "pair", self.draws[1])
            self.assertEqual(len(pin), 32)

    def test_resumed_barrier(self):
        # Keep the generated graphics stages and their inputs. Insert a
        # delayed launch between the original two indexed draws.
        base, count = struct.unpack_from("<QI", self.data, 32)
        original = list(struct.unpack_from(f"<{count}I", self.data, 44))
        first, second = [d["packet_word_offset"] for d in self.draws]
        table = [0x20c, 0x140, 0x20d, 0, 0x212, 9, 0x213, 0xb9c, 0x207, 8,
                 0x208, 8, 0x209, 1, 0x204, 0, 0x205, 0, 0x206, 0]
        bank = [0xc00e7600, 0x240] + [1]*8 + [0, 0, 0xc0031500, 0, 0x13000, 0]
        events = original[first+5:first+13]
        scratch = original[first+13:second]
        words = original[:first+5] + [0xc0036300, 0x10000, 0, 0x80000000, 10] + bank + events
        cut = len(words)
        words += [0xc0036300, 0, 0, 0x80000000, 0] + bank
        words += [0xc01e7600, 0xc, 33, 44] + [0xc0033500]*28
        words += [0xc0087600, 0x8c, 0x6000, 0, 0x8000, 0] + [0xc00c3f00]*4
        nop = len(words)
        words += scratch + bank[:10] + [0x12000, 16 << 16, 3, 0x4dfac] + bank[14:]
        grid = len(words)
        words += [0xc0031500, 16, 16, 1, 0x41]
        later = len(words)
        words += original[second:]
        self.assertEqual(grid - cut, 126)
        child = 0x1000000
        tail = self.root / "link.bin"
        link = [0xc00c3f00, 1, 0, 0, 0, 0, 0, 0, child, 0, len(words)-cut, 0, 0, 0]

        def frame(linked, registers=table, mutate=None, alias=False):
            w = words.copy()
            for at in (nop, later+13):
                label = child + 4*(at-cut+1) if linked else base + 4*(at+1)
                for j in (14, 20, 28, 31):
                    w[at+j] = label
            if mutate:
                w[mutate[0]] = mutate[1]
            data = bytearray(self.data[:40])
            resources, = struct.unpack_from("<I", data, 28)
            struct.pack_into("<I", data, 28, resources + 3 + alias)
            data += struct.pack(f"<I{len(w)}I", len(w), *w) + self.data[44+count*4:-4]
            data += struct.pack("<QI20I", 0x10000, 80, *registers)
            data += struct.pack("<QI48xQI32x", 0x12000, 48, 0x13000, 32)
            if alias:
                data += struct.pack("<QII", child+8, 4, 0)
            data += struct.pack("<I", zlib.crc32(data))
            self.frame.write_bytes(data)
            return data

        def compile_linked(ordinal, name, valid, jump=link):
            tail.write_bytes(struct.pack("<14I", *jump))
            out = self.root / name
            result = subprocess.run([compiler, "--indexed-tail", self.frame, str(ordinal), out, tail],
                                    env=self.env, capture_output=True)
            self.assertEqual(result.returncode == 0, valid, result.stderr)
            self.assertEqual(out.exists(), valid)
            return out

        control = frame(False)
        pairs = [self.compile_pair(i, f"control{i}") for i in range(2)]
        data = frame(True)
        draws = exporter.identities(data)
        self.assertEqual(draws, exporter.identities(control))
        self.assertEqual([d["packet_word_offset"] for d in draws], [first, later])
        for i, draw in enumerate(draws):
            out = compile_linked(i, f"child{i}", True)
            for stage in exporter.STAGES:
                spv = (out / (stage + ".spv")).read_bytes()
                self.assertEqual(spv, (pairs[i] / (stage + ".spv")).read_bytes())
                module = json.loads((out / (stage + ".json")).read_text())
                exporter.check_module(module, stage, draw, exporter.sha(data), spv)
        if translator and validator:
            args = SimpleNamespace(capture=self.frame, output=self.root/"pack", first_draw=compiler,
                                   translate_stage=translator, spirv_val=validator, sha256=exporter.sha(data),
                                   terminal=tail, terminal_sha256=exporter.sha(tail.read_bytes()))
            receipt = exporter.pack(args)
            self.assertEqual([struct.unpack_from("<II", receipt, j) for j in (40, 80)],
                             [(0, first), (1, later)])

        # Fail even when selecting the parent. No compiler output may escape.
        for at, value in [(cut+3, 0), (cut+22, 0x2b), (grid-4, 2), (grid-6, 0),
                          (later+13+14, base + 4*(later+14)), (grid+4, 0)]:
            frame(True, mutate=(at, value))
            compile_linked(0, "rejected", False)
        frame(True, registers=[0x20a, 0, 0x20b, 0] + table[4:])
        compile_linked(0, "missing-program", False)
        frame(True, alias=True)
        compile_linked(0, "alias", False)
        frame(True)
        for at, value in [(1, 0), (8, child+128), (10, len(words)-nop-10)]:
            bad = link.copy()
            bad[at] = value
            compile_linked(0, "wrong-link", False, bad)

    def test_window_export(self):
        if not translator or not validator:
            self.skipTest("requires indexed export tools")
        context = self.root / "context"
        subprocess.run([fixture, "--write-window", self.frame, context], check=True)
        capture_hash = exporter.sha(self.frame.read_bytes())
        state_hash = exporter.sha(context.read_bytes())
        out = self.root / "window"
        r, w = os.pipe()
        with os.fdopen(r, "rb") as reader:
            try:
                subprocess.run([sys.executable, "-B", exporter.__file__, self.frame, out,
                                "--first-draw", compiler, "--translate-stage", translator,
                                "--spirv-val", validator, "--receipt-fd", str(w),
                                "--sha256", capture_hash, "--window", context,
                                "--window-sha256", state_hash], check=True, pass_fds=(w,))
            finally:
                os.close(w)
            pin = exporter.sha((out/"pair256"/"manifest.json").read_bytes())
            self.assertEqual(reader.read(), struct.pack("<4s32s32sII32s", b"IPW1", bytes.fromhex(capture_hash),
                             bytes.fromhex(state_hash), 256, 35+256*5, bytes.fromhex(pin)))
        self.assertEqual(list(out.iterdir()), [out/"pair256"])
        self.compile_pair(256, "independent", error="unsupported_scoped_indexed_submission")

    def test_translation_restart(self):
        if not translator or not validator:
            self.skipTest("requires indexed export tools")
        context = self.root / "context"
        subprocess.run([fixture, "--write-window", self.frame, context], check=True)
        args = SimpleNamespace(capture=self.frame, sha256=exporter.sha(self.frame.read_bytes()),
                               window=context, window_sha256=exporter.sha(context.read_bytes()),
                               receipt_fd=3, first_draw=compiler, spirv_val=validator, translate_stage=translator)
        root = self.root / "translations"

        def launch(name, hits, misses):
            args.output = self.root / name
            args.store = exporter.translation_cache(root, args)
            with patch.object(exporter, "run", wraps=exporter.run) as run, \
                    patch.object(exporter, "check_reflection", wraps=exporter.check_reflection) as reflect:
                receipt = exporter.pack(args)
            self.assertEqual((args.store.hits, args.store.misses), (hits, misses))
            self.assertEqual(sum(c.args[0] == validator for c in run.call_args_list), 2)
            self.assertEqual(reflect.call_count, 2)
            return receipt

        cold = launch("cold", 0, 2)
        self.assertEqual(launch("warm", 2, 0), cold)
        # A corrupt entry is a single miss, never a source of draw metadata.
        entry = next(args.store.directory.glob("*.json"))
        entry.write_text("{}")
        self.assertEqual(launch("repair", 1, 1), cold)
        self.assertEqual(launch("repaired", 2, 0), cold)
        with self.assertRaisesRegex(ValueError, "invalid_indexed_translation_cache"):
            exporter.translation_cache(Path("relative"), args)
        root.chmod(0o755)
        with self.assertRaisesRegex(ValueError, "metal_cache_directory_not_private"):
            exporter.translation_cache(root, args)

    def test_shared_window_translations(self):
        if not translator or not validator:
            self.skipTest("requires indexed export tools")
        context = self.root / "context"
        subprocess.run([fixture, "--write-window", self.frame, context], check=True)
        original = context.read_bytes()
        args = SimpleNamespace(capture=self.frame, sha256=exporter.sha(self.frame.read_bytes()),
                               window=context, receipt_fd=3, first_draw=compiler,
                               spirv_val=validator, translate_stage=translator)

        def project(ordinal, name, cache):
            wire = bytearray(original)
            struct.pack_into("<II", wire, 4, ordinal, 35+5*ordinal+(4 if ordinal == 257 else 0))
            context.write_bytes(wire)
            args.window_sha256 = exporter.sha(wire)
            args.output = self.root / name
            receipt = exporter.pack(args, cache)
            pair = args.output / f"pair{ordinal}"
            self.assertEqual(receipt[36:68], bytes.fromhex(args.window_sha256))
            self.assertEqual(receipt[68:76], wire[4:12])
            self.assertEqual(receipt[76:].hex(), exporter.sha((pair/"manifest.json").read_bytes()))
            return receipt

        cache = exporter.WindowTranslations(args)
        with patch.object(exporter, "run", wraps=exporter.run) as run, \
                patch.object(exporter, "check_reflection", wraps=exporter.check_reflection) as reflection:
            first = project(255, "first", cache)
            second = project(256, "second", cache)
            self.assertNotEqual(first[76:], second[76:])
            self.assertEqual(reflection.call_count, 4)
            self.assertEqual([call.args[0] for call in run.call_args_list],
                             [validator, translator, validator, translator])
        # Fresh, uncached export must produce exactly the same receipt.
        self.assertEqual(second, project(256, "uncached", None))
        display = project(257, "display", cache)
        self.assertNotEqual(second[76:], display[76:])
        self.assertEqual(display, project(257, "display-uncached", None))
        # Exercise a changed descriptor without changing the selected range.
        # The current capture must be checked even on both translation hits.
        original_frame = self.frame.read_bytes()
        at = original_frame.index(struct.pack("<4I", 0x7000, 16 << 16, 4, 0x5204))

        def change_capacity(records):
            data = bytearray(original_frame)
            struct.pack_into("<I", data, at + 8, records)
            struct.pack_into("<I", data, len(data)-4, zlib.crc32(data[:-4]))
            self.frame.write_bytes(data)
            args.sha256 = exporter.sha(data)

        change_capacity(5)
        with patch.object(exporter, "run", wraps=exporter.run) as run:
            updated = project(257, "updated", cache)
            self.assertNotEqual(updated[4:36], display[4:36])
            self.assertNotEqual(updated[76:], display[76:])
            run.assert_not_called()
        self.assertEqual(updated, project(257, "updated-uncached", None))
        change_capacity(1)
        with self.assertRaises(subprocess.CalledProcessError):
            project(257, "short", cache)
        self.assertFalse(args.output.exists())
        change_capacity(4)

        # A different module or stage cannot hit. Exhaustion is a cache
        # miss, never a reason to change the artifact or accept a short key.
        key = next(iter(cache.stages))
        self.assertNotIn((key[0], key[1]+b"x"), cache.stages)
        args.spirv_val = "other-validator"
        with self.assertRaisesRegex(ValueError, "indexed_window_tools_changed"):
            project(256, "different-tools", cache)
        args.spirv_val = validator
        cache.remaining = 0
        cache.stages.clear()
        self.assertEqual(second, project(256, "full", cache))
        self.assertFalse(cache.stages)

    def test_identity(self):
        self.assertEqual([d["packet_word_offset"] for d in self.draws], [35, 95])
        cold = self.compile_pair(0, "cold")
        self.assertTrue(list((self.root / "cache").rglob("*.bin")))
        warm = self.compile_pair(0, "warm")
        second = self.compile_pair(1, "second")
        for stage in exporter.STAGES:
            spv = (cold / (stage + ".spv")).read_bytes()
            for pair in (warm, second):
                self.assertEqual(spv, (pair / (stage + ".spv")).read_bytes())
            module = json.loads((warm / (stage + ".json")).read_bytes())
            exporter.check_module(module, stage, self.draws[0], self.digest, spv)
            self.assertEqual(module["draw"], dict(self.draws[0], index_width=2, instance_count=2,
                             index_address=0x9002, base_vertex=1, minimum_vertex=1, maximum_vertex=3))
            for key in ("ordinal", "segment_address", "packet_word_offset"):
                with self.subTest(key=key), self.assertRaisesRegex(ValueError, "indexed_draw_mismatch"):
                    forged = dict(module, draw=dict(module["draw"], **{key: module["draw"][key]+1}))
                    exporter.check_module(forged, stage, self.draws[0], self.digest, spv)
        self.compile_pair(2, "missing", "unsupported_indexed_selection")
        self.compile_pair("1x", "bad", "invalid_indexed_ordinal")

        # Keep code identical while changing the current user bank and stage header.
        for offset, reason in ((44 + 4*17, "missing_range"),
                               (self.data.index(struct.pack("<II", 0x8a, 0x80012000))+4,
                                "mismatched_indexed_stage_resources")):
            changed = bytearray(self.data)
            changed[offset+1] ^= 1
            struct.pack_into("<I", changed, len(changed)-4, zlib.crc32(changed[:-4]))
            self.frame.write_bytes(changed)
            self.compile_pair(0, "invalid", reason)

    def test_vertex_launch(self):
        # Replace the constant position prologue while keeping the same export.
        offset = self.data.index(struct.pack("<III", 0x7e120280, 0x7e140280, 0x7e040280))

        def vertex(name, words, error=None):
            changed = bytearray(self.data)
            struct.pack_into("<" + "I"*len(words), changed, offset, *words)
            struct.pack_into("<I", changed, len(changed)-4, zlib.crc32(changed[:-4]))
            self.frame.write_bytes(changed)
            self.compile_pair(0, name, error)

        error = "unsupported_indexed_vertex_launch_state"
        # s_lshr_b32 s4,s3,6 / s_and_b32 s4,s4,1 / v_cvt_f32_u32 v2,s4
        # Position Z would change from 0 to 1 without a single ballot.
        vertex("bit6", [0x90048603, 0x87048104, 0x7e040c04, 0x7e0602f2, 0xf80008cf, 0x03020202], error)
        vertex("s2", [0x7e120202], error)
        vertex("s3", [0x7e120203], error)
        # An unconditional write kills the incoming definition.
        vertex("overwrite", [0xbe830380, 0x7e140203, 0x7e120280])
        # Only the vertex count can guard the position export.
        for name, extract in (("low", [0x8704ff03, 255]), ("high", [0x9384ff03, 0x80008])):
            tail = [0x90fe04c1, 0xf80008cf, 0x05050505]
            vertex(name, extract + [0x818404c0] + tail, error if name == "high" else None)
            vertex(name + "_short", extract + [0x818404bf] + tail, error)

    def test_vertex_inverse_ballot(self):
        subprocess.run([fixture, "--write-primitive", self.frame], check=True)
        data = self.frame.read_bytes()
        start = data.index(struct.pack("<II", 0x9384ff03, 0x80008))
        stages = data.index(struct.pack("<II", 0x2d5, 0x02002000)) + 4
        low, high = (0x8704ff03, 255), (0x9384ff03, 0x80008)
        for wave in (32, 64):
            def check(name, tail, error="unsupported_indexed_vertex_launch_state", field=low):
                changed = bytearray(data)
                struct.pack_into("<I", changed, stages, 0x02002000 | (0x400000 if wave == 32 else 0))
                # Form s[6:7] from the count, then compare v0 with zero into s[12:13].
                words = [*field, 0x818404c0, 0x908604c1, 0xd4c2000c, 0x02020080, *tail]
                words += [0xbf800000]*(11-len(words))
                struct.pack_into("<11I", changed, start, *words)
                struct.pack_into("<I", changed, len(changed)-4, zlib.crc32(changed[:-4]))
                self.frame.write_bytes(changed)
                self.compile_pair(0, name + str(wave), error)

            # s_andn2_b64 s[14:15],s[6:7],s[12:13] followed by a lane test.
            inverse, restore = 0x8a8e0c06, 0xbefe040e
            check("inverse", [inverse, restore], None)
            # Intersect with a new ballot for v0 == 1 before testing EXEC.
            check("remasked", [inverse, 0xd4c2000c, 0x02020081, 0x878e0c0e, restore], None)
            check("unverified_remask", [inverse, 0x878e080e, restore])
            check("primitive_inverse", [inverse, restore], field=high)
            check("non_ballot", [0x8a8e0806, restore])
            check("swapped_halves", [inverse, 0xbefe030f, 0xbeff030e])
            # Even a valid EXEC use must not also export the raw low word.
            check("escape", [inverse, restore, 0x7e04020e])

    def test_primitive_mask(self):
        subprocess.run([fixture, "--write-primitive", self.frame], check=True)
        data = self.frame.read_bytes()
        effect = data.index(struct.pack("<II", 0xf8000941, 0))
        stages = data.index(struct.pack("<II", 0x2d5, 0x02002000)) + 4
        for wave in (32, 64):
            def check(name, words, error="unsupported_indexed_vertex_launch_state"):
                changed = bytearray(data)
                struct.pack_into("<I", changed, stages, 0x02002000 | (0x400000 if wave == 32 else 0))
                struct.pack_into("<" + "I"*len(words), changed, effect, *words)
                struct.pack_into("<I", changed, len(changed)-4, zlib.crc32(changed[:-4]))
                self.frame.write_bytes(changed)
                self.compile_pair(0, name + str(wave), error)

            check("primitive", (0xf8000941, 0), None)
            check("position", (0xf80008cf, 0x03020a09))
            # v_mov_b32 v2,1.0 under the primitive mask, then restore
            # vertex EXEC. A triangle should get Z=[1,0,0]. A synthetic
            # full mask folds this to Z=[1,1,1] before SPIR-V emission.
            check("masked_z", (0x7e0402f2, 0xbf800000))
            check("primitive_and_masked_z", (0xf8000941, 0, 0x7e0402f2))

    def test_receipt_pipe(self):
        if not translator:
            self.skipTest("set INDEXED_TRANSLATE_STAGE and INDEXED_SPIRV_VAL to test Metal export")
        output = self.root / "pack"
        command = [sys.executable, "-B", exporter.__file__, self.frame, output, "--sha256", self.digest,
                   "--first-draw", compiler, "--translate-stage", translator, "--receipt-fd"]

        def export(writer, spirv_val):
            return subprocess.run([*command, str(writer), "--spirv-val", spirv_val],
                                  pass_fds=(writer,), capture_output=True)

        def through_pipe(spirv_val):
            reader, writer = os.pipe()
            with os.fdopen(reader, "rb") as pipe:
                with os.fdopen(writer, "wb"):
                    status = export(writer, spirv_val)
                return status, pipe.read()

        with tempfile.TemporaryFile() as file:
            rejected = export(file.fileno(), validator)
            self.assertNotEqual(rejected.returncode, 0)
            self.assertIn(b"invalid_indexed_receipt_pipe", rejected.stderr)
            self.assertEqual(file.tell(), 0)
        failed, receipt = through_pipe(self.root / "missing-validator")
        self.assertNotEqual(failed.returncode, 0)
        self.assertEqual(receipt, b"")
        self.assertFalse(output.exists())
        result, receipt = through_pipe(validator)
        self.assertEqual(result.returncode, 0, result.stderr)
        expected = struct.pack("<4s32sI", b"IPN1", bytes.fromhex(self.digest), 2)
        self.assertEqual({p.name for p in output.iterdir()}, {"pair0", "pair1"})
        for i, offset in enumerate((35, 95)):
            pair = output / f"pair{i}"
            self.assertEqual({p.name for p in pair.iterdir()}, exporter.ARTIFACTS | {"manifest.json"})
            pin = bytes.fromhex(exporter.sha((pair / "manifest.json").read_bytes()))
            expected += struct.pack("<II32s", i, offset, pin)
        self.assertEqual(receipt, expected)
        self.assertNotIn(receipt, result.stdout + result.stderr)

    def test_pack(self):
        if not translator:
            self.skipTest("set INDEXED_TRANSLATE_STAGE and INDEXED_SPIRV_VAL to test Metal export")
        args = SimpleNamespace(first_draw=compiler, translate_stage=translator, spirv_val=validator,
                               sha256=self.digest, capture=self.frame, output=self.root / "pack")
        # A manifest swapped as soon as the pack is published cannot supply its own pin.
        rename = Path.rename
        original = None

        def replace_manifest(source, target):
            nonlocal original
            rename(source, target)
            manifest = target / "pair0/manifest.json"
            original = manifest.read_bytes()
            manifest.write_bytes(original + b" ")

        with patch.object(Path, "rename", replace_manifest):
            receipt = exporter.pack(args)
        ordinal, offset, pin = struct.unpack_from("<II32s", receipt, 40)
        self.assertEqual((ordinal, offset, pin.hex()), (0, 35, exporter.sha(original)))
        self.assertNotEqual(pin.hex(), exporter.sha((args.output / "pair0/manifest.json").read_bytes()))
        for i, draw in enumerate(self.draws):
            pair = args.output / f"pair{i}"
            manifest = json.loads((pair / "manifest.json").read_bytes())
            self.assertEqual(manifest, {n: exporter.sha((pair / n).read_bytes()) for n in exporter.ARTIFACTS})
            module = json.loads((pair / "fragment.json").read_bytes())
            self.assertEqual(module["draw"]["ordinal"], i)
            self.assertEqual(module["draw"]["packet_word_offset"], draw["packet_word_offset"])
            state = module["color_exports"]
            self.assertEqual(state, dict(shader_mask=0xffffff, target_mask=15, export_formats=0x454444))
            abi = json.loads((pair / "fragment.abi.json").read_bytes())
            msl = (pair / "fragment.metal").read_text()
            self.assertEqual(len(abi["outputs"]), 6)
            self.assertEqual(exporter.check_exports(state, abi, msl), [0])
            abi["outputs"].pop()
            with self.assertRaisesRegex(ValueError, "indexed_export_mismatch"):
                exporter.check_exports(state, abi, msl)
        with self.assertRaisesRegex(ValueError, "output_exists"):
            exporter.pack(args)
        args.output = self.root / "failed"
        args.sha256 = "0"*64
        with self.assertRaisesRegex(ValueError, "capture_digest_mismatch"):
            exporter.pack(args)
        self.assertFalse(args.output.exists())
        args.sha256 = self.digest
        args.spirv_val = self.root / "missing-validator"
        with self.assertRaises(FileNotFoundError):
            exporter.pack(args)
        self.assertFalse(args.output.exists())


if __name__ == "__main__":
    fixture, compiler = sys.argv[1:3]
    translator, validator = sys.argv[3:5] or (None, None)
    unittest.main(argv=sys.argv[:1])
