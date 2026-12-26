#!/usr/bin/env bash
set -euo pipefail

if [[ ! ${CACHE_ROOT:-} =~ ^/[^/] ]]; then
    printf '%s\n' 'Set CACHE_ROOT to an absolute cache directory (WSL: /mnt/e/Cache).' >&2
    exit 1
fi
version=1.17.0
sha256=65fab701d9829d38cb77c14acdc431d2108bfdbf8979e40eb8ae567edf10b27c
packages="$CACHE_ROOT/Packages/StreamRelay"
prefix="$packages/googletest-$version"
archive="$prefix.tar.gz"
mkdir -p "$packages"
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT

if [[ ! -f "$archive" ]]; then
    curl -fsSL --retry 2 --max-time 120 -o "$work/source.tar.gz" \
        "https://codeload.github.com/google/googletest/tar.gz/refs/tags/v$version"
    (cd "$work" && echo "$sha256  source.tar.gz" | sha256sum --check)
    cp "$work/source.tar.gz" "$archive"
fi
echo "$sha256  $archive" | sha256sum --check
tar -xzf "$archive" -C "$work"
cmake -S "$work/googletest-$version" -B "$work/build" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_STANDARD=17 -DBUILD_GMOCK=OFF \
    -DCMAKE_INSTALL_PREFIX="$prefix" -DCMAKE_INSTALL_LIBDIR=lib
cmake --build "$work/build" --parallel 2
cmake --install "$work/build"
echo "GTest_ROOT=$prefix"
