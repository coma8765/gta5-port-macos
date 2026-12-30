"""Generated logs and submissions, optionally with a live-profile journal fixture."""
import contextlib
import csv
import hashlib
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

import analyze_gpu_submission as ag
import test_analyze_gpu_submission as packets

GOOD = packets.encode(packets.PREFIX + packets.DRAW)
FACT = ("site=vertex_buffer ordinal=3 ref=8 bytes=32 valid=1 owners=1 readable=1 writable=1 "
        "align=0 misaligned=0 gap=0 tail=0 covered=1 whole=1 gpu=1 reserved=0 alias=0 "
        "closed=0 writes=0 prior=0 tile=0\n")
SPLIT = FACT.replace("owners=1 readable=1 writable=1", "owners=2 readable=2 writable=2").replace("whole=1", "whole=0")
END = "IMAGE_SCAN_END\n"


def job(data=GOOD, link=None):
    line = f"INDEXED_JOB draws=1 dispatches=0 linked={int(link is not None)} queue=1 sequence=3 "
    line += "sha256=" + hashlib.sha256(data).hexdigest()
    if link is not None:
        line += " link_sha256=" + hashlib.sha256(link).hexdigest()
    return line + "\n"


class OwnershipTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.log = self.root / "ownership.log"
        self.out = self.root / "report"
        self.capture = self.root / "test.ps5s"
        self.capture.write_bytes(GOOD)

    def cli(self, *args):
        with contextlib.redirect_stdout(io.StringIO()):
            return ag.main([*map(str, args), "--strict", "--out", str(self.out)])

    def evidence(self, log, **kwargs):
        self.log.write_text(log)
        return ag.ownership.summarize(ag.ownership.read_trace(self.log), ag.decode(GOOD)[0], **kwargs)

    def test_single_owner_and_csv(self):
        self.log.write_text(job() + "IMAGE_RANGE " + FACT + END)
        self.assertEqual(self.cli(self.capture, "--ownership-log", self.log), 0)
        result = json.loads((self.out / "analysis.json").read_text())
        self.assertEqual(result["ownership"]["status"], "matched")
        self.assertEqual(result["ownership"]["rejections"], [])
        for name, count in (("ownership", 1), ("rejections", 0), ("unresolved", 0), ("packets", 3)):
            with (self.out / (name + ".csv")).open() as f:
                self.assertEqual(len(list(csv.DictReader(f))), count)

    def test_correlate_and_limit(self):
        bad = "IMAGE_RANGE " + SPLIT
        guard = "IMAGE_GUARD " + SPLIT.replace("vertex_buffer", "ordered_source")
        log = job(b"wrong") + bad + guard + END + job() + bad + bad + END + guard
        hits = self.evidence(log)["rejections"]
        self.assertEqual([r["evidence"] for r in hits], ["predicted", "observed"])
        self.assertEqual(hits[-1]["role"], "vertex_buffer")
        self.assertEqual(len(self.evidence(log, all_findings=True)["rejections"]), 3)
        self.assertEqual(self.evidence(job() + bad.replace("prior=0", "prior=1") + END)["rejections"], [])
        self.assertEqual(self.cli(self.capture, "--ownership-log", self.log), 0)

    def test_refuse_bad_joins(self):
        log = job() + "IMAGE_RANGE " + SPLIT + END
        for value, reason in (("", "no_ownership_records"), (log + log, "ambiguous_identity"),
                              (log.replace("sequence=3", "sequence=1"), "capture_mismatch"),
                              (log.replace("queue=1", "queue=2"), "capture_mismatch"),
                              (log.replace(job(), job(b"other")), "capture_mismatch"),
                              (log.replace(job(), job(link=b"mismatch")), "link_mismatch"),
                              (log.replace(job(), "INDEXED_JOB draws=1 dispatches=0 linked=0\n"), "unidentified_jobs")):
            result = self.evidence(value)
            self.assertEqual(result["ranges"], [])
            self.assertEqual(result["unresolved"][0]["reason"], reason)

    def test_malformed_or_partial(self):
        data = job() + "IMAGE_RANGE " + FACT
        for log, reason in ((data, "incomplete_scan"), (job() + END, "no_range_evidence"),
                            (data + "IMAGE_RANGE " + FACT.replace("ref=8", "ref=8 ref=9") + END, "malformed_trace"),
                            (data + "IMAGE_UNKNOWN site=attachment ordinal=0\n" + END, "unresolved_range")):
            result = self.evidence(log)
            self.assertEqual(result["status"], "incomplete")
            self.assertEqual(result["unresolved"][0]["reason"], reason)
        self.assertEqual(self.cli(self.capture, "--ownership-log", self.log), 1)

    def test_partial_dcc_pair(self):
        pair = "IMAGE_PAIR site=dcc_sample ordinal=3 layout=1 reserved=1\n"
        plane = FACT.replace("vertex_buffer", "dcc_sample").replace("align=0", "align=65536")
        log = job() + pair + "IMAGE_RANGE " + plane
        self.assertEqual(self.evidence(log + END)["status"], "incomplete")
        self.assertEqual(self.evidence(log + "IMAGE_RANGE " + plane.replace("65536", "4096") + END)["status"],
                         "matched")

    def test_unattributed_guard_and_target(self):
        event = SPLIT.replace("vertex_buffer", "dcc_gap")
        self.log.write_text("IMAGE_GUARD " + event + "IMAGE_TARGET " + event)
        self.assertEqual(self.cli("--ownership-log", self.log), 1)
        o = json.loads((self.out / "analysis.json").read_text())["ownership"]
        self.assertEqual(o["status"], "trace_only")
        self.assertEqual([r["target"] for r in o["rejections"]], [False, True])
        self.assertFalse((self.out / "packets.csv").exists())

    def test_dispatch_only_session(self):
        data = packets.encode(packets.GRID)
        self.capture.write_bytes(data)
        header = job(data).replace("draws=1 dispatches=0", "draws=0 dispatches=1")
        self.log.write_text(header + "IMAGE_RANGE " + FACT + END)
        self.cli("--session", self.root)
        result = json.loads((self.out / "submission-0001/analysis.json").read_text())
        self.assertEqual(result["ownership"]["status"], "matched")
        self.assertEqual(result["counts"]["dispatches"], 1)

    def test_session_with_link(self):
        packets.write_synthetic(self.root / "linked")
        data = (self.root / "linked/frame.ps5s").read_bytes()
        link = (self.root / "linked/link.bin").read_bytes()
        self.log.write_text(job(data, link) + "IMAGE_RANGE " + SPLIT + END + job() + "IMAGE_RANGE " + FACT + END)
        self.assertEqual(self.cli("--session", self.root, "--all-findings"), 1)
        rows = json.loads((self.out / "analysis.json").read_text())["submissions"]
        self.assertEqual([r["ownership"] for r in rows], ["matched", "matched"])
        self.assertEqual([r["predicted"] for r in rows], [0, 1])
        self.assertEqual([r["flagged"] for r in rows], [False, True])
        self.assertNotIn(str(self.root), (self.out / "report.md").read_text())

    def test_uninstrumented_and_generic_error(self):
        self.log.write_text('{"reason":"invalid_scoped_image_input","payload":"PRIVATE"}\n')
        self.assertEqual(self.cli("--session", self.root), 1)
        report = (self.out / "submission-0001/report.md").read_text()
        self.assertIn("invalid_scoped_image_input_without_guard", report)
        self.assertNotIn("PRIVATE", report)

    def test_bad_session_does_not_publish_partial_output(self):
        (self.root / "z.ps5s").write_bytes(b"bad")
        with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as failure:
            self.cli("--session", self.root)
        self.assertEqual(failure.exception.code, 2)
        self.assertFalse(self.out.exists())


