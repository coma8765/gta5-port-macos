#!/bin/bash
# Use a private copy of the pinned recipe. Only read external dependencies.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
input=$(cd "${1:?pass the realtime-33ms directory}" && pwd)
mode=${2:-opt}
case "$mode" in opt|compare|counts) ;; *) echo "expected opt, compare or counts" >&2; exit 2;; esac
mkdir -p "$here/../../build"
work=$(mktemp -d "$here/../../build/jit-lock.XXXXXXXX")
work=$(cd "$work" && pwd)
echo "Working in $work"
cp "$input/prepare-cpu.sh" "$work/"
for dir in patches deps; do ln -s "$input/$dir" "$work/$dir"; done
bash "$work/prepare-cpu.sh" --source-only
sources=("$work"/cpu-build.*/unicorn-2.1.4)
src=${sources[0]}
probe_flags=(-O3 -Wall -arch arm64)
if [[ $mode == counts ]]; then
    # Diagnostic builds only. Count actual calls in this thread, including
    # caller-mode restoration. Never replace or intercept the system API.
    sed -i '' '/return pthread_jit_write_protect_np(enabled);/i\
    extern __thread unsigned long probe_calls;\
    ++probe_calls;
' "$src/qemu/include/tcg/tcg-apple-jit.h"
    printf '\n__thread unsigned long probe_calls;\n' >> "$src/uc.c"
    probe_flags+=(-DPROBE_COUNTS)
fi
cmake -S "$src" -B "$work/out" -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_OSX_ARCHITECTURES=arm64 -DUNICORN_BUILD_TESTS=OFF -DUNICORN_ARCH=x86 \
    "-DCMAKE_C_FLAGS=-DPS5_EXPERIMENTAL_PAGE_HOOK_TLB -DPS5_EXPERIMENTAL_WIDE_TB_CACHE" \
    -DCMAKE_INSTALL_PREFIX="$work/opt"
build_probe() {
    local prefix="$work/$1"
    cmake --build "$work/out" --parallel 2
    cmake --install "$work/out" --prefix "$prefix"
    clang "${probe_flags[@]}" -I"$prefix/include" "$here/probe.c" \
        "$prefix/lib/libunicorn.a" -o "$prefix/probe"
    echo "Testing $1"
    "$prefix/probe" | tee "$prefix/results.txt"
}
if [[ $mode != opt ]]; then build_probe base; fi
patch -s -d "$src" -p1 < "$here/dispatch.patch"
build_probe opt
if [[ $mode != counts ]]; then echo "UNICORN_ROOT=$work/opt"; fi
