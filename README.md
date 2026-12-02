# VIspot

VIspot runs an Xbox Series X|S game natively on Linux. The game is your own
legally dumped copy of *Game* (`game_scarlett_master.exe`, a
Microsoft GDK title).

The Xbox Series CPU is an ordinary x86-64 (AMD Zen 2) chip, so VIspot does not
emulate a CPU. The game's code runs directly on your processor, and VIspot
supplies everything around it that a PC doesn't have:

- **Windows-style loading** through Wine, sandboxed and offline.
- **Xbox system libraries** rewritten from scratch: memory, DirectStorage,
  game runtime, input, audio.
- **Graphics:** Xbox Direct3D 12 is translated to Vulkan through vkd3d-proton.
- **Shaders:** the game's shaders ship as Xbox GPU machine code (AMD RDNA2).
  VIspot translates them to Vulkan SPIR-V with its own translator,
  `vispot-rdna2`.

## Status

**Not playable yet.** What works today, on the reference machine (RTX 3050 6 GB
laptop GPU, 13th-gen Intel i5, 15 GB RAM, Series S profile at 1080p):

| Stage | State |
|---|---|
| Boot, intro, menus, legal screens | Working, 30 fps, correct picture |
| Story loading | Gets through in most runs. An intermittent crash in the game's own code during loading, caused by something VIspot hands it, is being tracked down |
| First story cutscene | Reached, but the GPU stalls (NVIDIA Xid 109) shortly after it starts, around frame 6,200-6,500. Root cause found: GPU-driven compute work (culling, argument builders) was skipped, so later draws read data that was never written. With the fix in progress, one test run got about 6,000 frames further before failing. Parts of the scene still render dark while shader translation coverage is extended |
| Audio | Game audio reaches PipeWire as 48 kHz stereo with no underruns over a 15-minute run. Decoding matches a reference decoder sample for sample, at under 0.4% of a CPU core. The cutscene's reverb (Xbox XDsp) runs on the CPU. Sync with video and in-world audio are not checked yet |
| Memory | Game memory shared with the GPU is mapped in place; the shim's import table now grows on demand (over 6,000 imports seen with no failures). Peak RAM use is still high (about 9 GB plus swap on a 15 GB machine) and is being reduced |
| Open world | Not seen yet |
| Frame rate in play | Not measured yet (needs the open world) |

What's being worked on, and the measured results so far, is in
[`analysis/`](analysis/); start with
[`benchmarks.md`](analysis/benchmarks.md),
[`story-loading.md`](analysis/story-loading.md) and
[`texture-residency.md`](analysis/texture-residency.md).

## Ground rules

- **Your game folder is never written to.** It is mounted read-only. Nothing is
  copied out of it, and archives are never unpacked.
- **Completely offline.** The game runs with networking cut off, so it can
  never contact Microsoft or game servers. Online features fail quietly.
- **Everything stays inside this folder.** Wine prefix, shader caches, saves and
  logs live in `.cache/`; build output goes in `target/`. Both are gitignored.
- **No game data in git.** Screenshots, shader dumps and reference images stay
  in the ignored folders.
- **Quality first.** Performance work must not lower image quality. Anything
  that would is opt-in and off by default.

## Requirements

- Linux with a Vulkan 1.3 GPU driver. Developed on NVIDIA; mesh shader support
  (`VK_EXT_mesh_shader`) is needed.
- Wine 11.20 (Staging), `bwrap` (bubblewrap), the DXVK `dxgi.dll`
- MinGW-w64 (`x86_64-w64-mingw32-gcc`), the Rust toolchain (edition 2024),
  `meson`/`ninja` for vkd3d-proton
- Python 3 with `numpy` and `Pillow` (quality reports only; the system
  `/usr/bin/python3` is used, or set `VISPOT_PYTHON`)
- Optional: a Wayland session; Hyprland gets automatic window placement
- Optional: `vkcube` (vulkan-tools). On NVIDIA + Wayland the launcher runs it
  once per boot for a moment; without it, the first launch after a reboot can
  show a white window

## Setup

