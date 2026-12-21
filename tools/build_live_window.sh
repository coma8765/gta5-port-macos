#!/bin/bash
# Build only. Supply the prepared realtime bundle via REALTIME_ROOT or place
# realtime-33ms alongside this checkout. Set FEX_ROOT for offline use.
set -euo pipefail
unset CDPATH

usage() {
    cat <<'HELP'
Usage: tools/build_live_window.sh [--fex FEX_PREFIX] [build-dir]
--fex uses a prepared experiments/fex/build.sh prefix, source SMEM,
checked IR and automatic CPU PGO (default build-live-fex).
Build local ps5_live in Release mode on Apple silicon (default build-live-window).

Environment overrides:
  REALTIME_ROOT               prepared bundle (default ../realtime-33ms)
  PS5_FEXCORE                 ON (default) or OFF for a legacy build
  FEX_ROOT                    existing pinned prefix (default fetch and build)
  UNICORN_ROOT                patched arm64 Unicorn prefix (bundle/deps)
  PS5_STB_VORBIS_FILE         pinned source (bundle/deps/stb_vorbis.c)
  PS5_PRIVATE_SMEM_COLLECTOR  prepared collector (bundle/collector)
  PS5_SOURCE_SMEM_COLLECTOR   ON to build from source instead (default OFF)
  FIXTURE_LLVM                LLVM tools for live controls (project default)
  JOBS                        parallel jobs (default 4)
HELP
}

fail() { printf 'build_live_window: %s\n' "$*" >&2; exit 1; }
if [[ ${1:-} == --help || ${1:-} == -h ]]; then usage; exit 0; fi
fex=
if [[ ${1:-} == --fex ]]; then
    [[ -n ${2:-} ]] || { usage >&2; exit 2; }
    fex=$(cd "$2" && pwd -P) || fail "check FEX prefix"
    [[ -r $fex/lib/libFEXCore.a ]] || fail "missing FEXCore archive"
    grep -q '^#define FEXCORE_CHECKED_RAM_LIVE_V1 1$' "$fex/include/FEXCore/HLE/SyscallHandler.h" ||
        fail "rebuild the FEX prefix with the current experiments/fex/build.sh"
    shift 2
fi
if (( $# > 1 )); then usage >&2; exit 2; fi
[[ $(uname -s) == Darwin && $(uname -m) == arm64 ]] || fail "native Apple silicon shell required"

root=$(cd "$(dirname "$0")/.." && pwd -P)
build=${1:-"$root/build-live-window"}
bundle=${REALTIME_ROOT:-"$root/../realtime-33ms"}
prefix=${UNICORN_ROOT:-"$bundle/deps"}
vorbis=${PS5_STB_VORBIS_FILE:-"$bundle/deps/stb_vorbis.c"}
source_smem=${PS5_SOURCE_SMEM_COLLECTOR:-OFF}
if [[ -n $fex ]]; then
    build=${1:-"$root/build-live-fex"}
    source_smem=ON
fi
case "$source_smem" in
    ON)
        [[ -z ${PS5_PRIVATE_SMEM_COLLECTOR:-} ]] || fail "select only one live SMEM collector"
        collector=
        ;;
    OFF)
        collector=${PS5_PRIVATE_SMEM_COLLECTOR:-"$bundle/collector"}
        collector=$(cd "$collector" && pwd -P) || fail "check REALTIME_ROOT or PS5_PRIVATE_SMEM_COLLECTOR"
        for file in "$collector/smem_live_wrapper.hpp" "$collector/build-review/"libsmem_live_{wrapper,collector}.a; do
            [[ -f $file && -r $file ]] || fail "missing dependency: $file"
        done
        ;;
    *) fail "PS5_SOURCE_SMEM_COLLECTOR must be ON or OFF" ;;
