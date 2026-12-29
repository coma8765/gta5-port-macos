#!/bin/bash
# Clean profile directory per revision. Never reuse instrumented products for timings.
set -euo pipefail
scripts=$(cd "$(dirname "$0")" && pwd)
source_dir=$(cd "$1" && pwd)
build=$2
out=$3
mkdir -p "$out/raw"
cd "$source_dir"
if [[ ${COVERAGE_PREBUILT:-0} != 1 ]]; then
  flags='-O1 -DNDEBUG -fprofile-instr-generate -fcoverage-mapping'
  cmake -S . -B "$build" -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_CXX_FLAGS_RELEASE="$flags" -DCMAKE_OBJCXX_FLAGS_RELEASE="$flags" \
    -DPS5_CPU_AUTO_PGO=OFF -DPS5_CPU=ON -DPS5_FEXCORE=ON -DPS5_FEX_CHECKED_IR=ON \
    -DPS5_PACKAGED_UI=ON -DPS5_SOURCE_SMEM_COLLECTOR=ON -DPS5_STB_VORBIS_FILE="$RUNNER_TEMP/stb_vorbis.c" \
    -DPython3_EXECUTABLE="$(command -v python3)" -DFIXTURE_LLVM="$RUNNER_TEMP/fixture-tools/bin"
  cmake --build "$build" --parallel 4
fi
bash "$scripts/select-tests.sh" "$build"
status=0
LLVM_PROFILE_FILE="$out/raw/%m.profraw" ctest --test-dir "$build" --parallel 1 \
  --tests-from-file "$build/selected.txt" --no-tests=error --output-on-failure \
  --output-junit "$out/tests.xml" > "$out/ctest.log" 2>&1 || status=$?
echo "$status" > "$out/ctest-status"
tail -40 "$out/ctest.log"
# Keep partial coverage visible on failed tests, but propagate failure to CI.
xcrun llvm-profdata merge -sparse "$out/raw" -o "$out/merged.profdata"
python3 "$scripts/measure-lines.py" "$source_dir" "$build" "$out" "${@:4}"
exit "$status"
