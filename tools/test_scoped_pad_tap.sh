#!/bin/sh
# Run from the repository root. Only the mock reader is launched.
set -eu
dir=${1:-build-pad-test}
mkdir -p "$dir"
compile() {
    "${CXX:-c++}" -std=c++20 -Isrc -Iinclude -Iexperiments/live "$@"
}
compile tools/scoped_pad_tap.cpp -o "$dir/scoped_pad_tap"
compile tests/macos/scoped_pad_tap.cpp -o "$dir/reader"
tap() {
    "$dir/scoped_pad_tap" "$1" "$2" "$dir/reader" "$3" --execute-scoped \
        --pad-stdin --checkpoint-load "$2" --extended-mappings \
        --observe-pad-deliveries --capture-varied-flip synthetic.ppm --capture-after-pad-poll "${4:-$(($2+1))}"
}
tap down 1 64
tap up 2 16
tap neutral 2 0
tap left 15 128
tap right 31 32 <&-
tap confirm 2 16384
tap cross 15 16384
tap confirm 31 16384
tap circle 31 8192
tap down,confirm,neutral,cancel 1 64,16384,0,8192 8
tap down,up 1 64,16 4
tap neutral,confirm,down,left,right,up,cross 15 0,16384,64,128,32,16,16384 28
tap down,down 29 64,64 32 <&-
full=down,up,down,up,down,up,down,up,down,up,down,up,down,up,down,up
tap "$full" 1 64,16,64,16,64,16,64,16,64,16,64,16,64,16,64,16 32
reject() {
    direction=$1 poll=$2
    shift 2
    "$dir/scoped_pad_tap" "$direction" "$poll" "$dir/reader" 64 --execute-scoped "$@" 2>/dev/null && exit 1
    test "$?" = 2
}
for actions in "" "," ,down down, down,,up down,other "down, up" "$full,neutral"; do
    reject "$actions" 1 --pad-stdin --checkpoint-load 1
done
reject "$full" 2 --pad-stdin --checkpoint-load 1
reject down,up 30 --pad-stdin --checkpoint-load 1
reject down 4294967295 --pad-stdin --checkpoint-load 1
reject down 0 --pad-stdin --checkpoint-load 1
reject down 32 --pad-stdin --checkpoint-load 1
reject down 1x --pad-stdin --checkpoint-load 1
reject other 1 --pad-stdin --checkpoint-load 1
reject down 1 --pad-stdin
reject down 1 --checkpoint-load 1
reject down 1 --pad-stdin --checkpoint-load 1 --observe-pad-deliveries --observe-pad-deliveries
reject down 1 --pad-stdin --checkpoint-load 1 --capture-after-pad-poll 2
for i in 0 33 1x; do
    reject down 1 --pad-stdin --checkpoint-load 1 --capture-varied-flip out --capture-after-pad-poll "$i"
done
reject down 1 --pad-stdin --checkpoint-load 1 --checkpoint-save out --checkpoint-after-init
