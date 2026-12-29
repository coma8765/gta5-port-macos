#!/bin/bash
set -euo pipefail
arch -x86_64 /usr/bin/true || softwareupdate --install-rosetta --agree-to-license
zstd -dc checks.tar.zst | tar -xf - -C "$RUNNER_TEMP" build/deps fixture-tools
curl -fsSL --retry 3 https://raw.githubusercontent.com/nothings/stb/21866938dc8288aec83f31bb02e655a0d3847cd7/stb_vorbis.c -o "$RUNNER_TEMP/stb_vorbis.c"
for tree in master head; do
  dest="$RUNNER_TEMP/build-$tree"
  mkdir -p "$dest"
  cp -R "$RUNNER_TEMP/build/deps" "$dest/"
  # Relocate pinned prefixes. CMake selects them only if recipe and SDK match.
  for prefix in "$dest"/deps/*/prefix; do
    [[ -f "$prefix" ]] || continue
    old=$(cat "$prefix")
    printf '%s/deps/%s\n' "$dest" "${old##*/deps/}" > "$prefix"
  done
done
