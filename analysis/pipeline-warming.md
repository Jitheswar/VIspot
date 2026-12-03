# Mesh pipeline warming: store, corpus, `vispot precompile` (2026-11-30)

**Problem.** In the first story cutscene the world was not drawn: thousands of
indirect mesh draws were skipped because their mesh PSOs were still compiling
on the deferred compile workers (`pso_stream.c`, 2ce912c).

All runs: Series S, `scripts/inputs/auto.txt`, a private DLL set (fixed
translator build) via `VISPOT_DLL_DIR`, and a private vkd3d-proton build via
`VISPOT_VKD3D_DIR`. Every run that reaches the cutscene still ends in the
separate Xid 109 hang (story-loading.md section 9), so numbers stop there.

## 1. Measurements before (run pc-base, HEAD behaviour + telemetry)

New telemetry: `mesh jobs (...) at T s:` lines (every 512 jobs and when the
queue drains): queue wait, translation and backend-create times, a create-time
histogram, merged duplicates and pipeline-store counters. `stats draws` lines
gained `compiling-PSO skips: draws, indirect, binds | t=`. Bind lines give the
uptime.

- About 14,250 deferred mesh requests in story loading, starting at ~176 s
  (1,536 done + 12,718 queued at 180 s). They are 13,756 distinct requests
  (corpus) and 8,006 distinct backend pipelines (store keys).
- The NVIDIA driver cache (`__GL_SHADER_DISK_CACHE_PATH=.cache/driver`, 734 MB)
  keeps most of them: ~90 % of creates took < 10 ms, the rest < 100 ms. It
  does **not** reliably keep giant ones. The same translated module took
  30-60 s again in consecutive boots (for example `eba76276b396180f` in w6/w7
  and `cf2618d66658e3bc` in m2/m3; 19 creates of 5-62 s in pc-base alone).
- Throughput collapsed at ~190 s. Host available memory fell under the 20 %
  compile reserve (3.1 of 15.6 GB), so `compile_admit` admitted one compile at
  a time. Giants also queued behind the 2-slot giant semaphore. Workers took
  ~500 jobs in the next 400 s, and ~11,700 stayed queued.
- The cutscene bound still-compiling PSOs from 358 s on; all their draws were
  skipped until the run ended (Xid 109).
- `vkexec.pcache` (1a29362) covers only vkexec compute pipelines, not mesh
  PSOs. vkd3d-proton's shader cache keeps only SPIR-V/identifiers here and
  forces its global-pipeline-cache mode, so its D3D12 cached blobs carry no
  driver binaries.

## 2. Key stability

The store key hashes the translated stages and the desktop desc with pointers
cleared (`gfx_key`). In runs pc-s1/pc-s2 only ~45 % of keys matched between
boots, although the translated SPIR-V was identical. Byte dumps of the desc
(`VISPOT_PSTORE_TRACE=1`, runs pc-t3/pc-t4) showed the cause: the 3 padding
bytes after each render target's UINT8 `RenderTargetWriteMask` in BlendState
carry title garbage. After zeroing those and the 2 bytes after the stencil
masks, 283 of 283 boot keys matched (pc-t5/pc-t6), with 713 hits and 0 misses.
Creation order and object addresses do not enter the key.

## 3. Fixes

- **Per-pipeline store** (`pipeline_cache.c` "per-pipeline store", default on,
  `VISPOT_PSTORE=0` off). Every mesh pipeline, and any graphics pipeline with
  at least `VISPOT_PSTORE_MIN_KIB` (256) of translated stages, compiles into
  its own VkPipelineCache. Initial data comes from
  `.cache/pipelines/store/<key>.vkpc`. vkd3d-proton gets the cache for that
  one creation through a 16-byte CachedPSO marker (`VSPC`, version 1); the
  patch is in `third_party/vkd3d-proton/spirv-injection.patch` (state.c,
  `vkd3d_vispot_cache_marker_version` export). After a miss, the cache data is
  written atomically. A hit that still takes `VISPOT_PSTORE_STALE_MS` (250) or
  longer is rewritten, so driver or vkd3d changes heal themselves; the driver
  validates the header. A failed create through the store is retried once
  without it. Without the patched backend the store stays off.
