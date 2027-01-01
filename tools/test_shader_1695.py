"""Offline dispatch evidence for a copied pair used as both source and link."""
import csv
import hashlib
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

from test_shader_1663 import END, raw, request, seal


def call(user):
    # Separate low/high copies, then s_swappc_b64 s[14:15], s[14:15].
    return [0xbe8e0300 + user, 0xbe8f0301 + user, 0xbe8e210e]


NOP = 0xbf800000
RET = 0xbe80200e
CALLER = raw(*([NOP] * 27), *call(4), 0xbe880306, END)
CALLEE = raw(0xbe8603aa, RET)


def dispatch(caller=CALLER, callee=CALLEE, sequence=1, users=(0, 0, 0, 0, 0x4000, 0)):
    # Expand the generated direct queue's SET_SH_REG and resource2 count.
    body = bytearray(request(caller, callee, sequence=sequence)[40:-4])
    struct.pack_into("<I", body, 40, struct.unpack_from("<I", body, 40)[0] + len(users) - 2)
    body = body.replace(raw(0x212, 5, 4), raw(0x212, 5, len(users) * 2), 1)
    body = body.replace(raw(0xc0027600, 0x240, 0x4000, 0),
                        raw(0xc0007600 | len(users) << 16, 0x240, *users), 1)
    return seal(body)


def digest(data):
    return hashlib.sha256(data).hexdigest()


