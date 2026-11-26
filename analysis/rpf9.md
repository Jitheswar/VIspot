# RPF9 (`9FPR`) archive format — static findings

Source: read-only static analysis of `game_scarlett_master.exe` (PE32+, ImageBase
`0x140000000`, `.text` raw `0x400` → VA `0x140001000`) plus in-memory header reads
of `.rpf` files. No archive was extracted. No game bytes, keys or tables were copied
into this repo.

Status legend: **[V]** verified (in code and/or across all archives), **[H]** hypothesis.

## 1. File layout (all 22 `.rpf` files sampled)

```
0x0000            fixed header (0x40 bytes)
0x0040            "region A": n1a x u64          (identical bytes in every archive)
0x0060            "region B": u32@0x1c bytes      (0x150 everywhere, per-archive content)
0x01b0            "region C/D": index data       (n20 x 24 bytes, then (n20-n22)*cnt*b2c bytes)
u32@0x08          "tail" region of (f04 - f08) bytes, n22*cnt*b2c bytes
u32@0x04          end of header block; zero padding up to the next 0x1000 boundary
0x1000 / align    entry payloads (high entropy)
```

- **[V]** Every archive's header block ends at `u32@0x04`, followed by zero padding to a
  0x1000 boundary. Payload data starts there (for example `appdata0.rpf` payload is at
  `0x1000..0x22b0`).
- **[H]** `appdata0.rpf` and `story000_bvh4.rpf` have non-zero bytes after `f04`
  (up to 0x550 / 0x4f1). This may be a signature or an unused tail.
## Status (2026-11-26)

Track **halted**: RPF9 decryption is not on the boot critical path (the title
decrypts its own archives at runtime). Shaders for the precompile cache will be
captured at the `d3d12_xs` boundary when the title hands them to the device,
then persisted under `.cache/shaders/`. The layout notes above are partial.