1. Tell VIspot where the game is. Either set `VISPOT_GAME_DIR`, or create
   `.vispot.local` in this folder (it's gitignored):

   ```
   VISPOT_GAME_DIR=/path/to/your/game
   ```

2. Build:

   ```bash
   cargo build --release           # Rust crates (CLI and shader translator)
   scripts/build-vkd3d.sh          # pinned vkd3d-proton with VIspot's patch
   shims/build.sh                  # Xbox system DLLs -> target/win64-dlls/
   ```

3. Check that the game executable is found and valid:

   ```bash
   cargo run -p vispot -- check
   ```

4. Optional, recommended once: compile the game's recorded mesh pipelines
   ahead of time, so the first launch does not stutter while it compiles them
   (about 18 minutes, resumable):

   ```bash
   scripts/precompile.sh
   ```

## Playing

```bash
scripts/run.sh
```

Started from a terminal, the game gets your input only. Controllers work
through Wine's XInput. The keyboard acts as a gamepad:

| Gamepad | Keys | Gamepad | Keys |
|---|---|---|---|
| Left stick | W A S D | Right stick | arrow keys |
| A | Enter, Space | B | Esc |
| X | E | Y | Y |
| LB / RB | Q / R | LT / RT | Z / C |
| View / Menu | Tab / Backspace | Stick clicks | Left Shift / V |
| D-pad | 1 2 3 4 | | |

There's no mouse support yet. To remap keys, see
[`analysis/input.md`](analysis/input.md).

Useful options:

| Variable | Effect |
|---|---|
| `VISPOT_CONSOLE=s` / `x` | Series S profile, 1080p (default), or Series X, 4K |
| `VISPOT_INPUT_SCRIPT=none` | Never inject scripted button presses |
| `VISPOT_HYPR_WS=N` | Put the game window on Hyprland workspace N (default 5, without switching to it) |
| `VISPOT_WSI_WARM=0` | Skip the once-per-boot `vkcube` warm-up |
| `scripts/run.sh --timeout SECS` | Stop the game after SECS seconds |

Logs go to the terminal; `vispot[...]` lines come from VIspot itself.
Every other `VISPOT_*` variable (diagnostics and engineering switches) is
listed in [`analysis/env-switches.md`](analysis/env-switches.md).

## Testing

```bash
cargo test                 # translator and Rust unit tests
tests/win/run.sh           # Windows-side tests under Wine (needs the GPU)
tests/win/xapu-unit.sh     # audio decoder test only (no GPU, about 10 s)
tests/bench/heap-ops.sh    # GPU speed on imported vs driver memory
```

While a run is going, `scripts/audio-monitor.py --sid <session>` shows the
game's PipeWire errors, audio levels and per-thread CPU.

The full in-game check plays the game unattended. Scripted button presses get
it through the menus, and it grades stability, memory, leaks, shaders, frame
pacing and picture:

```bash
scripts/quality-run.sh NAME 1200 120   # 20-minute run, a screenshot every 2 minutes
```

The report is written to `target/quality/NAME/report.md`. Picture checks compare
screenshots with known-good reference screens kept in `target/quality/golden/`.

## Layout

```
crates/vispot         CLI: finds and checks the game, lists its imports
crates/vispot-rdna2   Xbox GPU (RDNA2) machine code -> Vulkan SPIR-V translator
crates/vispot-rdna2-capi  the translator as a Windows DLL the runtime loads
shims/                Xbox system DLLs (one folder per DLL), built with MinGW
  d3d12_xs            Xbox Direct3D 12 on top of vkd3d-proton
  xmem, xg_xs         Xbox memory and texture layouts
  xcrdapi             DirectStorage (asset streaming)
  xgameruntime        GDK runtime: users, saves (in .cache/saves), offline stubs
  gameinput, xapu, acphal, chad   input and audio
  vispot_unix         small Linux-side helper loaded by Wine
scripts/              launcher, test runs, quality reports, RE helpers
tests/win/            Windows-side test programs
third_party/          pinned upstream code and patches (vkd3d-proton, addrlib, opus)
analysis/             findings, designs and benchmark results
```

`AGENTS.md` holds the full engineering rules and roadmap;
`analysis/architecture.md` holds the design decisions.

## How VIspot differs from VIctory

[VIctory](https://github.com/Marvisak/VIctory) and its forks are the other
projects that run this game. They work, and their published findings (formats,
slot numbers, bug causes) helped here; VIspot copies none of their code.

| | VIctory (original) | VIspot |
|---|---|---|
| Platform | Windows | Linux |
| How the game runs | Its own loader on Windows with a D3D12 host | Wine, with replacement Xbox system DLLs |
| Graphics | Direct to the PC's D3D12 driver | Xbox D3D12 calls translated to Vulkan through vkd3d-proton |
| Game memory seen by the GPU | Copied to GPU buffers; changes found by watching and hashing memory | Mapped in place where the driver allows (host-memory import), so most memory is not copied. On the Linux NVIDIA driver, GPU access to imported memory measured as fast as driver-allocated memory ([`analysis/uma-driver-heap.md`](analysis/uma-driver-heap.md)) |
| Xbox GPU shaders | Translated by its own translator | Translated by VIspot's own RDNA2 -> SPIR-V translator |
| License | GPL-3.0 | MIT / Apache-2.0, clean-room |
| State | Playable (forks report e.g. ~44 fps at 1080p on an AMD RX 9070 XT) | Not playable yet (see Status) |

Linux forks such as VIctory-xmem run VIctory under Wine with patched Mesa
drivers on AMD cards. VIspot targets NVIDIA as well, where that driver route
does not exist. Notes on what each reference project found:
[`analysis/victory-reference.md`](analysis/victory-reference.md).

## License

VIspot's own code is dual-licensed under your choice of the
[MIT license](LICENSE-MIT) or the [Apache License 2.0](LICENSE-APACHE). Anyone
may use, modify and redistribute it, including in other projects, under either
license.

This covers VIspot's code only. It does not cover the game, its files or any
data derived from them (shader dumps, caches, screenshots), which belong to
their owners and are never part of this repository. Licensed Xbox SDK (GDKX)
tools can be used locally if you have them; they are never committed.

Third-party components keep their own licenses: Wine and vkd3d-proton are
LGPL-2.1+ and are used as separate components; Mesa addrlib is MIT. No GPL
emulator code (such as shadPS4 or VIctory) is copied into VIspot.

Unless you state otherwise, any contribution you submit for inclusion is
dual-licensed as above, without additional terms.
