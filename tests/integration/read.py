"""Exercise the same generated caller and preopened file through both sources."""
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "content"))
from parity import pack

with tempfile.TemporaryDirectory() as scratch:
    image = Path(scratch) / "C.ffpfsc"
    image.write_bytes(pack(Path(sys.argv[2]) / "C", reverse=True))
    sys.exit(subprocess.run([sys.argv[1], sys.argv[2], "--read", image], timeout=8).returncode)