- **Admission only for cold heavy compiles.** Host-memory admission and the
  giant limit now apply only to translated stages of at least 256 KiB with no
  stored blob. Store hits run on every worker.
- **Duplicate requests join** a queued or compiling identical job (native
  programs + state), and all requesters get the result: 505 joins per boot.
- **Corpus** (`.cache/pipelines/corpus/<dkey>.mjob`, `VISPOT_CORPUS=0` off).
  Each distinct deferred request is recorded when it is made: header, the
  pointer-free desc, and the native MS/PS (5-20 KB). That is 13,756 records,
  183 MB, captured runtime data under `.cache` like the existing shader caches.
- **`vispot precompile`** (`scripts/precompile.sh` -> `run.sh --headless` ->
  `target/win64-dlls/tools/vispot_precompile.exe` -> d3d12_xs
  `VispotPrecompileMesh`). It creates a backend device without the title and
  translates every corpus record on all logical CPUs. Records already in the
  store are skipped; the rest compile through the store, with cold heavy
  compiles under the same host-memory admission. Resumable and incremental:
  stored pipelines are skipped, and writes are atomic. It reports progress,
  store counters and failures.
- Failed deferred jobs mark their wrapper, so their binds count as
  untranslated, not as "still compiling".
- Bound-first (c) checked: the first bind of a pending PSO moves its job, or the
  job it joined, to the queue front (`bound pending mesh PSO moved to the queue
  front`). It cannot help while every worker holds a minute-long cold compile;
  the store removes those.

## 4. Results

| run | store state | mesh creates < 10 ms / < 100 ms / < 1 s / >= 1 s | store hits / misses | queue drained | cutscene binds of compiling PSOs |
|---|---|---|---|---|---|
| pc-base | off (driver cache only) | 2296 / 264 / 0 / 19+ slow (5-62 s) | - | never (~11,700 left) | from 358 s, all skipped |
| pc-s3 | empty (cold) | ... | 890 / 2,355 at 300 s | never | from 433 s |
| precompile | 2,324 -> 8,006 keys | 5,685 compiled, 2.8 s mean, 0 failed, 409 untranslatable | - | 1,087 s, 16 workers | - |
| pc-s4 | full | 8,987 / 4,508 / 254 / 0 | 13,540 / 0 (8 stale) | 295 s | binds at 383 s were the 409 untranslatable PSOs (counted wrongly; fixed) |
| pc-s5 | full | 9,695 / 3,996 / 59 / 0 | 13,549 / 0 (0 stale) | 240 s | none (Xid 109 at the first DispatchMesh, before the cutscene) |
| pc-s6 | full | same class | 13,750 jobs, 409 untranslatable | 236 s | **0 compiling-PSO binds**; 11 mesh ExecuteIndirect calls reached |

pc-base's cold column is the driver cache's own state after many earlier
boots, which is the old "second launch". pc-s3 shows a first boot with an
empty store (the slower ordinary compiles are the price of moving them off the
driver cache).

**Cutscene (pc-s6).** No bound PSO was still compiling: `compiling-PSO skips:
draws 0, indirect 0, binds 0`, and no `still compiling at bind` line. The
indirect draws skipped at the cutscene (`indirect skips (untranslated PSO)`,
8,192+ by the end) all come from the 409 mesh requests the translator rejects
(`s_getpc_b64` x11 distinct, `image_sample_d_cl` with 8 address dwords x2,
from `async mesh PSO not translated`). Those are translator coverage, not
pipeline readiness.

On a warm boot, store hits take 9-13 ms on average (driver binary load), and
translation (29 ms mean per job, 8 workers) is now the main per-job cost.
13,749 jobs drain within ~115 s of the start of story loading.

Disk: the store holds 8,006 files, 2.1 GB (`.cache/pipelines/store`).

## 5. Open

- The 409 untranslatable mesh requests (e.g. `image_sample_d_cl` with an
  8-dword image address) are translator gaps; their draws are skipped as
  untranslated. They belong to the translator work in `crates/vispot-rdna2`.
