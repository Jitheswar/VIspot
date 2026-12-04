#!/usr/bin/env bash
# Runs every Windows-side test under the sandboxed launcher (local only:
# needs Wine, and the GPU for d3d12_smoke). Exit status != 0 on any failure.
set -uo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
# Hold the GPU run lock for the whole suite at test priority, so a queued
# title run cannot slip in between two tests (run.sh reuses this lock).
mkdir -p "$root/.cache/run"
. "$root/scripts/run-lock.sh"
VISPOT_RUN_PRIO=${VISPOT_RUN_PRIO:-0} vispot_run_lock 7 "$root/.cache/run/run.lock" "${VISPOT_RUN_LOCK_WAIT:-5400}" ||
  { echo "tests/win/run.sh: GPU still busy (run lock)" >&2; exit 75; }
"$root/shims/build.sh" >/dev/null && "$root/tests/win/build.sh" >/dev/null && \
  "$root/shims/xg_xs/build.sh" --test >/dev/null || exit 1
t="$root/target/win-tests"; fail=0
run() { # name expected-pass-regex cmd...
  local name="$1" re="$2"; shift 2
  local out; out="$("$@" 2>&1)"; local rc=$?
  if [ $rc -eq 0 ] && grep -qE "$re" <<<"$out" && ! grep -q '^FAIL' <<<"$out"; then
    echo "ok   $name"
  else
    echo "FAIL $name (rc=$rc)"; grep -E 'FAIL|Assertion|fault:' <<<"$out" | head -5; fail=1
  fi
}
# Report the test's Windows exit code, not the Unix status of its process.
# After the last Windows thread ends, the NVIDIA driver's EGL atexit handler
# (loaded by its Vulkan ICD) tears down its GPU state from exit(). Under Wine
# that usually takes ~100 ms, sometimes over 0.5 s. wineserver then SIGKILLs
# the process, and a test that printed PASS and returned 0 exits 137.
# `start /wait` returns the code the program passed to ExitProcess, including
# crash codes. /d . keeps the working directory run.sh set (.cache/run).
R="$root/scripts/run.sh --headless --timeout 90 -- start /d . /wait /b /unix"
run placeholder_probe 'PASS placeholder probe' $R "$t/placeholder_probe.exe"
run xmem_phys 'PASS xmem physical pages' $R "$t/xmem_phys.exe"
run xmem_sse4a 'PASS xmem sse4a' $R "$t/xmem_sse4a.exe"
run xmem_amd 'PASS xmem amd' $R "$t/xmem_amd.exe"
run xmem_amd_fast 'PASS xmem amd' env VISPOT_AMD_FAST=1 $R "$t/xmem_amd.exe"
run xmem_stall_dump 'PASS xmem stall dump' $R "$t/xmem_stall_dump.exe"
run d3d12_smoke 'PASS d3d12 smoke' $R "$t/d3d12_smoke.exe"
run d3d12_smoke_xbox 'PASS title-ABI' $R "$t/d3d12_smoke.exe" --xbox
# Next-submission upload semantics; the default rescan rotation (8) would defer it.
run d3d12_texture_upload 'PASS D3D12.X tiled BC3 upload' env VISPOT_TEX_SCAN_PERIOD=1 $R "$t/d3d12_texture_upload.exe"
run d3d12_raw_uav 'PASS d3d12 raw UAV' $R "$t/d3d12_raw_uav.exe"
run d3d12_pending_pso 'PASS d3d12 pending PSO: bind waited' $R "$t/d3d12_pending_pso.exe"
run d3d12_pending_pso_fail 'PASS d3d12 pending PSO: a failed' $R "$t/d3d12_pending_pso.exe" --fail
run d3d12_pending_pso_timeout 'PASS d3d12 pending PSO: bind gave up' $R "$t/d3d12_pending_pso.exe" --timeout
# 3 MiB of uploads per pass through a fixed 1 MiB staging ring.
run d3d12_staging_ring 'PASS d3d12 staging ring' env VISPOT_TEX_SCAN_PERIOD=1 VISPOT_TEX_RING_MIB=1 $R "$t/d3d12_staging_ring.exe"
run residency_policy 'PASS residency policy' $R "$t/residency_policy.exe"
# Forced VRAM pressure: any texture no slot references is unbound.
run d3d12_residency 'PASS d3d12 residency \(lazy' env VISPOT_TEX_SCAN_PERIOD=1 VISPOT_TEX_VRAM_HEADROOM_MIB=1000000 \
  $R "$t/d3d12_residency.exe"
# Per-unit residency: page changes in private memory are found by the re-check every submission.
run d3d12_partial_residency 'PASS d3d12 partial residency' env VISPOT_TEX_SCAN_PERIOD=1 VISPOT_TEX_RECHECK_EVERY=1 \
  $R "$t/d3d12_partial_residency.exe"
# Video planes (Bink): committed images; plain CPU stores reach the GPU by the next
# submission, with the default re-check stagger (256) in force, and also when the
# VRAM admission gate refuses every tile pool (the green intro with a warm store).
run d3d12_video_plane_residency 'PASS d3d12 video plane residency' $R "$t/d3d12_partial_residency.exe" --video-plane
run d3d12_video_plane_gate 'PASS d3d12 video plane residency \(committed plane under' env VISPOT_TEX_VRAM_GATE_PCT=1 \
  $R "$t/d3d12_partial_residency.exe" --video-plane
