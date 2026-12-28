"""Verify shader relocation and release retirement from an independent ELF."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def check_graphics(live, fixture):
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp) / "graphics"
        subprocess.run([fixture, root, "1", "graphics"], check=True)
        readbacks = Path(tmp) / "readbacks"
        env = dict(os.environ, PS5_SCOPED_READBACK_DIR=str(readbacks), PS5_SCOPED_READBACK_CHANGES="0")
        result = subprocess.run([live, root, "--execute-session", "--validate-runtime",
                                 "--menu-probe-flips", "1,2,3", "--extended-mappings"],
                                capture_output=True, text=True, timeout=80, env=env)
        info = json.loads(result.stdout)
        if info["reason"] == "backend_unqualified":
            sys.exit(77)
        assert result.returncode == 1 and info["reason"] == "unresolved_call", info
        assert info["executed"] and info["nid"] == "BBBBBBBBBBB", info
        assert info["shader_calls"] == 2 and info["agc_version"] == 7, info
        assert info["mapped_bytes"] == 16384 and info["command_words"] == 8, info
        assert info["graphics_submission"] == "release_only", info
        assert info["retired_submissions"] == info["retired_releases"] == 1, info
        assert info["retired_dma"] == info["frames"] == info["menu_deliveries"] == 0, info
        assert info["shared_indexed_flips"] == info["indexed_flips"] == info["specialized_attempts"] == 0
        assert info["cpu_feedback_draws"] == info["shared_feedback_draws"] == info["feedback_dispatches"] == 0
        assert info["chain_dispatches"] == info["chain_flips"] == 0
        assert info["automatic_dispatches"] == info["automatic_flips"] == 0
        assert not readbacks.exists(), "a release must not count as a menu image"


if __name__ == "__main__":
    check_graphics(*sys.argv[1:])
