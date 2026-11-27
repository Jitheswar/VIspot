#!/usr/bin/env bash
set -euo pipefail
root="$(cd "$(dirname "$0")/../../.." && pwd)"
out="$root/target/win-tests"
mkdir -p "$out"
"$root/shims/build.sh" d3d12_xs >/dev/null
"${VISPOT_MINGW_CC:-x86_64-w64-mingw32-gcc}" -O2 -Wall -Wextra -Werror -I"$root/shims/include" \
    -o "$out/slot86.exe" "$root/shims/d3d12_xs/tests/slot86.c" -ld3d12 -ldxguid
fixture="$(cargo test -q --manifest-path "$root/Cargo.toml" -p vispot-rdna2 --test gpu_graphics \
    slot86_fixture -- --ignored --exact --nocapture)"
if [[ "$fixture" == *"SKIP slot86:"* ]]; then
    echo "SKIP slot86: game files unavailable"
    exit 0
fi
read -r -a args <<< "$(sed -n 's/^slot86 //p' <<< "$fixture")"
[[ ${#args[@]} == 8 ]]
rc=0
log="$(VISPOT_PSO_STREAM_TRACE=1 "$root/scripts/run.sh" --headless --timeout 60 -- "$out/slot86.exe" 'G:\shaders.rpf' "${args[@]}" 2>&1)" || rc=$?
grep -E '^PASS|^FAIL|^center|slot 86|direct draws|Unhandled page fault' <<< "$log"
[[ $rc == 0 && "$log" != *"Unhandled page fault"* ]]
grep -q '^PASS slot86 title graphics readback' <<< "$log"
grep -q 'slot 86 stream cache hit' <<< "$log"
