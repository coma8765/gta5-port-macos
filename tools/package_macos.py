"""Stage two relocatable Apple Silicon developer builds from one Release tree."""
import shutil
import subprocess
import sys
from pathlib import Path

from ssh_bench import bundle


def archive(root):
    subprocess.run(["ditto", "-c", "-k", "--keepParent", root,
                    f"{root.name}-macos-arm64.zip"], check=True)


def main(build):
    cli = Path("ps5-cli")
    gui = Path("ps5-gui")
    bundle(build, cli)
    shutil.copy2(build / "scoped_validation_fixture", cli)
    subprocess.run(["codesign", "--verify", cli / "ps5_live"], check=True)
    archive(cli)

    gui.mkdir()
    app = gui / "ps5_ui.app"
    subprocess.run(["ditto", build / "apps/macos/ps5_ui.app", app], check=True)
    subprocess.run(["codesign", "--verify", "--deep", app], check=True)
    runner = gui / "runner"
    shutil.copytree(cli, runner)
    shutil.copy2(build / "apps/macos/ui_runtime_fixture", runner)
    shutil.copytree(build / "draw", runner / "draw")
    archive(gui)


if __name__ == "__main__":
    main(Path(sys.argv[1]))
