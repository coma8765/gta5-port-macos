"""Check static launch prerequisites without compiling or fetching dependencies."""
from pathlib import Path
import subprocess
import sys
import tempfile


with tempfile.TemporaryDirectory() as scratch:
    prefix = Path(scratch) / "unicorn"
    headers = prefix / "include/unicorn"
    headers.mkdir(parents=True)
    (headers / "unicorn.h").touch()
    (prefix / "lib").mkdir()
    (prefix / "lib/libunicorn.a").touch()
    command = [sys.argv[1], "-S", Path(__file__).resolve().parents[2], "-B", Path(scratch) / "build",
               "-G", "Unix Makefiles", "-DCMAKE_BUILD_TYPE=Release", "-DPS5_CPU_AUTO_PGO=OFF",
               "-DPS5_ARM_STATIC_LAUNCH=ON", "-DPS5_OPTIMIZED_UNICORN=OFF",
               f"-DUNICORN_ROOT={prefix}", *sys.argv[2:]]
    result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if not result.returncode or "Static launch requires unicorn/x86-checked-ret.h" not in result.stdout:
        raise AssertionError(result.stdout)
    (headers / "x86-checked-ret.h").touch()
    subprocess.run(command, check=True)
