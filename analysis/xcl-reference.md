# XCL and VIctory (late Nov 2026): clean-room reference notes

These notes come from reading three GPL-3.0 projects as text only. Two are
newer than [victory-reference.md](victory-reference.md), and that note's
content is not repeated here. Everything below is a fact or a measurement,
written in my own words. No code, table or binary was copied, and no code was
paraphrased line by line. Each fact gives its source as `[repo:path]` or
`[repo@commit]`. The Sources section lists the commits read.

The VIspot comparisons ("VIspot does X") come from reading this tree on
2026-11-28 (`shims/`, `crates/vispot-rdna2`).

**What these projects are.**

- **XCL** is a full HLE loader on Windows with a native D3D12 host. It
  translates shaders RDNA2 → HLSL → DXIL, with a newer direct DXIL backend.
  Its README says the title starts in about 4 s, holds a steady 30 fps in its
  menus, reaches its settings, and has about 5 fps in the 3D world on the
  NVIDIA branch, averaging 14 fps over a 5-minute run on an RTX 5090.
  [xcl:README.md]
- **VIctory-NVIDIA**, on its foxhound base, plays the opening at 26–30 fps
  rendered (33–38 ms) on an RTX 5070, with the title's ray tracing off.
  [VIctory-NVIDIA:README.md, docs/README-foxhound.md]

Both copy title memory to host memory. VIspot aliases it instead, so their
coherency machinery is only partly relevant. Their **waiting, trapping and
pacing** findings apply directly.

---

## 1. Performance and frame pacing

### 1.1 The trap cost of Zen 2-only instructions (likely VIspot's biggest hidden cost)

- **The title zeroes memory with `clzero` loops at its first frames and
  afterwards.** VIctory measured **about 25,000 illegal-instruction
  exceptions a second (about 2,100 a frame)** in one scene. They came from
  five 12-byte `clzero` loops in one title function, each zeroing a few KB.
  That was **ten times what the wait instructions raised**.
  [VIctory-NVIDIA:crates/victory-loader/src/console_insn.rs, doc comment on the
  clzero patch switch]
- **Fix 1, from XCL.** The decoder recognises the whole loop shape: `clzero`,
  add 0x40 to rax, compare rax with an end register, branch back. On the first
  fault the handler zeroes the whole range from rax to the end register at
  once. It sets rax and the flags as the loop would leave them, so one trap
  replaces one trap per cache line. It falls back to a single line when the
  range is empty, wraps, or is not writable. With an address-size prefix (0x67)
  the line is at EAX, zero-extended.
  [xcl:crates/xcl/src/insn.rs, crates/xcl/src/eh.rs]
- **Fix 2, from VIctory (on by default).** The first fault of such a loop
  **rewrites it in memory into a jump** to a generated stub. The stub runs the
  same loop with plain 64-byte stores and leaves the registers and flags
  identical, so the loop never faults again. Monitorx is rewritten once into
  a 3-byte NOP, and mwaitx into `pause` plus a NOP. Their stated reasoning: each
  pass of an emulated wait loop is two kernel round trips through every
  vectored handler, and the emulation waits no longer than `pause` does.
  Opt-outs: `VICTORY_PATCH_WAITS=0` and `VICTORY_PATCH_CLZERO=0`.
  [VIctory-NVIDIA:crates/victory-loader/src/console_insn.rs]
- **XCL** also rewrites `clwb` in place into NOPs after the first fault. It
  emulates `rdpru` with QPC and `rdpid` with the processor number.
  [xcl:crates/xcl/src/eh.rs]
- **VIspot today.** `shims/xmem/xmem.c` handles one cache line per trap for
  CLZERO and calls `SwitchToThread` per trap for MWAITX. Under Wine, each #UD
  goes through SIGILL delivery, context conversion and the vectored-handler
  chain. That costs far more than on Windows, roughly tens of µs.
  - At VIctory's 2,100 clzero faults a frame, this alone could cost tens of
    ms per frame, spread across the title's threads. That fits "no thread
    above about 31 %, GPU idle".
  - The host CPU (i5-13450HX) lacks clzero, mwaitx and SSE4a but has clwb.
  - Rewriting code pages in memory does not touch the game folder.

### 1.2 Fences, memory waits and serialization

