"""Fail on regression of the mapped smoke path, skip unavailable host features."""
import errno
import subprocess
import sys
from pathlib import Path

try:
    result = subprocess.run([sys.argv[1], "smoke"], timeout=10)
except OSError as error:
    if error.errno in (errno.ENOEXEC, 86):  # Darwin EBADARCH
        sys.exit(77)
    raise
if result.returncode:
    sys.exit(result.returncode)
if Path(sys.argv[1]).name == "ps5_unicorn":
    subprocess.run([sys.argv[1], "tls"], check=True, timeout=5)
    control = subprocess.run([sys.argv[1], "tls_same_base"], capture_output=True, timeout=5)
    if control.returncode != 1 or control.stderr.strip() != b"fs_base":
        raise RuntimeError(f"TLS negative control: {control}")
