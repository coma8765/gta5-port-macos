#!/bin/bash
# Interactive only. Keep each export directory alive for indexed shader reuse.
set -euo pipefail
unset CDPATH
umask 077

usage() {
    echo 'Usage: tools/run_fex_window.sh BUILD_DIR IMAGE SHADER_LIBRARY TRUSTED_EXPORTER STATE_DIR'
}
if [[ ${1:-} == --help || ${1:-} == -h ]]; then usage; exit 0; fi
if (( $# != 5 )); then usage >&2; exit 2; fi
fail() { printf 'run_fex_window: %s\n' "$*" >&2; exit 1; }
binary="$1/ps5_live"
[[ -x $binary ]] || fail 'build the window with tools/build_live_window.sh --fex first'
[[ -f $2 && -r $2 ]] || fail 'cannot read game image'
[[ -r $3/index.json ]] || fail 'missing shader index'
[[ -x $4/compiler-x86-build/first_draw ]] || fail 'missing trusted first_draw compiler'
[[ -n $5 ]] || fail 'empty state directory'
# Resolve the exporter toolchain before a cold shader request interrupts play.
metal_root="$4/apple-toolchain/mounted/Metal.xctoolchain/usr/metal"
metal_bin=${METAL_BIN_DIR:-"$metal_root/current/bin"}
if [[ -z ${METAL_BIN_DIR:-} && ! -d $metal_bin ]]; then
    metal_bin="$metal_root/32023/bin"
fi
for tool in metal metallib metal-nm air-validate; do
    [[ -f $metal_bin/$tool && -x $metal_bin/$tool ]] ||
        fail "missing $metal_bin/$tool. Set METAL_BIN_DIR to a complete Metal toolchain bin directory."
done
METAL_BIN_DIR=$(cd "$metal_bin" && pwd -P)
export METAL_BIN_DIR
translator="$4/metal-build/translate_stage"
[[ -x $translator ]] || fail "missing $translator"
# The current helper checks the stage before opening files. Older helpers
# reject the extra argument before reaching that check.
probe=$("$translator" /dev/null probe /dev/null /dev/null --inline-precise --scalar-regions 2>&1 || true)
[[ $probe == *unsupported_stage* ]] ||
    fail "incompatible $translator. Rebuild translate_stage from tools/anyps5/metal with --inline-precise --scalar-regions support."
mkdir -p -- "$5"
state=$(cd -- "$5" && pwd -P)
session=$(mktemp -d "$state/window.XXXXXXXX")
printf 'Session logs: %s\n' "$session"

# Use the live launcher's GOAL30 preset so its checked option list stays authoritative.
export PS5_FEX_PRIMARY=1 PS5_FEX_CONTINUOUS=1 PS5_FEX_PRIMARY_DEFAULTS=1
export PS5_FEX_GOAL30=1 PS5_FEX_ADMIT=0 PS5_FEX_COVERAGE=0 PS5_FEX_TIMING=0
export PS5_FEX_FAST_DISPATCH=1 PS5_FEX_TCG_SPANS=1 PS5_CPU_DIRECT_SCALAR_REGS=1
export PS5_TCG_REGISTER_REUSE=1 PS5_TCG_MEMORY_REUSE=1
export PS5_CAPTURE_REUSE=1 PS5_SERVICE_INDEX=1

# --cross-frame selects asynchronous execution with one frame of lag.
exec "$binary" --window "$2" --execute-launch --experimental-fexcore \
    --shader-library "$3" --cross-frame --experimental-shader-prep \
    --shader-requests "$session/requests" --shader-exporter "$4" \
    --shader-store "$state/store" >"$session/guest.json" 2>"$session/live.log"
