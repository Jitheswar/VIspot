#!/usr/bin/env bash
# Build the pinned vkd3d-proton x64 backend with MinGW.
set -euo pipefail
root="$(cd "$(dirname "$0")/.." && pwd)"
upstream=https://github.com/HansKristian-Work/vkd3d-proton.git
revision=4522cc1a8b1347f1ab1b0f7b14a23ed9444d95d1 # v3.1
src="$root/target/vkd3d-src"
build="$root/target/vkd3d-build"
patch="$root/third_party/vkd3d-proton/spirv-injection.patch"
# Xbox GDK xbox.* intrinsics + insertvalue for dxil-spirv (MIT), applied inside the pinned submodule.
dxil_patch="$root/third_party/vkd3d-proton/dxil-spirv-xbox.patch"
dxil_src="$src/subprojects/dxil-spirv"
case "${1:-}" in
  '') ;;
  --stock) build="$root/target/vkd3d-build-stock" ;;
  *) echo "Usage: $0 [--stock]" >&2; exit 2 ;;
esac

for tool in git meson ninja flock x86_64-w64-mingw32-{gcc,g++,ar,strip}; do
  command -v "$tool" >/dev/null || { echo "Missing build tool: $tool" >&2; exit 1; }
done

export TMPDIR="$root/target/tmp"
mkdir -p "$TMPDIR"
exec 9>"$root/target/vkd3d-build.lock"
flock 9

if [[ ! -e "$src/.git" ]]; then
  git init "$src"
  git -C "$src" remote add origin "$upstream"
fi
if ! git -C "$src" cat-file -e "$revision^{commit}" 2>/dev/null; then
  git -C "$src" fetch --depth 1 "$upstream" "$revision"
fi
# The checkout belongs to this script. Reset patch changes between build modes.
git -C "$src" checkout --detach --force "$revision"
git -C "$src" submodule update --init --recursive --force --depth 1 --jobs "$(nproc)"
git -C "$dxil_src" clean -fdq
if [[ "${1:-}" != --stock ]]; then
  git -C "$src" apply "$patch"
  git -C "$dxil_src" apply "$dxil_patch"
fi

meson_args=(--cross-file "$src/build-win64.txt" --buildtype release
  --strip --prefix "$build" --bindir x64 --libdir x64)
if [[ -f "$build/obj/meson-private/coredata.dat" ]]; then
  meson_args+=(--reconfigure)
fi
meson setup "${meson_args[@]}" "$build/obj" "$src"
ninja -C "$build/obj" install
echo "vkd3d-proton x64 DLLs: $build/x64"