- First boot after a translator change: keys change, so the store misses and
  ordinary pipelines lose the driver cache's ~2 ms hits (24-50 ms each
  instead). Run `vispot precompile` (18 min for the full corpus here) before
  playing.
- (d) Cutting compile cost (graphics pipeline library, pipeline binaries,
  splitting giant modules) is not done. With a warm store, no compile cost
  stays on the critical path.

## Deferred RDNA2 compute PSOs

Coverage-3 exposed a boot-time compilation bottleneck. In int3b, the title
presented black at 30 FPS through the 1,200 s run. It never issued a dispatch.
The NVIDIA driver repeatedly compiled large compute modules even with the
existing monolithic `vkexec.pcache`. The master comparison reported a legal
screen around 120 s.

The two title compute creation paths (ACCC and native slot 67) copy the
shader input and queue the translation and Vulkan creation. Requests for
the same active job share its result. Binding promotes a pending job.
A dispatch waits for publication of the pipeline, layout, samplers, and
binding metadata, or compiles its own job if it is still queued. Heavy
Vulkan compiles share host-memory admission and the giant-pipeline limit. Existing D3D12 root state remains on the
command list and is read at dispatch.

The `ExecuteIndirect` hook also waits for a bound RDNA2 PSO, but vkexec
still lacks execution of RDNA2 compute indirect signatures. This is an
open functional gap. Mesh indirect signatures use the backend path.

Compute uses an individual Vulkan cache per pipeline under
`.cache/pipelines/compute-store/`. Its key includes the translated SPIR-V,
translator ABI and emitter revision, GPU and driver identity, subgroup
configuration, and immutable sampler state. It reuses the mesh store's
atomic writer and Vulkan cache helpers. Compute calls Vulkan directly.
The mesh path passes its cache to the backend in the existing `VSPC`
CachedPSO marker. The compute path no longer loads or rewrites
`vkexec.pcache`. Invalid headers and header-only blobs do not count as
usable entries. Slow loads refresh the entry and a failed cached creation
is retried without the rejected blob.

Compute requests record their inputs in the ignored `*.cjob` corpus.
`VISPOT_PRECOMPILE_ONLY=compute scripts/precompile.sh` replays these records
on the runtime's Vulkan device. The default replays compute and mesh.
`VISPOT_CORPUS=0` disables recording. `VISPOT_CS_ASYNC=0` selects
synchronous creation for comparison, `VISPOT_CS_ASYNC_THREADS` controls
the worker count, and `VISPOT_CS_PSTORE=0` disables the compute store.

Emitter revision 15 reduces repeated scalar and vector register traffic
within a native basic block, materializes EXEC-masked vector writes before
observations, and reuses guarded buffer access helpers. It retains the
existing range checks and discards only unused pure SPIR-V operations.
The synthetic 17-add test requires at most four selects and four bitcasts
across an EXEC update. Before forwarding and delayed materialization, the
same sequence required at least 17 selects and 34 bitcasts.

Two large revision-14 compute modules from int3b illustrate where the
words go. The counts below include instruction headers. The native byte
sizes include literals and multiword instructions.

| Native code | SPIR-V words | Load, store, bitcast, select words | Label and branch words, including merge instructions |
|---:|---:|---:|---:|
| 102,976 B | 984,542 | 481,407 (48.9%) | 53,391 (5.4%) |
| 83,072 B | 1,479,558 | 677,279 (45.8%) | 97,224 (6.6%) |

These instructions include repeated register loads and stores, integer/float
reinterpretations, per-lane EXEC selects, and branches for guarded memory
access. The int3b driver log records 64 slow creates totaling 8,073.7 s
across title threads. That sum is cumulative compile time.

### cd1 diagnosis and compiler admission

The 120 s capture is black. The first sampled change from black was at 219 s,
and the 240 s capture shows the startup video. The 360 s capture shows a
loading spinner, which is still visible in the 720 s capture. At 840 s the
capture is black again, during the transition out of loading.

