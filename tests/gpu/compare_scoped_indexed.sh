#!/bin/bash
# Run from the repository root on a Metal-capable Mac. Example:
#   git archive bfd4ecb7 src/gpu/metal | tar -x -C build --strip-components 1
#   git show bfd4ecb7:experiments/gpu/scoped_indexed.mm > build/reference.mm
#   bash tests/gpu/compare_scoped_indexed.sh build/reference.mm build/parity
set -eu
if [[ $# != 2 || ! -f "$1" ]]; then
    echo 'usage: compare_scoped_indexed.sh TRUSTED_REFERENCE.mm NEW_BUILD_DIR' >&2
    exit 2
fi
mkdir "$2"
export SDKROOT="$(xcrun --sdk macosx --show-sdk-path)"
flags=(-std=c++20 -O2 -Iinclude -Isrc -Iexperiments/gpu)
clang++ "${flags[@]}" -fobjc-arc -Drender_scoped_indexed=reference_scoped_indexed \
    -DColorBatch=ReferenceColorBatch -DColorStreams=ReferenceColorStreams -c "$1" -o "$2/reference.o"
clang++ "${flags[@]}" -fobjc-arc -c experiments/gpu/scoped_indexed.mm -o "$2/candidate.o"
clang++ "${flags[@]}" -DPS5_INDEXED_PARITY tests/gpu/scoped_indexed.cpp \
    "$2/reference.o" "$2/candidate.o" -framework Metal -framework Foundation -o "$2/compare"
"$2/compare"
