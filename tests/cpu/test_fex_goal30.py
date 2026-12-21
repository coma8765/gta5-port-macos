"""Check the Goal30 activation CLI with synthetic stderr only."""

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
import runpy


TOOL = Path(__file__).resolve().parents[2] / "tools" / "fex_goal30.py"
GUEST = "FEX_GUEST compiled=10 refills=0\n"
BASE = "CPU_BACKEND fexcore\nFEX_PREFIX_POLLS 1\nFEX_FAST_GUARDS 1\nFEX_BUDGETREG 1\n" + GUEST
MARKERS = (
    "FEX_GUARDLIT 1", "FEX_ENTRY_FAST 1", "FEX_FASTCUT 1", "FEX_CHECKPAGE 1",
    "FEX_SINGLE_ENTRY 1", "FEX_ENTRY_LOCAL 1", "FEX_REGCUT 1", "FEX_CUTMASK 1",
    "FEX_RAM_INLINE 12", "FEX_RAM_LIVE 7", "FEX_ADJACENT 1", "FEX_COLD_UNALIGNED 1",
    "FEX_VECTOR_PROOFS 5 13", "FEX_INLINE_DIVSS 1",
)
ON = BASE + "\n".join(MARKERS) + "\n"


class ActivationTests(unittest.TestCase):
    def test_explicit_counters_only(self):
        check = runpy.run_path(str(TOOL))["check"]
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "on.log"
            marker = "FEX_TIMING counters_only\n"
            path.write_text(ON + marker)
            check(path, True, counters_only=True)
            for invalid in (ON, ON + marker * 2, ON + "FEX_TIMING other\n",
                            ON + marker + "FEX_ADMIT 1\n", BASE + marker):
                path.write_text(invalid)
                with self.assertRaises(SystemExit):
                    check(path, True, counters_only=True)

    def verify(self, off=BASE, on=ON, *, accepted=False):
        with tempfile.TemporaryDirectory() as tmp:
            paths = [Path(tmp) / name for name in ("off.log", "on.log")]
            paths[0].write_text(off)
            paths[1].write_text(on)
            result = subprocess.run([sys.executable, "-B", TOOL, *paths],
                                    capture_output=True, text=True, timeout=10)
            self.assertNotIn("Traceback", result.stderr)
            self.assertEqual(result.returncode == 0, accepted, result.stdout + result.stderr)

    def test_active(self):
        self.verify(accepted=True)

    def test_guest_compilation_required_in_both_logs(self):
        for guest in ("", "FEX_GUEST compiled=0 refills=3\n"):
            with self.subTest(off=guest):
                self.verify(off=BASE.replace(GUEST, guest))
            with self.subTest(on=guest):
                self.verify(on=ON.replace(GUEST, guest))

    def test_each_marker_required_and_off_must_be_clean(self):
        for marker in MARKERS:
            with self.subTest(missing=marker):
                self.verify(on=ON.replace(marker + "\n", ""))
            with self.subTest(leaked=marker):
                self.verify(off=BASE + marker + "\n")

    def test_concatenated_launches(self):
        self.verify(off=BASE + BASE)
        self.verify(on=ON + ON)

    def test_invalid_values(self):
        for line in ("FEX_RAM_INLINE 0", "FEX_RAM_LIVE 0", "FEX_VECTOR_PROOFS 0 13",
                     "FEX_VECTOR_PROOFS 5 0", "FEX_VECTOR_PROOFS 5", "FEX_RAM_LIVE -1",
                     "FEX_RAM_INLINE 12x", "FEX_GUARDLIT 2", "FEX_INLINE_DIVSS 1 extra"):
            with self.subTest(line=line):
                original = next(m for m in MARKERS if m.split()[0] == line.split()[0])
                self.verify(on=ON.replace(original, line))

    def test_disallowed_modes_in_either_log(self):
        for mode in ("FEX_ADMIT 1\n", "FEX_TIMING counters_only\n"):
            with self.subTest(off=mode):
                self.verify(off=BASE + mode)
            with self.subTest(on=mode):
                self.verify(on=ON + mode)


if __name__ == "__main__":
    unittest.main()