class DispatchEvidence(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.probe = os.environ["PS5_TEST_SHADER_PROBE"]

    def report(self, *requests):
        paths = []
        for index, data in enumerate(requests):
            suffix = ".ps5c" if data.startswith(b"PS5C") else ".bin"
            path = self.root / f"compute-{index}{suffix}"
            path.write_bytes(data)
            paths.append(path)
        out = self.root / "report"
        subprocess.run([sys.executable, "-B", Path(__file__).with_name("analyze_shaders.py"),
                        "--probe", self.probe, "--no-metal", "--out", out, *paths],
                       stdout=subprocess.DEVNULL, check=True)
        with (out / "compute_calls.csv").open() as stream:
            return list(csv.DictReader(stream))

    def test_same_caller_distinct_dispatches(self):
        other = raw(0xbe8603ab, RET)
        a, b = dispatch(), dispatch(callee=other, sequence=2)
        missing = dispatch(callee=None, sequence=3)
        rows = self.report(a, b, missing, CALLER)
        self.assertEqual(len(rows), 8)
        for phase in ("ir32", "ir64"):
            by_id = {r["dispatch_sha256"]: r for r in rows if r["phase"] == phase}
            for data, callee in ((a, CALLEE), (b, other), (missing, None), (None, None)):
                row = by_id[digest(data[40:]) if data else ""]
                self.assertEqual(row["sha256"], digest(CALLER))
                self.assertEqual([row[k] for k in ("pc_bytes", "source_sgpr", "link_sgpr",
                                                   "user_sgpr")], ["116", "14", "14", "4" if data else ""])
                self.assertEqual(row["callee_sha256"], digest(callee) if callee else "")
                self.assertEqual(row["source_status"], "proven" if data else "missing_caller_registration")
                self.assertEqual(row["callee_status"], "linked" if callee else
                                 "missing_target_allocation" if data else "not_checked")
                self.assertEqual(row["ir_status"], "ok" if callee else "failed")
        for index in (0, 1):
            subprocess.run([self.probe, "--no-metal", "--check-compute-fixture",
                            self.root / f"compute-{index}.ps5c"], check=True)

    def test_copied_pair_shapes(self):
        # Both inventories use split copies (in either order) and a
        # single s_mov_b64. Keep the callee result outside all user pairs.
        callee = raw(0xbe8a03aa, RET)
        cases = [
            (64, 0, call(0)[:2]),
            (120, 2, call(2)[1::-1]),
            (1800, 4, call(4)[:2]),
            (312, 4, [0xbe8e0404]),
            (112, 6, call(6)[:2]),
            (180, 8, call(8)[1::-1]),
            (464, 8, call(8)[:2]),
        ]
        inputs = []
        expected = []
        for pc, user, copies in cases:
            # Separate the definitions from the call with unrelated work.
            caller = raw(*copies, *([NOP] * (pc // 4 - len(copies))),
                         0xbe8e210e, 0xbe8c030a, END)
            scoped = dispatch(caller, callee, users=(0,) * user + (0x4000, 0))
            inputs.extend((caller, scoped))
            for phase in ("ir32", "ir64"):
                site = (digest(caller), phase, str(pc), "14", "14")
                expected.append((*site, "", "no_dispatch", "", "", "not_checked", "failed"))
                expected.append((*site, digest(scoped[40:]), "request", str(user),
                                 digest(callee), "linked", "ok"))
        fields = ("sha256", "phase", "pc_bytes", "source_sgpr", "link_sgpr",
                  "dispatch_sha256", "evidence", "user_sgpr", "callee_sha256",
                  "callee_status", "ir_status")
        rows = self.report(*inputs)
        self.assertCountEqual([tuple(row[k] for k in fields) for row in rows], expected)

    def test_absent_user_pair(self):
        # A valid target at s[0:1] cannot supply the absent s[4:5].
        caller = raw(0xbe8e0404, 0xbe8e210e, END)
        rows = self.report(dispatch(caller, users=(0x4000, 0)))
        self.assertEqual(sorted(r["phase"] for r in rows), ["ir32", "ir64"])
        for row in rows:
            self.assertEqual(row["evidence"], "unproven_user_pair")
            self.assertEqual((row["user_sgpr"], row["callee_sha256"]), ("", ""))
            self.assertEqual(row["ir_status"], "failed")

    def test_rejected_proofs(self):
        clobbered = raw(*call(4)[:2], 0xbe8e0380, call(4)[2], END)
        cases = [(dispatch(caller=clobbered), "unproven_user_pair"),
                 (dispatch(callee=raw(RET - 2)), "invalid_return_path"),
                 (dispatch(callee=CALLEE + raw(RET)), "invalid_return_extent"),
                 (dispatch(callee=raw(0xbf82ffff, RET)), "backward_branch"),
                 (dispatch(callee=raw(0xbe840380, RET)), "callee_clobbers_source")]
        rows = self.report(*(data for data, _ in cases))
        self.assertEqual(len(rows), 2 * len(cases))
        for data, reason in cases:
            hits = [r for r in rows if r["dispatch_sha256"] == digest(data[40:])]
            self.assertEqual({r["phase"] for r in hits}, {"ir32", "ir64"})
            for row in hits:
                self.assertEqual(row["evidence"], reason)
                self.assertEqual(row["ir_status"], "failed")
                self.assertEqual(row["callee_sha256"], "")
                self.assertEqual(row["user_sgpr"], "" if reason == "unproven_user_pair" else "4")

    def test_repeated_copies(self):
        sites = [(116, 4), (164, 8), (228, 8), (288, 8)]
        words = []
        for pc, user in sites:
            words.extend([NOP] * (pc // 4 - len(words) - 2))
            words.extend(call(user))
        users = (0, 0, 0, 0, 0x4000, 0, 0, 0, 0x4000, 0)
        rows = self.report(dispatch(caller=raw(*words, END), users=users))
        for phase in ("ir32", "ir64"):
            self.assertEqual([(int(r["pc_bytes"]), int(r["user_sgpr"])) for r in rows
                              if r["phase"] == phase and r["ir_status"] == "ok"], sites)

    def test_missing_second_target(self):
        # Graph construction falls back to the original first call. The
        # missing allocation diagnostic must still identify the second.
        caller = raw(*call(4), *call(8), END)
        rows = self.report(dispatch(caller=caller, users=(0, 0, 0, 0, 0x4000, 0, 0, 0, 0x5000, 0)))
        self.assertEqual(len(rows), 2)
        for row in rows:
            self.assertEqual((row["pc_bytes"], row["user_sgpr"]), ("20", "8"))
            self.assertEqual(row["callee_status"], "missing_target_allocation")

    def test_later_ir_failure(self):
        caller = raw(*call(4), 0xf80001ff, 0, END)  # unsupported EXP target after return
        rows = self.report(dispatch(caller=caller))
        self.assertEqual({r["phase"] for r in rows}, {"ir32", "ir64"})
        for row in rows:
            self.assertEqual((row["callee_status"], row["ir_status"]), ("linked", "failed"))
        with (self.root / "report/translation_failures.csv").open() as stream:
            errors = list(csv.DictReader(stream))
        self.assertEqual(len(errors), 2)
        self.assertTrue(all("unsupported EXP target" in r["detail"] for r in errors))

    def test_wrong_caller_and_stale_target(self):
        original = dispatch()
        body = original[40:-4]
        # Reseal a queue naming the callee instead of the registered caller.
        wrong = body.replace(raw(0x20c, 0x20, 0), raw(0x20c, 0x40, 0), 1)
        changed = dispatch(callee=raw(0xbe8603ab, RET))
        for data, reason in ((seal(wrong), "wrong_compute_program"),
                             (original[:40] + changed[40:], "stale_compute_request")):
            with self.subTest(reason=reason):
                path = self.root / "compute-invalid.ps5c"
                path.write_bytes(data)
                result = subprocess.run([self.probe, "--no-metal", path], capture_output=True, text=True)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(reason, result.stderr)


if __name__ == "__main__":
    unittest.main()