fixture = None


class JournalTests(unittest.TestCase):
    def test_all_guards(self):
        if not fixture:
            self.skipTest("requires the scoped_image_trace_test journal fixture")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            process = subprocess.run([fixture, str(root)])
            if process.returncode == 77:
                self.skipTest("Unicorn host cache query unavailable")
            process.check_returncode()
            out = root / "report"
            with contextlib.redirect_stdout(io.StringIO()):
                code = ag.main(["--session", tmp, "--all-findings", "--strict", "--out", str(out)])
            self.assertEqual(code, 1)
            reports = json.loads((out / "analysis.json").read_text())["submissions"]
            self.assertEqual(len(reports), 13)
            observed = []
            for row in reports:
                self.assertEqual(row["ownership"], "matched")
                result = json.loads((out / row["report"] / "analysis.json").read_text())
                hits = result["ownership"]["rejections"]
                if row["capture"]["sequence"] == 14:
                    self.assertFalse(row["flagged"])
                    self.assertFalse(hits)
                    continue
                guard, = [x["guard"] for x in hits if x["evidence"] == "observed"]
                self.assertIn(guard, [x["guard"] for x in hits if x["evidence"] == "predicted"])
                observed.append(guard)
            self.assertCountEqual(observed, ag.ownership.GUARDS)


if __name__ == "__main__":
    fixture = sys.argv.pop() if len(sys.argv) == 2 and Path(sys.argv[1]).is_file() else None
    unittest.main(defaultTest="JournalTests" if fixture else "OwnershipTests")
