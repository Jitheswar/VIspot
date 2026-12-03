# D3D12 reference loader and Reference Loader (late Nov 2026): clean-room reference notes

Project and fork names are aliases. Source paths and configuration variable
prefixes that contained those names also use aliases.

These notes come from reading three GPL-3.0 projects as text only. Two are
newer than [compatibility-reference.md](compatibility-reference.md), and that note's
content is not repeated here. Everything below is a fact or a measurement,
written in my own words. No code, table or binary was copied, and no code was
paraphrased line by line. Each fact gives its source as `[repo:path]` or
`[repo@commit]`. The Sources section lists the commits read.

The VIspot comparisons ("VIspot does X") come from reading this tree on
2026-11-28 (`shims/`, `crates/vispot-rdna2`).

**What these projects are.**

- **D3D12 reference loader** is a full HLE loader on Windows with a native D3D12 host. It
  translates shaders RDNA2 → HLSL → DXIL, with a newer direct DXIL backend.
  Its README says the title starts in about 4 s, holds a steady 30 fps in its
  menus, reaches its settings, and has about 5 fps in the 3D world on the
  NVIDIA branch, averaging 14 fps over a 5-minute run on an RTX 5090.
  [D3D12 reference loader:README.md]
- **NVIDIA fork**, on its NVIDIA base base, plays the opening at 26–30 fps
  rendered (33–38 ms) on an RTX 5070, with the title's ray tracing off.
  [NVIDIA fork:README.md, docs/README-NVIDIA base.md]

Both copy title memory to host memory. VIspot aliases it instead, so their
coherency machinery is only partly relevant. Their **waiting, trapping and
pacing** findings apply directly.

---

## 1. Performance and frame pacing

### 1.1 The trap cost of Zen 2-only instructions (likely VIspot's biggest hidden cost)

- **The title zeroes memory with `clzero` loops at its first frames and
  afterwards.** Reference Loader measured **about 25,000 illegal-instruction
  exceptions a second (about 2,100 a frame)** in one scene. They came from
  five 12-byte `clzero` loops in one title function, each zeroing a few KB.
  That was **ten times what the wait instructions raised**.
  [NVIDIA fork:crates/reference-loader/src/console_insn.rs, doc comment on the
  clzero patch switch]
- **Fix 1, from D3D12 reference loader.** The decoder recognises the whole loop shape: `clzero`,
  add 0x40 to rax, compare rax with an end register, branch back. On the first
  fault the handler zeroes the whole range from rax to the end register at
  once. It sets rax and the flags as the loop would leave them, so one trap
  replaces one trap per cache line. It falls back to a single line when the
  range is empty, wraps, or is not writable. With an address-size prefix (0x67)
  the line is at EAX, zero-extended.
  [D3D12 reference loader:crates/d3d12-reference/src/insn.rs, crates/d3d12-reference/src/eh.rs]
- **Fix 2, from Reference Loader (on by default).** The first fault of such a loop
  **rewrites it in memory into a jump** to a generated stub. The stub runs the
  same loop with plain 64-byte stores and leaves the registers and flags
  identical, so the loop never faults again. Monitorx is rewritten once into
  a 3-byte NOP, and mwaitx into `pause` plus a NOP. Their stated reasoning: each
  pass of an emulated wait loop is two kernel round trips through every
  vectored handler, and the emulation waits no longer than `pause` does.
  Opt-outs: `REFERENCE_PATCH_WAITS=0` and `REFERENCE_PATCH_CLZERO=0`.
  [NVIDIA fork:crates/reference-loader/src/console_insn.rs]
- **D3D12 reference loader** also rewrites `clwb` in place into NOPs after the first fault. It
  emulates `rdpru` with QPC and `rdpid` with the processor number.
  [D3D12 reference loader:crates/d3d12-reference/src/eh.rs]
- **VIspot today.** `shims/xmem/xmem.c` handles one cache line per trap for
  CLZERO and calls `SwitchToThread` per trap for MWAITX. Under Wine, each #UD
  goes through SIGILL delivery, context conversion and the vectored-handler
  chain. That costs far more than on Windows, roughly tens of µs.
  - At Reference Loader's 2,100 clzero faults a frame, this alone could cost tens of
    ms per frame, spread across the title's threads. That fits "no thread
    above about 31 %, GPU idle".
  - The host CPU (i5-13450HX) lacks clzero, mwaitx and SSE4a but has clwb.
  - Rewriting code pages in memory does not touch the game folder.

### 1.2 Fences, memory waits and serialization

- **Completed-value address.** D3D12 reference loader does what VIspot does. Each fence asked
  for its address gets a value on its own cache line. Every Signal the title
  queues arms SetEventOnCompletion on one shared auto-reset event, and one
  `d3d12-reference-fences` thread refreshes every cell on each wake. CPU Signals update the
  cell at once. [D3D12 reference loader:crates/d3d12-reference/src/hle/d3d12x/fence_x.rs]
- **Memory waits must not block the submitting CPU thread.** D3D12 reference loader first held
  the CPU submission thread on `Wait64BitValueX` / `Wait32BitValueX` until a
  timeout. They replaced this with bridging: a monotonic Write64 on one queue
  becomes a real fence Signal, and the matching wait on another queue becomes
  `queue.Wait` on that fence.
  - An exact graph of (queue, sequence) dependencies finds true cross-queue
    cycles and breaks them at Signal time.
  - A list that holds a Write64 followed later by a Wait on a value that
    another queue produces from that write is **split into segments** around
    the wait. Run as one atomic submission, it would deadlock.
  - A GPU watchdog (5 s, `D3D12_REFERENCE_GPU_WAIT_TIMEOUT_MS`) releases stuck waits, and
    its clock is paused while a submit is held for a pipeline build.

  [D3D12 reference loader@8a5643f4e, D3D12 reference loader@285560fae, D3D12 reference loader@52e9014e9, D3D12 reference loader:README.md]
- **Reference Loader's measurement of the same issue.** Settling ("wait for the card,
  copy back, apply bottom-of-pipe writes") at every point where the title
  could observe results left **172 ms of waiting in a 200 ms frame**. Their
  "late wait" design does the following:
  - A memory wait that an in-flight bottom-of-pipe write will satisfy counts
    as met. The waiting part goes to the GPU behind that flight.
  - Bottom-of-pipe writes and fence values are told to the title only once
    the GPU has really run the work.
  - Stage 3: the present copy is itself an unwaited flight.
  - The "relay" mode adds a dedicated landing thread, so the submitting
    thread never waits.

  [NVIDIA fork:crates/reference-gpu/src/host.rs, docs on `late`, stages 1–3,
  and the relay]
- **VIspot today.** `memwait_before_submit` in `shims/d3d12_xs/fence.c` spins
  with SwitchToThread for up to `VISPOT_MEMWAIT_MS` (100 ms) per unmet wait,
  on the submitting thread, before the backend submit. If the producer's value
  only lands after GPU completion plus the watcher thread, every such wait is a
  full CPU↔GPU round trip, and the GPU drains in between. That matches GPU
  P8 at 30–50 % utilisation.
