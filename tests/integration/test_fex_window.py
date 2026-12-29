"""Check build and launch arguments without a game, GPU or private toolchain."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[2] / "tools"


class FexWindow(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="window test ")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name).resolve()
        self.env = {"PATH": f"{self.root}:/usr/bin:/bin", "REALTIME_ROOT": str(self.root)}

    def executable(self, name, body):
        script = self.root / name
        script.write_text("#!/bin/bash\nset -eu\n" + body)
        script.chmod(0o700)

    def test_build(self):
        self.executable("uname", 'if [[ $1 == -s ]]; then echo Darwin; else echo arm64; fi')
        self.executable("cmake", 'printf "%s\\n" "$@"')
        self.executable("nm", """for name in emu_start_resident_x86 x86_set_checked_guard${SUFFIX} \\
            x86_commit_checked_ret x86_commit_resident_checked_ret x86_enable_owned_code_ram \\
            x86_read_resident_dispatch_regs x86_read_resident_stack_word x86_resume_resident_dispatch x86_write_resident_rax
            do echo "0 T _uc_$name"; done""")
        deps = self.root / "deps"
        headers = deps / "include/unicorn"
        headers.mkdir(parents=True)
        (deps / "lib").mkdir()
        (deps / "lib/libunicorn.a").touch()
        (deps / "stb_vorbis.c").touch()
        for name in ("unicorn", "x86-checked-ret", "x86-resident-dispatch"):
            (headers / (name + ".h")).touch()
        guard = headers / "x86-checked-guard.h"
        guard.touch()
        (deps / "lib/libFEXCore.a").touch()
        fex = deps / "include/FEXCore/HLE/SyscallHandler.h"
        fex.parent.mkdir(parents=True)
        fex.write_text("#define FEXCORE_CHECKED_RAM_LIVE_V1 1\n")
        cmd = [TOOLS / "build_live_window.sh"]
        self.env.update(SUFFIX="", PS5_SOURCE_SMEM_COLLECTOR="ON")
        automatic = subprocess.check_output(cmd, env=self.env, text=True).splitlines()
        self.assertIn("-DPS5_FEXCORE:BOOL=ON", automatic)
        self.assertIn("-DPS5_FEX_CHECKED_IR:BOOL=ON", automatic)
        self.assertIn("-DFEX_ROOT:PATH=", automatic)
        legacy = subprocess.check_output(cmd, env=dict(self.env, PS5_FEXCORE="OFF"), text=True).splitlines()
        self.assertIn("-DPS5_FEXCORE:BOOL=OFF", legacy)
        self.assertIn("-DPS5_FEX_CHECKED_IR:BOOL=OFF", legacy)
        guard.write_text("#define UC_X86_PAIRED_STORES 1\n")
        self.assertNotEqual(subprocess.run(cmd, env=self.env, capture_output=True).returncode, 0)
        self.env.update(SUFFIX="_v3", PS5_SOURCE_SMEM_COLLECTOR="OFF")
        args = subprocess.check_output([*cmd, "--fex", deps], env=self.env, text=True).splitlines()
        for option in ("PS5_FEXCORE", "PS5_FEX_CHECKED_IR", "PS5_CPU_AUTO_PGO",
                       "PS5_OPTIMIZED_UNICORN", "PS5_SOURCE_SMEM_COLLECTOR"):
            self.assertIn(f"-D{option}:BOOL=ON", args)
        self.assertIn(f"-DFEX_ROOT:PATH={deps}", args)

    def test_interactive(self):
        self.executable("ps5_live", """[[ $PS5_FEX_PRIMARY$PS5_FEX_CONTINUOUS$PS5_FEX_GOAL30 == 111 ]]
[[ $PS5_CAPTURE_REUSE$PS5_SERVICE_INDEX$PS5_FEX_ADMIT$PS5_FEX_TIMING == 1100 ]]
printf "%s\\n" "$@"
""")
        image = self.root / "game image"
        image.touch()
        (self.root / "index.json").touch()
        (self.root / "compiler-x86-build").mkdir()
        self.executable("compiler-x86-build/first_draw", "exit 0")
        state = self.root / "state"
        cmd = [TOOLS / "run_fex_window.sh", self.root, image, self.root, self.root, state]
        metal = self.root / "Metal bin"
        metal.mkdir()
        self.env["METAL_BIN_DIR"] = str(metal)
        for tool in ("metal", "metallib", "metal-nm"):
            self.executable("Metal bin/" + tool, "exit 0")
        missing = subprocess.run(cmd, env=self.env, capture_output=True)
        self.assertNotEqual(missing.returncode, 0)
        self.assertIn(b"air-validate", missing.stderr)
        self.executable("Metal bin/air-validate", "exit 0")
        (self.root / "metal-build").mkdir()
        self.executable("metal-build/translate_stage", "echo expected INPUT.spv >&2; exit 1")
        old = subprocess.run(cmd, env=self.env, capture_output=True)
        self.assertNotEqual(old.returncode, 0)
        self.assertIn(b"--inline-precise", old.stderr)
        self.assertFalse(state.exists())
        self.executable("metal-build/translate_stage",
                        '[[ $5 == --inline-precise && $6 == --scalar-regions ]] && echo unsupported_stage >&2; exit 1')
        for _ in range(2):
            subprocess.run([TOOLS / "run_fex_window.sh", self.root, image, self.root, self.root, state],
                           env=self.env, check=True, capture_output=True)
        sessions = list(state.glob("window.*"))
        self.assertEqual(len(sessions), 2)
        for session in sessions:
            self.assertEqual(session.stat().st_mode & 0o077, 0)
            args = (session / "guest.json").read_text().splitlines()
            self.assertEqual(args, ["--window", str(image), "--execute-launch", "--experimental-fexcore",
                                    "--shader-library", str(self.root), "--cross-frame",
                                    "--experimental-shader-prep", "--shader-requests", str(session / "requests"),
                                    "--shader-exporter", str(self.root), "--shader-store", str(state / "store")])


if __name__ == "__main__":
    unittest.main()