- **Completed-value address.** XCL does what VIspot does. Each fence asked
  for its address gets a value on its own cache line. Every Signal the title
  queues arms SetEventOnCompletion on one shared auto-reset event, and one
  `xcl-fences` thread refreshes every cell on each wake. CPU Signals update the
  cell at once. [xcl:crates/xcl/src/hle/d3d12x/fence_x.rs]
- **Memory waits must not block the submitting CPU thread.** XCL first held
  the CPU submission thread on `Wait64BitValueX` / `Wait32BitValueX` until a
  timeout. They replaced this with bridging: a monotonic Write64 on one queue
  becomes a real fence Signal, and the matching wait on another queue becomes
  `queue.Wait` on that fence.
  - An exact graph of (queue, sequence) dependencies finds true cross-queue
    cycles and breaks them at Signal time.
  - A list that holds a Write64 followed later by a Wait on a value that
    another queue produces from that write is **split into segments** around
    the wait. Run as one atomic submission, it would deadlock.
  - A GPU watchdog (5 s, `XCL_GPU_WAIT_TIMEOUT_MS`) releases stuck waits, and
    its clock is paused while a submit is held for a pipeline build.

  [xcl@8a5643f4e, xcl@285560fae, xcl@52e9014e9, xcl:README.md]
- **VIctory's measurement of the same issue.** Settling ("wait for the card,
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

  [VIctory-NVIDIA:crates/victory-gpu/src/host.rs, docs on `late`, stages 1–3,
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
  second frame. [xcl:crates/xcl/src/hle/d3d12x/cpu_writes.rs; xcl:HANDOFF.md
  "Retail game bring-up"]

### 1.3 Frame events and the frame interval

- **XCL's frame clock** runs on its own time-critical thread. It sleeps on a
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

  [xcl:crates/xcl/src/hle/d3d12x/frame.rs; xcl:HANDOFF.md]
- **VIspot today.** `shims/d3d12_xs/present.c` times each event inside the
  waiter itself, with millisecond condition-variable sleeps. It **ignores the
  ancillary block** (the `params`/`origin` pointer) and the unschedule flag.
  Any title thread blocked on an ancillary handle would then only move on
  through its own timeouts, so check whether the title passes non-null blocks.
- **The interval is quantised.** With a 33,333 µs interval, a frame that takes
  even slightly longer than 33 ms waits for the next origin and runs at
  15 fps. VIspot's **13–15 fps is exactly that bucket**. XCL offers
  `XCL_FRAME_INTERVAL_US=0` (WaitFrameEventX returns at once with a fresh
  token) or a smaller cap, for measuring real throughput.
  [xcl:README.md switches; frame.rs `parse_interval_override`] To go past
  30 fps, the title's three reads of the setting must be raised, as
  victory-reference D5 describes.

### 1.4 Present

- **XCL** presents plane 0's resource at once. It queues the copy, then marks
  the token flipped, so flip statistics follow the queued copy.
  - The swap chain is FLIP_DISCARD with **3 buffers**, `Present(0, 0)`, with
    no vsync wait.
  - A **2-slot allocator and fence ring** means frame N waits only for frame
    N−2. Only a resize, a queue switch or a frame dump drains everything
    (`XCL_PRESENT_SYNC=1` drops to 1 slot).
  - The copy runs on the title's own queue.

  [xcl:crates/xcl/src/hle/d3d12x/present.rs]
- **VIctory stage 3** sends the back-buffer copy as an unwaited flight, and
  the queue call returns at once. [VIctory-NVIDIA:host.rs `late` stage 3]
- **VIspot today.** VIspot waits for the previous copy (N−1) inside PresentX
  and copies 3840×2160. Moving to N−2 with 3 buffers takes that wait off the
  title's present thread.

### 1.5 Detecting CPU-written textures cheaply

XCL, on write-watched memory:

- XCL watches only **write-watched** regions with `GetWriteWatch` and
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

[xcl:crates/xcl/src/hle/d3d12x/title_textures.rs, xcl@fb9d05910]

XCL, on unwatched memory:

- **Memory that cannot be write-watched** (physical-page and mapped views,
  which is VIspot's file-backed case) is not hashed in full on every submit.
  XCL fingerprints at most 48 KiB per texture (start, middle and end slices of
  16 KiB each). It re-checks only at frames **4, 12, 40, 120 and 400** after
  the last upload or change. A change re-queues the texture and restarts its
  schedule, so later mip streams are caught. Switch: `XCL_TEXTURE_STREAM_RECHECK`.
  [xcl@dea355211]
- Reads use a VirtualQuery-checked copy that never trips guard pages.
  [title_textures.rs `read_committed`]

VIctory, on unwatched memory:

- **VIctory uses guards instead of hashing.** Each 64 KiB block of a
  physical-page view is left read-only after a copy takes it. A vectored
  handler takes the first write, marks the block dirty and restores access.
  A block counts as clean only while **every view of the same physical page
  is read-only**: a write through any alias opens all of them.
  - A page shown in very many places is excluded.
  - The runtime tells the watcher about each map and unmap, which resets
    protection.
  - Write-watch is used wherever it works.

  [VIctory-NVIDIA:crates/victory-gpu/src/watch.rs]
- A hot fault source was the title's per-use "flag set" stores
  (`or byte [obj+n], bit`) into guarded objects: a fifth of one frame's write
  faults came from one site. VIctory learns these sites at runtime and
  rewrites them to test the byte first and store only if it would change.
  [VIctory-NVIDIA:crates/victory-loader/src/write_sites.rs]
- "Stores into guarded memory looked at first, fewer guards reset" took
  thread time from **69 ms to about 6 ms**. [VIctory-NVIDIA:docs/findings.md]

**Relevance to VIspot.** Snapshotting and hashing up to 200 MB per submission
(about 26 ms) is the opposite end of this trade-off. Either XCL's spaced,
sampled re-check or VIctory's alias-aware read-only guards removes almost all
of it.

### 1.6 Where their other ~2× wins came from

- **Pipeline waits off the title's threads.** In XCL, SetPipelineState binds
  whatever exists. A dispatch whose pipeline is still being built ends the
  list segment and is recorded at submit, so the title keeps recording and
  more builds run in parallel. A pipeline without shaders gets a stand-in at
  once. Huge pipelines (256 KiB or more of DXIL) are built on background
  workers in a gated lane. [xcl@52e9014e9, xcl:README.md switches]
- **The title's stall watchdog.** A title thread ticks once a second with
  Sleep and **ends the process after 30 ticks** without a sign of the main
  thread. XCL hooks Sleep: a sleep of 100 ms or more does not count time
  during which the title was held inside a "PC call" (bind wait, submit,
  placement, in-call PSO build) once such calls sum to 250 ms since the last
  shown frame. Shorter sleeps pass through untouched. Switch: `XCL_SLEEP_HOLD`.
  [xcl@9cdae10f0, xcl@d4c6d3455]
- **VIctory's costs** (foxhound, RX 7900 XTX):
  - The submission-preparing thread was 48 ms of a 55 ms frame, and the
    GPU's 41 ms was the next limit.
  - The title makes 36,000 list calls a frame, 67,000 in a chase.
  - Leaving descriptor records to draw time took the frame from 280 to
    124 ms.
  - A dedicated preparing thread gave 103 → 75 ms.
  - Eight translation threads gave 75 → 68 ms.

  [VIctory-NVIDIA:docs/findings.md]
- **"Soft views"** keep the title's tiled-heap page mappings without Windows
  views. They removed freezes at scene cuts. [VIctory-NVIDIA:docs/README-foxhound.md]
- **Measured and not worth it:** a second graphics queue, the Series S
  profile, mapping pages on 16 threads, and shader micro-options (each about
  0.1 ms). [VIctory-NVIDIA:docs/findings.md]
- **The timer.** XCL sets the finest timer resolution and opts out of power
  throttling. At the default 15.6 ms tick, the title's audio mixer ran at a
  third of real time. Under Wine, check that `Sleep(1)` really sleeps about
  1 ms. [xcl:crates/xcl/src/hle/kernelx.rs `fine_timer`]
- **Driver caches are kept per program path** (NVIDIA). A build run from
  another folder starts cold. [VIctory-NVIDIA:docs/README-foxhound.md]

---

## 2. The boot-flow stall (logo and brightness stage)

None of the projects names the stall directly. These are concrete mismatches
between VIspot and what made their boots progress:

1. **DirectStorage status arrays must start complete.** XCL created every slot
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

   [xcl@5bd7cd8e7]
2. **The audio processor channel must talk.** AcpHalCreate's object is
   Connect, Disconnect, SubmitCommand, PopMessage (returns a bool), a message
   count, then Release. Messages are `{u32 type; u32; u64 value; u64 id}`:
   - type 2 is an **audio frame**, due every 128 samples at 48 kHz;
   - type 0x10 is **command done** for an id;
   - type 0x80 is disconnected.

   XCL's channel acknowledges each command with id ≠ 0 by a type-0x10
   message. When nothing is queued, it returns an audio-frame message once
   one is due, without catching up more than 8 late frames. The title sends
   one command (type 2, id `0xF0F0F0F0`) right after Connect. `chad.dll`
   (XDsp) must connect and accept commands; on failure the title stops at a
   breakpoint.
   - **VIspot today:** `shims/acphal/acphal.c` answers every IAcpHal slot with
     S_OK (0). PopMessage therefore returns false forever, with no command-done
     and no audio frames. An audio thread pacing itself on those messages
     would never advance.

   [xcl:crates/xcl/src/hle/acphal.rs]
3. **The ancillary frame-event handles** (§1.3) are never signalled by VIspot.
4. **The stall watchdog** (§1.6). VIspot's long CPU memory waits, synchronous
   pipeline builds and snapshots all keep title threads inside "free" console
   calls. That does not freeze boot, but it explains self-termination about
   30 s into heavy phases.
5. **Device association.** XCL associates every input device with the local
   user once the title has the user, and calls each registered
   `XUserRegisterForDeviceAssociationChanged` callback once, on that queue's
   completion port. Minecraft treats a controller as connected only through
   this callback. VIctory instead associates nothing and never calls these
   callbacks, and it still reaches the account picker and gameplay, so this is
   **not required for this title**.
   - VIspot has no such registration at all, so look for an unimplemented
     log.

   [xcl:crates/xcl/src/hle/xgameruntime/mod.rs; VIctory-NVIDIA:crates/victory-hle/src/modules/xuser.rs]
6. **Other XGameRuntime facts from VIctory:**
   - HDR mode reports "disabled" (2).
   - The device type is not a runtime call: linked code reads a `ConsoleMode`
     registry value, and a missing value means PC.
   - Constrained and suspend routines are only called at quit.
   - Thread-pool task-queue ports start a new worker whenever more tasks wait
     than workers are idle, so a callback that blocks on another never starves
     it.

   [VIctory-NVIDIA:crates/victory-hle/src/modules/{display,xsystem,lifecycle,xasync}.rs]
7. **XCL hands most of XTaskQueue/XAsync to the real Windows `xgameruntime.dll`**
   when Gaming Services is installed. Its own queue behaviour is therefore not
   evidence of what this title needs. VIctory's own implementation is.
   [xcl:crates/xcl/src/hle/xgameruntime/api.rs module doc]

---

## 3. Story loading (archives stream, but no world appears)

- **Ray tracing is not needed to load or play.** VIctory runs with the title's
  BVH builder **off by default**: builder dispatches are dropped, and the
  world loads and plays. Turned on, it gives about 3 fps and a broken picture.
  - About **1,000 `CS_RaytracingResolve` pipelines** are also left out of the
    compile queue, since without a BVH they shade nothing.
  - The screen-probe ray activation must still run: left out, surfaces took a
    magenta cast.

  [VIctory-NVIDIA:crates/victory-gpu/src/{pipeline.rs, pipeline/make.rs, upload.rs};
  docs/README-foxhound.md]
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

  [xcl@bb27ed6d6]
- **XApu (Opus) must decode.** The title drives XApu for speech and music:
  - Commands are a 24-byte header plus fields: kind 1 activates (channels,
    48 kHz), kind 3 processes one raw Opus packet (960 frames, pre-skip 312 on
    a stream's first), kind 2 deactivates.
  - Output is float PCM into a fixed ring. The title polls
    XApuDequeueResult, where state bit 0 means output ready and bit 1 means
    more input wanted.
  - XCL decodes through Windows' `MSOpusDecoder.dll`. For VIspot, libopus
    (BSD-3) is a clean equivalent.
  - **VIspot today:** `XApuEnqueueCommand` and `XApuDequeueResult` return
    E_NOTIMPL, and `XApuGetResultCount` returns 0. Loading a scene that waits
    for its audio streams to prime would never finish.

  [xcl:crates/xcl/src/hle/acphal.rs module doc, crates/xcl/src/hle/opus.rs; xcl:README.md]
- **BCPack.** XCL now decodes BCPack streams for BC1, BC3, BC4, BC5, BC6H and
  BC7, byte-exact on retail chunks. BC2 and the hardware swizzle are refused.
  Decoding (see victory-reference §B) is needed for correct pictures, not for
  progress.
  - A late BC7 fix keeps all 32 indices in dictionary entry 0.
  - BC7 rotation applies only in modes 4 and 5.

  [xcl:README.md, xcl@7881dbc94; VIctory-NVIDIA@6726920a8]
- **The minimap trap.** A few pipeline streams place an **MS container in the
  AS subobject slot** with no MS subobject (the minimap's `MSNC_VS_TransformUnlit_*`).
  Translated as mesh shaders, "the title rendered nothing from then on, black
  every run". XCL **refuses** these pipelines. [xcl:HANDOFF.md "Retail game
  bring-up"; xcl:README.md limits]
- **Other world-loading requirements XCL hit:**
  - Physical pages mapped into plain reservations are committed lazily.
  - XMemMapPhysicalPagesScatter with no page array unmaps every address; the
    title hits its own `int3` if that fails. VIspot already accepts this.
  - Arenas for D32S8 and MSAA stay at exact size. Over-allocating them caused
    a device removal at about 14 s.
  - UAV/RTV formats the PC lacks are remapped (B5G5R5A1 to RGBA8; 7e3/6e4 to
    RGBA16F).
  - The struct-returning device methods take either argument order.
  - Without the warm-up pass, loading compiles about 3,500 shaders.

  [xcl:HANDOFF.md "Retail game bring-up"; xcl@d4c6d3455]
- **Ocean maps need GPU→CPU readback** (victory-reference D9); without it,
  physics sinks boats. **Command-list allocation (slot 148)** and **DispatchX
  thread counts** are already in victory-reference D1.

---

## 4. XCL's RDNA2 → DXIL approach, in brief

- **Pipeline.** XCL decodes RDNA2 and builds a structured CFG and SSA. It
  then lowers either to HLSL and compiles with DXC (in parallel, with a disk
  cache), or goes straight to DXIL (`XCL_DIRECT_DXIL=1`).
  - It reports **26,698 / 26,698 programs of the retail pack translating**.
  - Compute programs with many memory accesses are compiled as two linked
    libraries.
  - Programs above 12,500 instructions are split into pieces built in
    parallel; loops stay whole.
  - The per-access memory-window `switch` doubled DXC and driver time
    (41.6 s vs 22.5 s for one 21,000-instruction CS).

  [xcl:README.md; xcl:HANDOFF.md]
- **Mesh (NGG) and GS run as two passes.** The console program runs as a
  compute pass that writes one record per group. A pass-through mesh shader
  generated for the paired PS then emits it.
  - The pass-through's outputs are exactly the PS's inputs, in order.
    **In MS+PS pairs from one effect the semantics do not match**: the console
    links attributes **by export index**, D3D12 by name. Vulkan's
    location-based linking makes VIspot's direct MeshEXT path naturally
    index-based, so keep it that way.
  - The **32 KiB mesh output limit per group** is exceeded by large PSs
    (17 attributes × 16 B × 128 vertices). XCL then splits one record across
    N mesh groups, each with its own copies of vertices, and dispatches
    groups × N. NVIDIA's `maxMeshOutputMemorySize` is the same limit.
  - Rect lists (topology 17 / type 19) are drawn as two triangles per rect.
  - A GPU without mesh shaders draws none of these.

  [xcl:HANDOFF.md "MS (NGG) and GS pipelines"; xcl:README.md]
- **Wave64 mesh on wave32** is designed only on paper. The default exchange
  between halves is a bounded spin: plain group barriers can hang an SM if the
  halves diverge. [xcl:crates/xcl/src/gpu/recomp/mesh_dispatch.rs, mesh_wave.rs;
  xcl@066ae5b2d; xcl:docs/wave64-on-wave32.md]
- **`s_getpc_b64`.** XCL uses it only for **far jumps**: getpc, then a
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
  - XCL's test runner also places the code region at address 0, so
    PC-relative constant loads resolve. No runtime path for getpc-addressed
    data appears.

  [xcl:crates/xcl/src/gpu/rdna2.rs far-jump docs; gpu/recomp/lower.rs `salu`;
  gpu/recomp/runner.rs; xcl:README.md "Far-jump address calculations"]
- **Image cases that VIspot's translator rejects** (VIspot's
  `spirv.rs` compute path accepts DIM 0/1/2/5 only; `spirv_img.rs` rejects
  MSAA, sample offsets and a16). XCL covers all of these:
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

  [xcl:crates/xcl/src/gpu/dxil/lower_image.rs; xcl@ec356bc5c, xcl@cafda82ea,
  xcl@2dcc926d8]

---

## Top 5 actionable findings (ranked by expected impact on playable frame rate)

1. **Stop trapping on every iteration (§1.1).** On the first fault, rewrite
   in memory:
   - `clzero` loops into a jump to a plain-store stub, or at least zero the
     whole range in one trap;
   - `mwaitx` into `pause` plus a NOP;
   - `monitorx` into a NOP.

   VIctory saw 2,100 clzero traps a frame, ten times the wait traps. Under
   Wine each one is far more expensive than on Windows. This is the cheapest
   change and the most likely large win for CPU-bound, unevenly loaded frames.
2. **Move memory waits from the CPU to the GPU (§1.2).** Replace
   `memwait_before_submit`'s CPU spin (up to 100 ms each) with:
   - fence Signal/Wait bridging between producing writes and waiting queues;
   - list splitting at a wait that follows a write;
   - a wait that an in-flight bottom-of-pipe write will satisfy counting as
     met.

   VIctory measured 172 of 200 ms a frame lost to this kind of settling. It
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
   - XCL's spaced, sampled re-check (frames 4, 12, 40, 120, 400; 48 KiB per
     texture); or
   - VIctory's alias-aware read-only guards per 64 KiB block.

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

## Sources

All repositories are GPL-3.0. They were read on 2026-11-28 as depth-1 clones
under `target/ref2/`, removed afterwards, plus commit metadata through `gh api`.

- **xcl-dev/xcl** @ `753e8b1a2568`. Paths:
  - `README.md`, `HANDOFF.md`, `docs/wave64-on-wave32.md`
  - `crates/xcl/src/{insn.rs, eh.rs}`
  - `crates/xcl/src/hle/d3d12x/{frame.rs, fence_x.rs, cpu_writes.rs,
    present.rs, title_textures.rs, vram.rs, uma_driver.rs, late_release.rs}`
  - `crates/xcl/src/gpu/fence.rs`
  - `crates/xcl/src/hle/{acphal.rs, dstorage.rs, kernelx.rs, user.rs}`
  - `crates/xcl/src/hle/xgameruntime/{api.rs, mod.rs, taskqueue.rs, xasync.rs}`
  - `crates/xcl/src/gpu/{rdna2.rs, recomp/lower.rs, recomp/runner.rs,
    recomp/mesh_dispatch.rs, recomp/mesh_wave.rs, recomp/partition.rs,
    dxil/lower_image.rs}`
  - Commits: `5bd7cd8e7`, `bb27ed6d6`, `9cdae10f0`, `d4c6d3455`, `52e9014e9`,
    `8a5643f4e`, `285560fae`, `066ae5b2d`, `dea355211`, `fb9d05910`,
    `7881dbc94`, `ec356bc5c`, `cafda82ea`, `2dcc926d8`.
  - Its PR and issue numbers (for example #2057) did not resolve through the
    API.
- **trustno1-coder/VIctory-NVIDIA** @ `a4d05e7fd0af` (foxhound base). Paths:
  - `README.md`, `docs/{findings.md, README-foxhound.md, bug-journal.md}`
  - `crates/victory-loader/src/{console_insn.rs, write_sites.rs}`
  - `crates/victory-gpu/src/{watch.rs, host.rs, pipeline.rs, pipeline/make.rs,
    upload.rs}`
  - `crates/victory-hle/src/modules/{xuser.rs, lifecycle.rs, xgameui.rs,
    display.rs, xsystem.rs, xasync.rs}`
  - Commit `6726920a8`.
- **Marvisak/VIctory** @ `63bcca43c6a0`: cloned. Nothing new beyond
  victory-reference.md was used from it.

Nothing was copied from these repositories.
