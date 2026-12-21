"""Portable controls. No guest, shader tools or Metal required."""
import hashlib
import json
from pathlib import Path
import tempfile
import unittest
import zlib

from audit import check_light, telemetry
from run import decide, schedule
from video import timeline, RAW_BYTES


class RunnerTest(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.run_dir = Path(work.name)

    def test_plan(self):
        self.assertEqual(schedule(None, 965), {})
        self.assertEqual(schedule(["1900:wiggle"], 1924), {1900: "wiggle"})
        with self.assertRaises(ValueError):
            schedule(["1900:wiggle"], 1923)
        self.assertEqual(schedule(["1000:left", "1030:hold-cross"], 1100),
                         {1000: "left", 1030: "hold-cross"})
        self.assertEqual(schedule(["1050:right", "1000:cross"], 1100), {1000: "cross", 1050: "right"})
        for bad in [["963:cross"], ["1077:right"], ["990:bad"], ["990:cross", "990:right"]]:
            with self.assertRaises(ValueError):
                schedule(bad, 1100)

    def test_receipt(self):
        p = self.run_dir / "964"
        p.mkdir()
        receipt = p / "registration.json"
        receipt.write_text('{"status":"matched","queue":1,"sequence":963}')
        with self.assertRaises(ValueError):
            decide(self.run_dir, 964, "advance")
        self.assertFalse((p / "step-control").exists())
        receipt.write_text('{"status":"matched","queue":1,"sequence":964}\n')
        decide(self.run_dir, 964, "right")
        digest = hashlib.sha256(receipt.read_bytes()).hexdigest()
        self.assertEqual((p / "step-control").read_text(), f"right\n{digest}\n")
        with self.assertRaises(ValueError):
            decide(self.run_dir, 964, "advance")

    def test_flower_interaction(self):
        self.assertEqual(schedule(None, 2100)[1900], "circle")
        self.assertEqual(schedule(["1900:circle"], 1902), {1900: "circle"})
        frame = self.run_dir / "1900"
        frame.mkdir()
        data = b'{"status":"matched","queue":1,"sequence":1900}'
        (frame / "registration.json").write_bytes(data)
        decide(self.run_dir, 1900, "circle")
        self.assertEqual((frame / "step-control").read_bytes(),
                         b"pad-2000\n" + hashlib.sha256(data).hexdigest().encode() + b"\n")

    def test_light(self):
        pixels = bytearray(b"\x00\x00\x00\xff" * (RAW_BYTES // 4))
        with self.assertRaisesRegex(ValueError, "flower"):
            check_light(pixels)
        for y in range(1400, 1544):
            start = (y * 3840 + 1824) * 4
            pixels[start:start + 192 * 4:4] = bytes([64]) * 192
        self.assertEqual(check_light(pixels), 192 * 144)

    def test_wiggle_samples(self):
        log = self.run_dir / "live.log"
        with log.open("w") as stream:
            for n in range(1, 989):
                if n == 964:
                    stream.write("RT_DECISION 964\nPAD_WIGGLE 964\n")
                if n == 988:
                    stream.write("PAD_RELEASE 988 samples=24\n")
                row = dict(origin="live", backend="metal", status="gpu_completed",
                           clock="monotonic", output_reused=False, gpu_us=1, queue=1,
                           sequence=n, ticket=n, slot=(n-1)%2, display_ticket=(n+1)//2,
                           render_wait_ticket=n//2, resume_ns=2*n, submit_ns=2*n,
                           gpu_commit_ns=2*n, gpu_complete_ns=2*n+1, retire_ns=2*n+1,
                           guest_ret_ns=2*n+1)
                stream.write("RT_FRAME " + json.dumps(row) + "\n")
        _, _, holds = telemetry(self.run_dir, {964: "wiggle"})
        self.assertEqual(holds, [dict(press=964, release=988, samples=24)])
        with self.assertRaisesRegex(ValueError, "unexpected hold"):
            telemetry(self.run_dir, {964: "right"})

    def test_bad_hold(self):
        (self.run_dir / "live.log").write_text("PAD_RELEASE 25 samples=0\n")
        with self.assertRaisesRegex(ValueError, "pad release"):
            telemetry(self.run_dir, {})

    def test_timing(self):
        run = self.run_dir
        obs = run / "observations/2"
        obs.mkdir(parents=True)
        data = bytes([80, 20, 60, 255]) * (RAW_BYTES // 4)
        (obs / "pixels.z").write_bytes(zlib.compress(data, 1))
        (obs / "hash").write_text(hashlib.sha256(data).hexdigest())
        rows = [dict(clock="monotonic", status="gpu_completed", sequence=i,
                     retire_ns=1000000000 + ms * 1000000, nonblack_pixels=colored)
                for i, (ms, colored) in enumerate([(0, 0), (79, 1), (190, 1), (802, 0)], 1)]
        log = run / "live.log"
        log.write_text("".join("RT_FRAME " + json.dumps(row) + "\n" for row in rows))
        self.assertEqual(timeline(run, run, 1), [0, 79, 802])
        self.assertEqual(timeline(run, run, 10), [0, 8, 80])
        (obs / "hash").write_text("0" * 64)
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            timeline(run, run, 1)


if __name__ == "__main__":
    unittest.main()
