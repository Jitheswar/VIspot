#!/usr/bin/env bash
# Builds vispot_rdna2.dll (x86_64-pc-windows-gnu) into target/win64-dlls/.
# Uses a REPO-LOCAL rustup/cargo home so ~/.rustup and ~/.cargo stay untouched:
#   RUSTUP_HOME=<repo>/target/rustup  CARGO_HOME=<repo>/target/cargo-home
# Toolchain: minimal stable + x86_64-pc-windows-gnu target; linker x86_64-w64-mingw32-gcc.
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
export RUSTUP_HOME="$root/target/rustup" CARGO_HOME="$root/target/cargo-home"
rustup_bin="${VISPOT_RUSTUP:-$(command -v rustup)}"
if ! "$rustup_bin" toolchain list 2>/dev/null | grep -q '^stable'; then
  "$rustup_bin" toolchain install stable --profile minimal --no-self-update --target x86_64-pc-windows-gnu
fi
if ! "$rustup_bin" target list --installed --toolchain stable | grep -qx x86_64-pc-windows-gnu; then
  "$rustup_bin" target add --toolchain stable x86_64-pc-windows-gnu
fi
# Line tables only: crash addresses in vispot_rdna2.dll resolve with addr2line
# (no codegen change; the DLL grows, nothing is loaded at run time).
export CARGO_PROFILE_RELEASE_DEBUG="${CARGO_PROFILE_RELEASE_DEBUG:-line-tables-only}"
export CARGO_TARGET_X86_64_PC_WINDOWS_GNU_LINKER="${VISPOT_MINGW_CC:-x86_64-w64-mingw32-gcc}"
"$rustup_bin" run stable cargo build --quiet --release --locked \
  --manifest-path "$root/crates/vispot-rdna2-capi/Cargo.toml" \
  --target x86_64-pc-windows-gnu --target-dir "$root/target/win"
mkdir -p "$root/target/win64-dlls"
cp "$root/target/win/x86_64-pc-windows-gnu/release/vispot_rdna2_capi.dll" "$root/target/win64-dlls/vispot_rdna2.dll"
echo "built vispot_rdna2.dll"
