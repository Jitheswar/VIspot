/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Decoder for the title's slot-86 graphics PSO stream (analysis/pso-stream.md). */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "pso_stream.h"

#define TAG(off) (*(const uint32_t *)(s + (off)))
#define PTR(off) (*(void *const *)(s + (off)))
#define U64(off) (*(const uint64_t *)(s + (off)))
#define U32(off) (*(const uint32_t *)(s + (off)))

int pso_stream_decode(const void *stream, size_t size, xbox_gfx_pso *p) {
    const uint8_t *s = stream;
    if (!s || size != 0x2b0) return 0;
    memset(p, 0, sizeof *p);
    if (TAG(0x00) != 0x00 || TAG(0x28) != 0x02 || TAG(0x40) != 0x03 || TAG(0x70) != 0x05 || TAG(0x88) != 0x08 ||
        TAG(0x1d8) != 0x09 || TAG(0x1e0) != 0x0a || TAG(0x210) != 0x15 || TAG(0x250) != 0x11 ||
        TAG(0x260) != 0x0c || TAG(0x278) != 0x0e || TAG(0x280) != 0x0f || TAG(0x2a8) != 0x10)
        return 0;
    uint32_t vs_tag = TAG(0x10), hs_tag = TAG(0x58);
    if ((vs_tag != 0x01 && vs_tag != 0x18) || (hs_tag != 0x04 && hs_tag != 0x17)) return 0;
    p->mesh = vs_tag == 0x18;
    p->amplification = hs_tag == 0x17;
    p->root_signature = PTR(0x08);
    static const unsigned stage_off[XPSO_STAGES] = {0x18, 0x30, 0x48, 0x60, 0x78};
    for (int i = 0; i < XPSO_STAGES; i++) {
        p->stage[i].pShaderBytecode = PTR(stage_off[i]);
        p->stage[i].BytecodeLength = (SIZE_T)U64(stage_off[i] + 8);
    }
    memcpy(&p->blend, s + 0x8c, sizeof p->blend);
    p->sample_mask = U32(0x1dc);
    memcpy(&p->raster, s + 0x1e4, sizeof p->raster);
    memcpy(p->depth_stencil1, s + 0x214, sizeof p->depth_stencil1);
    p->samples.Count = U32(0x254);
    p->samples.Quality = U32(0x258);
    p->input_layout.pInputElementDescs = PTR(0x268);
    p->input_layout.NumElements = U32(0x270);
    p->topology_type = U32(0x27c);
    for (int i = 0; i < 8; i++) p->rtv[i] = (DXGI_FORMAT)U32(0x284 + 4 * i);
    p->num_rts = U32(0x2a4);
    p->dsv = (DXGI_FORMAT)U32(0x2ac);
    return 1;
}

/* FourCC of a shader container plus, for DXBC, its chunk list. */
static void container(const D3D12_SHADER_BYTECODE *b, char *buf, size_t n) {
    const uint8_t *c = b->pShaderBytecode;
    if (!c || b->BytecodeLength < 4) { snprintf(buf, n, "-"); return; }
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(c, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) { snprintf(buf, n, "?"); return; }
    int k = snprintf(buf, n, "%.4s/%zu", (const char *)c, (size_t)b->BytecodeLength);
    if (!memcmp(c, "DXBC", 4) && b->BytecodeLength >= 32) {
        uint32_t count = *(const uint32_t *)(c + 28);
        if (k > 0 && (size_t)k < n) k += snprintf(buf + k, n - k, "[");
        for (uint32_t i = 0; i < count && i < 12 && 32 + 4 * i + 4 <= b->BytecodeLength; i++) {
            uint32_t off = *(const uint32_t *)(c + 32 + 4 * i);
            if (off + 4 > b->BytecodeLength || k <= 0 || (size_t)k >= n) break;
            k += snprintf(buf + k, n - k, "%s%.4s", i ? "," : "", (const char *)c + off);
        }
        if (k > 0 && (size_t)k < n) snprintf(buf + k, n - k, "]");
    }
}

void pso_stream_describe(const xbox_gfx_pso *p, char *buf, size_t n) {
    static const char *names[XPSO_STAGES] = {"VS", "PS", "DS", "HS", "GS"};
    int k = snprintf(buf, n, "rs=%p%s%s", p->root_signature, p->mesh ? " MESH" : "", p->amplification ? " AMP" : "");
    for (int i = 0; i < XPSO_STAGES && k > 0 && (size_t)k < n; i++) {
        if (!p->stage[i].pShaderBytecode) continue;
        char c[160];
        container(&p->stage[i], c, sizeof c);
        k += snprintf(buf + k, n - k, " %s=%s", names[i], c);
    }
    if (k > 0 && (size_t)k < n)
        snprintf(buf + k, n - k, " IL=%u topo=%u rts=%u[%d,%d] dsv=%d samples=%u", p->input_layout.NumElements,
                 p->topology_type, p->num_rts, p->rtv[0], p->rtv[1], p->dsv, p->samples.Count);
}

/* Does a DXBC container's DXIL chunk carry LLVM bitcode ('BC' C0 DE)? */
int pso_dxil_has_bitcode(const D3D12_SHADER_BYTECODE *b) {
    const uint8_t *c = b->pShaderBytecode;
    if (!c || b->BytecodeLength < 32 || memcmp(c, "DXBC", 4)) return 0;
    uint32_t count = *(const uint32_t *)(c + 28);
    for (uint32_t i = 0; i < count && 32 + 4 * i + 4 <= b->BytecodeLength; i++) {
        uint32_t off = *(const uint32_t *)(c + 32 + 4 * i);
        if (off + 8 + 24 > b->BytecodeLength || memcmp(c + off, "DXIL", 4)) continue;
        const uint8_t *d = c + off + 8;            /* chunk payload: program header */
        uint32_t bc_off = *(const uint32_t *)(d + 16), bc_size = *(const uint32_t *)(d + 20);
        if ((uint64_t)off + 8 + 16 + bc_off + 4 > b->BytecodeLength || bc_size < 4) return 0;
        const uint8_t *bc = d + 16 + bc_off;
        return bc[0] == 'B' && bc[1] == 'C' && bc[2] == 0xc0 && bc[3] == 0xde;
    }
    return 0;
}

/* Desktop graphics PSO desc from the decoded stream (formats left to the caller). */
void pso_stream_to_desktop(const xbox_gfx_pso *p, D3D12_GRAPHICS_PIPELINE_STATE_DESC *d) {
    memset(d, 0, sizeof *d);
    d->pRootSignature = p->root_signature;
    d->VS = p->stage[XPSO_VS];
    d->PS = p->stage[XPSO_PS];
    d->DS = p->stage[XPSO_DS];
    d->HS = p->stage[XPSO_HS];
    d->GS = p->stage[XPSO_GS];
    d->BlendState = p->blend;
    d->SampleMask = p->sample_mask;
    d->RasterizerState = p->raster;
    memcpy(&d->DepthStencilState, p->depth_stencil1, sizeof d->DepthStencilState); /* DESC1 prefix == DESC */
    d->InputLayout = p->input_layout;
    d->PrimitiveTopologyType = (D3D12_PRIMITIVE_TOPOLOGY_TYPE)p->topology_type;
    d->NumRenderTargets = p->num_rts;
    for (int i = 0; i < 8; i++) d->RTVFormats[i] = p->rtv[i];
    d->DSVFormat = p->dsv;
    d->SampleDesc = p->samples;
}