Direct compute was already executing and the present count increased by 600
per 20 seconds between the 107 and 187 s telemetry samples. The only logged
first-use wait before the first changed capture was 1.7 s. The first
120 presents took about 83.6 s in cd1 and 7.1 s in ac2, accounting for
about 76.5 s of the difference in early progress. The first stall dumps
precede the large compute queue. Symbolizing cd1's shim shows a title
worker inside synchronous graphics pipeline creation
(`dev_create_pso_stream_x` → `create_graphics` → `create_cached`)
at the 20 s stall snapshot. That identifies a separate stall during
early boot. The CPU and memory
cost of background compilation was concurrent with startup. By 118 s there
were 2,545 jobs queued and the shared memory gate logged below-reserve
conditions. The timing alone cannot isolate the initial delay to compilation.

Story loading did stall on compute first use. A 166.5 s wait finished at
752 s. A 161.4 s wait and several waits on a shared PSO (up to 219.5 s)
finished between 975 and 1033 s. The last 15.2 presents/s measurement is
cumulative and includes these gaps. Before the long black interval it was
22.8 presents/s at frame 11,880. The run ended at its 1,200 s launcher
deadline (exit 124), with work still being recorded near 1,181 s and no Xid
reported. The quality report itself failed to generate because the Python
used by the script lacked NumPy.

Queue promotion by itself could not help jobs already waiting behind the
memory gate or giant semaphore. The shared compiler admission now grants
the two resources together and gives promoted compute jobs priority
without bypassing either limit. Live dispatch can still claim a queued job
or wait for its published pipeline. Slow-create logs report admission time
separately from Vulkan create time. If the backend enabled
`pipelineCreationCacheControl`, vkexec can probe a heavy cache entry with
`FAIL_ON_PIPELINE_COMPILE_REQUIRED` before admission. Successful loads
bypass admission. A result that requires compilation takes the normal
admission path and refreshes the blob. The corpus records jobs before enqueue
so offline replay can warm pipelines that never reached a compiler during
the capture. A replay reports a failure if Vulkan creates a pipeline but
leaves no usable cache entry on disk.

Matching shader IDs across the int3b and cd1 logs gives two examples of the
revision 15 reduction. The 102,976 B shader fell from 984,542 to 530,319
SPIR-V words (46.1% smaller). The 83,072 B shader fell from 1,479,558 to
759,311 words (48.7% smaller). cd1 records a 97.1 s create for the first
shader and no completed create with the second shader's ID.

### defer-compute-pipeline-3: what held boot and the 840 s black

**Boot before the first frames (runs dc3a, dc3b).** New `graphics PSO sync
creates` lines time the title's synchronous graphics PSO creations. The title
creates about 32,768 of them on five loader threads before its first real
frames. In dc3a they took 291.6 s of thread time, so 64 s passed before the
presents continued, at about 9 ms of compile plus vkd3d-proton work each. In
ac2 (master, legal screen at 120 s) the same 32,768 streams went by within a
few log lines. They were driver-cache hits. The NVIDIA disk cache
(`.cache/driver/GLCache`, shared through the worktree symlinks) is wiped once
it outgrows its size limit. It was 1.2 GB before dc3a and 65 MB during it.
Giant RDNA2 compute binaries fill it, so after a cleanup the next boot
cold-compiles every graphics PSO. cd1 lost its first ~80 s the same way.
That was the "first 120 presents in 83.6 s".

Fixes:
- `run.sh` sets `__GL_SHADER_DISK_CACHE_SKIP_CLEANUP=1` (the cache lives in
  `.cache/driver`; `VISPOT_DRIVER_CACHE_CLEANUP=1` restores the cleanup).
- Every non-mesh graphics PSO now uses the per-pipeline store
  (`VISPOT_PSTORE_GFX_MIN_KIB`, default 0; it was 256 KiB). Warm boots no
  longer depend on the driver cache.
- Store writes from title threads go to one writer thread
  (`pipeline_cache.c` "Store writer", 64 MiB pending at most). In dc3b the
  synchronous create-and-rename on the five loader threads put them in
  file-system waits (D state, 73 % of the CPU idle). The cold store filled at
  8,192 pipelines per 60 s.
- The store needs the `VSPC` marker in vkd3d-proton. The shared
  `target/vkd3d-build` (2026-11-28) predates the patch (66ff04e). Every
  worktree that symlinks it logged `pipeline store off (backend has no
  pipeline-cache marker support)`, cd1 included, so the mesh store was off
  as well. Rebuild it with `scripts/build-vkd3d.sh`. This branch's runs use a
  worktree-local build.

