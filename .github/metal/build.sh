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
mkdir "$out/metal-bin"
cp build/texture_copy_test build/apps/macos/ui_scene_test "$out/metal-bin/"
for bin in "$out"/metal-bin/*; do
  codesign --verify --strict "$bin"
  lipo "$bin" -verify_arch arm64
done
# CTest needs the FEX prefix and Unicorn wheel. Skip compiler intermediates
# and the checked static Unicorn build, already linked into the probes.
export COPYFILE_DISABLE=1
tar -cf - --exclude=CMakeFiles --exclude=.cpu-qualification --exclude='build/deps/checked-*' \
    --exclude=Testing --exclude='.ninja*' build fixture-tools | \
    zstd -T3 -1 --long=26 -o "$out/checks.tar.zst"
cmake -S src -B build -DPS5_SSH_BENCH=ON
cmake --build build --target ps5_live --parallel 6
cd "$out"
python3 -B ../../src/tools/package_macos.py "$HOME/build"
tar -cf - checks.tar.zst ps5-*-macos-arm64.zip metal-bin > "$HOME/products.tar"