esac
enable_fex=${PS5_FEXCORE:-ON}
[[ $enable_fex == ON || $enable_fex == OFF ]] || fail "PS5_FEXCORE must be ON or OFF"
if [[ -n ${FEX_ROOT:-} && $FEX_ROOT != /* ]]; then FEX_ROOT="$PWD/$FEX_ROOT"; fi
jobs=${JOBS:-4}
[[ $jobs =~ ^[1-9][0-9]*$ ]] || fail "JOBS must be a positive integer"

[[ $vorbis == /* ]] || vorbis="$PWD/$vorbis"
prefix=$(cd "$prefix" && pwd -P) || fail "check REALTIME_ROOT or UNICORN_ROOT"
include="$prefix/include"
archive="$prefix/lib/libunicorn.a"
for file in "$archive" "$include/unicorn/"{unicorn,x86-checked-guard,x86-checked-ret,x86-resident-dispatch}.h \
            "$vorbis"; do
    [[ -f $file && -r $file ]] || fail "missing dependency: $file"
done

# Require definitions in the arm64 slice, not just declarations or undefined references.
symbols=$(nm -arch arm64 -gU "$archive" | awk '$2 == "T" {print $3}') || fail "cannot inspect $archive"
# Match the guard ABI selected by src/cpu/unicorn.cpp.
guard=uc_x86_set_checked_guard
if grep -Eq '^#define[[:space:]]+UC_X86_PAIRED_STORES([[:space:]]|$)' "$include/unicorn/x86-checked-guard.h"; then
    guard=uc_x86_set_checked_guard_v3
fi
for symbol in uc_emu_start_resident_x86 "$guard" uc_x86_commit_checked_ret \
              uc_x86_commit_resident_checked_ret uc_x86_enable_owned_code_ram \
              uc_x86_read_resident_dispatch_regs uc_x86_read_resident_stack_word \
              uc_x86_resume_resident_dispatch uc_x86_write_resident_rax; do
    grep -Fxq "_$symbol" <<< "$symbols" || fail "$archive lacks $symbol (need patched Unicorn)"
done

# ps5_live requires BUILD_TESTING for its live controls. Pin both cached
# discovery results so an existing build cannot select a stock Unicorn.
args=(-S "$root" -B "$build" -DCMAKE_BUILD_TYPE:STRING=Release)
if [[ -n $fex ]]; then
    [[ $enable_fex == ON ]] || fail "--fex conflicts with PS5_FEXCORE=OFF"
    args+=(-DPS5_FEXCORE:BOOL=ON "-DFEX_ROOT:PATH=$fex" -DPS5_FEX_CHECKED_IR:BOOL=ON
           -DPS5_FEX_REPLAY:BOOL=OFF -DPS5_CPU_AUTO_PGO:BOOL=ON -DPS5_OPTIMIZED_UNICORN:BOOL=ON)
else
    args+=("-DPS5_FEXCORE:BOOL=$enable_fex" "-DPS5_FEX_CHECKED_IR:BOOL=$enable_fex" "-DFEX_ROOT:PATH=${FEX_ROOT:-}")
fi
if [[ -n ${FIXTURE_LLVM:-} ]]; then
    FIXTURE_LLVM=$(cd "$FIXTURE_LLVM" && pwd -P) || fail "check FIXTURE_LLVM"
    args+=("-DFIXTURE_LLVM:PATH=$FIXTURE_LLVM" "-DCPU_OBJCOPY:FILEPATH=$FIXTURE_LLVM/llvm-objcopy")
fi
CMAKE_BUILD_PARALLEL_LEVEL="$jobs" cmake "${args[@]}" \
    -DBUILD_TESTING:BOOL=ON -DPS5_CPU:BOOL=ON -DPS5_SSH_BENCH:BOOL=OFF \
    -DPS5_CPU_PROFILE_GENERATE:BOOL=OFF -DPS5_CPU_PROFILE_USE:FILEPATH= \
    -DUNICORN_ROOT:PATH="$prefix" -DCPU_INCLUDE:PATH="$include" -DCPU_LIBRARY:FILEPATH="$archive" \
    -DPS5_SOURCE_SMEM_COLLECTOR:BOOL="$source_smem" \
    -DPS5_STB_VORBIS_FILE:FILEPATH="$vorbis" -DPS5_PRIVATE_SMEM_COLLECTOR:PATH="$collector"
cmake --build "$build" --config Release --target ps5_live --parallel "$jobs"
