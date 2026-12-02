#!/usr/bin/env bash
# End-to-end test of the d3d12_xs RDNA2 compute executor (vkexec.c), local only:
# needs Wine + vkd3d-proton, a Vulkan GPU and the game files (SKIP otherwise).
#   1. Linux: vkexec_e2e prepare - synthetic inputs + CPU-interpreter expectations
#      for FidelityFX ACCC shaders (default: #2 wave32, #6 wave64), in target/tmp.
#   2. Windows (scripts/run.sh): vkexec_e2e.exe runs the shader through d3d12_xs
#      (+0x1f0 PSO, title heap, root args, Dispatch) and reads the buffers back.
#   3. Linux: vkexec_e2e compare. Scratch data is deleted afterwards.
# Usage: shims/d3d12_xs/tests/run.sh   (VISPOT_E2E_SHADERS="2 6" to choose)
set -uo pipefail
root="$(cd "$(dirname "$0")/../../.." && pwd)"
cc="${VISPOT_MINGW_CC:-x86_64-w64-mingw32-gcc}"
tool="$root/target/release/examples/vkexec_e2e"
exe="$root/target/win-tests/vkexec_e2e.exe"
dirs=()
trap 'rm -rf -- "${dirs[@]}"' EXIT

"$root/shims/build.sh" d3d12_xs >/dev/null || exit 1
mkdir -p "$root/target/win-tests"
"$cc" -O2 -Wall -Wextra -Werror -I"$root/shims/include" -o "$exe" "$root/shims/d3d12_xs/tests/vkexec_e2e.c" -ld3d12 -ldxguid || exit 1
cargo build -q --release --manifest-path "$root/Cargo.toml" -p vispot-rdna2 --example vkexec_e2e || exit 1
"$tool" list >/dev/null; rc=$?
if [ $rc -eq 77 ]; then echo "SKIP vkexec e2e: game files not available"; exit 0; fi

fail=0
# Each shader runs twice: through CreateComputePipelineStateX (+0x1f0) and as
# an Xbox-native compute PSO built from its FSPX parts (+0x218).
for idx in ${VISPOT_E2E_SHADERS:-2 6}; do
 for mode in dxbc native; do
  d="$root/target/tmp/vkexec-e2e-$idx"; dirs+=("$d"); rm -rf -- "$d"
  "$tool" prepare "$d" "$idx" || { echo "FAIL shader $idx: prepare"; fail=1; continue; }
  out="$("$root/scripts/run.sh" --headless --timeout 120 -- "$exe" "Z:${d//\//\\}" \
         'G:\amd_fidelityfx_upscaler_xbox.dll' $([ $mode = native ] && echo native) 2>&1)"
  grep -E '^(PASS|FAIL)|RDNA2 (compute|dispatch)' <<<"$out" | sed 's/^/  /'
  origin=cs
  [ "$mode" = native ] && origin='native cs'
  want="RDNA2 compute PSO #[0-9]+ id [[:xdigit:]]+ translated \($origin "
  if ! grep -q '^PASS vkexec e2e' <<<"$out" || ! grep -qE "$want" <<<"$out" ||
     ! grep -q 'RDNA2 dispatch #1 executed' <<<"$out"; then
    echo "FAIL shader $idx ($mode): executor path not taken"; fail=1; continue
  fi
  if "$tool" compare "$d"; then echo "ok   vkexec e2e shader $idx ($mode)"; else echo "FAIL vkexec e2e shader $idx ($mode)"; fail=1; fi
 done
done
exit $fail
