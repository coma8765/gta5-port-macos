#!/bin/bash
# Build only the embedded MIT-licensed FEXCore. No guest loader or Linux runtime.
set -euo pipefail
if [[ "$(uname -sm)" != "Darwin arm64" || $# != 1 ]]; then
    echo "Usage on Apple Silicon: $0 /path/to/private-fex-prefix" >&2
    exit 2
fi
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$1"
prefix=$(cd "$1" && pwd)
src="$prefix/source"
build="$prefix/build"
revision=f11af159d180c7f906b43c4fa3fd660f493ee18f
if [[ ! -e "$src" ]]; then
    git init -q "$src"
    git -C "$src" remote add origin https://github.com/JackTYM/FEX.git
    git -C "$src" fetch --depth 1 origin "$revision"
    git -C "$src" checkout -q --detach "$revision"
fi
if [[ $(git -C "$src" rev-parse HEAD) != "$revision" ]]; then
    echo "Unexpected FEX revision. Use a new prefix." >&2
    exit 1
fi
# Gitlinks in the pinned tree select the exact dependency commits.
git -C "$src" submodule update --init --depth 1 --jobs 4
# Require the pinned source plus exactly our local changes on repeated builds.
# Assemble the expected tree in a private index without staging changes for the user.
(
    cd "$src"
    export GIT_INDEX_FILE="$prefix/expected-index"
    git read-tree "$revision"
    patches=("$here/runtime.patch" "$here/dispatch.patch" "$here/frontend.patch" "$here/memory.patch" "$here/flags.patch" "$here/chaining.patch" "$here/accounting.patch" "$here/group-memory.patch" "$here/vex.patch" "$here/vector-memory.patch" "$here/scalar.patch" "$here/metrics.patch" "$here/jit-scope.patch" "$here/more-moves.patch" "$here/stack.patch" "$here/cmov.patch" "$here/setcc.patch" "$here/word.patch" "$here/packed.patch" "$here/widen.patch" "$here/byte.patch" "$here/accum.patch" "$here/cmovram.patch" "$here/unary.patch" "$here/vecshift.patch" "$here/movword.patch" "$here/imul.patch" "$here/legacyfp.patch" "$here/lowbyte.patch" "$here/shift.patch" "$here/ucom.patch" "$here/convert.patch" "$here/insert.patch" "$here/precise-poll.patch" "$here/unaligned.patch" "$here/roots.patch" "$here/packmath.patch" "$here/fastram.patch" "$here/fastbudget.patch" "$here/alignalu.patch" "$here/fpguard.patch" "$here/groupff.patch" "$here/groupf7.patch" "$here/groupf6.patch" "$here/aluimm.patch" "$here/prefix-polls.patch" "$here/retshift.patch" "$here/movenext.patch" "$here/packednext.patch" "$here/pushimm.patch" "$here/movesplit.patch" "$here/widenbroadcast.patch" "$here/bmishift.patch" "$here/sibbase.patch" "$here/conditions.patch" "$here/shiftqueue.patch" "$here/packedqueue.patch" "$here/rotatequeue.patch" "$here/bytequeue.patch" "$here/minqueue.patch" "$here/logicqueue.patch" "$here/fpqueue.patch" "$here/scanqueue.patch" "$here/carryqueue.patch" "$here/bcastqueue.patch" "$here/rotqueue.patch" "$here/doublequeue.patch" "$here/roundqueue.patch" "$here/movsdnext.patch" "$here/bitnext.patch" "$here/blendsnext.patch" "$here/lanesnext.patch" "$here/countnext.patch" "$here/rangereuse.patch" "$here/budgetreg.patch" "$here/alignpath.patch" "$here/regionsopt.patch" "$here/guardcache.patch" "$here/jumpmem.patch" "$here/vmulsd.patch" "$here/vaddss-memory.patch")
    if [[ ${PS5_FEX_BUILD_CODE_MAP:-0} == 1 || ${PS5_FEX_BUILD_BLOCK_PROFILE:-0} == 1 ]]; then
        patches+=("$here/attribution.patch")
    fi
    if [[ ${PS5_FEX_BUILD_HOT_REGIONS:-0} == 1 ]]; then
        patches+=("$here/hotregions.patch")
    fi
    patches+=("$here/admission.patch")
    if [[ ${PS5_FEX_BUILD_VECTOR_BOUNDS:-0} == 1 ]]; then
        patches+=("$here/vectorbounds.patch")
    fi
    patches+=("$here/fusetest.patch")
    patches+=("$here/retainflags.patch")
    patches+=("$here/directpage.patch")
    patches+=("$here/vex-float.patch")
    patches+=("$here/goal30layout.patch" "$here/goal30memory.patch"
              "$here/goal30vector.patch" "$here/goal30guards.patch")
    if [[ ${PS5_FEX_BUILD_ENTRYPAIR30:-0} == 1 ]]; then
        patches+=("$here/entrypair30.patch")
    fi
    if [[ ${PS5_FEX_BUILD_FAST_TLB:-0} == 1 ]]; then patches+=("$here/fasttlb.patch"); fi
    if [[ ${PS5_FEX_BUILD_POLL_SHARE:-0} == 1 ]]; then patches+=("$here/poll-share.patch"); fi
    cheap=0
    if [[ ${PS5_FEX_BUILD_CHEAP_GUARDS:-0} == 1 || ${PS5_FEX_BUILD_CHEAP_MEMORY:-0} == 1 || ${PS5_FEX_BUILD_CHEAP_ENTRY:-0} == 1 ]]; then cheap=1; fi
    if [[ $cheap == 1 || ${PS5_FEX_BUILD_BLOCK_BUDGET:-0} == 1 || ${PS5_FEX_BUILD_REGION_POLL:-0} == 1 ||
          ${PS5_FEX_BUILD_VALIDATED_RANGE:-0} == 1 || ${PS5_FEX_BUILD_LAZY_FLAGS:-0} == 1 ||
          ${PS5_FEX_BUILD_REGION_REGS:-0} == 1 ]]; then
        patches+=("$here/sevenlayout.patch")
    fi
    if [[ ${PS5_FEX_BUILD_BLOCK_BUDGET:-0} == 1 ]]; then patches+=("$here/blockbudget.patch"); fi
    if [[ ${PS5_FEX_BUILD_BLOCK_BUDGET:-0} == 1 && ${PS5_FEX_BUILD_ENTRYPAIR30:-0} == 1 ]]; then
        patches+=("$here/blockbudget-short.patch")
    fi
    if [[ ${PS5_FEX_BUILD_REGION_POLL:-0} == 1 ]]; then patches+=("$here/regionpoll.patch"); fi
    if [[ ${PS5_FEX_BUILD_VALIDATED_RANGE:-0} == 1 ]]; then patches+=("$here/validatedrange.patch"); fi
    if [[ ${PS5_FEX_BUILD_LAZY_FLAGS:-0} == 1 ]]; then patches+=("$here/lazyflags.patch"); fi
    if [[ ${PS5_FEX_BUILD_LAZY_FLAGS:-0} == 1 && ${PS5_FEX_BUILD_POLL_SHARE:-0} == 1 ]]; then
        patches+=("$here/lazyflags-share.patch")
    fi
    if [[ ${PS5_FEX_BUILD_REGION_REGS:-0} == 1 ]]; then patches+=("$here/regionregs.patch"); fi
    if [[ $cheap == 1 ]]; then patches+=("$here/cheaplayout.patch"); fi
    if [[ ${PS5_FEX_BUILD_CHEAP_GUARDS:-0} == 1 ]]; then patches+=("$here/cheapguards.patch"); fi
    if [[ ${PS5_FEX_BUILD_CHEAP_MEMORY:-0} == 1 ]]; then patches+=("$here/cheapmemory.patch"); fi
    if [[ ${PS5_FEX_BUILD_CHEAP_ENTRY:-0} == 1 ]]; then patches+=("$here/cheapentry.patch"); fi
    if [[ ${PS5_FEX_BUILD_BLOCK_PROFILE:-0} == 1 ]]; then patches+=("$here/block-profile.patch"); fi
    if [[ ${PS5_FEX_BUILD_N0:-0} == 1 ]]; then patches+=("$here/n0.patch"); fi
    patches+=("$here/arm-code-buffer.patch")
    patches+=("$here/scoped-ss.patch")
    patches+=("$here/vex-move-high.patch")
    patches+=("$here/vex-c4-arithmetic.patch")
    patches+=("$here/vex-logic-dup.patch")
    patches+=("$here/checked-wide-logic.patch")
    patches+=("$here/scoped-minmax.patch")
    patches+=("$here/scoped-divss.patch")
    for patch in "${patches[@]}"; do git apply --cached "$patch"; done
    if ! git diff --quiet; then
        # Only patch a clean pinned checkout. In particular, reject stale
        # SyscallHandler vtables before modifying any source or headers.
        git diff --quiet "$revision" -- || {
            echo "Unexpected FEX edits. Use a fresh prefix." >&2
            exit 1
        }
        git diff --cached --binary "$revision" | git apply
        git diff --quiet
    fi
)

cmake -S "$src" -B "$build" -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=arm64 \
    -DENABLE_CCACHE=OFF -DENABLE_LTO=OFF -DBUILD_TESTING=OFF \
    -DBUILD_FEXCONFIG=OFF -DBUILD_FEX_LINUX_TESTS=OFF -DBUILD_THUNKS=OFF \
    -DENABLE_FEX_ALLOCATOR=OFF -DENABLE_JEMALLOC_GLIBC_ALLOC=OFF -DENABLE_OFFLINE_TELEMETRY=OFF \
    -DCMAKE_DISABLE_FIND_PACKAGE_fmt=ON -DCMAKE_DISABLE_FIND_PACKAGE_range-v3=ON \
    -DCMAKE_DISABLE_FIND_PACKAGE_unordered_dense=ON -DCMAKE_DISABLE_FIND_PACKAGE_xxhash=ON
cmake --build "$build" --target FEXCore JemallocLibs --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-4}"

# Keep source and generated headers separate, mirroring FEX's include paths.
mkdir -p "$prefix/include" "$prefix/lib"
cd "$prefix"
ln -sfn ../source/FEXCore/include/FEXCore include/FEXCore
ln -sfn ../source/External/fmt/include/fmt include/fmt
ln -sfn ../source/External/unordered_dense/include/ankerl include/ankerl
ln -sfn build/include generated
# Standalone static linkage preserves hardened runtime library validation with
# the project's ad-hoc signatures. Fold in the pinned transitive archives.
xcrun libtool -static -o lib/libFEXCore.a \
    build/FEXCore/Source/{libFEXCore,libFEXCore_Base,libJemallocLibs}.a \
    build/External/{fmt/libfmt,cephes/libcephes_128bit}.a \
    build/External/xxhash/cmake_unofficial/libxxhash.a \
    build/External/SoftFloat-3e/libsoftfloat_3e.a
lipo lib/libFEXCore.a -verify_arch arm64
if [[ ${PS5_FEX_BUILD_BLOCK_PROFILE:-0} == 1 ]]; then touch fex-block-v2; fi
printf 'FEXCore revision %s ready in %s\n' "$revision" "$prefix"
