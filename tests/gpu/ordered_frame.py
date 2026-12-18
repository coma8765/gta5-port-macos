"""Exercise registered target selection and interleaved fills at the replay CLI."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile


capture = subprocess.check_output([sys.argv[2], "ordered_frame"], timeout=5)
capture_hash = hashlib.sha256(capture).hexdigest()


def run(address, *, slot=0, hash_value=capture_hash, renderer="generated_profiles", draws=(), data=capture, prefix=None):
    with tempfile.TemporaryDirectory() as directory:
        base = Path(directory)
        submission, manifest, registration = (base / name for name in ("capture.ps5s", "frame.json", "registration.json"))
        submission.write_bytes(data)
        manifest.write_text(json.dumps(dict(version=1, capture_sha256=hash_value, renderer=renderer,
                                           queue=1, sequence=1, draws=draws)))
        registration.write_text(json.dumps(dict(version=1, capture_sha256=hashlib.sha256(data).hexdigest(), handle=1, slot=slot,
                                                address=address, width=320, height=180, row_bytes=1280)))
        mode = "--ordered-frame" if prefix is None else "--ordered-prefix"
        args = [sys.argv[1], "--submission", submission, mode, manifest, "--registration", registration]
        if prefix is not None:
            args.append(str(prefix))
        return subprocess.run(args, capture_output=True, timeout=20)


def reject(result, reason):
    assert result.returncode == 1 and not result.stdout, result
    assert result.stderr.split()[0] == ("reason=" + reason).encode(), result.stderr


base = 0x200000000
early = base + 0x100000
latest = base + 12 * 0x100000
reject(run(latest, slot=1), "ordered_flip_registration_mismatch")
reject(run(latest, hash_value="0" * 64), "ordered_frame_capture_mismatch")
reject(run(base), "ordered_flip_target_not_rendered")
reject(run(latest, renderer="compiled"), "missing_ordered_draw_artifact")
reject(run(latest, renderer="compiled", prefix=1), "missing_ordered_draw_artifact")
reject(run(latest, renderer="compiled", prefix=0), "invalid_ordered_prefix_count")
reject(run(latest, prefix=1), "ordered_prefix_requires_compiled_artifacts")
reject(run(latest, renderer="compiled", draws=[dict(status="unavailable", packet_word_offset=192)]),
       "ordered_draw_artifact_unavailable")

for fixture, reason in (("ordered_sampled_release", "replay_memory_write_alias"),
                        ("ordered_target_release", "replay_memory_write_alias"),
                        ("ordered_unknown_release", "unsupported_replay_memory_write")):
    data = subprocess.check_output([sys.argv[2], fixture], timeout=5)
    reject(run(latest, hash_value=hashlib.sha256(data).hexdigest(), data=data), reason)

first, last = run(early), run(latest)
if first.returncode == 77:
    assert not first.stdout and last.returncode == 77 and not last.stdout
    sys.exit(77)
for result in (first, last):
    assert result.returncode == 0 and len(result.stdout) == 320 * 180 * 4, result.stderr
    fields = dict(x.split("=", 1) for x in result.stderr.decode().split()[1:])
    assert fields["completed"] == "true" and fields["draws"] == "6", fields
    assert fields["groups"] == "3" and fields["flip_slot"] == "0", fields
    assert fields["presented"] == "false", fields
assert first.stdout != last.stdout, "Both registrations selected the same image"
again = run(latest)
assert (again.returncode, again.stdout, again.stderr) == (last.returncode, last.stdout, last.stderr)
