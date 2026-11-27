/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Decoder for the title's slot-86 graphics PSO stream (analysis/pso-stream.md). */
#define COBJMACROS
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "pso_stream.h"
#include "d3d12_xs_internal.h"
#include "vkexec.h"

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
            if ((size_t)off + 4 > b->BytecodeLength || k <= 0 || (size_t)k >= n) break;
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
        if ((size_t)off + 8 + 24 > b->BytecodeLength || memcmp(c + off, "DXIL", 4)) continue;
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

/* Keep the serialized layout with the backend root object. Private data
 * follows its COM lifetime and is copied when the title's blob goes away. */
const GUID pso_root_blob_key = {0x8449fd71, 0x169b, 0x482b, {0xa1, 0xbb, 0x26, 0x06, 0xb1, 0x09, 0x8c, 0x97}};

static uint8_t *(*translate_vspv)(const void *, size_t, const void *, size_t, const void *, size_t,
                                  uint32_t, uint32_t, uint32_t, size_t *);
static void (*free_vspv)(void *, size_t);
static const char *(*last_error)(void);

static BOOL CALLBACK load_vspv(PINIT_ONCE once, PVOID param, PVOID *context) {
    HMODULE dll = LoadLibraryA("vispot_rdna2.dll");
    if (dll) {
        translate_vspv = (void *)GetProcAddress(dll, "vr2_translate_vspv");
        free_vspv = (void *)GetProcAddress(dll, "vr2_free_vspv");
        last_error = (void *)GetProcAddress(dll, "vr2_last_error");
    }
    return TRUE;
}

static int format_int_class(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R10G10B10A2_UINT: case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R8G8_UINT: case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R8_UINT:
        return 1;
    case DXGI_FORMAT_R32G32B32A32_SINT: case DXGI_FORMAT_R32G32B32_SINT:
    case DXGI_FORMAT_R16G16B16A16_SINT: case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R32_SINT: case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_R8_SINT:
        return -1;
    default:
        return 0;
    }
}

HRESULT pso_stream_create_graphics(ID3D12Device *device, const xbox_gfx_pso *p,
                                  ID3D12PipelineState **out, const char **why) {
    char env[4];
    if (GetEnvironmentVariableA("VISPOT_GFX_BACKEND", env, sizeof env) == 1 && env[0] == '0') {
        *why = "graphics backend disabled";
        return E_NOTIMPL;
    }
    if (p->mesh || p->amplification || p->stage[XPSO_DS].BytecodeLength ||
        p->stage[XPSO_HS].BytecodeLength || p->stage[XPSO_GS].BytecodeLength) {
        *why = "mesh, tessellation or geometry stage";
        return E_NOTIMPL;
    }
    if (!p->root_signature || !p->stage[XPSO_VS].BytecodeLength || p->num_rts > 8 ||
        p->input_layout.NumElements > D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT) {
        *why = "missing root/VS or invalid attachments/input layout";
        return E_INVALIDARG;
    }

    if (p->topology_type < D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT ||
        p->topology_type > D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE) {
        *why = "unsupported graphics topology class";
        return E_NOTIMPL;
    }

    BOOL native_vs = !pso_dxil_has_bitcode(&p->stage[XPSO_VS]);
    BOOL native_ps = p->stage[XPSO_PS].BytecodeLength && !pso_dxil_has_bitcode(&p->stage[XPSO_PS]);
    if (p->stage[XPSO_PS].BytecodeLength && native_vs != native_ps) {
        *why = "mixed native and portable stage interfaces";
        return E_NOTIMPL;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC g;
    pso_stream_to_desktop(p, &g);
    D3D12_INPUT_ELEMENT_DESC input[D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT];
    if (g.InputLayout.NumElements) {
        if (!g.InputLayout.pInputElementDescs) {
            *why = "missing input elements";
            return E_INVALIDARG;
        }
        memcpy(input, g.InputLayout.pInputElementDescs, g.InputLayout.NumElements * sizeof *input);
        for (UINT i = 0; i < g.InputLayout.NumElements; ++i)
            input[i].Format = mem_format_to_desktop(input[i].Format);
        g.InputLayout.pInputElementDescs = input;
    }
    uint32_t rt_uint = 0, rt_sint = 0;
    for (UINT i = 0; i < g.NumRenderTargets; ++i) {
        g.RTVFormats[i] = mem_format_to_desktop(g.RTVFormats[i]);
        int cls = format_int_class(g.RTVFormats[i]);
        if (cls > 0) rt_uint |= 1u << i;
        if (cls < 0) rt_sint |= 1u << i;
    }
    g.DSVFormat = mem_format_to_desktop(g.DSVFormat);

    void *bytecode[2] = {NULL, NULL};
    size_t size[2] = {0, 0};
    HRESULT hr;
    if (native_vs) {
        const uint32_t flags = vkx_vspv_flags();
        if (!(flags & 8)) {
            *why = "backend root-data ABI unavailable";
            return E_NOTIMPL;
        }
        static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
        InitOnceExecuteOnce(&once, load_vspv, NULL, NULL);
        if (!translate_vspv || !free_vspv || !last_error) {
            *why = "VSPV translator unavailable";
            return E_NOTIMPL;
        }
        UINT len = 0;
        hr = ID3D12RootSignature_GetPrivateData(g.pRootSignature, &pso_root_blob_key, &len, NULL);
        if (FAILED(hr) || !len) {
            *why = "root signature layout unavailable";
            return E_NOTIMPL;
        }
        void *root = HeapAlloc(GetProcessHeap(), 0, len);
        if (!root) {
            *why = "root signature allocation";
            return E_OUTOFMEMORY;
        }
        hr = ID3D12RootSignature_GetPrivateData(g.pRootSignature, &pso_root_blob_key, &len, root);
        if (SUCCEEDED(hr)) {
            bytecode[0] = translate_vspv(g.VS.pShaderBytecode, g.VS.BytecodeLength, NULL, 0,
                                         root, len, flags, rt_uint, rt_sint, &size[0]);
            if (bytecode[0] && native_ps)
                bytecode[1] = translate_vspv(g.PS.pShaderBytecode, g.PS.BytecodeLength,
                                             g.VS.pShaderBytecode, g.VS.BytecodeLength,
                                             root, len, flags, rt_uint, rt_sint, &size[1]);
        }
        HeapFree(GetProcessHeap(), 0, root);
        if (FAILED(hr) || !bytecode[0] || (native_ps && !bytecode[1])) {
            *why = FAILED(hr) ? "failed to read root signature layout" : last_error();
            free_vspv(bytecode[0], size[0]);
            return FAILED(hr) ? hr : E_NOTIMPL;
        }
        g.VS = (D3D12_SHADER_BYTECODE){bytecode[0], size[0]};
        if (native_ps) g.PS = (D3D12_SHADER_BYTECODE){bytecode[1], size[1]};
    }

    *why = "backend CreateGraphicsPipelineState";
    hr = ID3D12Device_CreateGraphicsPipelineState(device, &g, &IID_ID3D12PipelineState, (void **)out);
    if (native_vs) {
        free_vspv(bytecode[0], size[0]);
        free_vspv(bytecode[1], size[1]);
    }
    return hr;
}
