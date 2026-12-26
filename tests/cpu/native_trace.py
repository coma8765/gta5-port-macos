"""Private trace activation, boundaries, binary format and safe publication."""
import os
from pathlib import Path
import stat
import struct
import subprocess
import sys
import tempfile


def test(binary, frame):
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / 'private.bin'
        env = dict(os.environ, PS5_EXPERIMENT_ARM_NATIVE='1', PS5_FEX_TIMING='1',
                   PS5_ARM_PRIVATE_TRACE=str(path))

        def run(*args, **overrides):
            return subprocess.run([binary, *args], env={**env, **overrides}, check=True,
                                  capture_output=True).stderr

        run(PS5_EXPERIMENT_ARM_NATIVE='0')
        run(PS5_FEX_TIMING='0')
        run(PS5_ARM_PRIVATE_TRACE='')
        assert not list(path.parent.iterdir())
        assert b'status=overflow' in run('overflow')
        assert not list(path.parent.iterdir())
        assert b'status=complete' in run()
        assert stat.S_IMODE(path.stat().st_mode) == 0o600
        words = [0x100000, 0x100001, 0, 0x100000, 0] + [0x100002, 0] * frame
        assert path.read_bytes() == struct.pack(f'<{len(words)}Q', *words)
        path.write_bytes(b'keep')
        assert b'status=write_failed' in run()
        assert path.read_bytes() == b'keep' and list(path.parent.iterdir()) == [path]
        path.unlink()
        path.symlink_to('absent')
        assert b'status=write_failed' in run()
        assert path.is_symlink() and not path.exists()


if __name__ == '__main__':
    test(sys.argv[1], int(sys.argv[2]))
