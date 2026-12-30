"""Delay a real shader response and offer it to another generated session."""

from pathlib import Path
import shutil
import signal
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/anyps5"))
import live_export_worker as worker
from export_shader_projection import PROOF

real_export = worker.export


def export(exporter, projected, seq):
    root = exporter.work.parent
    if projected or seq != "1":
        return real_export(exporter, projected, seq)
    if root.name == "stale-b":
        # Return A's finished bundle with B's own frame.ps5s still in place.
        source = root.parent / "held-a" / seq
        frame = root / seq
        shutil.copytree(source / "export", frame / "export")
        if (source / PROOF).is_file():
            shutil.copyfile(source / PROOF, frame / PROOF)
        shutil.copytree(source / "pack", frame / "pack")
        return True

    ok = real_export(exporter, projected, seq)
    if ok and root.name == "held-a":
        (root / "held").touch(exist_ok=False)
        # Cancellation must reap this worker without an acknowledgement.
        # Bound its lifetime even if the test parent crashes.
        signal.alarm(10)
        signal.pause()
        return False
    return ok


if __name__ == "__main__":
    worker.export = export
    worker.main()
