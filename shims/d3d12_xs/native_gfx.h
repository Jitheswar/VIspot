/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Xbox-native graphics PSOs (device +0x1c8, slot 57): see native_gfx.c. */
#ifndef VS_NATIVE_GFX_H
#define VS_NATIVE_GFX_H
#include <d3d12.h>
#include <stdint.h>

#define NGFX_MAX 65536u
/* Keeps a copy of the 13-word descriptor for placeholder `serial`. */
void ngfx_record(ID3D12Device *dev, uint32_t serial, const uint64_t q[13]);
const uint64_t *ngfx_desc(uint32_t serial);
/* Run-stable id of placeholder `serial`'s programs (FNV-1a of the VS and PS
 * digests; 0 if unknown): the id GPU crumbs and VISPOT_PSO_DUMP use. */
uint64_t ngfx_stable_id(uint32_t serial);
/* Backend PSO for the current render-target formats (created on first use,
 * cached, owned by the cache), or NULL with *why set. */
ID3D12PipelineState *ngfx_resolve(uint32_t serial, UINT nrt, const DXGI_FORMAT rtv[8], DXGI_FORMAT dsv,
                                  const char **why);
/* RECTLIST (0x11) expansion: three vertices per rectangle (v3 = v0 + v2 -
 * v1 per attribute) become two triangles in an upload ring. `vb` is the
 * title's slot-0 vertex buffer view, `ib` (indexed draws) its index buffer
 * view, both in CPU-readable title memory. Returns the new (non-indexed)
 * vertex count, or 0 when not expandable. */
typedef struct { DXGI_FORMAT format; UINT offset, slot; } ngfx_rect_attr;
UINT ngfx_rect_expand(const ngfx_rect_attr *attr, UINT nattr, const D3D12_VERTEX_BUFFER_VIEW *vb,
                      const D3D12_INDEX_BUFFER_VIEW *ib, UINT count, UINT first, INT base_vertex,
                      D3D12_VERTEX_BUFFER_VIEW *out);
UINT ngfx_expand_rects(uint32_t serial, const D3D12_VERTEX_BUFFER_VIEW *vb, const D3D12_INDEX_BUFFER_VIEW *ib,
                       UINT count, UINT first, INT base_vertex, D3D12_VERTEX_BUFFER_VIEW *out);
UINT ngfx_expand_rects_pso(ID3D12PipelineState *pso, const D3D12_VERTEX_BUFFER_VIEW *vb,
                           const D3D12_INDEX_BUFFER_VIEW *ib, UINT count, UINT first, INT base_vertex,
                           D3D12_VERTEX_BUFFER_VIEW *out);
extern const GUID ngfx_rect_layout_key;
void ngfx_log_layout(uint32_t serial);
void ngfx_describe(uint32_t serial, char *out, size_t n);
/* Exposed for tests. */
int ngfx_code_digest(uint64_t va, uint64_t len, uint8_t d[16]);
void ngfx_decode_blend(uint32_t cb_blend_control, D3D12_RENDER_TARGET_BLEND_DESC *rt);
/* Raster, depth/stencil and colour write masks from the register block. */
int ngfx_decode_state(const uint32_t *st, uint32_t len, D3D12_RASTERIZER_DESC *raster, D3D12_DEPTH_STENCIL_DESC1 *ds,
                      UINT8 write_mask[8]);
int ngfx_decode_input(const uint8_t *block, size_t n, D3D12_INPUT_ELEMENT_DESC *el, char names[][32], UINT max,
                      UINT *count);
#endif
