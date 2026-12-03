# Missing menu glyphs

The legal-notice headings render, while the body text leaves blank spaces
where glyphs should appear. The `s_legal_terms.png` reference in the main
worktree's `target/quality/golden/` is byte-identical to `world4_350.png`.
It shows readable body text on the Terms & Policies screen. The affected
health-warning screen is a different panel in the same menu flow.

The earlier `nav-glyph-probe` and `fp4` draw fingerprints show two text
pipelines. The current menu trace also saw them draw directly into the
RGBA8 present target. Both PSOs decode to source-alpha and
inverse-source-alpha color blending with `ADD` and all channels enabled.

| Draw | Vertex / pixel shader prefix | Shader data source |
|---|---|---|
| Body text | `acf05b29` / `b741098a` | Vertex buffer and four indexed 16-byte loads from a constant-buffer view |
| Glyph-cache quads | `5e1fb701` / `bdf2de54` | 2048×2048 `A8_UNORM`, one mip, XG linear (`0x100`) |

The body-text pixel shader uses four interpolants and performs no image
operation. The glyph-cache pixel shader uses `image_sample` with alpha
selected from the A8 view and a sampler from the shader-visible sampler heap.
The original A8 probe's CPU snapshot and GPU readback had identical byte
digests at presents 2399 and 2400.

A 64×64×32 `R16_UNORM` array in nearby descriptor tables initially looked
like an atlas candidate. Neither of these shaders consumes it. The original
placement uses one mip and XG `4KB_S` (`0x105`). The Lockhart XG differential
and a synthetic GPU upload/readback both passed for this array shape. The
menu trace showed all 32 layers uploading with distinct byte digests.

The 300-second `glyphs-menu` run used scripted input and reached Navigation
Experience. The option label and description were intact at 145 s and
220 s. The script stopped on Navigation Experience, so this run yielded no
legal capture. The earlier `hm11-repeat` capture at 120 s shows the same
privacy-policy and terms-of-service labels as the golden legal screen.
Both labels have missing body glyphs in the `hm11-repeat` capture, while
the headings remain legible. The earlier health-warning capture from
`hm11-gated` shows the same symptom. Both runs used emitter revision 17.
