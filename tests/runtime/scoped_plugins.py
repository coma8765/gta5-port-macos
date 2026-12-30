"""Exercise the plugin trap index with two generated PRXs sharing one service."""
from pathlib import Path
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory() as folder:
    app = Path(folder) / "plugin"
    subprocess.run([sys.argv[1], app, "1", "plugin"], check=True)
    sys.exit(subprocess.run([sys.argv[2], app]).returncode)