**Host memory during boot.** In dc3a, available host memory fell from 6.3 GB
to 1.3 GB between 92 and 154 s, while about 1,800 compute jobs were queued
for eight background workers plus the title's own load. The game's anonymous
RSS rose to 7.9 GB, compared with 5.2 GB in ac2 at the same point. cd1 shows
the same step at 125 s. Background compute compiles now use ncpu/8
workers. Each worker lowers its Linux nice value to 10
(`VISPOT_COMPILE_NICE`, through a new `vispot_unix` call, because Wine leaves
nice values alone without RLIMIT_NICE, which is 0 here). Every background
compile, not only heavy ones, passes host-memory admission. A bind of a
queued job moves it to an urgent queue. ncpu/8 workers at normal priority
serve that queue (`VISPOT_CS_URGENT_THREADS`). A dispatch still compiles its
own queued job inline.

**Black from 840 s in cd1.** The cd1 stall dumps from 815 to 1,033 s,
symbolized against a rebuild of 0f13f31, show the cause. Three of the title's
command-list threads (01e8, 01ec, 01f8) wait in `cs_wait_ready`. Two (01f0,
01f4) compile their PSO inline but wait in `compile_admit`, together with all
eight mesh workers and the compute workers. Host memory was under the 3.1 GB
reserve (0.8-1.2 GB available from 430 s), so the gate admitted one compile
at a time. Giant compiles took 60-100 s each. Presents went from 12,000 to
12,120 in about 300 s, and the title presented black while it waited:
dispatch waits of 166 s (ending at 752 s), 161 s (975 s) and 219 s (1,033 s).
This was a scheduling problem, not a shader output bug. Now the title always
has a path to compile:
- `compile_admit` always has room for one urgent compile (a compile the
  title waits for), whatever the host memory.
- Urgent compiles get one giant slot beyond `VISPOT_MESH_GIANT_COMPILES`.
- Background workers are niced and fewer, so urgent compiles get the CPU.
A warm compute store removes these compiles entirely.

**Store lookups scanned a 41k-entry directory (first dc3cold attempt).** With
the compute store and driver cache empty, the graphics store hits took 5-14
ms each, and the 1,371 misses before 95 s took 165 ms each. All screenshots
up to 240 s were black. `/proc/<pid>/task/*/wchan` put the title's PSO threads
in `getdents64` and `btrfs_inode_lock`. Wine resolves a path whose last
component does not exist by reading the whole directory for a
case-insensitive match. That covers every store miss, `pstore_exists` probe,
new entry and temporary file. With 41,205 flat files in `.cache/pipelines/store`,
each such lookup cost O(directory). The store, compute store and corpus are
now sharded into `<dir>/<xx>/` (xx is the key's top byte, so about 200 entries
per directory). `pstore_init` moves flat entries from older builds in once, and
`corpus_collect` walks the shards for `vispot precompile`. A one-time
migration of 41k files through Wine is slow. `find <dir> -maxdepth 1 -type f`
with `mv` into `${name:0:2}/` does it from Linux in seconds.

**Formal cold run dc3cold (sharded store, empty compute store and driver
cache, graphics store kept).**
- The 32,768 boot graphics PSOs were all store hits at 0.9 ms each. They were
  done by 12 s, compared with 95 s before sharding.
- Presents reached 120 by about 15 s and 3,840 by about 165 s, at 18-24/s.
- The legal screen was up by 120 s (black at 60 s). The loading card ran from
  180 to 420 s, and the screen was black from 480 s.
- No Xid.

The black from 480 s has the same mechanism as cd1 (see above), only reached
earlier. Presents stopped at 8,040 (about 440 s) and did not resume before
1,200 s. By 951 s, 512 compute jobs were done and 2,194 were still queued.
Dispatch waits totalled 1,605 s, the longest 103 s. Host memory stayed at
1-3 GB available against a 3.1 GB reserve, so admission held background
compiles back.