- **CPU-side bottom-of-pipe writes** (into memory the GPU cannot see) are done
  by a worker after a per-queue fence passes. A wait on such memory reads the
  CPU copy. Dropping these writes made the title wait forever after its
  second frame. [D3D12 reference loader:crates/d3d12-reference/src/hle/d3d12x/cpu_writes.rs; D3D12 reference loader:HANDOFF.md
  "Retail game bring-up"]

### 1.3 Frame events and the frame interval

- **D3D12 reference loader's frame clock** runs on its own time-critical thread. It sleeps on a
  high-resolution waitable timer and spins the last ~0.6 ms. Its rules:
  - It is **not locked to vblank**.
  - **Every event type due at the same deadline fires together.** The retail
    title schedules the origin and type 2 both at offset 0, and its present
    thread waits on type 2. Picking a single event per deadline meant type 2
    never fired, and the title showed only 2 frames.
  - At each event the clock releases the type's semaphore (origin) or sets its
    event. It **also signals the title's ancillary handles** from the block
    `{u32 count; HANDLE* @8; i32* signaled @0x10}` passed to
    Schedule/WaitFrameEventX. WaitFrameEventX waits on its own event plus
    those handles (WAIT_ALL with flag 1), and writes which one fired through
    the `signaled` pointer.
  - Each released origin is queued, so every token gets its own origin QPC
    when 2–3 frames are in flight.
  - ScheduleFrameEventX flag 1 means unschedule.

  [D3D12 reference loader:crates/d3d12-reference/src/hle/d3d12x/frame.rs; D3D12 reference loader:HANDOFF.md]
- **VIspot today.** `shims/d3d12_xs/present.c` times each event inside the
  waiter itself, with millisecond condition-variable sleeps. It **ignores the
  ancillary block** (the `params`/`origin` pointer) and the unschedule flag.
  Any title thread blocked on an ancillary handle would then only move on
  through its own timeouts, so check whether the title passes non-null blocks.
- **The interval is quantised.** With a 33,333 µs interval, a frame that takes
  even slightly longer than 33 ms waits for the next origin and runs at
  15 fps. VIspot's **13–15 fps is exactly that bucket**. D3D12 reference loader offers
  `D3D12_REFERENCE_FRAME_INTERVAL_US=0` (WaitFrameEventX returns at once with a fresh
  token) or a smaller cap, for measuring real throughput.
  [D3D12 reference loader:README.md switches; frame.rs `parse_interval_override`] To go past
  30 fps, the title's three reads of the setting must be raised, as
  compatibility-reference D5 describes.

### 1.4 Present

- **D3D12 reference loader** presents plane 0's resource at once. It queues the copy, then marks
  the token flipped, so flip statistics follow the queued copy.
  - The swap chain is FLIP_DISCARD with **3 buffers**, `Present(0, 0)`, with
    no vsync wait.
  - A **2-slot allocator and fence ring** means frame N waits only for frame
    N−2. Only a resize, a queue switch or a frame dump drains everything
    (`D3D12_REFERENCE_PRESENT_SYNC=1` drops to 1 slot).
  - The copy runs on the title's own queue.

  [D3D12 reference loader:crates/d3d12-reference/src/hle/d3d12x/present.rs]
- **Reference Loader stage 3** sends the back-buffer copy as an unwaited flight, and
  the queue call returns at once. [NVIDIA fork:host.rs `late` stage 3]
- **VIspot today.** VIspot waits for the previous copy (N−1) inside PresentX
  and copies 3840×2160. Moving to N−2 with 3 buffers takes that wait off the
  title's present thread.

### 1.5 Detecting CPU-written textures cheaply

D3D12 reference loader, on write-watched memory:

- D3D12 reference loader watches only **write-watched** regions with `GetWriteWatch` and
  `WRITE_WATCH_FLAG_RESET`. Each call costs about 3.5 µs, however little it
  covers. Thousands of small calls put the intro video's submitting thread at
  **42 % in GetWriteWatch**, so ranges closer than **64 MiB are merged** into
  one call. The watched-range list is cached and recomputed only when the set
  of textures, tiles or reservations changes.
- A full output buffer resumes after the last page it reported. Restarting
  from the base cost 105 ms against 47 ms on 4 GiB.
- A page flagged dirty leads to a **whole-texture 64-bit hash**, skipped when
  it equals the hash at the last upload. A title writes next to its textures,
  so page-level dirtiness alone re-uploaded about 25 MB per frame where about
  3 MB had changed.
- **Uploads are deferred to the title's next ExecuteCommandLists**, not done
  at CreatePlacedResourceX. Creating thousands while streaming had stalled the
  render thread. Uploads go in batches capped at 32 MiB / 256 textures, and
  batches of 1 MiB or more are detiled on several threads.

[D3D12 reference loader:crates/d3d12-reference/src/hle/d3d12x/title_textures.rs, D3D12 reference loader@fb9d05910]

D3D12 reference loader, on unwatched memory:

