#!/bin/bash
# Build only from the hash-pinned Unicorn 2.1.4 release archive.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
archive=${1:?pass unicorn-2.1.4.tar.gz}
mode=${2:-opt}
case "$mode" in opt|compare|counts|install) ;; *) echo "expected opt, compare, counts or install" >&2; exit 2;; esac
if [[ $mode == install ]]; then
    mkdir -p "${3:?pass an output directory}"
    work=$(mktemp -d "$3/build.XXXXXXXX")
else
    mkdir -p "$here/../../build"
    work=$(mktemp -d "$here/../../build/jit-lock.XXXXXXXX")
fi
work=$(cd "$work" && pwd)
echo "Working in $work"
cp "$archive" "$work/source.tar.gz"
(cd "$work" && echo "ea8863f095a0136388694e5a6063afd9bb7650e30243dd6251af59c5ce5601f4  source.tar.gz" | shasum -a 256 -c -)
tar -xzf "$work/source.tar.gz" -C "$work"
src="$work/unicorn-2.1.4"
patch -s -l -F0 -d "$src" -p1 < "$here/runtime.patch"
if [[ ${4:-OFF} == ON ]]; then
    patch -s -l -F0 -d "$src" -p1 < "$here/ro-tlb.patch"
fi
if [[ ${5:-OFF} == ON ]]; then
    [[ ${4:-OFF} == ON ]] || { echo "paired TLB requires ro-tlb" >&2; exit 2; }
    patch -s -l -F0 -d "$src" -p1 < "$here/paired-tlb.patch"
fi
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
    if [[ $mode == install ]]; then return; fi
    clang "${probe_flags[@]}" -I"$prefix/include" "$here/probe.c" \
        "$prefix/lib/libunicorn.a" -o "$prefix/probe"
    echo "Testing $1"
    "$prefix/probe" | tee "$prefix/results.txt"
}
if [[ $mode == compare || $mode == counts ]]; then build_probe base; fi
patch -s -l -F0 -d "$src" -p1 < "$here/dispatch.patch"
build_probe opt
if [[ $mode != counts ]]; then echo "UNICORN_ROOT=$work/opt"; fi
if [[ $mode == install ]]; then
    printf '%s\n' "$work/opt" > "$work/prefix"
    mv "$work/prefix" "$3/prefix"
fi
