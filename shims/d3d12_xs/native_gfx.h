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
/* Backend PSO for the current render-target formats (created on first use,
 * cached, owned by the cache), or NULL with *why set. */
ID3D12PipelineState *ngfx_resolve(uint32_t serial, UINT nrt, const DXGI_FORMAT rtv[8], DXGI_FORMAT dsv,
                                  const char **why);
/* RECTLIST (0x11) draw over title vertex buffer `vb` (slot 0): writes two
 * triangles per rectangle to an upload ring; returns the new vertex count (0:
 * not expandable) and the replacement view. */
UINT ngfx_expand_rects(uint32_t serial, const D3D12_VERTEX_BUFFER_VIEW *vb, UINT count, UINT first,
                       D3D12_VERTEX_BUFFER_VIEW *out);
/* Exposed for tests. */
int ngfx_code_digest(uint64_t va, uint64_t len, uint8_t d[16]);
void ngfx_decode_blend(uint32_t cb_blend_control, D3D12_RENDER_TARGET_BLEND_DESC *rt);
int ngfx_decode_input(const uint8_t *block, size_t n, D3D12_INPUT_ELEMENT_DESC *el, char names[][32], UINT max,
                      UINT *count);
#endif