- **Memory that cannot be write-watched** (physical-page and mapped views,
  which is VIspot's file-backed case) is not hashed in full on every submit.
  D3D12 reference loader fingerprints at most 48 KiB per texture (start, middle and end slices of
  16 KiB each). It re-checks only at frames **4, 12, 40, 120 and 400** after
  the last upload or change. A change re-queues the texture and restarts its
  schedule, so later mip streams are caught. Switch: `D3D12_REFERENCE_TEXTURE_STREAM_RECHECK`.
  [D3D12 reference loader@dea355211]
- Reads use a VirtualQuery-checked copy that never trips guard pages.
  [title_textures.rs `read_committed`]

Reference Loader, on unwatched memory:

- **Reference Loader uses guards instead of hashing.** Each 64 KiB block of a
  physical-page view is left read-only after a copy takes it. A vectored
  handler takes the first write, marks the block dirty and restores access.
  A block counts as clean only while **every view of the same physical page
  is read-only**: a write through any alias opens all of them.
  - A page shown in very many places is excluded.
  - The runtime tells the watcher about each map and unmap, which resets
    protection.
  - Write-watch is used wherever it works.

  [NVIDIA fork:crates/reference-gpu/src/watch.rs]
- A hot fault source was the title's per-use "flag set" stores
  (`or byte [obj+n], bit`) into guarded objects: a fifth of one frame's write
  faults came from one site. Reference Loader learns these sites at runtime and
  rewrites them to test the byte first and store only if it would change.
  [NVIDIA fork:crates/reference-loader/src/write_sites.rs]
- "Stores into guarded memory looked at first, fewer guards reset" took
  thread time from **69 ms to about 6 ms**. [NVIDIA fork:docs/findings.md]

**Relevance to VIspot.** Snapshotting and hashing up to 200 MB per submission
(about 26 ms) is the opposite end of this trade-off. Either D3D12 reference loader's spaced,
sampled re-check or Reference Loader's alias-aware read-only guards removes almost all
of it.

### 1.6 Where their other ~2× wins came from

- **Pipeline waits off the title's threads.** In D3D12 reference loader, SetPipelineState binds
  whatever exists. A dispatch whose pipeline is still being built ends the
  list segment and is recorded at submit, so the title keeps recording and
  more builds run in parallel. A pipeline without shaders gets a stand-in at
  once. Huge pipelines (256 KiB or more of DXIL) are built on background
  workers in a gated lane. [D3D12 reference loader@52e9014e9, D3D12 reference loader:README.md switches]
- **The title's stall watchdog.** A title thread ticks once a second with
  Sleep and **ends the process after 30 ticks** without a sign of the main
  thread. D3D12 reference loader hooks Sleep: a sleep of 100 ms or more does not count time
  during which the title was held inside a "PC call" (bind wait, submit,
  placement, in-call PSO build) once such calls sum to 250 ms since the last
  shown frame. Shorter sleeps pass through untouched. Switch: `D3D12_REFERENCE_SLEEP_HOLD`.
  [D3D12 reference loader@9cdae10f0, D3D12 reference loader@d4c6d3455]
- **Reference Loader's costs** (NVIDIA base, RX 7900 XTX):
  - The submission-preparing thread was 48 ms of a 55 ms frame, and the
    GPU's 41 ms was the next limit.
  - The title makes 36,000 list calls a frame, 67,000 in a chase.
  - Leaving descriptor records to draw time took the frame from 280 to
    124 ms.
  - A dedicated preparing thread gave 103 → 75 ms.
  - Eight translation threads gave 75 → 68 ms.

  [NVIDIA fork:docs/findings.md]
- **"Soft views"** keep the title's tiled-heap page mappings without Windows
  views. They removed freezes at scene cuts. [NVIDIA fork:docs/README-NVIDIA base.md]
- **Measured and not worth it:** a second graphics queue, the Series S
  profile, mapping pages on 16 threads, and shader micro-options (each about
  0.1 ms). [NVIDIA fork:docs/findings.md]
- **The timer.** D3D12 reference loader sets the finest timer resolution and opts out of power
  throttling. At the default 15.6 ms tick, the title's audio mixer ran at a
  third of real time. Under Wine, check that `Sleep(1)` really sleeps about
  1 ms. [D3D12 reference loader:crates/d3d12-reference/src/hle/kernelx.rs `fine_timer`]
- **Driver caches are kept per program path** (NVIDIA). A build run from
  another folder starts cold. [NVIDIA fork:docs/README-NVIDIA base.md]

---

## 2. The boot-flow stall (logo and brightness stage)

None of the projects names the stall directly. These are concrete mismatches
between VIspot and what made their boots progress:

1. **DirectStorage status arrays must start complete.** D3D12 reference loader created every slot
   as E_PENDING, so IsComplete was false for a slot never enqueued. "A title
   that waits for IsComplete before it reuses a ring slot, including the
   slot's first use, waits forever." The fix starts every slot at S_OK,
   complete. EnqueueStatus marks a slot pending, and execution completes it.
   This follows ATG's public Win32 sample wrapper (MIT) and `dstorage_win32.h`
   ("can be enqueued again once IsComplete").
   - **VIspot today:** `shims/xcrdapi/xcrdapi.c` CreateStatusArray sets every
     slot to E_PENDING.
   - Whether it shows up depends on which ring slot the title reuses first,
     so it can look intermittent.

   [D3D12 reference loader@5bd7cd8e7]
2. **The audio processor channel must talk.** AcpHalCreate's object is
   Connect, Disconnect, SubmitCommand, PopMessage (returns a bool), a message
   count, then Release. Messages are `{u32 type; u32; u64 value; u64 id}`:
   - type 2 is an **audio frame**, due every 128 samples at 48 kHz;
   - type 0x10 is **command done** for an id;
   - type 0x80 is disconnected.

   D3D12 reference loader's channel acknowledges each command with id ≠ 0 by a type-0x10
   message. When nothing is queued, it returns an audio-frame message once
   one is due, without catching up more than 8 late frames. The title sends
   one command (type 2, id `0xF0F0F0F0`) right after Connect. `chad.dll`
   (XDsp) must connect and accept commands; on failure the title stops at a
   breakpoint.
   - **VIspot today:** `shims/acphal/acphal.c` answers every IAcpHal slot with
     S_OK (0). PopMessage therefore returns false forever, with no command-done
     and no audio frames. An audio thread pacing itself on those messages
     would never advance.

   [D3D12 reference loader:crates/d3d12-reference/src/hle/acphal.rs]
3. **The ancillary frame-event handles** (§1.3) are never signalled by VIspot.
4. **The stall watchdog** (§1.6). VIspot's long CPU memory waits, synchronous
   pipeline builds and snapshots all keep title threads inside "free" console
   calls. That does not freeze boot, but it explains self-termination about
   30 s into heavy phases.
5. **Device association.** D3D12 reference loader associates every input device with the local
   user once the title has the user, and calls each registered
   `XUserRegisterForDeviceAssociationChanged` callback once, on that queue's
   completion port. Minecraft treats a controller as connected only through
   this callback. Reference Loader instead associates nothing and never calls these
   callbacks, and it still reaches the account picker and gameplay, so this is
   **not required for this title**.
   - VIspot has no such registration at all, so look for an unimplemented
     log.

   [D3D12 reference loader:crates/d3d12-reference/src/hle/xgameruntime/mod.rs; NVIDIA fork:crates/reference-hle/src/modules/xuser.rs]
6. **Other XGameRuntime facts from Reference Loader:**
   - HDR mode reports "disabled" (2).
   - The device type is not a runtime call: linked code reads a `ConsoleMode`
     registry value, and a missing value means PC.
   - Constrained and suspend routines are only called at quit.
   - Thread-pool task-queue ports start a new worker whenever more tasks wait
     than workers are idle, so a callback that blocks on another never starves
     it.

   [NVIDIA fork:crates/reference-hle/src/modules/{display,xsystem,lifecycle,xasync}.rs]
7. **D3D12 reference loader hands most of XTaskQueue/XAsync to the real Windows `xgameruntime.dll`**
   when Gaming Services is installed. Its own queue behaviour is therefore not
   evidence of what this title needs. Reference Loader's own implementation is.
   [D3D12 reference loader:crates/d3d12-reference/src/hle/xgameruntime/api.rs module doc]

---

## 3. Story loading (archives stream, but no world appears)

- **Ray tracing is not needed to load or play.** Reference Loader runs with the title's
  BVH builder **off by default**: builder dispatches are dropped, and the
  world loads and plays. Turned on, it gives about 3 fps and a broken picture.
  - About **1,000 `CS_RaytracingResolve` pipelines** are also left out of the
    compile queue, since without a BVH they shade nothing.
  - The screen-probe ray activation must still run: left out, surfaces took a
    magenta cast.

  [NVIDIA fork:crates/reference-gpu/src/{pipeline.rs, pipeline/make.rs, upload.rs};
  docs/README-NVIDIA base.md]
- **Re-read DirectStorage destination page lists when the request runs, not
  at enqueue.** The title fills a slot of its own page-list table after
  EnqueueRequest. A list captured at enqueue still names the previous
  request's pages.
  - Over 16,000 requests a run were written into reused pages: objects got
    garbage pointers, a **crash about 20 s into world loading**, or
    E_ACCESS_VIOLATION once the old pages were freed.
  - The fix re-reads the list at execution. It takes the new list only if it
    differs and every page in it is live. A list on the enqueuing thread's
    stack keeps the snapshot.
  - **VIspot today:** `capture_destination_pages` runs inside EnqueueRequest
    (`shims/xcrdapi/xcrdapi.c`).

  [D3D12 reference loader@bb27ed6d6]
- **XApu (Opus) must decode.** The title drives XApu for speech and music:
  - Commands are a 24-byte header plus fields: kind 1 activates (channels,
    48 kHz), kind 3 processes one raw Opus packet (960 frames, pre-skip 312 on
    a stream's first), kind 2 deactivates.
  - Output is float PCM into a fixed ring. The title polls
    XApuDequeueResult, where state bit 0 means output ready and bit 1 means
    more input wanted.
  - D3D12 reference loader decodes through Windows' `MSOpusDecoder.dll`. For VIspot, libopus
    (BSD-3) is a clean equivalent.
  - **VIspot today:** `XApuEnqueueCommand` and `XApuDequeueResult` return
    E_NOTIMPL, and `XApuGetResultCount` returns 0. Loading a scene that waits
    for its audio streams to prime would never finish.

  [D3D12 reference loader:crates/d3d12-reference/src/hle/acphal.rs module doc, crates/d3d12-reference/src/hle/opus.rs; D3D12 reference loader:README.md]
- **BCPack.** D3D12 reference loader now decodes BCPack streams for BC1, BC3, BC4, BC5, BC6H and
  BC7, byte-exact on retail chunks. BC2 and the hardware swizzle are refused.
  Decoding (see compatibility-reference §B) is needed for correct pictures, not for
  progress.
  - A late BC7 fix keeps all 32 indices in dictionary entry 0.
  - BC7 rotation applies only in modes 4 and 5.

  [D3D12 reference loader:README.md, D3D12 reference loader@7881dbc94; NVIDIA fork@6726920a8]
- **The minimap trap.** A few pipeline streams place an **MS container in the
  AS subobject slot** with no MS subobject (the minimap's `MSNC_VS_TransformUnlit_*`).
  Translated as mesh shaders, "the title rendered nothing from then on, black
  every run". D3D12 reference loader **refuses** these pipelines. [D3D12 reference loader:HANDOFF.md "Retail game
  bring-up"; D3D12 reference loader:README.md limits]
- **Other world-loading requirements D3D12 reference loader hit:**
  - Physical pages mapped into plain reservations are committed lazily.
  - XMemMapPhysicalPagesScatter with no page array unmaps every address; the
    title hits its own `int3` if that fails. VIspot already accepts this.
  - Arenas for D32S8 and MSAA stay at exact size. Over-allocating them caused
    a device removal at about 14 s.
  - UAV/RTV formats the PC lacks are remapped (B5G5R5A1 to RGBA8; 7e3/6e4 to
    RGBA16F).
  - The struct-returning device methods take either argument order.
  - Without the warm-up pass, loading compiles about 3,500 shaders.

  [D3D12 reference loader:HANDOFF.md "Retail game bring-up"; D3D12 reference loader@d4c6d3455]
- **Ocean maps need GPU→CPU readback** (compatibility-reference D9); without it,
  physics sinks boats. **Command-list allocation (slot 148)** and **DispatchX
  thread counts** are already in compatibility-reference D1.

---

## 4. D3D12 reference loader's RDNA2 → DXIL approach, in brief

- **Pipeline.** D3D12 reference loader decodes RDNA2 and builds a structured CFG and SSA. It
  then lowers either to HLSL and compiles with DXC (in parallel, with a disk
  cache), or goes straight to DXIL (`D3D12_REFERENCE_DIRECT_DXIL=1`).
  - It reports **26,698 / 26,698 programs of the retail pack translating**.
  - Compute programs with many memory accesses are compiled as two linked
    libraries.
  - Programs above 12,500 instructions are split into pieces built in
    parallel; loops stay whole.
  - The per-access memory-window `switch` doubled DXC and driver time
    (41.6 s vs 22.5 s for one 21,000-instruction CS).

  [D3D12 reference loader:README.md; D3D12 reference loader:HANDOFF.md]
- **Mesh (NGG) and GS run as two passes.** The console program runs as a
  compute pass that writes one record per group. A pass-through mesh shader
  generated for the paired PS then emits it.
  - The pass-through's outputs are exactly the PS's inputs, in order.
    **In MS+PS pairs from one effect the semantics do not match**: the console
    links attributes **by export index**, D3D12 by name. Vulkan's
    location-based linking makes VIspot's direct MeshEXT path naturally
    index-based, so keep it that way.
  - The **32 KiB mesh output limit per group** is exceeded by large PSs
    (17 attributes × 16 B × 128 vertices). D3D12 reference loader then splits one record across
    N mesh groups, each with its own copies of vertices, and dispatches
    groups × N. NVIDIA's `maxMeshOutputMemorySize` is the same limit.
  - Rect lists (topology 17 / type 19) are drawn as two triangles per rect.
  - A GPU without mesh shaders draws none of these.

  [D3D12 reference loader:HANDOFF.md "MS (NGG) and GS pipelines"; D3D12 reference loader:README.md]
- **Wave64 mesh on wave32** is designed only on paper. The default exchange
  between halves is a bounded spin: plain group barriers can hang an SM if the
  halves diverge. [D3D12 reference loader:crates/d3d12-reference/src/gpu/recomp/mesh_dispatch.rs, mesh_wave.rs;
  D3D12 reference loader@066ae5b2d; D3D12 reference loader:docs/wave64-on-wave32.md]
- **`s_getpc_b64`.** D3D12 reference loader uses it only for **far jumps**: getpc, then a
  32-bit add/sub on the low half and an addc/subb on the high half, then
  setpc. That resolves to a fixed branch. Its getpc lowering yields the
  address after the instruction, as a program offset.
  - The constant may be either source of the add.
  - Negative offsets use sub/subb.
  - The high half may be a non-zero constant.
  - Every entry into the sequence must pass through the getpc. An entry
    partway through keeps the jump indirect.
  - VIspot's `crates/vispot-rdna2/src/cfg.rs` `resolve_setpc` accepts the
    constant only as the second source and only a zero high carry.
  - D3D12 reference loader's test runner also places the code region at address 0, so
    PC-relative constant loads resolve. No runtime path for getpc-addressed
    data appears.

  [D3D12 reference loader:crates/d3d12-reference/src/gpu/rdna2.rs far-jump docs; gpu/recomp/lower.rs `salu`;
  gpu/recomp/runner.rs; D3D12 reference loader:README.md "Far-jump address calculations"]
- **Image cases that VIspot's translator rejects** (VIspot's
  `spirv.rs` compute path accepts DIM 0/1/2/5 only; `spirv_img.rs` rejects
  MSAA, sample offsets and a16). D3D12 reference loader covers all of these:
  - Cube T#s are treated as **cube arrays**, where the layer is face plus
    8 × cube. Hardware (s, t, face) becomes a direction.
  - `image_get_resinfo` on a **1D array returns layers in y**. Depth is 0 for
    DIMs without layers. A cube array's layers count faces, 6 per cube.
  - MSAA: `image_load` and `image_msaa_load` take the fragment index as the
    sample. Samples past the count read 0. Stores need writable MSAA.
  - DIM 1D/2D on an MSAA T# is queried as multisampled.
  - Unnormalised coordinates on non-cube samples and gathers are scaled by
    the dimensions first.
  - Explicit-LOD gather on 2D/2DArray is emulated with four mip-level loads
    that honour the S# address modes, border colour and the depth-compare
    function.
  - Array slice indices are rounded and clamped.
  - An image_load after an image_store to the same image returns the stored
    value.

  [D3D12 reference loader:crates/d3d12-reference/src/gpu/dxil/lower_image.rs; D3D12 reference loader@ec356bc5c, D3D12 reference loader@cafda82ea,
  D3D12 reference loader@2dcc926d8]

---

## Top 5 actionable findings (ranked by expected impact on playable frame rate)

1. **Stop trapping on every iteration (§1.1).** On the first fault, rewrite
   in memory:
   - `clzero` loops into a jump to a plain-store stub, or at least zero the
     whole range in one trap;
   - `mwaitx` into `pause` plus a NOP;
   - `monitorx` into a NOP.

   Reference Loader saw 2,100 clzero traps a frame, ten times the wait traps. Under
   Wine each one is far more expensive than on Windows. This is the cheapest
   change and the most likely large win for CPU-bound, unevenly loaded frames.
2. **Move memory waits from the CPU to the GPU (§1.2).** Replace
   `memwait_before_submit`'s CPU spin (up to 100 ms each) with:
   - fence Signal/Wait bridging between producing writes and waiting queues;
   - list splitting at a wait that follows a write;
   - a wait that an in-flight bottom-of-pipe write will satisfy counting as
     met.

   Reference Loader measured 172 of 200 ms a frame lost to this kind of settling. It
   is the best match for an idle GPU at P8.
3. **Measure the 30 → 15 fps quantisation and unblock present (§1.3, §1.4).**
   - Add an uncapped or override frame-interval switch to confirm that
     13–15 fps is ~35–60 ms frames rounded to two intervals.
   - Present with 3 buffers and an N−2 wait, without vsync, marking the
     token flipped after queuing the copy.
   - Signal ancillary frame-event handles and fire all types due at a
     deadline.
4. **Replace the up-to-200 MB per-submit snapshot and hash (§1.5).** For
   file-backed views use either:
   - D3D12 reference loader's spaced, sampled re-check (frames 4, 12, 40, 120, 400; 48 KiB per
     texture); or
   - Reference Loader's alias-aware read-only guards per 64 KiB block.

   Also merge write-watch ranges with a 64 MiB gap, hash before re-upload,
   and defer the first upload to the next submit.
5. **Fix the progress blockers that gate boot and loading (§2, §3):**
   - start DirectStorage status-array slots complete (S_OK);
   - re-read destination page lists at execution;
   - make IAcpHal post command-done (0x10) and 128-sample audio-frame (2)
     messages;
   - implement XApu Opus decoding (libopus);
   - drop BVH-builder and RT-resolve work instead of translating it;
   - refuse pipelines with an MS container in the AS slot.

---

## Updates since 753e8b1 (read 2026-11-29)

The range `753e8b1a2568..d8bd9a382` has 927 commits (763 without merges, 19
of those triage scripts). Many were written on side branches days before
the merge, so their dates go back to 2026-11-23. Each line says what changed,
how, and the commit. Most of the work is lock splitting, telemetry and exact
pipeline-generation bookkeeping. None of that is listed. The README still
gives **~5 fps in the world** on an RTX 5090. Even with the switches below,
D3D12 reference loader's own runs stay **over the video memory budget** in the world (for
example 3.1 GB over on a 16 GB card, `24fdb7b9`). D3D12 reference loader has not solved the
memory problem; it has only made it smaller.