# Admission gate at 1% of the budget: a texture in use is still backed at once (evict first, then past the gate).
run d3d12_residency_gate 'PASS d3d12 residency gate \(texture in use bound' env VISPOT_TEX_RECHECK_EVERY=1 VISPOT_TEX_VRAM_GATE_PCT=1 \
  $R "$t/d3d12_partial_residency.exe"
# Title-memory reclaim: quiet after 4 submissions; every byte through both aliases.
run d3d12_reclaim 'PASS d3d12 reclaim' env VISPOT_TEX_RECLAIM=1 VISPOT_TEX_SCAN_PERIOD=1 VISPOT_TEX_RECLAIM_QUIET=4 \
  $R "$t/d3d12_reclaim.exe"
# Descriptors written after a dispatch is recorded (heap slots and raw tables) reach the GPU (story-loading 12.16).
run d3d12_late_descriptors 'PASS d3d12 late descriptors' $R "$t/d3d12_late_descriptors.exe"
run d3d12_title_va_map 'PASS d3d12 title VA map' env VISPOT_RDNA2_BVH=1 $R "$t/d3d12_late_descriptors.exe" --va-map
run d3d12_bvh_builder 'PASS d3d12 BVH builder root layout and batch admission' $R "$t/d3d12_bvh_builder.exe"
run d3d12_bvh_va_check 'BVH title VA misses' env VISPOT_RDNA2_BVH=1 VISPOT_BVH_VA_CHECK=1 $R "$t/d3d12_late_descriptors.exe" --va-map
# ExecuteIndirect with a translated RDNA2 compute PSO dispatches the recorded group counts (story-loading 12.19).
run d3d12_indirect_dispatch 'PASS d3d12 indirect dispatch' $R "$t/d3d12_indirect_dispatch.exe"
# The same with GPU crumbs on and no indirect readback (run int1 faulted here).
run d3d12_indirect_dispatch_crumbs 'PASS d3d12 indirect dispatch' env VISPOT_GPU_CRUMBS=1 $R "$t/d3d12_indirect_dispatch.exe"
# WaitOnMemory across queues: the consumer waits on the GPU for its producer.
run d3d12_memory_wait 'PASS d3d12 memory wait' $R "$t/d3d12_memory_wait.exe"
run d3d12_import_placement 'PASS d3d12 import placement' $R "$t/d3d12_import_placement.exe"
run d3d12_import_growth 'PASS d3d12 import ledger grew' $R "$t/d3d12_import_placement.exe" --many-imports
# Placements follow a remap of their pages (story-loading section 11); detect-only reproduces the old corruption.
run d3d12_stale_placement 'PASS d3d12 stale placement: GPU' $R "$t/d3d12_stale_placement.exe"
run d3d12_stale_placement_detect 'PASS d3d12 stale placement \(detect only\)' $R "$t/d3d12_stale_placement.exe" --detect-only
# Backend buffer device address colliding with committed title memory (FSR ring, story-loading section 10).
run d3d12_backend_va 'PASS d3d12 backend VA' $R "$t/d3d12_backend_va.exe"
# Synthetic native PSO fixture, in a fresh per-test pipeline cache.
pso_cache="$(mktemp -d "$root/.cache/pipelines/vkx-test.XXXXXXXX")"
run d3d12_compute_lifetime 'PASS d3d12 compute pipeline lifetime' env VISPOT_COMPUTE_LIFETIME_CACHE="$pso_cache" \
  $R "$t/d3d12_compute_lifetime.exe"
rm -rf -- "$pso_cache"
# Bounded pipeline LRU: fenced eviction and re-creation (story-loading 12.25).
pso_cache="$(mktemp -d "$root/.cache/pipelines/vkx-test.XXXXXXXX")"
run d3d12_compute_lru 'PASS d3d12 compute pipeline LRU' env VISPOT_COMPUTE_LIFETIME_CACHE="$pso_cache" \
  $R "$t/d3d12_compute_lru.exe"
rm -rf -- "$pso_cache"
run xcrdapi_pages 'PASS XCRDAPI destination pages' $R "$t/xcrdapi_pages.exe"
run xapu_opus 'PASS xapu opus' $R "$t/xapu_opus.exe"
run xdsp 'PASS xdsp' $R "$t/xdsp.exe"
# Requires a real Wine audio endpoint in the current desktop session.
if command -v pactl >/dev/null && pactl info >/dev/null 2>&1; then
  run xaudio2_pcm 'PASS XAudio2 stereo PCM' $R "$t/xaudio2_pcm.exe"
else
  echo "SKIP xaudio2_pcm: PulseAudio-compatible server unavailable"
fi
run d3d12_frame_events 'PASS D3D12.X frame events' $R "$t/d3d12_present.exe" --timing-only
if [ -n "${WAYLAND_DISPLAY:-}" ]; then
  run d3d12_present 'PASS D3D12.X PresentX' "$root/scripts/run.sh" --timeout 90 -- "$t/d3d12_present.exe"
else
  echo "SKIP d3d12_present: WAYLAND_DISPLAY is unset"
fi
scratch="$(mktemp -d "$root/.cache/saves/xgr-test.XXXXXXXX")"
run xgameruntime_smoke 'passed' env VISPOT_SAVE_DIR="$scratch" $R "$t/xgameruntime_smoke.exe"
rm -rf -- "$scratch"
run gameinput 'PASS gameinput \(' $R "$t/gameinput_smoke.exe"
run gameinput_remap 'PASS gameinput remap' env VISPOT_INPUT_MAP='clear;Y=ENTER;LX+=W' $R "$t/gameinput_smoke.exe" --remap
run xg_xs_layout 'PASS depth-stencil format 45' $R "$root/target/xg/xg-layout-test.exe"
exit $fail
