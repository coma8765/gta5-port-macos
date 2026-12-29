"""Start independently generated ELF guests through the common session CLI."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "content"))
from parity import pack

live, fixture = sys.argv[1:]


def run(root, *options, status=1, env=None):
    result = subprocess.run([live, root, *options],
                            capture_output=True, text=True, timeout=80, env=env)
    if '"reason":"backend_unqualified"' in result.stdout:
        print(result.stderr[-2000:], file=sys.stderr)
        sys.exit(77)
    assert result.returncode == status, (result.returncode, result.stdout, result.stderr[-2000:])
    info = json.loads(result.stdout)
    if root.is_file():
        assert info["source_unchanged"] is True, info
    return info


def launch(root, *options):
    info = run(root, *options)
    assert info["executed"] and info["reason"] == "unresolved_call", info
    assert info["nid"] == "BBBBBBBBBBB" and info["return_pc"], info
    assert info["graphics_submission"] == "not_reached", info
    return info


with tempfile.TemporaryDirectory() as tmp:
    # Both guests finish CRT setup, then reach the same missing import from
    # different call sites. The second checks each worker's result in guest code.
    tree, other = Path(tmp) / "callbacks", Path(tmp) / "workers"
    subprocess.run([fixture, tree, "7", "indirect"], check=True)
    subprocess.run([fixture, other, "2", "recycle"], check=True)
    package = Path(tmp) / "unnamed.dat"
    original = pack(tree, clusters=208)
    package.write_bytes(original)
    for source in (tree, package):
        prepared = run(source, "--prepare-session", status=0)
        assert not prepared["executed"] and prepared["reason"] == "prepared", prepared
    callbacks = launch(tree)
    assert callbacks["service_count"] == 3 + 7 and not callbacks["workers_started"], callbacks
    for source, args in ((package, ()), (tree, ("--auto",)), (package, ("--auto",)),
                         (tree, ("--execute-scoped",))):
        info = launch(source, *args)
        for key in ("return_pc", "service_count", "nid"):
            assert info[key] == callbacks[key], info
    workers = launch(other, "--execute-session")
    assert workers["service_count"] == 3 + 2 * 2, workers
    assert workers["workers_started"] == workers["workers_exited"] == 2, workers
    assert workers["return_pc"] != callbacks["return_pc"], (callbacks, workers)

    state = Path(tmp) / "state"
    saved = run(package, "--auto", "--checkpoint-save", state, "--checkpoint-after-init", status=0)
    assert saved["reason"] == "checkpoint_saved", saved
    restored = launch(tree, "--execute-session", "--checkpoint-load", state)
    assert restored["return_pc"] == callbacks["return_pc"], restored
    mismatch = run(other, "--auto", "--checkpoint-load", state)
    assert not mismatch["executed"] and mismatch["reason"] == "checkpoint_incompatible", mismatch
    indexed = Path(tmp) / "indexed"
    tools = {key: str(Path(tmp) / key) for key in
             ("PS5_INDEXED_FIRST_DRAW", "PS5_INDEXED_SPIRV_VAL", "PS5_INDEXED_TRANSLATE_STAGE")}
    environment = {**os.environ, **tools}
    saved = run(tree, "--auto", "--checkpoint-save", indexed, "--checkpoint-after-init",
                status=0, env=environment)
    assert saved["reason"] == "checkpoint_saved", saved
    same = run(tree, "--auto", "--checkpoint-load", indexed, env=environment)
    assert same["executed"] and same["return_pc"] == callbacks["return_pc"], same
    for key in tools:
        mismatch = run(tree, "--auto", "--checkpoint-load", indexed,
                       env={**environment, key: tools[key] + "-changed"})
        assert not mismatch["executed"] and mismatch["reason"] == "checkpoint_incompatible", mismatch
    assert package.read_bytes() == original and pack(tree, clusters=208) == original

    (tree / "sce_module/libc.prx").unlink()
    missing = run(tree)
    assert not missing["executed"] and missing["reason"] == "missing_scoped_module", missing

    for flag in ("--checkpoint-load", "--capture-submission", "--gpu-capture-dir"):
        result = subprocess.run([live, tmp, "--execute-session", "--stop-after-first-submission", flag, "unused"],
                                capture_output=True, text=True, timeout=10)
        assert result.returncode == 2 and not result.stdout, (flag, result)
