#!/usr/bin/env bash
# Only public dependencies cross from the packaging build. Do not reuse its
# CMake cache, launchers, compiler cache or synthetic PGO products.
set -euo pipefail
arch -x86_64 /usr/bin/true || softwareupdate --install-rosetta --agree-to-license
zstd -dc checks.tar.zst | tar -xf - build/deps fixture-tools
python3 -c 'import sys; assert sys.version_info >= (3, 10)'
python3 -m pip install --only-binary=:all: --target "$RUNNER_TEMP/python" capstone==5.0.7
export PYTHONPATH="$RUNNER_TEMP/python"
echo "PYTHONPATH=$PYTHONPATH" >> "$GITHUB_ENV"

case "$1" in
  fixture) mode=PS5_ARM_NATIVE_FIXTURE; targets=(native_static_test native_owner_test) ;;
  worker) mode=PS5_ARM_STATIC_LAUNCH; targets=(ps5_live ps5_native_text) ;;
  *) exit 2 ;;
esac
cmake -G "Unix Makefiles" -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON \
  -DPS5_SSH_BENCH=OFF -DPS5_CPU=ON -DPS5_FEXCORE=ON -DPS5_FEX_CHECKED_IR=ON -DPS5_CPU_AUTO_PGO=OFF \
  -D"$mode"=ON -DFIXTURE_LLVM="$PWD/fixture-tools/bin" -DPython3_EXECUTABLE="$(command -v python3)"
cmake --build build --target "${targets[@]}" --parallel 4