Background for the memory lines. D3D12 reference loader also keeps every CPU-written texture
twice: once in title memory and once as a PC texture. Each placed texture is
a reserved resource. Its 64 KiB tiles map onto video-memory pages keyed by
the **title address**, so two placements over the same title pages share one
VRAM page. An older sampled texture under a newer one at a different range is
shadowed, and its unshared tiles are unmapped. That model was already there
at 753e8b1. What follows is new.

### Video memory and RAM (blocker 1)

- **Lazy level backing, and giving back levels that lost their texels.**
  With `D3D12_REFERENCE_TEXTURE_LEVEL_PAGES=1` a streamed texture's mip level gets pages
  only at the first upload that has texels for it. New: when the title takes
  memory away from the large levels of a texture it no longer shows at that
  size, those levels upload as all zeros. A group of levels that is all zero
  now gives its tiles back (NULL mapping, pages returned to the pool after the
  idle time). This is exact because unmapped tiles read as zero on tiled tier
  2. Without it, target pages grew from 2.7 to 4.2 GB in four minutes of
  world on an 8 GB card, more than the title's whole texture pool (63,632
  pages, 3.98 GB), and VRAM reached 10.2 GB on a 7.1 GB budget.
  `db0780c3`, `0c837846`
- **A sparse page pool committed up front is backed only on first use.** On
  the Series S profile the title commits a 63,632-page pool (4.3 GB) at once,
  and 3.75 GB of it is never written by the CPU. With `D3D12_REFERENCE_SPARSE_LAZY=1` a
  committed tile gets VRAM at its first CPU bytes, its first recorded GPU
  write, or its first placed buffer. Bytes that find no memory are owed until
  some is free. On an RTX 3060 Ti 8 GB this took VRAM from 7,503 to
  3,022 MB, and 60 s produced 542 frames against 376. Off by default.
  `d24b4250`
