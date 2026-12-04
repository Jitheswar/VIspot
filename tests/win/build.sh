#!/usr/bin/env bash
# Builds Windows-side test programs into target/win-tests/.
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
out="$root/target/win-tests"; mkdir -p "$out"
cc="${VISPOT_MINGW_CC:-x86_64-w64-mingw32-gcc}"
"$cc" -O2 -Wall -Werror -I"$root/shims/include" -o "$out/d3d12_smoke.exe" "$root/tests/win/d3d12_smoke.c" -ld3d12 -ldxgi -ldxguid
"$cc" -O2 -Wall -Werror -o "$out/placeholder_probe.exe" "$root/tests/win/placeholder_probe.c"
"$cc" -O2 -Wall -Werror -o "$out/xmem_phys.exe" "$root/tests/win/xmem_phys.c"
"$cc" -O2 -Wall -Werror -o "$out/xmem_sse4a.exe" "$root/tests/win/xmem_sse4a.c"
"$cc" -O2 -Wall -Wextra -Werror -o "$out/xmem_amd.exe" "$root/tests/win/xmem_amd.c"
"$cc" -O2 -Wall -Wextra -Werror -o "$out/xmem_stall_dump.exe" "$root/tests/win/xmem_stall_dump.c"
"$cc" -std=gnu11 -O1 -Wall -Wextra -Werror -Wno-unused-parameter -I"$root/shims/include" \
  -o "$out/xgameruntime_smoke.exe" "$root/shims/xgameruntime/tests/smoke.c"
"$cc" -O2 -Wall -Wextra -Werror -o "$out/d3d12_present.exe" "$root/tests/win/d3d12_present.c" -ldxguid
"$cc" -O2 -Wall -Wextra -Werror -I"$root/shims/include" \
  -o "$out/d3d12_texture_upload.exe" "$root/tests/win/d3d12_texture_upload.c" -ldxguid
"$cc" -O2 -Wall -Wextra -Werror -I"$root/shims/include" \
  -o "$out/d3d12_raw_uav.exe" "$root/tests/win/d3d12_raw_uav.c" -ldxguid
"$cc" -O2 -Wall -Wextra -Werror -I"$root/shims/include" \
  -o "$out/d3d12_staging_ring.exe" "$root/tests/win/d3d12_staging_ring.c" -ldxguid
"$cc" -O2 -Wall -Wextra -Werror -I"$root/shims/include" \
  -o "$out/d3d12_pending_pso.exe" "$root/tests/win/d3d12_pending_pso.c" -ldxguid
"$cc" -O2 -Wall -Wextra -Werror -o "$out/gameinput_smoke.exe" "$root/tests/win/gameinput_smoke.c"
"$cc" -O2 -Wall -Wextra -Werror -I"$root/shims/include" \
  -o "$out/d3d12_import_placement.exe" "$root/tests/win/d3d12_import_placement.c" -ldxguid
"$cc" -O2 -Wall -Wextra -Werror -I"$root/shims/include" \
  -o "$out/d3d12_backend_va.exe" "$root/tests/win/d3d12_backend_va.c" -ldxguid
"$cc" -O2 -Wall -Wextra -Werror -o "$out/d3d12_compute_lifetime.exe" \
  "$root/tests/win/d3d12_compute_lifetime.c" -ldxguid
"$cc" -O2 -Wall -Wextra -Werror -o "$out/d3d12_compute_lru.exe" \
  "$root/tests/win/d3d12_compute_lru.c" -ldxguid
"$cc" -O2 -Wall -Wextra -Werror -I"$root/shims/include" \
  -o "$out/d3d12_stale_placement.exe" "$root/tests/win/d3d12_stale_placement.c" -ldxguid
"$cc" -O2 -Wall -Wextra -Werror -I"$root/shims/include" \
  -o "$out/d3d12_residency.exe" "$root/tests/win/d3d12_residency.c" -ldxguid
"$cc" -O2 -Wall -Wextra -Werror -I"$root/shims/include" \
  -o "$out/d3d12_partial_residency.exe" "$root/tests/win/d3d12_partial_residency.c" -ldxguid
"$cc" -O2 -Wall -Wextra -Werror -I"$root/shims/include" \
  -o "$out/d3d12_reclaim.exe" "$root/tests/win/d3d12_reclaim.c" -ldxguid
"$cc" -O2 -Wall -Wextra -Werror -o "$out/d3d12_bvh_builder.exe" "$root/tests/win/d3d12_bvh_builder.c" -ld3d12 -ldxguid
"$cc" -O2 -Wall -Wextra -Werror -I"$root/shims/include" \
  -o "$out/d3d12_late_descriptors.exe" "$root/tests/win/d3d12_late_descriptors.c" -ld3d12 -ldxguid
"$cc" -O2 -Wall -Wextra -Werror -I"$root/shims/include" \
  -o "$out/d3d12_indirect_dispatch.exe" "$root/tests/win/d3d12_indirect_dispatch.c" -ld3d12 -ldxguid
"$cc" -O2 -Wall -Wextra -Werror -I"$root/shims/include" \
  -o "$out/d3d12_memory_wait.exe" "$root/tests/win/d3d12_memory_wait.c" -ld3d12 -ldxguid
"$cc" -O2 -Wall -Wextra -Werror -o "$out/residency_policy.exe" "$root/tests/win/residency_policy.c"
"$cc" -O2 -Wall -Wextra -Werror -o "$out/xcrdapi_pages.exe" "$root/shims/xcrdapi/tests/pages.c"
"$cc" -O2 -Wall -Wextra -Werror -o "$out/xdsp.exe" "$root/tests/win/xdsp.c"
"$cc" -O2 -Wall -Wextra -Werror -o "$out/xaudio2_pcm.exe" "$root/tests/win/xaudio2_pcm.c" -lxaudio2_9 -lole32
"$root/third_party/opus/build-opus.sh" >/dev/null
"$cc" -O2 -Wall -Wextra -Werror -I"$root/target/opus-mingw/include" -o "$out/xapu_opus.exe" "$root/tests/win/xapu_opus.c" \
  "$root/target/opus-mingw/lib/libopus.a"
echo "built $out/{d3d12_smoke,d3d12_present,d3d12_texture_upload,placeholder_probe,xmem_phys,xmem_amd,xmem_stall_dump,xgameruntime_smoke,gameinput_smoke,xcrdapi_pages,xapu_opus,xdsp,xaudio2_pcm,d3d12_import_placement,d3d12_stale_placement,d3d12_backend_va,d3d12_residency,d3d12_partial_residency,d3d12_reclaim,d3d12_late_descriptors,d3d12_indirect_dispatch,d3d12_memory_wait,residency_policy}.exe"
