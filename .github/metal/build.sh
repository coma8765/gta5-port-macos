#!/bin/bash
set -euo pipefail
cd /private/tmp/ps5-m1-ci
export HOME=$PWD TMPDIR=$PWD/tmp PATH=/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin
mkdir -p tmp
python3 -B -m unittest discover -s src/.github/metal
export SDKROOT="$(xcrun --sdk macosx --show-sdk-path)"
cmake -G Ninja -S src -B build -DCMAKE_BUILD_TYPE=Release -DPython3_EXECUTABLE=/usr/bin/python3 \
  -DPS5_SOURCE_SMEM_COLLECTOR=ON -DPS5_STB_VORBIS_FILE="$PWD/stb_vorbis.c" \
  -DPS5_PACKAGED_UI=ON -DPS5_SSH_BENCH=OFF -DPS5_CPU=ON -DPS5_FEXCORE=ON \
  -DPS5_FEX_CHECKED_IR=ON -DFIXTURE_LLVM="$PWD/fixture-tools/bin"
cmake --build build --parallel 6
out=$(mktemp -d "$PWD/tmp/products.XXXXXXXX")
trap 'rm -rf "$out"' EXIT
export COPYFILE_DISABLE=1
if [[ ${BASELINE:-0} == 0 ]]; then
  mkdir "$out/metal-bin"
  cp build/texture_copy_test build/apps/macos/ui_scene_test "$out/metal-bin/"
  for bin in "$out"/metal-bin/*; do
    codesign --verify --strict "$bin"
    lipo "$bin" -verify_arch arm64
  done
  # CTest needs the FEX prefix and Unicorn wheel. Skip compiler intermediates
  # and the checked static Unicorn build, already linked into the probes.
  # Keep the native capability probe on both platforms. Preserve failures for
  # the dedicated CI test step, even when CTest exits nonzero.
  if [[ -f src/.github/physical-tests.txt ]]; then
    { cat src/.github/physical-tests.txt; echo cpu.cold_capability; } > "$out/physical.txt"
    ctest --test-dir build --parallel 1 --tests-from-file "$out/physical.txt" \
      --no-tests=error --output-on-failure --output-junit "$out/metal-bin/physical.xml" \
      > "$out/metal-bin/physical.log" 2>&1 || echo failed > "$out/metal-bin/physical.failed"
  fi
  tar -cf - --exclude=CMakeFiles --exclude=.cpu-qualification --exclude='build/deps/checked-*' \
      --exclude=Testing --exclude='.ninja*' build fixture-tools | \
      zstd -T3 -5 --long=27 -o "$out/checks.tar.zst"
fi
cmake -S src -B build -DPS5_SSH_BENCH=ON
cmake --build build --target ps5_live --parallel 6
cd "$out"
if [[ ${BASELINE:-0} == 1 ]]; then
  # The baseline only consumes the CLI. Use the pinned tree's bundle logic.
  PYTHONPATH="$HOME/src/tools" python3 -B -c 'from ssh_bench import bundle; from pathlib import Path; bundle(Path("../../build"), Path("ps5-cli"))'
  sed -i '' 's/${CMAKE_CURRENT_LIST_DIR}/$ENV{PS5_CONTROL_ROOT}/g' ps5-cli/CTestTestfile.cmake
  cp "$HOME/build/scoped_validation_fixture" ps5-cli/
  ditto -c -k --keepParent ps5-cli ps5-cli-macos-arm64.zip
  tar -cf "$HOME/products.tar" ps5-cli-macos-arm64.zip
  exit
fi
python3 -B ../../src/tools/package_macos.py "$HOME/build"
if [[ -f physical.txt ]]; then
  # Both ZIPs contain the same launcher and tools. Send those bytes once.
  zstd -3 --long=27 --patch-from=ps5-cli-macos-arm64.zip ps5-gui-macos-arm64.zip -o metal-bin/gui.patch
  shasum -a 256 ps5-gui-macos-arm64.zip > metal-bin/gui.sha256
fi
tar -cf - checks.tar.zst ps5-*-macos-arm64.zip metal-bin > "$HOME/products.tar"
