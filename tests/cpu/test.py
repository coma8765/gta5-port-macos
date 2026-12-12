"""Fail on regression of the mapped smoke path, skip unavailable host features."""
import errno
import subprocess
import sys

try:
    result = subprocess.run([sys.argv[1], "smoke"], timeout=10)
except OSError as error:
    if error.errno in (errno.ENOEXEC, 86):  # Darwin EBADARCH
        sys.exit(77)
    raise
sys.exit(result.returncode)