The stall dump at 460 s shows the title's threads:
- 01e8 is compiling one pipeline inline.
- 01ec, 01f0, 01f4 and 01f8 are in `cs_wait_ready`.
- Two background compute workers and all eight mesh workers are in
  `compile_admit`.

Under memory pressure only one urgent compile ran at a time. Further urgent
compiles (ones the title is waiting for) are now admitted while available
memory stays above half the reserve.

A cold first boot still has to compile about 2,700 compute pipelines. The
title needs hundreds of them before story loading. Each giant needs about
3 GB and 60-110 s in the NVIDIA compiler, single-threaded. The precompile
process measured 6.5 GB RSS with two giants compiling. Warm boots
(`vispot precompile`) are the fix that lasts. Making giant modules smaller is
what would make cold boots acceptable.

**Precompile throughput.** The first precompile pass compiled 36 pipelines in
750 s (42.6 s mean). Its 16 workers queued behind the two giant slots, so the
cheap majority waited. Pass 1 now defers modules over 1 MiB of SPIR-V, and
pass 2 compiles them. `precompile.sh` allows three giant compiles offline,
and memory admission still keeps the reserve.

**What the giant modules are (e15 SPIR-V, 86 of 872 cached modules over
1 MiB).**
- Two of the largest (5.2 and 3.3 MB) are int8 ML kernels. 94k of their 245k
  instructions are `OpBitFieldSExtract`, plus 47k `OpIMul` and 61k `OpIAdd`.
  Each `v_dot4_i32_i8` is lowered as 8 extracts, 4 multiplies and 4 adds.
  `OpSDot` with `PackedVectorFormat4x8Bit` (`DotProductInput4x8BitPacked`,
  required in Vulkan 1.3 as `shaderIntegerDotProduct`) is one instruction
  plus an add, so these modules would shrink by about 75 %. It needs
  vkd3d-proton to enable `shaderIntegerDotProduct` on its device. It doesn't
  today, so this means a vkd3d-proton patch and a rebuild.
- The usual giant has 115-160k instructions in about 1,160 blocks. Most of it
  is the register file and EXEC predication: per module about 14k `OpStore`,
  14k `OpLoad`, 11k `OpSelect` and 12k `OpBitcast`, plus about 750 ballots.
  No single pattern dominates. Shrinking these means emitter work: skip
  predication where EXEC is provably full, and promote registers out of
  Function variables.