- **Pool heaps that become entirely free are released.** The 64 MiB heaps
  behind title-texture pages used to only grow; two runs showed 350 MB of
  free pool tiles on a full card. A heap with every tile free is now retired.
  It is released after the mapping fence passes and 2 s go by, and only through
  `late_release`, after every queue has passed work that may still read a
  released texture's tiles (a heap freed under that work is a GPU page fault).
  Sparse-window pool heaps shrank from 64 MiB to 4 MiB because titles free
  tiles in runs spread across every heap. In one world load 1.5 of 4.6 GB was
  unmapped but only 3 of 78 heaps went back. With 4 MiB heaps 1.25 GB goes
  back and 0.2 GB stays. `2385fb23`, `508672fa`, `76969bc1`
- **Free-tile allocation is per heap and best-fit.** Free tiles are kept per
  heap, and a texture is placed in one heap if any heap fits it (preferred
  heap first, then best fit, then the heap with the most free tiles). Reused
  tiles are taken from the fullest partly-used heap, so nearly empty heaps can
  drain and be retired. The flat FIFO before scattered one texture over dozens
  of heaps and needed one `UpdateTileMappings` call per heap. That was the
  "world freeze at 180 s" (PR #1747). The per-heap packing took 17% of
  `UpdateTileMappings` calls away and 224 MB off peak commit. `7ef81b41`,
  `8cf249e5`
- **Freed tiles cool for 2 s before reuse.** This was added to sparse
  windows; `vram` already did it. Without it, last-in-first-out reuse let
  title work still running on another queue read the new owner's bytes. It
  is a time bound, not a fence. `9554f33e`
- **Small sampled textures go on 4 KiB placements.** A texture the shared
  pages refuse used to be committed, at 64 KiB minimum. There were 8,361 of
  them (523 MiB), mostly ~5k Texture1D RGBA8 of 4 KiB or less. With
  `D3D12_REFERENCE_SMALL_TEXTURES=1` these go into 4 MiB heaps of D3D12 reference loader's own when
  `GetResourceAllocationInfo` reports 4 KiB alignment. Result: 8,192 textures
  in 58 MiB, and -461 MB of VRAM. Frame rate did not change. `24fdb7b9`
- **Command allocators leaked through parked list segments.** Spare segments
  still counted as users of the PC allocator they last recorded on, so each
  later Reset set aside another allocator, and none was ever reused. PC
  allocators fell from 1,928 to ~880, and **non-local (system) video memory
  from 9.6 to 5.4 GB** at 240 s. `bf42a6ee`; also `31930d85`, `8e7b566a`,
  `0ac14d3c`
- **Mesh record buffers are capped by DXGI headroom.** The two-pass mesh
  record pool is capped at 25% of the remaining local budget (floor
  `budget/32` clamped to 256-512 MiB, ceiling `min(budget/4, 2 GiB)`). Waits
  are bounded, and record buffers shrink step by step. `a2c10b4a`, `42ae6051`
- **Compute pipelines can be evicted under pressure (opt-in, experimental).**
  Above 90% of budget, `D3D12_REFERENCE_PSO_PRESSURE_EVICT=1` releases at most one
  rebuildable compute pipeline every 2 s. A candidate must have been unused
  for 600 frames. Eviction stops below 75%. The README says Release does not
  prove the driver freed the memory. `5ec65338` and its chain
- **Dropping top mips under budget was tried and reverted.** From 75% of the
  budget, new sampled textures got no tiles for their largest mips, and views
  were clamped with `ResourceMinLODClamp` (largest side 2048 from 75%, 1024
  from 85%, 512 from 92%). It was reverted the same day; the revert gives no
  reason. `005a4427`, `81c0cff2`
- **Coherent title memory moved into a driver heap (Windows/NVIDIA).** GPU
  loads from imported host pages (`OpenExistingHeapFromAddress`) ran 8-24x
  slower, and atomics 13-22x slower, than from a driver CUSTOM write-back L0
  heap of the same CPU caching. One captured frame took 1,427 ms of GPU time
  imported and 172 ms in a driver heap. D3D12 reference loader releases the window, holds every
  other free gap of 1 GiB or more so the driver's mapping can only land in the
  hole, and copies the pages back. The mixed mode keeps one range of the
  window in GPU_UPLOAD (BAR) VRAM and the rest in L0 heaps: 25 fps against
  12. CPU reads through the BAR ran at 12-84 MiB/s, so D3D12 reference loader reads those
  ranges with a GPU copy. An opt-in sets the BAR segment to maximum residency
  priority, because Windows demoted that 1.8 GB heap first when over budget.
  `8d36887d`, `dbaa3b24`, `b3d63124`, `2fc61b64`, `da9c69f7`
- **Memory telemetry by owner.** Every 2 s D3D12 reference loader logs memory by owner, the
  budget on every memory line, and an over-budget warning. `d3e60ecb`,
  `de57fe43`, `e2716790`, `33c18faf`, `db157fe5`
- **Groundwork for budget eviction of texture SRVs, not a policy yet.**
  `D3D12_REFERENCE_TEXTURE_BUDGET_EVICT` records the exact generation of every live
  texture SRV (all eight console words, heap generation, leases). The commits
  say outright that recorded lists can still name older descriptor contents,
  so it does not yet make eviction GPU-safe. `d87f1a05`, `00dfb305`,
  `d4084ba0`, `a3b43590`, `c524972c`

### Mesh/GPU hangs and the first world frames (blocker 2)

- **Direct DXIL: barriers across several hardware waves go to the HLSL
  path.** A plain group barrier waits for every hardware wave. A console wave
  that has left, or that ran one barrier fewer, never arrives: on NVIDIA the
  GPU hangs. All 36 of the title's mesh programs have this pattern. The first
  wave of a group whose vertex or primitive count is 0 or over 128 runs a
  barrier that the other waves branch around. 216 compute programs have it
  too. The HLSL path uses a barrier that counts only the waves still present.
  The world ended in a driver time-out in 2 of 3 runs. `fb55e49e`
- **Split wave64 exchanges hung NVIDIA at group barriers when several
  programs ran at once.** Hangs (driver event 153) came in 11 of 25 parallel
  runs on an RTX 5070. Compute and mesh groups of one console wave now
  exchange through bounded group-shared counters, and so does the ES phase of
  geometry. Later, a one-wave group was given the barrier again; that is safe
  because both halves take the same wave-uniform branches. A missed
  rendezvous now fails closed: both halves return. It no longer stands in a
  zero. A branch on a partial DispatchX limit is made wave-uniform with
  `WaveActiveAllTrue`. `1be95b1b`, `685cf9cb`, `6ee3743c`, `4701a874`,
  `86a90eeb`, `ad19a1c1`
- **Mesh exports are bounded by the record's slots.** A thread past
  `max_vertices`/`max_primitives` wrote into the next record, or past the
  buffer through a root UAV. Hardware drops such exports. On an RTX 5090
  there were five "SM Warp Exception, MMU Fault" errors seconds after the
  first two-pass mesh draws. `46b385a9`
- **The loop bound is shared by the dispatch.** A per-lane bound of 65,536
  passes still lets a big dispatch outlast Windows' 2 s TDR: one program
  dispatched as 16x16x16 groups would take 31 s. A known-size dispatch now
  passes its share of 2^28 passes per group, between 1,024 and 65,536 per
  lane. `2536d2ff`, `a0b82da2`
- **Other device-hang causes found in the world:**
  - The argument-rewrite pass of an `ExecuteIndirect(DispatchMesh)` declared
    a count-buffer UAV that was never set, and the driver loaded from address
    0. Every declared view now gets an address. `6737e7bd`
  - Indirect draws with garbage counts are zeroed above 2^28 vertices or 2^24
    instances. `38774461`
  - Dispatches over 65,535 groups in X are folded into Y. The title's
    indirect arguments reached 72-75k groups, a hang at ~100 s. `fe650b66`
  - A command list resubmitted before its previous run finished now waits for
    it (2 s limit). The title does this about once a second in the world, and
    it is correlated with MMU faults. `2e72554c`
  - A texture upload on the title's queue now waits for pending tile mappings
    first. Without the wait there was a copy-engine page fault in 3 of 4
    world loads. `e9c60bd4`
- **Console cache flushes are UAV barriers.** List slots 131 and 132 (newer
  layout) and `FlushPipelineX` were no-ops. The title calls them thousands of
  times a minute to order indirect-argument writers before their readers.
  `0d25b89c`
- **Barriers with console-only flag bits are kept.** Before, a record with
  extra flag bits (for example `0x4`, `0x10000`, `0x80000000`) was dropped
  whole, losing the transition. The fix masks the flags down to
  `BEGIN_ONLY|END_ONLY` and keeps the barrier. `b3e67617`
- **Mesh pipelines in the AS slot are translated, no longer refused.** This
  corrects §3. The black screen came from the translated MS going over the
  ms_6_6 output budget; the DXC vertex-chunk budget fixed that. The container
  is moved to the MS slot, and its stand-in is a mesh pipeline. `70f91859`,
  `7654a2a4`
- **Depth buffers with UAV access get a twin texture (opt-in).** Before,
  UAVs of such buffers were null views, which lost the stencil codes the
  lighting tests. `D3D12_REFERENCE_DEPTH_UAV_TWIN=1` gives them a twin texture (R8 for
  stencil) and redirects clears to it. `6580640a`, `4f32a5ab`, `8f775c95`
- **Two-pass mesh cost.** `D3D12_REFERENCE_GPU_TIMES` showed two-pass draws taking 114 ms
  of a 195 ms frame. The cost was the barrier drain between the passes, not
  the shaders. Double-buffered records halve the barriers (`D3D12_REFERENCE_TWO_PASS_BATCH`).
  Moving the state sets into the batched runs gave 10.2 → 11.1 fps.
  `5506ab14`, `6f3ad70c`
- **3D render targets of unknown console size no longer overwrite their
  neighbours.** They keep only the pages of their first level's texels and
  get their own tiles for the rest. A placement over part of a live target
  supersedes it. This fixed colour-grading LUTs that came out teal or
  negative. `b59d2638`, `fa61e10e`, `5d00b390`, `c22c0ac2`

### Title-thread cost during resource bursts (blocker 3)

- **Reserved sampled textures are recycled by exact (desc, state).**
  `CreateReservedResource` + `GetResourceTiling` cost ~111-140 µs per texture
  on NVIDIA and 0.6-1.7 ms on AMD. Released textures go into a FIFO pool of
  512 per device once every queue has passed them; their tiles are unmapped on
  a background thread. `cd1c1d8d`
- **The last Release of a texture is handed to D3D12 reference loader's thread.** Before, it
  signalled every queue and waited for idle, 130-190 µs each; a title releases
  thousands when it changes place. Now it costs 2-5 µs. Queues found busy are
  assumed busy for 5 ms. Only buffers over pages about to be freed keep the
  synchronous path. `0ba3b8c4`, `680a7193`, `6a7e44e2`
- **Texture uploads run on the title's own DIRECT queue, ahead of its lists,
  with no CPU wait.** Before, uploads went to D3D12 reference loader's queue with a CPU fence
  wait. While the world streamed over the VRAM budget, the submit thread sat
  in that wait, presents dropped to a few per 20 s, and the title's watchdog
  killed it on the loading screen. Batches retire by fence, and only above
  512 MB in flight does the oldest get waited for. `cfa24826`, `124ccfb1`,
  `5e525c99`
- **Other per-submit and per-texture costs removed:**
  - The submit scan of all 65,000 textures (2-9 ms) became an index by 1 MiB
    source pieces. `9acc0314`
  - `VirtualQuery` on a 2 GB region took 20-30 ms a call, 30-50 ms a frame;
    it was replaced by working-set queries. `55e58c35`
  - Thread creation per batch became a reused detile worker pool. `34273586`
  - Zero-filled mips share one staging span. `a6dcf43a`
  - Mirror-range lookups are cached per thread. `66f0ea54`
- **CLZERO loops are patched to a native stub, and wait instructions are
  rewritten after their first fault.** On Intel a thread sat in the CLZERO
  handler at every dump while the world loaded; GPU work was 0.17-0.51 s in
  frames of 17-43 s. Each 12-byte loop becomes a call to a `rep stosb` stub
  that preserves the loop's registers and flags. MONITORX/MWAITX sites become
  NOPs or `pause`. Presents went from 1.24 to 2-3.5 per second. `f9362ed3`,
  `d634138c`
- **Pipelines.** All ~2,700 lazy graphics pipelines the title makes in its
  first 6 s are compiled in the background, in the previous run's first-use
  order. Without that, 14 new pipelines meant 156 s with no frame. Wait
  budgets per bind (`D3D12_REFERENCE_GFX_PSO_WAIT_MS`, `D3D12_REFERENCE_CS_PSO_WAIT_MS`) keep cold
  compiles off title threads. One 827 KB compute program took 57 s in the
  driver and stalled a frame for all of it. Late builds wait for half the
  commit headroom instead of all of it. `69a48a24`, `58674b54`, `a2883d87`,
  `4bc4cea9`, `7716b4cf`
- **Diagnostics.** `D3D12_REFERENCE_STALL_TRACE`, `D3D12_REFERENCE_GPU_PROFILE` / `D3D12_REFERENCE_GPU_TIMES`
  (per-program GPU time) and a submit-cost breakdown. In the world, each
  submit waited ~2.1 ms for the sparse lock, ~45 ms a frame
  (`D3D12_REFERENCE_SUBMIT_LOCK_FIRST`). The intro cutscene at 0.3-0.5 fps had the GPU at
  98-100%. `ad05bf97`, `ea22791d`, `eb784bc3`, `3c1a475a`

### Loading screen to world (blocker 4)

- **The fence-cycle detector broke false cycles.** A wait already satisfied
  by an earlier signal was counted as waiting on the new one. Pipelined frames
  looked like cycles and were released on the CPU early, 14-32 times per
  world load on an RTX 4070 Laptop. `4cdb71f1`, `f98a1d6b`
- **The GPU-wait watchdog lost wakeups.** A notify sent without the
  watchdog's lock could fall between its check and its sleep. It also now
  fails closed: an expired wait stops the title rather than counting as done.
  `62f37212`, `dd84e0ad`
- **DirectStorage.**
  - `EnqueueSetEvent` is an ordered marker. `21e225e4`
  - Queues created with `AutoSubmitDisabled` (desc +0x18 bit 0) wait for
    `Submit`. `5b1518fc`
  - Requests into a GPU-only view address are written through the CPU view.
    `5dca2597`
  - Input buffers of small sequential reads are reused. `73643dae`
  - VIspot already has the first two and the page-list re-read.
- **Queue `CopyPageMappingsBatchX` (slot 29/31).** It was a stub, and
  streamed textures uploaded as zeros. VIspot already implements it as
  `queue_update_page_mappings`. `1ae1a17e`
- **Indirect dispatches are no longer skipped while their pipeline
  builds.** A dispatch deferred to submit time was dropped, yet its labels and
  fences still fired. The title then saw work as done whose outputs were never
  written. Such a dispatch now waits for its pipeline. `ec538f11`
- **Release of unified-memory blocks.** It now tells sparse the block's
  size and unlinks the tiles over it. Before, reused blocks showed the
  previous owner's pages. `c3b80c43`

### Relevant to VIspot now (ranked)

1. **Decide backing by texel content, not only by committed pages
   (`db0780c3`).**
   - VIspot's uncommitted "Residency units" work in `texture_upload.c`
     already backs each mip unit only while its title pages are committed.
   - D3D12 reference loader's further rule: a level group whose texels are **all zero** gets no
     tiles, or gives its tiles back, even when its memory is present.
     Unbacked tiles read as zero, so this is exact.
   - VIspot measured 3.85 GB of texture memory that is allocated and zeroed
     but not yet streamed (rc2). Under a committed-pages rule that memory is
     still backed once it is bindable. A zero check per unit at upload (the
     CRC `digest` is already computed) would keep it unbacked.
   - D3D12 reference loader saw target pages grow 2.7 → 4.2 GB in 4 minutes without this rule.
     It is the closest match to the 300-340 s VRAM fill.
2. **Audit system-memory growth by owner before blaming textures.** D3D12 reference loader's
   largest RAM win was not textures: leaked command allocators cost ~4 GB of
   non-local memory by 240 s (`bf42a6ee`).
   - VIspot's RAM goes from 5 to 9.5 GB in the late load.
   - Split that growth into command allocators and lists, mesh scratch,
     staging, pool heaps, host imports and driver spill (as `d3e60ecb` does).
   - Check that allocator and list pools are actually reused. This is cheap
     and may explain much of the RAM jump.
3. **Release fully free pool heaps and pack tiles best-fit
   (`2385fb23`, `508672fa`, `8cf249e5`, `7ef81b41`).**
   - VIspot's 64 MiB pooled heaps for reserved images need both rules.
   - The release has to be fence-gated against released textures' last work
     (late release), not just time-gated.
   - Smaller heaps let freed runs actually return.
4. **The mesh hang patterns (`fb55e49e`, `1be95b1b`, `46b385a9`,
   `2536d2ff`).**
   - VIspot's fix (uniform barriers, bounded loop) matches D3D12 reference loader's findings.
   - Also check three things in `vispot-rdna2` mesh output:
     - exports are bounded by `max_vertices`/`max_primitives`;
     - no plain workgroup barrier sits where some waves skip it (the
       zero-count first wave);
     - loop bounds scale with dispatch size, not just per lane.
   - Then the in-world checks:
     - garbage-count indirect args (`38774461`);
     - X > 65,535 group folding (`fe650b66`);
     - resubmitting a list still in flight (`2e72554c`);
     - every declared UAV is bound (`6737e7bd`).
5. **Console barrier flag bits and cache flushes.** `list_barrier` in
   `shims/d3d12_xs/d3d12_xs.c` passes title barrier records straight to
   vkd3d-proton, console-only flag bits included.
   - D3D12 reference loader saw such records (`0x4`, `0x10000`, `0x80000000` bits) and now masks
     the flags to `BEGIN_ONLY|END_ONLY` (`b3e67617`). Do the same and log the
     bits once.
   - D3D12 reference loader also turns slot 132 into a UAV barrier. VIspot keeps 132 a no-op by
     default because of the black-UI result, so retest that once the flags
     are masked.
6. **Intro lag: take resource churn off the title thread.**
   - Recycle reserved images by exact description (`cd1c1d8d`). In vkd3d
     terms, avoid a fresh sparse `VkImage` and memory requirements query per
     texture.
   - Defer final Release to a worker (`0ba3b8c4`).
   - Run uploads on the title's queue with fence retirement instead of CPU
     waits (`cfa24826`).
   - Index textures by source range instead of scanning them all
     (`9acc0314`).
   - These match "slow frames coincide with bursts of creation and imports".
7. **Host imports are slow for GPU reads (`8d36887d`).** On NVIDIA/Windows,
   imported host pages ran 8-24x slower for GPU loads than driver host
   memory. VIspot imports ~2.4 GB of title memory. If GPU time in the world
   is high, test whether driver-allocated `HOST_CACHED` memory placed at the
   title address (`VK_EXT_map_memory_placed`, if the driver exposes it) beats
   `VK_EXT_external_memory_host`. Not verified on Linux.
8. **Small textures and lazy sparse commit.** 4 KiB placements
   (`24fdb7b9`) matter less for VIspot, since vkd3d-proton already
   suballocates small images. Lazy commit (`d24b4250`) applies wherever
   VIspot backs title-committed GPU memory before it is written.
9. **Don't copy the mip-drop-under-budget idea yet.** It was reverted
   with no reason given (`81c0cff2`).

---

## Sources

All repositories are GPL-3.0. They were read on 2026-11-28 as depth-1 clones
under `target/ref2/`, removed afterwards, plus commit metadata through `gh api`.
The update section was read on 2026-11-29 from a blobless clone under
`target/ref/d3d12-reference/` (removed afterwards).

- **D3D12 reference loader** @ `753e8b1a2568`. Paths:
  - `README.md`, `HANDOFF.md`, `docs/wave64-on-wave32.md`
  - `crates/d3d12-reference/src/{insn.rs, eh.rs}`
  - `crates/d3d12-reference/src/hle/d3d12x/{frame.rs, fence_x.rs, cpu_writes.rs,
    present.rs, title_textures.rs, vram.rs, uma_driver.rs, late_release.rs}`
  - `crates/d3d12-reference/src/gpu/fence.rs`
  - `crates/d3d12-reference/src/hle/{acphal.rs, dstorage.rs, kernelx.rs, user.rs}`
  - `crates/d3d12-reference/src/hle/xgameruntime/{api.rs, mod.rs, taskqueue.rs, xasync.rs}`
  - `crates/d3d12-reference/src/gpu/{rdna2.rs, recomp/lower.rs, recomp/runner.rs,
    recomp/mesh_dispatch.rs, recomp/mesh_wave.rs, recomp/partition.rs,
    dxil/lower_image.rs}`
  - Commits: `5bd7cd8e7`, `bb27ed6d6`, `9cdae10f0`, `d4c6d3455`, `52e9014e9`,
    `8a5643f4e`, `285560fae`, `066ae5b2d`, `dea355211`, `fb9d05910`,
    `7881dbc94`, `ec356bc5c`, `cafda82ea`, `2dcc926d8`.
  - Its PR and issue numbers (for example #2057) did not resolve through the
    API.
- **D3D12 reference loader** @ `d8bd9a382` (HEAD, 2026-11-29), range `753e8b1a2568..d8bd9a382`
  (927 commits). Read: commit messages of the whole range; diffs and doc
  comments of `crates/d3d12-reference/src/hle/d3d12x/{vram.rs, uma_driver.rs,
  late_release.rs, title_textures.rs}`; `README.md` diff. Commits cited are
  in "Updates since 753e8b1".
- **NVIDIA fork author/NVIDIA fork** @ `a4d05e7fd0af` (NVIDIA base base). Paths:
  - `README.md`, `docs/{findings.md, README-NVIDIA base.md, bug-journal.md}`
  - `crates/reference-loader/src/{console_insn.rs, write_sites.rs}`
  - `crates/reference-gpu/src/{watch.rs, host.rs, pipeline.rs, pipeline/make.rs,
    upload.rs}`
  - `crates/reference-hle/src/modules/{xuser.rs, lifecycle.rs, xgameui.rs,
    display.rs, xsystem.rs, xasync.rs}`
  - Commit `6726920a8`.
- **Upstream author/Reference Loader** @ `63bcca43c6a0`: cloned. Nothing new beyond
  compatibility-reference.md was used from it.

Nothing was copied from these repositories.
