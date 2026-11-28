#!/usr/bin/env bash
# Build a pinned libopus (BSD-3-Clause, https://opus-codec.org) as a static
# MinGW library for xapu.dll's Opus decoding. Output: target/opus-mingw/.
# The source tarball is fetched once into target/opus-dl and verified.
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
ver=1.5.2
sha=65c1d2f78b9f2fb20082c38cbe47c951ad5839345876e46941612ee87f9a7ce1
dl="$root/target/opus-dl"
out="$root/target/opus-mingw"
[ -f "$out/lib/libopus.a" ] && [ "$(cat "$out/.version" 2>/dev/null)" = "$ver" ] && exit 0
mkdir -p "$dl"
tarball="$dl/opus-$ver.tar.gz"
[ -f "$tarball" ] || curl -sSfL -o "$tarball" "https://downloads.xiph.org/releases/opus/opus-$ver.tar.gz"
echo "$sha  $tarball" | sha256sum -c --quiet -
src="$root/target/opus-src"
rm -rf "$src" "$root/target/opus-build"
mkdir -p "$src"
tar -xzf "$tarball" -C "$src" --strip-components=1
cmake -S "$src" -B "$root/target/opus-build" -G Ninja \
  -DCMAKE_SYSTEM_NAME=Windows -DCMAKE_C_COMPILER=x86_64-w64-mingw32-gcc \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$out" \
  -DOPUS_BUILD_SHARED_LIBRARY=OFF -DOPUS_BUILD_TESTING=OFF -DOPUS_BUILD_PROGRAMS=OFF \
  -DOPUS_STACK_PROTECTOR=OFF -DOPUS_FORTIFY_SOURCE=OFF >/dev/null
cmake --build "$root/target/opus-build" >/dev/null
cmake --install "$root/target/opus-build" >/dev/null
echo "$ver" > "$out/.version"
rm -rf "$src" "$root/target/opus-build"
echo "libopus $ver: $out/lib/libopus.a"