**Shared stores.** `scripts/run.sh` (via `scripts/shared-stores.sh`, under the
global run lock) now symlinks each checkout's `.cache/pipelines/{store,
compute-store,corpus}` to the main checkout's `.cache/pipelines/`. A store
warmed by `vispot precompile` or by a run in any worktree is then hit by every
branch. On first use, a worktree's own entries are moved in (renames, existing
entries kept), and flat entries from older builds are sharded. Keys hash the
translated SPIR-V or stages, the translator ABI and the driver identity
(vendor, device, driver version, pipelineCacheUUID), so branches with
different translators only miss each other's entries. The vkd3d-proton
monolithic cache and `.cache/driver` stay per checkout.
`VISPOT_SHARED_PIPELINES=<dir>` points the stores elsewhere; `0` keeps them
local.

**Root cause of the giant compiles: case count, not size (emitter
revision 16).**
- In e15, each machine block was one case of the dispatch-loop `switch`.
  Every case stored the registers it wrote and the next pc to `Function`
  variables. After SSA promotion, each of the ~260 register variables got a
  phi at the loop header with one operand per case. That is about 1,300 cases
  for a typical giant.
- `spirv_plan.rs` now gives one case to each of these:
  - block chains;
  - acyclic single-entry/single-exit selections;
  - natural loops with one latch and one exit. These are emitted as
    structured SPIR-V loops. Their continue block counts against the
    dispatch-loop trip bound and runs the loop diagnostic.
- Results:
  - SPIR-V size is unchanged: 99 % of e15 over the 2,638 translatable corpus
    records.
  - Cases: 760243fd 1,270 → 43, 56ccb7da 1,368 → 55. 1e201eae, a93faed4 and
    79a8848e go to 1 case each, with no pc dispatch left.
  - NVIDIA compile time (`pipeline_time`, RTX 3050): 760243fd 95.5 s → 35.7 s
    (chains and selections only) → 27.6 s (plus loops); 56ccb7da 98.1 → 41.1
    → 29.7 s.
- The 72 untranslated records are unchanged; all are BVH or other
  unsupported ops.
- Emitter revision 17 (2026-12-03):
  - Pixel shaders end a case at each top-level selection merge.
  - Why: with the merge continuing in the same case, title PS 9
    (`gpu_graphics` `title_vs_ps_render`) rendered wrong on NVIDIA 615.78.
    Its `image_sample_lz` at 0x4d4 returned one texel for every pixel
    (3040 mismatched components).
  - Register probes showed the sample's coordinates and descriptors were
    identical to a passing build. The SPIR-V is identical apart from the case
    split, and spirv-val reports it clean. Changing these did not help:
    - `MaximallyReconvergesKHR`
    - `NonUniform` image handles
    - `DISABLE_OPTIMIZATION`
    - a broadcast-uniform If condition
  - Compute and mesh stages pass the GPU differential suites with joins, so
    they keep them. Without top-level joins, the giants compile ~27 % slower
    (760243fd 29.9 → 38.0 s, 56ccb7da 33.6 → 42.8 s).
  - Giant compile times at e17 (loop diagnostic inlined in every
    structured-loop continue block): 760243fd 29.9 s, 56ccb7da 33.6 s. Without
    that diagnostic they would be 27.3 s and 29.3 s.
  - Moving the diagnostic's SGPR dump into one out-of-line SPIR-V function
    made NVIDIA compiles much slower, so it stays inline:

    | Arguments | 760243fd | 56ccb7da |
    | --- | --- | --- |
    | SGPRs by pointer | 65 s | 140 s |
    | SGPRs by value | 67 s | 137 s |
  - Shared-store precompile at e17 (2026-12-03):
    - Compute: 3,454 records, 1,204 compiled (957 MiB), 0 failed, 72
      untranslated. Giants: 555 compiles of ≥ 20 s, mean 23.1 s, max 37.2 s,
      2–3 in parallel under the MemAvailable gate. Total 7,805 s.
    - Mesh: 13,803 records, 8,165 compiled (rev 17 re-keys pixel shaders),
      0 failed, 3,816 s.
    - Untranslated compute (coverage gaps):
      - `image_bvh_intersect_ray` and `image_bvh64_intersect_ray` (31 keys);
        7d5f72971c898c6e is created in title runs.
      - `image_sample_lz` with a non-immediate SGPR sampler (5 keys).
    - Run precompiles as their own systemd user unit (`systemd-run --user
      --unit=...`). Started from an agent shell, even under `setsid`, the
      process stays in the agent's cgroup scope. It is killed when that agent
      session ends; two runs died this way at 13:33 and 14:33.
  - Warm quality run `e17warm` (1200 s budget):
    - Boot: 0 cold compute pipelines, 891 store hits, longest dispatch wait
      62 ms.
    - Progress: passed the hang-5 stall at 6,840 presents and reached 11,400
      presents (~20/s on loading screens). First content (the brightness
      screen) was in the 180 s shot, legal terms in the 240 s shot, then the
      loading spinner until the end.
    - No Xid.
    - End: at ~670 s the run died with `vkAllocateMemory` access violation in
      the Unix call. The kernel logged 6 NVRM `NV_ERR_NO_MEMORY` and
      `dma.c:159` assertions. VRAM was at 5,855 of 6,144 MiB from 143 s on,
      and host MemAvailable was about 1 GiB.
- The remaining cost is raw size: about 18 words per RDNA instruction, from
  register `OpLoad`/`OpStore` and EXEC `OpSelect` predication.
- The int8 `v_dot4` modules would shrink further with `OpSDot`. That needs
  `shaderIntegerDotProduct` enabled in vkd3d-proton.

Measure with `crates/vispot-rdna2-capi/examples/cjob_spv.rs`, which translates
corpus records to SPIR-V and prints plan stats with
`VISPOT_RDNA2_PLAN_STATS=1`. Then time with `vispot-rdna2`'s `pipeline_time`.
