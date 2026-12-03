# Sourced by scripts/run.sh under the run lock. Points this checkout's
# per-pipeline stores and corpus (.cache/pipelines/{store,compute-store,corpus})
# at the main checkout's, so a store warmed by `vispot precompile` or by a run
# from any worktree is hit by every branch. Keys hash the translated SPIR-V or
# pipeline stages plus translator ABI and driver identity, so branches whose
# translators differ just miss each other's entries. The vkd3d-proton
# monolithic cache and the driver cache stay per checkout.
# VISPOT_SHARED_PIPELINES: directory to share (default: <main checkout>/.cache/pipelines); 0 disables.
vispot_shared_stores() {
  local local_dir="$1" shared="${VISPOT_SHARED_PIPELINES:-}"
  [ "$shared" = 0 ] && return 0
  if [ -z "$shared" ]; then
    local common
    common="$(git -C "$root" rev-parse --path-format=absolute --git-common-dir 2>/dev/null)" || return 0
    shared="$(dirname "$common")/.cache/pipelines"
  fi
  [ "$(realpath -m "$shared")" = "$(realpath -m "$local_dir")" ] && return 0
  local sub f
  for sub in store compute-store corpus; do
    mkdir -p "$shared/$sub" || return 0
    if [ -d "$local_dir/$sub" ] && [ ! -L "$local_dir/$sub" ]; then
      # Move this checkout's entries into the shared directory (same file
      # system: renames), keeping entries already there.
      (cd "$local_dir/$sub" && find . -type f ! -name '*.tmp' -printf '%P\n') | while IFS= read -r f; do
        mkdir -p "$shared/$sub/$(dirname "$f")" && mv -n "$local_dir/$sub/$f" "$shared/$sub/$f"
      done
      rm -rf -- "${local_dir:?}/$sub"
    fi
    [ -L "$local_dir/$sub" ] || ln -sfn "$shared/$sub" "$local_dir/$sub"
    # Older builds wrote flat <dir>/<key>.*: shard them (<dir>/<xx>/) here,
    # where it takes seconds, instead of through Wine at the first boot.
    (cd "$shared/$sub" && find . -maxdepth 1 -type f \( -name '*.vkpc' -o -name '*.mjob' -o -name '*.cjob' \) -printf '%f\n') |
      while IFS= read -r f; do mkdir -p "$shared/$sub/${f:0:2}" && mv -f "$shared/$sub/$f" "$shared/$sub/${f:0:2}/"; done
  done
  echo "run.sh: pipeline stores shared from $shared" >&2
}
