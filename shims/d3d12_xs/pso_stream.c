/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Decoder for the title's slot-86 graphics PSO stream (analysis/pso-stream.md). */
#define COBJMACROS
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include "pso_stream.h"
#include "d3d12_xs_internal.h"
#include "vkexec.h"
#include "native_gfx.h"
#include "vispot_shim.h"
#include "pipeline_cache.h"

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

/* DXIL program kind of a DXBC container (0 PS, 1 VS, 5 CS, 13 MS), or -1. */
int pso_dxbc_kind(const D3D12_SHADER_BYTECODE *b) {
    const uint8_t *c = b->pShaderBytecode;
    if (!c || b->BytecodeLength < 32 || memcmp(c, "DXBC", 4)) return -1;
    uint32_t count = *(const uint32_t *)(c + 28);
    for (uint32_t i = 0; i < count && 32 + 4 * i + 4 <= b->BytecodeLength; i++) {
        uint32_t off = *(const uint32_t *)(c + 32 + 4 * i);
        if ((size_t)off + 12 > b->BytecodeLength || memcmp(c + off, "DXIL", 4)) continue;
        return (int)(*(const uint32_t *)(c + off + 8) >> 16);
    }
    return -1;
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

static const GUID hybrid_data_key = {0xcde606c3, 0x517e, 0x4fb5, {0xac, 0x95, 0x54, 0x26, 0x71, 0x5f, 0x68, 0x01}};
static const GUID hybrid_root_key = {0xcde606c3, 0x517e, 0x4fb5, {0xac, 0x95, 0x54, 0x26, 0x71, 0x5f, 0x68, 0x02}};
typedef struct vr2_module vr2_module;
typedef struct {
    uint32_t local_size[3], subgroup, wave, lanes, lds, user_sgprs, nbindings, nsamplers, cached, fourcc[8];
} vr2_info;
typedef struct {
    uint32_t kind, sgpr, param, reg, table_offset, dimension;
} vr2_binding;
static uint8_t *(*translate_hybrid)(const void *, size_t, const void *, size_t, uint32_t,
                                    uint32_t, uint32_t, size_t *, vr2_module **);
static void (*hybrid_info)(const vr2_module *, vr2_info *);
static int (*hybrid_binding)(const vr2_module *, uint32_t, vr2_binding *);
static int (*hybrid_sampler)(const vr2_module *, uint32_t, uint32_t *);
static uint32_t (*hybrid_table_bytes)(const vr2_module *, uint32_t);
static void (*hybrid_free)(vr2_module *);

HRESULT pso_get_hybrid(ID3D12PipelineState *pso, gfx_hybrid *data) {
    UINT size = sizeof *data;
    return ID3D12PipelineState_GetPrivateData(pso, &hybrid_data_key, &size, data);
}

static uint8_t *(*translate_vspv)(const void *, size_t, const void *, size_t, const void *, size_t,
                                  uint32_t, uint32_t, uint32_t, size_t *);
static void (*free_vspv)(void *, size_t);
static const char *(*last_error)(void);

static INIT_ONCE vspv_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK load_vspv(PINIT_ONCE once, PVOID param, PVOID *context) {
    HMODULE dll = LoadLibraryA("vispot_rdna2.dll");
    if (dll) {
        translate_vspv = (void *)GetProcAddress(dll, "vr2_translate_vspv");
        free_vspv = (void *)GetProcAddress(dll, "vr2_free_vspv");
        last_error = (void *)GetProcAddress(dll, "vr2_last_error");
        translate_hybrid = (void *)GetProcAddress(dll, "vr2_translate_vspv_hybrid");
        hybrid_info = (void *)GetProcAddress(dll, "vr2_info");
        hybrid_binding = (void *)GetProcAddress(dll, "vr2_binding");
        hybrid_sampler = (void *)GetProcAddress(dll, "vr2_sampler");
        hybrid_table_bytes = (void *)GetProcAddress(dll, "vr2_table_bytes"); /* ABI 5 */
        hybrid_free = (void *)GetProcAddress(dll, "vr2_free");
    }
    return TRUE;
}

static D3D12_TEXTURE_ADDRESS_MODE sampler_address(unsigned word) {
    static const D3D12_TEXTURE_ADDRESS_MODE modes[] = {
        D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_MIRROR,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE,
        D3D12_TEXTURE_ADDRESS_MODE_BORDER,
    };
    return word < sizeof modes / sizeof *modes ? modes[word] : D3D12_TEXTURE_ADDRESS_MODE_BORDER;
}

/* Most stream variants share their synthesized root layout. Retain one
 * reference per cached layout so pipeline creation can reuse it. */
typedef struct {
    ID3D12Device *device;
    ID3D12RootSignature *root;
    UINT count;
    D3D12_STATIC_SAMPLER_DESC samplers[64];
} hybrid_root_entry;
static hybrid_root_entry root_cache[64];
static SRWLOCK root_cache_lock = SRWLOCK_INIT;

static HRESULT make_hybrid_root(ID3D12Device *device, vr2_module *const modules[2], gfx_hybrid *data, BOOL mesh) {
    D3D12_STATIC_SAMPLER_DESC samplers[64];
    UINT n = 0;
    for (UINT stage = 0; stage < 2; ++stage) {
        if (!modules[stage]) continue;
        vr2_info info;
        hybrid_info(modules[stage], &info);
        if (info.nsamplers > sizeof samplers / sizeof *samplers - n) return E_NOTIMPL;
        for (UINT i = 0; i < info.nbindings; ++i) {
            vr2_binding b;
            if (!hybrid_binding(modules[stage], i, &b)) return E_INVALIDARG;
            if (b.kind == GFX_STATIC_SAMPLER || b.kind == GFX_OTHER) continue;
            if (b.kind == GFX_SAMPLER_HEAP) b.param = 0; /* no root parameter (u32::MAX) */
            if (b.sgpr >= GFX_USER_WORDS || b.param >= 64) return E_INVALIDARG;
            gfx_sgpr *slot = &data->stage[stage][b.sgpr];
            if (slot->kind_plus_one && slot->root_param != b.param) return E_NOTIMPL;
            slot->root_param = b.param;
            slot->kind_plus_one = b.kind + 1;
            slot->word = b.table_offset / 4 < 64 ? (uint8_t)(b.table_offset / 4) : 63;
            if (b.kind == GFX_SRV_TABLE || b.kind == GFX_UAV_TABLE || b.kind == GFX_CBV_TABLE) {
                uint32_t bytes = hybrid_table_bytes(modules[stage], b.sgpr);
                uint16_t slots = raw_table_slots(bytes);
                if (bytes != UINT32_MAX && bytes > RAW_TABLE_MAX_SLOTS * 32u) {
                    static volatile LONG clipped;
                    VS_LOG_ONCE_PER_POW2(clipped, "d3d12_xs: hybrid stage %u table s%u reaches %u bytes; raw-table "
                                         "copies are clipped to %u [%ld]", stage, b.sgpr, bytes,
                                         RAW_TABLE_MAX_SLOTS * 32u, clipped);
                }
                if (slots > data->table_slots[b.param]) data->table_slots[b.param] = slots;
            }
        }
        for (UINT i = 0; i < info.nsamplers; ++i) {
            uint32_t w[4];
            if (!hybrid_sampler(modules[stage], i, w)) return E_INVALIDARG;
            D3D12_FILTER_TYPE mag = (w[2] >> 20 & 3) == 1 ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
            D3D12_FILTER_TYPE min = (w[2] >> 22 & 3) == 1 ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
            D3D12_FILTER_TYPE mip = (w[2] >> 26 & 3) == 2 ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
            samplers[n++] = (D3D12_STATIC_SAMPLER_DESC){
                .Filter = D3D12_ENCODE_BASIC_FILTER(min, mag, mip, D3D12_FILTER_REDUCTION_TYPE_STANDARD),
                .AddressU = sampler_address(w[0] & 7), .AddressV = sampler_address(w[0] >> 3 & 7),
                .AddressW = sampler_address(w[0] >> 6 & 7), .MaxAnisotropy = 1,
                .ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS, .MaxLOD = D3D12_FLOAT32_MAX,
                .ShaderRegister = i, .RegisterSpace = stage + 1,
                .ShaderVisibility = stage ? D3D12_SHADER_VISIBILITY_PIXEL
                                    : mesh ? D3D12_SHADER_VISIBILITY_MESH : D3D12_SHADER_VISIBILITY_VERTEX,
            };
        }
    }
    uint64_t key = (uintptr_t)device ^ n;
    const uint8_t *layout_bytes = (const uint8_t *)samplers;
    size_t layout_size = n * sizeof *samplers;
    for (size_t i = 0; i < layout_size; ++i) key = (key ^ layout_bytes[i]) * 1099511628211ull;
    hybrid_root_entry *entry = &root_cache[key % (sizeof root_cache / sizeof *root_cache)];
    AcquireSRWLockShared(&root_cache_lock);
    if (entry->root && entry->device == device && entry->count == n &&
        !memcmp(entry->samplers, samplers, layout_size)) {
        data->root = entry->root;
        ID3D12RootSignature_AddRef(data->root);
    }
    ReleaseSRWLockShared(&root_cache_lock);
    if (data->root) return S_OK;

    const D3D12_DESCRIPTOR_RANGE ranges[] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT32_MAX, 0, 0, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, UINT32_MAX, 0, 0, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, UINT32_MAX, 0, 0, 0},
    };
    const D3D12_ROOT_PARAMETER parameters[] = {
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, .Constants = {0, 0, GFX_PUSH_WORDS}},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {2, ranges}},
        {.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .DescriptorTable = {1, ranges + 2}},
    };
    const D3D12_ROOT_SIGNATURE_DESC desc = {
        .NumParameters = 3, .pParameters = parameters, .NumStaticSamplers = n, .pStaticSamplers = samplers,
        .Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT,
    };
    HMODULE backend = GetModuleHandleA("d3d12.dll");
    typedef HRESULT (WINAPI *serialize_fn)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **, ID3DBlob **);
    serialize_fn serialize = backend ? (void *)GetProcAddress(backend, "D3D12SerializeRootSignature") : NULL;
    if (!serialize) return E_NOTIMPL;
    ID3DBlob *blob = NULL;
    HRESULT hr = serialize(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, NULL);
    if (SUCCEEDED(hr)) {
        hr = ID3D12Device_CreateRootSignature(device, 0, ID3D10Blob_GetBufferPointer(blob),
            ID3D10Blob_GetBufferSize(blob), &IID_ID3D12RootSignature, (void **)&data->root);
        ID3D10Blob_Release(blob);
    }
    if (SUCCEEDED(hr)) {
        AcquireSRWLockExclusive(&root_cache_lock);
        ID3D12RootSignature *evicted = entry->root;
        entry->root = data->root;
        ID3D12RootSignature_AddRef(entry->root);
        entry->device = device;
        entry->count = n;
        memcpy(entry->samplers, samplers, layout_size);
        ReleaseSRWLockExclusive(&root_cache_lock);
        if (evicted) ID3D12RootSignature_Release(evicted);
    }
    return hr;
}

/* Mesh pipeline through the desktop pipeline-state stream: the graphics
 * desc's VS slot carries the translated mesh stage. Each subobject is
 * pointer-aligned, as in the d3dx12 stream helpers. */
#define MESH_SUBOBJECT(name, T) struct { _Alignas(void *) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; T v; } name
static HRESULT create_mesh_pipeline(ID3D12Device *device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *g,
                                    ID3D12PipelineState **out) {
    /* g->CachedPSO is carried as a CACHED_PSO subobject (pipeline_cache.c). */
    struct {
        MESH_SUBOBJECT(root, ID3D12RootSignature *);
        MESH_SUBOBJECT(ms, D3D12_SHADER_BYTECODE);
        MESH_SUBOBJECT(ps, D3D12_SHADER_BYTECODE);
        MESH_SUBOBJECT(blend, D3D12_BLEND_DESC);
        MESH_SUBOBJECT(mask, UINT);
        MESH_SUBOBJECT(raster, D3D12_RASTERIZER_DESC);
        MESH_SUBOBJECT(depth, D3D12_DEPTH_STENCIL_DESC);
        MESH_SUBOBJECT(dsv, DXGI_FORMAT);
        MESH_SUBOBJECT(rtv, struct D3D12_RT_FORMAT_ARRAY); /* mingw declares no typedef */
        MESH_SUBOBJECT(samples, DXGI_SAMPLE_DESC);
        MESH_SUBOBJECT(topology, D3D12_PRIMITIVE_TOPOLOGY_TYPE);
        MESH_SUBOBJECT(cached, D3D12_CACHED_PIPELINE_STATE);
    } stream = {
        .root = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, g->pRootSignature},
        .ms = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, g->VS},
        .ps = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, g->PS},
        .blend = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, g->BlendState},
        .mask = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, g->SampleMask},
        .raster = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, g->RasterizerState},
        .depth = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, g->DepthStencilState},
        .dsv = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, g->DSVFormat},
        .rtv = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, {.NumRenderTargets = g->NumRenderTargets}},
        .samples = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, g->SampleDesc},
        .topology = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE},
        .cached = {D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO, g->CachedPSO},
    };
    for (UINT i = 0; i < 8; ++i) stream.rtv.v.RTFormats[i] = g->RTVFormats[i];
    ID3D12Device2 *d2 = NULL;
    HRESULT hr = ID3D12Device_QueryInterface(device, &IID_ID3D12Device2, (void **)&d2);
    if (FAILED(hr)) return hr;
    const D3D12_PIPELINE_STATE_STREAM_DESC desc = {sizeof stream, &stream};
    hr = ID3D12Device2_CreatePipelineState(d2, &desc, &IID_ID3D12PipelineState, (void **)out);
    ID3D12Device2_Release(d2);
    return hr;
}

/* Mesh pipeline creations in flight. A watchdog logs any that run for more
 * than 30 s (title loading waits on its PSO workers) and dumps their
 * translated MS/PS blobs to .cache/mesh-hang/ for offline reproduction. */
#define MESH_INFLIGHT 64
static struct {
    volatile LONG used;
    ULONGLONG start;
    const D3D12_SHADER_BYTECODE *ms, *ps;
    uint64_t hash;
    int reported;
} mesh_inflight[MESH_INFLIGHT];
static uint64_t blob_hash(const D3D12_SHADER_BYTECODE *b) {
    uint64_t h = 1469598103934665603ull;
    const uint8_t *p = b->pShaderBytecode;
    for (size_t i = 0; p && i < b->BytecodeLength; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
static void dump_blob(uint64_t hash, const char *kind, const D3D12_SHADER_BYTECODE *b) {
    /* run.sh points VKD3D_SHADER_CACHE_PATH at .cache/pipelines (a host path). */
    char dir[MAX_PATH], path[MAX_PATH + 64];
    DWORD n = GetEnvironmentVariableA("VKD3D_SHADER_CACHE_PATH", dir, sizeof dir);
    if (!n || n >= sizeof dir - 64 || dir[0] != '/') return;
    snprintf(path, sizeof path, "Z:%s/../mesh-hang", dir);
    CreateDirectoryA(path, NULL);
    snprintf(path, sizeof path, "Z:%s/../mesh-hang/%016llx-%s.bin", dir, (unsigned long long)hash, kind);
    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD w;
    WriteFile(f, b->pShaderBytecode, (DWORD)b->BytecodeLength, &w, NULL);
    CloseHandle(f);
}
static DWORD WINAPI mesh_watchdog(void *arg) {
    for (;;) {
        Sleep(10000);
        ULONGLONG now = GetTickCount64();
        for (int i = 0; i < MESH_INFLIGHT; i++) {
            if (!mesh_inflight[i].used || mesh_inflight[i].reported || now - mesh_inflight[i].start < 30000) continue;
            mesh_inflight[i].reported = 1;
            vs_log("d3d12_xs: mesh PSO creation running for %llu s (MS %016llx, %zu B; PS %zu B): backend compile "
                   "hang?", (now - mesh_inflight[i].start) / 1000, (unsigned long long)mesh_inflight[i].hash,
                   (size_t)mesh_inflight[i].ms->BytecodeLength, (size_t)mesh_inflight[i].ps->BytecodeLength);
            dump_blob(mesh_inflight[i].hash, "ms", mesh_inflight[i].ms);
            if (mesh_inflight[i].ps->BytecodeLength) dump_blob(mesh_inflight[i].hash, "ps", mesh_inflight[i].ps);
        }
    }
    return 0;
}
static int mesh_begin(const D3D12_SHADER_BYTECODE *ms, const D3D12_SHADER_BYTECODE *ps) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    BOOL pending;
    if (InitOnceBeginInitialize(&once, 0, &pending, NULL) && pending) {
        HANDLE t = CreateThread(NULL, 0, mesh_watchdog, NULL, 0, NULL);
        if (t) CloseHandle(t);
        InitOnceComplete(&once, 0, NULL);
    }
    for (int i = 0; i < MESH_INFLIGHT; i++)
        if (!InterlockedCompareExchange(&mesh_inflight[i].used, 1, 0)) {
            mesh_inflight[i].start = GetTickCount64();
            mesh_inflight[i].ms = ms;
            mesh_inflight[i].ps = ps;
            mesh_inflight[i].hash = blob_hash(ms);
            mesh_inflight[i].reported = 0;
            return i;
        }
    return -1;
}
static void mesh_end(int i) {
    if (i < 0) return;
    /* Creation-time stats every 512 mesh PSOs (loading is compile-bound). */
    static volatile LONG64 total_ms, window_ms, max_ms;
    static volatile LONG n;
    LONG64 ms = (LONG64)(GetTickCount64() - mesh_inflight[i].start);
    InterlockedAdd64(&total_ms, ms);
    InterlockedAdd64(&window_ms, ms);
    if (ms > max_ms) InterlockedExchange64(&max_ms, ms);
    LONG k = InterlockedIncrement(&n);
    if (k % 512 == 0) {
        LONG64 w = InterlockedExchange64(&window_ms, 0);
        vs_log("d3d12_xs: mesh PSOs: %ld created, %.1f ms mean (last 512: %.1f ms), %lld ms max", (long)k,
               (double)total_ms / k, (double)w / 512, (long long)max_ms);
    }
    if (mesh_inflight[i].reported)
        vs_log("d3d12_xs: mesh PSO creation (MS %016llx) finished after %llu s", (unsigned long long)mesh_inflight[i].hash,
               (GetTickCount64() - mesh_inflight[i].start) / 1000);
    InterlockedExchange(&mesh_inflight[i].used, 0);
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

/* Backend creation through the persistent pipeline cache: a stored blob is
 * passed as CachedPSO (dropped and recompiled if the backend rejects it);
 * slow compiles are stored for the next boot. */
static _Thread_local int in_mesh_worker; /* background compile worker (not the title) */
/* Compiles from this many bytes of translated stages (VISPOT_PSTORE_MIN_KIB,
 * default 256) are heavy: they pass host-memory admission (compile_admit). */
static size_t pstore_min_bytes(void) {
    static LONG64 v = -1;
    if (v < 0) {
        char e[16];
        DWORD n = GetEnvironmentVariableA("VISPOT_PSTORE_MIN_KIB", e, sizeof e);
        v = (n && n < sizeof e ? _atoi64(e) : 256) << 10;
    }
    return (size_t)v;
}
/* Run-stable key of a backend pipeline: its translated stages and the desc
 * with pointers cleared, then the input layout (creation order and object
 * addresses do not enter it). */
static void gfx_key(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, BOOL mesh, uint64_t key[2]) {
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC g = *desc;
    {
        struct {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC d;
            uint32_t mesh;
            uint32_t el[16][6];
            uint64_t names[16];
        } st;
        memset(&st, 0, sizeof st);
        st.d = g;
        st.d.pRootSignature = NULL;
        st.d.VS.pShaderBytecode = st.d.PS.pShaderBytecode = st.d.DS.pShaderBytecode = NULL;
        st.d.HS.pShaderBytecode = st.d.GS.pShaderBytecode = NULL;
        /* Pointer members and padding bytes (whatever the caller's copy held)
         * are zeroed byte-wise: the key must be equal across runs. */
        memset(&st.d.StreamOutput, 0, sizeof st.d.StreamOutput);
        memset(&st.d.InputLayout, 0, sizeof st.d.InputLayout);
        st.d.InputLayout.NumElements = g.InputLayout.NumElements;
        memset(&st.d.CachedPSO, 0, sizeof st.d.CachedPSO);
        {
            char *b = (char *)&st.d;
            const size_t a = offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, NodeMask) + sizeof st.d.NodeMask;
            const size_t z = offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, Flags) + sizeof st.d.Flags;
            memset(b + a, 0, offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, CachedPSO) - a);
            memset(b + z, 0, sizeof st.d - z);
            /* Padding inside the state structs: after each UINT8 render
             * target write mask (3 bytes; run pc-t3/t4 found title garbage
             * there, so ~40 % of keys changed between boots) and after the
             * two UINT8 stencil masks (2 bytes). */
            for (int i = 0; i < 8; i++) {
                char *m = (char *)&st.d.BlendState.RenderTarget[i].RenderTargetWriteMask + 1;
                memset(m, 0, (char *)(&st.d.BlendState.RenderTarget[i] + 1) - m);
            }
            char *sm = (char *)&st.d.DepthStencilState.StencilWriteMask + 1;
            memset(sm, 0, (char *)&st.d.DepthStencilState.FrontFace - sm);
        }
        st.mesh = mesh;
        for (UINT i = 0; i < g.InputLayout.NumElements && i < 16; i++) {
            const D3D12_INPUT_ELEMENT_DESC *e = &g.InputLayout.pInputElementDescs[i];
            st.el[i][0] = e->SemanticIndex;
            st.el[i][1] = e->Format;
            st.el[i][2] = e->InputSlot;
            st.el[i][3] = e->AlignedByteOffset;
            st.el[i][4] = e->InputSlotClass;
            st.el[i][5] = e->InstanceDataStepRate;
            for (const char *c = e->SemanticName; c && *c; c++) st.names[i] = (st.names[i] ^ (uint8_t)*c) * 1099511628211ull;
        }
        const D3D12_SHADER_BYTECODE stages[5] = {g.VS, g.PS, g.DS, g.HS, g.GS};
        pcache_key(key, stages, 5, &st, sizeof st);
    }
}
/* Non-mesh graphics pipelines use the per-pipeline store from this many bytes
 * of stages (VISPOT_PSTORE_GFX_MIN_KIB, default 0: all of them). The title
 * creates ~32k of them synchronously before its first frames; left to the
 * driver's disk cache, they cold-compiled whenever that cache was cleaned up
 * (~60 s of boot in run dc3a). */
static size_t pstore_gfx_min_bytes(void) {
    static LONG64 v = -1;
    if (v < 0) {
        char e[16];
        DWORD n = GetEnvironmentVariableA("VISPOT_PSTORE_GFX_MIN_KIB", e, sizeof e);
        v = (n && n < sizeof e ? _atoi64(e) : 0) << 10;
    }
    return (size_t)v;
}
static BOOL wants_store(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *g, BOOL mesh) {
    return !pcache_enabled() && (mesh || g->VS.BytecodeLength + g->PS.BytecodeLength >= pstore_gfx_min_bytes()) &&
           pstore_enabled();
}
static HRESULT create_cached_inner(ID3D12Device *device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, BOOL mesh,
                                   ID3D12PipelineState **out);
/* Synchronous creations run on the title's PSO threads, which boot waits for:
 * "graphics PSO sync creates" lines (count, total, max, with uptime) and each
 * creation of 1 s or more. */
static volatile LONG gs_n, gs_slow;
static volatile LONG64 gs_ms, gs_max;
static HRESULT create_cached(ID3D12Device *device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, BOOL mesh,
                             ID3D12PipelineState **out) {
    if (in_mesh_worker) return create_cached_inner(device, desc, mesh, out);
    const ULONGLONG t0 = GetTickCount64();
    HRESULT hr = create_cached_inner(device, desc, mesh, out);
    const LONG64 ms = (LONG64)(GetTickCount64() - t0);
    LONG n = InterlockedIncrement(&gs_n);
    InterlockedAdd64(&gs_ms, ms);
    for (LONG64 o = gs_max; ms > o; o = gs_max)
        if (InterlockedCompareExchange64(&gs_max, ms, o) == o) break;
    if (ms >= 1000) {
        LONG k = InterlockedIncrement(&gs_slow);
        if (k <= 32 || vs_should_log(k))
            vs_log("d3d12_xs: graphics PSO sync create #%ld took %lld ms at %.0f s (%s, VS %zu B, PS %zu B)", (long)k,
                   (long long)ms, vs_uptime_s(), mesh ? "mesh" : "graphics", (size_t)desc->VS.BytecodeLength,
                   (size_t)desc->PS.BytecodeLength);
    }
    if (vs_should_log(n) && n >= 256) {
        char st[256];
        pstore_stats(st, sizeof st);
        vs_log("d3d12_xs: graphics PSO sync creates at %.0f s: %ld, %.1f s total, %lld ms max, %ld slow | %s",
               vs_uptime_s(), (long)n, gs_ms / 1000.0, (long long)gs_max, (long)gs_slow, st);
    }
    return hr;
}
/* NVIDIA refuses new pipeline code once the device's code region is full
 * (vkd3d: vr -13, E_OUTOFMEMORY; kernel: "NVRM: ... vaddr < (baseVirtAddr +
 * virtSize) @ dma.c:159"; story-loading 12.29). That is not the pipeline's
 * fault: free room by evicting idle compute pipelines (re-created from the
 * store on their next dispatch) and create it again, asking for more each
 * time, until it succeeds or nothing is left to evict. */
typedef HRESULT (*pso_create_fn)(void *ctx);
static volatile LONG relief_retries, relief_recovered;
static HRESULT create_relieved(HRESULT hr, pso_create_fn create, void *ctx, const char *what, size_t vs, size_t ps) {
    for (int attempt = 1; hr == E_OUTOFMEMORY && attempt <= 4; attempt++) {
        const uint64_t freed = vkx_pipeline_relieve((uint64_t)attempt << 27); /* 128, 256, 384, 512 MiB */
        hr = create(ctx);
        const LONG k = InterlockedIncrement(&relief_retries);
        if (SUCCEEDED(hr)) InterlockedIncrement(&relief_recovered);
        if (k <= 16 || vs_should_log(k))
            vs_log("d3d12_xs: %s PSO creation out of memory: retry %d after freeing %.1f MiB %s (%ld retries, %ld "
                   "recovered; VS/MS %zu B, PS %zu B)", what, attempt, freed / 1048576.0,
                   SUCCEEDED(hr) ? "succeeded" : "failed", (long)k, (long)relief_recovered, vs, ps);
        if (FAILED(hr) && !freed) break; /* nothing left to evict */
    }
    return hr;
}
typedef struct {
    ID3D12Device *device;
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC *g;
    BOOL mesh;
    ID3D12PipelineState **out;
} backend_create_ctx;
static HRESULT backend_create(void *ctx) {
    backend_create_ctx *c = ctx;
    return c->mesh ? create_mesh_pipeline(c->device, c->g, c->out)
                   : ID3D12Device_CreateGraphicsPipelineState(c->device, c->g, &IID_ID3D12PipelineState,
                                                              (void **)c->out);
}
/* Test hook (tests/win d3d12_compute_lru): runs the retry policy against a
 * creation that fails `failures` times with E_OUTOFMEMORY before succeeding. */
static HRESULT fake_create(void *ctx) {
    LONG *left = ctx;
    return (*left)-- > 0 ? E_OUTOFMEMORY : S_OK;
}
__declspec(dllexport) HRESULT WINAPI VispotTestPsoRelief(LONG failures) {
    LONG left = failures;
    return create_relieved(fake_create(&left), fake_create, &left, "test", 0, 0);
}
static HRESULT create_cached_inner(ID3D12Device *device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, BOOL mesh,
                                   ID3D12PipelineState **out) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC g = *desc;
    uint64_t key[2] = {0, 0};
    void *blob = NULL;
    size_t len = 0;
    const BOOL want_store = wants_store(&g, mesh);
    if (pcache_enabled() || want_store) {
        gfx_key(&g, mesh, key);
        if (pcache_enabled()) blob = pcache_load(key, &len);
    }
    static int trace = -1;
    if (trace < 0) trace = GetEnvironmentVariableA("VISPOT_PSTORE_TRACE", NULL, 0) != 0;
    if (trace && want_store) {
        /* Key-stability diagnosis: key, stage hashes and the state hash. */
        uint64_t sk[2], vk[2], pk[2];
        D3D12_GRAPHICS_PIPELINE_STATE_DESC z = g;
        z.VS = z.PS = (D3D12_SHADER_BYTECODE){0};
        gfx_key(&z, mesh, sk);
        pcache_key(vk, &g.VS, 1, NULL, 0);
        pcache_key(pk, &g.PS, 1, NULL, 0);
        {
            static _Thread_local char hex[2 * sizeof(D3D12_GRAPHICS_PIPELINE_STATE_DESC) + 1];
            static volatile LONG once;
            const uint8_t *b = (const uint8_t *)&g;
            if (InterlockedIncrement(&once) <= 40) {
                for (size_t i = 0; i < sizeof g; i++) snprintf(hex + 2 * i, 3, "%02x", b[i]);
                vs_log("d3d12_xs: pstore trace desc %016llx/%zu %s", (unsigned long long)pk[0],
                       (size_t)g.PS.BytecodeLength, hex);
            }
        }
        vs_log("d3d12_xs: pstore trace key %016llx%016llx state %016llx vs %016llx/%zu ps %016llx/%zu",
               (unsigned long long)key[0], (unsigned long long)key[1], (unsigned long long)sk[0],
               (unsigned long long)vk[0], (size_t)g.VS.BytecodeLength, (unsigned long long)pk[0],
               (size_t)g.PS.BytecodeLength);
    }
    ULONGLONG t0 = GetTickCount64();
    HRESULT hr;
    if (blob) {
        g.CachedPSO = (D3D12_CACHED_PIPELINE_STATE){blob, len};
        hr = mesh ? create_mesh_pipeline(device, &g, out)
                  : ID3D12Device_CreateGraphicsPipelineState(device, &g, &IID_ID3D12PipelineState, (void **)out);
        g.CachedPSO = (D3D12_CACHED_PIPELINE_STATE){0};
        pcache_free(blob);
        if (SUCCEEDED(hr)) return hr;
        pcache_reject(key, hr);
        t0 = GetTickCount64();
    }
    if (!in_mesh_worker) title_hold_begin(); /* a synchronous create: the title waits for it */
    pstore_ticket tk;
    const int stored = want_store && pstore_begin(key, &tk);
    if (stored) g.CachedPSO = (D3D12_CACHED_PIPELINE_STATE){&tk.marker, sizeof tk.marker};
    hr = mesh ? create_mesh_pipeline(device, &g, out)
              : ID3D12Device_CreateGraphicsPipelineState(device, &g, &IID_ID3D12PipelineState, (void **)out);
    g.CachedPSO = (D3D12_CACHED_PIPELINE_STATE){0};
    if (stored) {
        pstore_end(key, &tk, hr, GetTickCount64() - t0, !in_mesh_worker);
        if (FAILED(hr)) /* never lose a pipeline to the store: once more without it */
            hr = mesh ? create_mesh_pipeline(device, &g, out)
                      : ID3D12Device_CreateGraphicsPipelineState(device, &g, &IID_ID3D12PipelineState, (void **)out);
    }
    if (hr == E_OUTOFMEMORY) {
        backend_create_ctx bc = {device, &g, mesh, out};
        hr = create_relieved(hr, backend_create, &bc, mesh ? "mesh" : "graphics", (size_t)g.VS.BytecodeLength,
                             (size_t)g.PS.BytecodeLength);
    }
    if (!in_mesh_worker) title_hold_end();
    if (SUCCEEDED(hr) && pcache_enabled()) pcache_store(key, *out, GetTickCount64() - t0);
    return hr;
}

/* Deferred backend compile of a giant mesh pipeline. The job owns the
 * translated bytecode, the hybrid root reference and a device reference. */
typedef struct mesh_job {
    struct mesh_job *next;
    ID3D12Device *device;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC g;
    void *bytecode[2];
    size_t size[2];
    gfx_hybrid hybrid;
    pso_ready_fn ready;
    void *ctx;
    /* The native programs point into an owned corpus record until translation. */
    void *record;
    BOOL record_mapped, native_ps;
    uint32_t rt_uint, rt_sint;
    ULONGLONG queued_at; /* GetTickCount64 */
    volatile LONG priority; /* the title waits for it: urgent host-memory admission */
    /* Identical requests while this job is queued or compiling join it
     * (dkey: native programs + desktop state) instead of compiling again. */
    uint64_t dkey;
    struct mesh_job *hnext;
    struct mesh_follower {
        struct mesh_follower *next;
        pso_ready_fn ready;
        void *ctx;
    } *followers;
} mesh_job;
/* Corpus record (pipeline_cache.c corpus_map): header, then the native MS
 * and PS programs. desc has every pointer and padding byte zeroed. */
typedef struct {
    uint32_t magic, version; /* "VSMJ", 1 */
    uint32_t vs_len, ps_len, native_ps, rt_uint, rt_sint, desc_size;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc;
} mjob_record;
#define MJOB_MAGIC 0x4a4d5356u
#define MESH_ACTIVE_BUCKETS 4096
static mesh_job *mesh_active[MESH_ACTIVE_BUCKETS]; /* queued or compiling, under mesh_q_lock */
static volatile LONG mj_joined;
/* Deferred compile telemetry: queue wait, translation and backend creation
 * times, creation-time histogram, logged every 512 jobs and when the queue
 * drains ("mesh jobs:" lines, with process uptime). */
static volatile LONG mj_done, mj_failed, mj_giant, mj_last_logged;
static volatile LONG mj_hist[6]; /* creation < 10 ms, 100 ms, 1 s, 10 s, 30 s, more */
static volatile LONG64 mj_wait_ms, mj_wait_max, mj_tr_ms, mj_tr_max, mj_cr_ms, mj_cr_max;
static void max64(volatile LONG64 *m, LONG64 v) {
    for (LONG64 o = *m; v > o; o = *m)
        if (InterlockedCompareExchange64(m, v, o) == o) break;
}
static volatile LONG mesh_q_len;
static volatile LONG64 mesh_q_native_bytes[2]; /* private, file-backed */
static void mesh_jobs_log(const char *why) {
    LONG d = mj_done;
    char st[256];
    pstore_stats(st, sizeof st);
    vs_log("d3d12_xs: mesh jobs (%s) at %.0f s: %ld done, %ld failed, %ld queued, %ld giant | wait mean %.0f max %lld ms"
           " | translate mean %.1f max %lld ms | create mean %.1f max %lld ms, <10ms %ld <100ms %ld <1s %ld <10s %ld"
           " <30s %ld >=30s %ld | joined %ld | queued shader bytes %.1f MiB private, %.1f MiB file-backed | %s",
           why, vs_uptime_s(), (long)d, (long)mj_failed, (long)mesh_q_len, (long)mj_giant,
           d ? (double)mj_wait_ms / d : 0.0, (long long)mj_wait_max, d ? (double)mj_tr_ms / d : 0.0,
           (long long)mj_tr_max, d ? (double)mj_cr_ms / d : 0.0, (long long)mj_cr_max, (long)mj_hist[0],
           (long)mj_hist[1], (long)mj_hist[2], (long)mj_hist[3], (long)mj_hist[4], (long)mj_hist[5], (long)mj_joined,
           InterlockedCompareExchange64(&mesh_q_native_bytes[0], 0, 0) / 1048576.0,
           InterlockedCompareExchange64(&mesh_q_native_bytes[1], 0, 0) / 1048576.0, st);
}
static void mesh_jobs_note(LONG64 wait, LONG64 tr, LONG64 cr, BOOL giant, BOOL ok) {
    if (!ok) InterlockedIncrement(&mj_failed);
    if (giant) InterlockedIncrement(&mj_giant);
    InterlockedAdd64(&mj_wait_ms, wait);
    max64(&mj_wait_max, wait);
    InterlockedAdd64(&mj_tr_ms, tr);
    max64(&mj_tr_max, tr);
    InterlockedAdd64(&mj_cr_ms, cr);
    max64(&mj_cr_max, cr);
    InterlockedIncrement(&mj_hist[cr < 10 ? 0 : cr < 100 ? 1 : cr < 1000 ? 2 : cr < 10000 ? 3 : cr < 30000 ? 4 : 5]);
    LONG d = InterlockedIncrement(&mj_done);
    if (d % 512 == 0) mesh_jobs_log("every 512");
    else if (mesh_q_len == 0 && d - mj_last_logged >= 64) {
        InterlockedExchange(&mj_last_logged, d);
        mesh_jobs_log("queue empty");
    }
}
/* FIFO of deferred compiles served by a fixed pool of workers (half the
 * logical processors, VISPOT_MESH_ASYNC_THREADS to override). */
static CRITICAL_SECTION mesh_q_lock;
static CONDITION_VARIABLE mesh_q_cv = CONDITION_VARIABLE_INIT;
static mesh_job *mesh_q_head, *mesh_q_tail;
static void mesh_job_run(mesh_job *j);
static DWORD WINAPI mesh_worker(void *arg) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    in_mesh_worker = 1;
    title_hold_worker();
    for (;;) {
        EnterCriticalSection(&mesh_q_lock);
        while (!mesh_q_head) SleepConditionVariableCS(&mesh_q_cv, &mesh_q_lock, INFINITE);
        mesh_job *j = mesh_q_head;
        mesh_q_head = j->next;
        if (!mesh_q_head) mesh_q_tail = NULL;
        InterlockedAdd64(&mesh_q_native_bytes[j->record_mapped],
                         -(LONG64)(j->g.VS.BytecodeLength + j->g.PS.BytecodeLength));
        InterlockedDecrement(&mesh_q_len);
        LeaveCriticalSection(&mesh_q_lock);
        mesh_job_run(j);
    }
    return 0;
}
static BOOL CALLBACK mesh_pool_init(INIT_ONCE *o, void *p, void **c) {
    InitializeCriticalSection(&mesh_q_lock);
    char e[8];
    DWORD n = GetEnvironmentVariableA("VISPOT_MESH_ASYNC_THREADS", e, sizeof e);
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    int threads = n && n < sizeof e ? atoi(e) : (int)si.dwNumberOfProcessors / 2;
    if (threads < 1) threads = 1;
    for (int i = 0; i < threads; i++) {
        HANDLE t = CreateThread(NULL, 0, mesh_worker, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
    vs_log("d3d12_xs: %d mesh PSO compile workers", threads);
    return TRUE;
}
static INIT_ONCE mesh_pool_once = INIT_ONCE_STATIC_INIT;
static void mesh_job_queue(mesh_job *j) {
    InitOnceExecuteOnce(&mesh_pool_once, mesh_pool_init, NULL, NULL);
    const size_t ms_bytes = j->g.VS.BytecodeLength, ps_bytes = j->g.PS.BytecodeLength;
    j->next = NULL;
    j->queued_at = GetTickCount64();
    EnterCriticalSection(&mesh_q_lock);
    j->hnext = mesh_active[j->dkey % MESH_ACTIVE_BUCKETS];
    mesh_active[j->dkey % MESH_ACTIVE_BUCKETS] = j;
    if (mesh_q_tail) mesh_q_tail->next = j;
    else mesh_q_head = j;
    mesh_q_tail = j;
    InterlockedAdd64(&mesh_q_native_bytes[j->record_mapped], (LONG64)(ms_bytes + ps_bytes));
    LONG n = InterlockedIncrement(&mesh_q_len);
    LeaveCriticalSection(&mesh_q_lock);
    WakeConditionVariable(&mesh_q_cv);
    static volatile LONG queued;
    LONG k = InterlockedIncrement(&queued);
    if (vs_should_log(k))
        vs_log("d3d12_xs: mesh PSO #%ld deferred to the compile workers (native MS %zu B, PS %zu B; %ld queued)",
               (long)k, ms_bytes, ps_bytes, (long)n);
}
/* The backend compiler's memory grows with the module: each giant (> 1 MiB of
 * translated stages) compile held hundreds of MiB of native heap. Eight in
 * parallel pushed the 15 GB host into NVRM out-of-memory during story
 * loading, so at most VISPOT_MESH_GIANT_COMPILES (default 2) run at once;
 * ordinary pipelines are not limited. */
static BOOL mesh_job_matches(const mesh_job *j, const void *ctx) {
    if (j->ctx == ctx) return TRUE;
    for (const struct mesh_follower *f = j->followers; f; f = f->next)
        if (f->ctx == ctx) return TRUE;
    return FALSE;
}
/* The title has bound the pending pipeline of `ctx` and waits for it. A job
 * still queued is unlinked and compiled on the calling thread (like a
 * compute dispatch that steals its queued job); one already compiling is
 * marked urgent for host-memory admission. ctx is compared, never read.
 * Returns TRUE if the job ran here (its ready callback has been called). */
BOOL pso_stream_run_now(void *ctx) {
    InitOnceExecuteOnce(&mesh_pool_once, mesh_pool_init, NULL, NULL);
    mesh_job *stolen = NULL;
    EnterCriticalSection(&mesh_q_lock);
    for (mesh_job *prev = NULL, *j = mesh_q_head; j; prev = j, j = j->next) {
        if (!mesh_job_matches(j, ctx)) continue;
        if (prev) prev->next = j->next;
        else mesh_q_head = j->next;
        if (mesh_q_tail == j) mesh_q_tail = prev;
        j->next = NULL;
        InterlockedAdd64(&mesh_q_native_bytes[j->record_mapped],
                         -(LONG64)(j->g.VS.BytecodeLength + j->g.PS.BytecodeLength));
        InterlockedDecrement(&mesh_q_len);
        stolen = j;
        break;
    }
    if (!stolen)
        for (int b = 0; b < MESH_ACTIVE_BUCKETS; b++)
            for (mesh_job *j = mesh_active[b]; j; j = j->hnext)
                if (mesh_job_matches(j, ctx)) InterlockedExchange(&j->priority, 1);
    LeaveCriticalSection(&mesh_q_lock);
    if (stolen) {
        InterlockedExchange(&stolen->priority, 1);
        static volatile LONG n;
        VS_LOG_ONCE_PER_POW2(n, "d3d12_xs: bound pending mesh PSO compiled on the waiting thread #%ld", n);
        mesh_job_run(stolen);
    }
    return stolen != NULL;
}
void pso_stream_prioritize(void *ctx) {
    InitOnceExecuteOnce(&mesh_pool_once, mesh_pool_init, NULL, NULL);
    BOOL moved = FALSE;
    EnterCriticalSection(&mesh_q_lock);
    for (mesh_job *prev = NULL, *j = mesh_q_head; j; prev = j, j = j->next) {
        if (!mesh_job_matches(j, ctx)) continue;
        InterlockedExchange(&j->priority, 1);
        if (prev) {
            prev->next = j->next;
            if (mesh_q_tail == j) mesh_q_tail = prev;
            j->next = mesh_q_head;
            mesh_q_head = j;
            moved = TRUE;
        }
        break;
    }
    LeaveCriticalSection(&mesh_q_lock);
    static volatile LONG n;
    if (moved) VS_LOG_ONCE_PER_POW2(n, "d3d12_xs: bound pending mesh PSO moved to the queue front #%ld", n);
}

static HRESULT translate_stages(ID3D12Device *device, D3D12_GRAPHICS_PIPELINE_STATE_DESC *g, BOOL native_ps,
                                BOOL mesh, BOOL use_hybrid, uint32_t rt_uint, uint32_t rt_sint,
                                void *bytecode[2], size_t size[2], gfx_hybrid *hybrid, const char **why);

/* Host-memory admission for backend compiles. The driver compiler's heap
 * grows after a compile starts (a giant RDNA2 compute module: ~3 GB over its
 * 30-100 s), so checking available memory only at the start let several
 * giants pass at once and take the host to 240-700 MiB available (run h5h,
 * killed). Each running compile is therefore charged its expected peak,
 * SPIR-V bytes x a per-byte cost, minus what it has already drawn (the drop
 * in MemAvailable since it started). A compile starts only while
 *     MemAvailable - outstanding charges >= floor + its own charge
 * (a compile the title waits for: + half its charge), or when nothing
 * compiles (compiling never stops). The per-byte cost starts at
 * VISPOT_COMPILE_COST_PER_BYTE (default 768: 3 GB for a 4 MiB module, run
 * dc3cold) and follows measurements: a sampler records the lowest MemAvailable
 * while compiles run, and each compile that ran alone updates the cost from
 * its own drop (rising at once, falling slowly). Floor: VISPOT_COMPILE_FLOOR_MIB
 * (default 1536); VISPOT_COMPILE_RESERVE_PCT=0 disables the memory gate. */
#define COMPILE_SLOTS 64
typedef struct {
    BOOL used, solo;
    uint64_t a0, low, charge;
    size_t bytes;
} compile_slot;
static INIT_ONCE compile_once = INIT_ONCE_STATIC_INIT;
static SRWLOCK compile_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE compile_changed = CONDITION_VARIABLE_INIT;
static LONG compiles_running, giants_running, giant_limit, priority_waiters, urgent_running;
static BOOL compile_gate;
static uint64_t compile_floor, cost_per_byte;
static compile_slot compile_slots[COMPILE_SLOTS];
static _Thread_local int compile_urgent;   /* this thread's admitted compile was urgent */
static _Thread_local int compile_slot_ix;  /* 1-based slot of this thread's compile, 0 none */
static volatile LONG64 compile_waits, compile_low_mib = -1, compile_learned;

static uint64_t mem_available(void) {
    MEMORYSTATUSEX m = {.dwLength = sizeof m};
    return GlobalMemoryStatusEx(&m) ? m.ullAvailPhys : 0;
}

/* Lowest MemAvailable per running compile; marks overlapping compiles. */
static DWORD WINAPI compile_sampler(void *arg) {
    (void)arg;
    for (;;) {
        AcquireSRWLockExclusive(&compile_lock);
        while (!compiles_running) SleepConditionVariableSRW(&compile_changed, &compile_lock, INFINITE, 0);
        ReleaseSRWLockExclusive(&compile_lock);
        const uint64_t avail = mem_available();
        AcquireSRWLockExclusive(&compile_lock);
        for (int i = 0; i < COMPILE_SLOTS; i++) {
            compile_slot *c = &compile_slots[i];
            if (!c->used) continue;
            if (avail < c->low) c->low = avail;
            if (compiles_running > 1) c->solo = FALSE;
        }
        const LONG64 mib = (LONG64)(avail >> 20);
        if (compile_low_mib < 0 || mib < compile_low_mib) compile_low_mib = mib;
        ReleaseSRWLockExclusive(&compile_lock);
        Sleep(50);
    }
    return 0;
}

static BOOL CALLBACK compile_init(INIT_ONCE *once, void *arg, void **ctx) {
    (void)once; (void)arg; (void)ctx;
    char e[16];
    DWORD n = GetEnvironmentVariableA("VISPOT_MESH_GIANT_COMPILES", e, sizeof e);
    giant_limit = n && n < sizeof e ? atol(e) : 2;
    if (giant_limit < 1) giant_limit = 1;
    n = GetEnvironmentVariableA("VISPOT_COMPILE_RESERVE_PCT", e, sizeof e);
    compile_gate = !(n == 1 && e[0] == '0');
    n = GetEnvironmentVariableA("VISPOT_COMPILE_FLOOR_MIB", e, sizeof e);
    LONG64 floor_mib = n && n < sizeof e ? _atoi64(e) : 1536;
    compile_floor = (uint64_t)(floor_mib > 0 ? floor_mib : 0) << 20;
    n = GetEnvironmentVariableA("VISPOT_COMPILE_COST_PER_BYTE", e, sizeof e);
    LONG64 cpb = n && n < sizeof e ? _atoi64(e) : 768;
    cost_per_byte = cpb > 0 ? (uint64_t)cpb : 1;
    if (compile_gate) {
        HANDLE t = CreateThread(NULL, 0, compile_sampler, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
    return TRUE;
}

/* Charges of running compiles not yet drawn from MemAvailable. */
static uint64_t compile_outstanding(void) {
    uint64_t out = 0;
    for (int i = 0; i < COMPILE_SLOTS; i++) {
        const compile_slot *c = &compile_slots[i];
        if (!c->used) continue;
        const uint64_t drawn = c->a0 > c->low ? c->a0 - c->low : 0;
        if (c->charge > drawn) out += c->charge - drawn;
    }
    return out;
}

void compile_admit(BOOL giant, size_t bytes, volatile LONG *priority) {
    InitOnceExecuteOnce(&compile_once, compile_init, NULL, NULL);
    AcquireSRWLockExclusive(&compile_lock);
    BOOL urgent = FALSE, waited = FALSE;
    uint64_t avail = 0, charge = 0;
    for (;;) {
        if (!urgent && priority && InterlockedCompareExchange(priority, 0, 0)) {
            urgent = TRUE;
            ++priority_waiters;
        }
        avail = compile_gate ? mem_available() : 0;
        charge = (uint64_t)bytes * cost_per_byte;
        const uint64_t out = compile_outstanding();
        const uint64_t free_after = avail > out ? avail - out : 0;
        /* A compile the title waits for may count half its charge: its
         * first-use compiles otherwise queued behind background giants
         * until presents stopped (run cd1, black from 840 s). */
        const uint64_t need = compile_floor + (urgent ? charge / 2 : charge);
        const BOOL room = !compile_gate || !compiles_running || free_after >= need;
        /* One giant slot beyond the limit is kept for a pipeline the title
         * waits for, so a first use never queues behind background giants. */
        if (room && (!giant || giants_running < giant_limit + (urgent ? 1 : 0)) && (urgent || !priority_waiters))
            break;
        if (!room && !waited) {
            waited = TRUE;
            LONG64 k = InterlockedIncrement64(&compile_waits);
            if (vs_should_log((LONG)k))
                vs_log("d3d12_xs: compile #%lld waits for host memory (%.0f MiB available, %.0f MiB charged to %ld "
                       "running, needs %.0f MiB: floor %.0f + %.0f for %zu KiB SPIR-V%s)",
                       (long long)k, avail / 1048576.0, out / 1048576.0, (long)compiles_running,
                       need / 1048576.0, compile_floor / 1048576.0, (need - compile_floor) / 1048576.0, bytes >> 10,
                       urgent ? ", title waits" : "");
        }
        /* Recheck memory and promotions even when no compile finishes. */
        SleepConditionVariableSRW(&compile_changed, &compile_lock, 20, 0);
    }
    ++compiles_running;
    if (giant) ++giants_running;
    if (urgent) {
        --priority_waiters;
        ++urgent_running;
    }
    compile_urgent = urgent;
    compile_slot_ix = 0;
    if (compile_gate) {
        for (int i = 0; i < COMPILE_SLOTS; i++) compile_slots[i].solo = FALSE; /* overlapped now */
        for (int i = 0; i < COMPILE_SLOTS; i++) {
            if (compile_slots[i].used) continue;
            compile_slots[i] = (compile_slot){TRUE, compiles_running == 1, avail, avail, charge, bytes};
            compile_slot_ix = i + 1;
            break;
        }
    }
    ReleaseSRWLockExclusive(&compile_lock);
    WakeAllConditionVariable(&compile_changed); /* starts the sampler */
}

static void trim_after_compile(void) {
    static volatile LONG64 last_check;
    char mode[2];
    if (!compile_gate || (GetEnvironmentVariableA("VISPOT_NATIVE_HEAP_TRIM", mode, sizeof mode) == 1 &&
                          mode[0] == '0')) return;
    LONG64 now = (LONG64)GetTickCount64();
    LONG64 last = InterlockedCompareExchange64(&last_check, 0, 0);
    if (now - last < 5000 || InterlockedCompareExchange64(&last_check, now, last) != last ||
        mem_available() / 2 >= compile_floor) return;
    HMODULE ux = GetModuleHandleA("vispot_unix.dll");
    BOOL (WINAPI *trim)(void) = ux ? (void *)GetProcAddress(ux, "VispotUnixTrimHeap") : NULL;
    if (trim && trim()) {
        static volatile LONG trims;
        VS_LOG_ONCE_PER_POW2(trims, "d3d12_xs: released free native allocator pages after compile #%ld", trims);
    }
}

void compile_done(BOOL giant) {
    trim_after_compile();
    AcquireSRWLockExclusive(&compile_lock);
    --compiles_running;
    if (giant) --giants_running;
    if (compile_urgent) --urgent_running;
    compile_urgent = 0;
    if (compile_slot_ix) {
        compile_slot *c = &compile_slots[compile_slot_ix - 1];
        /* Learn from compiles that ran alone and were large enough to measure. */
        if (c->solo && c->bytes >= (256u << 10) && c->a0 > c->low) {
            const uint64_t per = (c->a0 - c->low) / c->bytes * 5 / 4; /* +25% margin */
            const uint64_t old = cost_per_byte;
            cost_per_byte = per > old ? per : (3 * old + per) / 4;
            if (cost_per_byte < 1) cost_per_byte = 1;
            LONG64 k = InterlockedIncrement64(&compile_learned);
            if (vs_should_log((LONG)k))
                vs_log("d3d12_xs: compile memory: %zu KiB SPIR-V drew %.0f MiB alone; cost %llu -> %llu B per byte "
                       "(lowest available %lld MiB)", c->bytes >> 10, (c->a0 - c->low) / 1048576.0,
                       (unsigned long long)old, (unsigned long long)cost_per_byte, (long long)compile_low_mib);
        }
        c->used = FALSE;
        compile_slot_ix = 0;
    }
    ReleaseSRWLockExclusive(&compile_lock);
    WakeAllConditionVariable(&compile_changed);
}

static void mesh_job_finish(mesh_job *j, ID3D12PipelineState *pso);
/* Why the job finishing on this thread failed, for its ready callbacks. */
static _Thread_local char mesh_fail_why[160];
const char *pso_stream_failure(void) { return mesh_fail_why[0] ? mesh_fail_why : "unknown"; }
static void mesh_job_run(mesh_job *j) {
    mesh_fail_why[0] = 0;
    const ULONGLONG t_start = GetTickCount64();
    ID3D12PipelineState *pso = NULL;
    if (j->record) {
        /* Translated stages are several times larger than the native
         * programs and thousands of jobs queue during story loading, so
         * translation happens here, right before the backend compile. */
        const char *why = "translation";
        HRESULT hr = translate_stages(j->device, &j->g, j->native_ps, TRUE, TRUE, j->rt_uint, j->rt_sint,
                                      j->bytecode, j->size, &j->hybrid, &why);
        if (j->record_mapped) pcache_free(j->record);
        else HeapFree(GetProcessHeap(), 0, j->record);
        j->record = NULL;
        if (FAILED(hr)) {
            static volatile LONG failed;
            VS_LOG_ONCE_PER_POW2(failed, "d3d12_xs: async mesh PSO not translated #%ld: %s (%#lx)", failed,
                                 why ? why : "?", (unsigned long)hr);
            snprintf(mesh_fail_why, sizeof mesh_fail_why, "not translated: %s (%#lx)", why ? why : "?",
                     (unsigned long)hr);
            ID3D12Device_Release(j->device);
            mesh_jobs_note((LONG64)(t_start - j->queued_at), (LONG64)(GetTickCount64() - t_start), 0, FALSE, FALSE);
            mesh_job_finish(j, NULL);
            return;
        }
    }
    const ULONGLONG t_translated = GetTickCount64();
    /* Host-memory admission and the giant limit apply to cold heavy compiles
     * only: a pipeline-store hit loads a driver binary and holds little
     * memory, so warm boots compile on every worker. (Run pc-base: once host
     * memory fell under the reserve, cold and warm jobs alike ran one at a
     * time and story loading left ~11,700 jobs queued.) */
    const size_t bytes = j->size[0] + j->size[1];
    BOOL warm = FALSE;
    if (bytes >= pstore_min_bytes() && wants_store(&j->g, TRUE)) {
        uint64_t key[2];
        gfx_key(&j->g, TRUE, key);
        warm = pstore_exists(key);
    }
    const BOOL heavy = bytes >= pstore_min_bytes() && !warm;
    BOOL giant = heavy && bytes > (1u << 20);
    if (heavy) compile_admit(giant, bytes, &j->priority);
    const ULONGLONG t_create = GetTickCount64();
    int slot = mesh_begin(&j->g.VS, &j->g.PS);
    HRESULT hr = create_cached(j->device, &j->g, TRUE, &pso);
    mesh_end(slot);
    const LONG64 create_ms = (LONG64)(GetTickCount64() - t_create);
    if (create_ms >= 5000)
        vs_log("d3d12_xs: mesh PSO slow create %lld ms at %.0f s (MS %zu B, PS %zu B, waited %llu ms in queue)",
               (long long)create_ms, vs_uptime_s(), j->size[0], j->size[1],
               (unsigned long long)(t_start - j->queued_at));
    if (SUCCEEDED(hr) && j->hybrid.root) {
        hr = ID3D12PipelineState_SetPrivateDataInterface(pso, &hybrid_root_key, (IUnknown *)j->hybrid.root);
        if (SUCCEEDED(hr)) hr = ID3D12PipelineState_SetPrivateData(pso, &hybrid_data_key, sizeof j->hybrid, &j->hybrid);
    }
    if (FAILED(hr) && pso) {
        ID3D12PipelineState_Release(pso);
        pso = NULL;
    }
    static volatile LONG done, failed;
    if (pso) VS_LOG_ONCE_PER_POW2(done, "d3d12_xs: async mesh PSO #%ld ready (MS %zu B, PS %zu B)", done, j->size[0], j->size[1]);
    else {
        VS_LOG_ONCE_PER_POW2(failed, "d3d12_xs: async mesh PSO failed #%ld: %#lx", failed, (unsigned long)hr);
        snprintf(mesh_fail_why, sizeof mesh_fail_why, "backend create failed (%#lx, MS %zu B, PS %zu B)",
                 (unsigned long)hr, j->size[0], j->size[1]);
    }
    if (j->hybrid.root) ID3D12RootSignature_Release(j->hybrid.root);
    free_vspv(j->bytecode[0], j->size[0]);
    free_vspv(j->bytecode[1], j->size[1]);
    ID3D12Device_Release(j->device);
    if (heavy) compile_done(giant);
    mesh_jobs_note((LONG64)(t_start - j->queued_at), (LONG64)(t_translated - t_start), create_ms, giant, pso != NULL);
    mesh_job_finish(j, pso);
}
/* Delivers the result to the job's requester and every joined request (one
 * reference each), then frees the job. */
static void mesh_job_finish(mesh_job *j, ID3D12PipelineState *pso) {
    EnterCriticalSection(&mesh_q_lock);
    for (mesh_job **pp = &mesh_active[j->dkey % MESH_ACTIVE_BUCKETS]; *pp; pp = &(*pp)->hnext)
        if (*pp == j) {
            *pp = j->hnext;
            break;
        }
    struct mesh_follower *f = j->followers;
    j->followers = NULL;
    LeaveCriticalSection(&mesh_q_lock);
    while (f) {
        struct mesh_follower *n = f->next;
        if (pso) ID3D12PipelineState_AddRef(pso);
        f->ready(f->ctx, pso);
        HeapFree(GetProcessHeap(), 0, f);
        f = n;
    }
    j->ready(j->ctx, pso);
    HeapFree(GetProcessHeap(), 0, j);
}
static BOOL mesh_job_record(mesh_job *j) {
    const size_t vs = j->g.VS.BytecodeLength, ps = j->native_ps ? j->g.PS.BytecodeLength : 0;
    if (vs > UINT32_MAX || ps > UINT32_MAX || vs > SIZE_MAX - sizeof(mjob_record) - ps) return FALSE;
    const size_t len = sizeof(mjob_record) + vs + ps;
    mjob_record *r = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, len);
    if (!r) return FALSE;
    r->magic = MJOB_MAGIC;
    r->version = 1;
    r->vs_len = (uint32_t)vs;
    r->ps_len = (uint32_t)ps;
    r->native_ps = !!j->native_ps;
    r->rt_uint = j->rt_uint;
    r->rt_sint = j->rt_sint;
    r->desc_size = sizeof r->desc;
    const D3D12_GRAPHICS_PIPELINE_STATE_DESC *g = &j->g;
    /* Field by field into the zeroed record: no pointer or padding byte. */
    r->desc.BlendState = g->BlendState;
    r->desc.SampleMask = g->SampleMask;
    r->desc.RasterizerState = g->RasterizerState;
    r->desc.DepthStencilState = g->DepthStencilState;
    r->desc.IBStripCutValue = g->IBStripCutValue;
    r->desc.PrimitiveTopologyType = g->PrimitiveTopologyType;
    r->desc.NumRenderTargets = g->NumRenderTargets;
    memcpy(r->desc.RTVFormats, g->RTVFormats, sizeof g->RTVFormats);
    r->desc.DSVFormat = g->DSVFormat;
    r->desc.SampleDesc = g->SampleDesc;
    r->desc.NodeMask = g->NodeMask;
    r->desc.Flags = g->Flags;
    memcpy(r + 1, g->VS.pShaderBytecode, vs);
    if (ps) memcpy((char *)(r + 1) + vs, g->PS.pShaderBytecode, ps);
    mjob_record *mapped = corpus_map(j->dkey, r, len, sizeof *r);
    if (mapped) {
        HeapFree(GetProcessHeap(), 0, r);
        r = mapped;
    }
    j->record = r;
    j->record_mapped = mapped != NULL;
    const BYTE *native = (const BYTE *)(r + 1);
    j->g.VS = (D3D12_SHADER_BYTECODE){native, vs};
    j->g.PS = (D3D12_SHADER_BYTECODE){ps ? native + vs : NULL, ps};
    return TRUE;
}
/* Joins an identical queued or compiling job; returns 1 if joined. */
static int mesh_job_join(uint64_t dkey, pso_ready_fn ready, void *ctx) {
    InitOnceExecuteOnce(&mesh_pool_once, mesh_pool_init, NULL, NULL);
    struct mesh_follower *f = HeapAlloc(GetProcessHeap(), 0, sizeof *f);
    if (!f) return 0;
    int joined = 0;
    EnterCriticalSection(&mesh_q_lock);
    for (mesh_job *j = mesh_active[dkey % MESH_ACTIVE_BUCKETS]; j; j = j->hnext)
        if (j->dkey == dkey) {
            *f = (struct mesh_follower){j->followers, ready, ctx};
            j->followers = f;
            joined = 1;
            break;
        }
    LeaveCriticalSection(&mesh_q_lock);
    if (!joined) HeapFree(GetProcessHeap(), 0, f);
    else VS_LOG_ONCE_PER_POW2(mj_joined, "d3d12_xs: mesh PSO request #%ld joined an identical pending job", mj_joined);
    return joined;
}
static uint64_t mesh_job_dkey(const D3D12_GRAPHICS_PIPELINE_STATE_DESC *g, BOOL native_ps, uint32_t rt_uint,
                              uint32_t rt_sint) {
    uint64_t key[2];
    gfx_key(g, TRUE, key); /* g carries the native programs here */
    return (key[0] ^ (key[1] * 0x9e3779b97f4a7c15ull)) ^ ((uint64_t)native_ps << 63) ^
           ((uint64_t)rt_uint << 40) ^ ((uint64_t)rt_sint << 48);
}
static size_t mesh_async_bytes(void) {
    static LONG64 v = -1;
    if (v < 0) {
        char e[24];
        DWORD n = GetEnvironmentVariableA("VISPOT_MESH_ASYNC_BYTES", e, sizeof e);
        v = n && n < sizeof e ? _atoi64(e) : 1; /* every mesh pipeline; 0 disables */
    }
    return (size_t)v;
}

static HRESULT create_graphics(ID3D12Device *device, const xbox_gfx_pso *p, ID3D12PipelineState **out,
                               const char **why, pso_ready_fn ready, void *ctx);
HRESULT pso_stream_create_graphics(ID3D12Device *device, const xbox_gfx_pso *p,
                                  ID3D12PipelineState **out, const char **why) {
    return create_graphics(device, p, out, why, NULL, NULL);
}
HRESULT pso_stream_create_graphics_async(ID3D12Device *device, const xbox_gfx_pso *p, ID3D12PipelineState **out,
                                        const char **why, pso_ready_fn ready, void *ctx) {
    return create_graphics(device, p, out, why, ready, ctx);
}
/* Translates the native VS/MS (and PS) of g in place: g->VS/g->PS then
 * point at bytecode[] (free with free_vspv), and for the hybrid ABI
 * g->pRootSignature is the synthesized root in hybrid->root. */
static HRESULT translate_stages(ID3D12Device *device, D3D12_GRAPHICS_PIPELINE_STATE_DESC *g, BOOL native_ps,
                                BOOL mesh, BOOL use_hybrid, uint32_t rt_uint, uint32_t rt_sint,
                                void *bytecode[2], size_t size[2], gfx_hybrid *hybrid, const char **why) {
    HRESULT hr;
    const uint32_t flags = vkx_vspv_flags();
    if (!(flags & 8)) {
        *why = "backend root-data ABI unavailable";
        return E_NOTIMPL;
    }
    InitOnceExecuteOnce(&vspv_once, load_vspv, NULL, NULL);
    if (!translate_vspv || !free_vspv || !last_error) {
        *why = "VSPV translator unavailable";
        return E_NOTIMPL;
    }
    if (use_hybrid) {
        /* vr2_table_bytes: ABI 5 (a DLL without it lacks the graphics sampler-heap records too). */
        if (!translate_hybrid || !hybrid_info || !hybrid_binding || !hybrid_sampler || !hybrid_table_bytes ||
            !hybrid_free) {
            *why = "hybrid translator unavailable";
            return E_NOTIMPL;
        }
        vr2_module *modules[2] = {NULL, NULL};
        bytecode[0] = translate_hybrid(g->VS.pShaderBytecode, g->VS.BytecodeLength, NULL, 0,
            flags, rt_uint, rt_sint, &size[0], &modules[0]);
        if (bytecode[0] && native_ps)
            bytecode[1] = translate_hybrid(g->PS.pShaderBytecode, g->PS.BytecodeLength,
                g->VS.pShaderBytecode, g->VS.BytecodeLength, flags, rt_uint, rt_sint, &size[1], &modules[1]);
        if (!bytecode[0] || (native_ps && !bytecode[1])) {
            *why = last_error();
            hr = E_NOTIMPL;
        } else {
            *why = "hybrid root signature";
            hr = make_hybrid_root(device, modules, hybrid, mesh);
        }
        for (UINT i = 0; i < 2; ++i) if (modules[i]) hybrid_free(modules[i]);
        if (FAILED(hr)) {
            free_vspv(bytecode[0], size[0]);
            free_vspv(bytecode[1], size[1]);
            return hr;
        }
        g->pRootSignature = hybrid->root;
    } else {
        UINT len = 0;
        hr = ID3D12RootSignature_GetPrivateData(g->pRootSignature, &pso_root_blob_key, &len, NULL);
        if (FAILED(hr) || !len) {
            *why = "root signature layout unavailable";
            return E_NOTIMPL;
        }
        void *root = HeapAlloc(GetProcessHeap(), 0, len);
        if (!root) {
            *why = "root signature allocation";
            return E_OUTOFMEMORY;
        }
        hr = ID3D12RootSignature_GetPrivateData(g->pRootSignature, &pso_root_blob_key, &len, root);
        if (SUCCEEDED(hr)) {
            bytecode[0] = translate_vspv(g->VS.pShaderBytecode, g->VS.BytecodeLength, NULL, 0,
                                         root, len, flags, rt_uint, rt_sint, &size[0]);
            if (bytecode[0] && native_ps)
                bytecode[1] = translate_vspv(g->PS.pShaderBytecode, g->PS.BytecodeLength,
                                             g->VS.pShaderBytecode, g->VS.BytecodeLength,
                                             root, len, flags, rt_uint, rt_sint, &size[1]);
        }
        HeapFree(GetProcessHeap(), 0, root);
        if (FAILED(hr) || !bytecode[0] || (native_ps && !bytecode[1])) {
            *why = FAILED(hr) ? "failed to read root signature layout" : last_error();
            free_vspv(bytecode[0], size[0]);
            return FAILED(hr) ? hr : E_NOTIMPL;
        }
    }
    g->VS = (D3D12_SHADER_BYTECODE){bytecode[0], size[0]};
    if (native_ps) g->PS = (D3D12_SHADER_BYTECODE){bytecode[1], size[1]};
    return S_OK;
}

static HRESULT create_graphics(ID3D12Device *device, const xbox_gfx_pso *p, ID3D12PipelineState **out,
                               const char **why, pso_ready_fn ready, void *ctx) {
    char env[4];
    if (GetEnvironmentVariableA("VISPOT_GFX_BACKEND", env, sizeof env) == 1 && env[0] == '0') {
        *why = "graphics backend disabled";
        return E_NOTIMPL;
    }
    if (p->amplification || p->stage[XPSO_DS].BytecodeLength ||
        p->stage[XPSO_HS].BytecodeLength || p->stage[XPSO_GS].BytecodeLength) {
        *why = "amplification, tessellation or geometry stage";
        return E_NOTIMPL;
    }
    char env_mesh[4];
    if (p->mesh && GetEnvironmentVariableA("VISPOT_MESH", env_mesh, sizeof env_mesh) == 1 && env_mesh[0] == '0') {
        *why = "mesh stage (VISPOT_MESH=0)";
        return E_NOTIMPL;
    }
    if (!p->root_signature || !p->stage[XPSO_VS].BytecodeLength || p->num_rts > 8 ||
        p->input_layout.NumElements > D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT) {
        *why = "missing root/VS or invalid attachments/input layout";
        return E_INVALIDARG;
    }

    /* Xbox topology class 19 goes with RECTLIST (0x11) draws, which are
     * expanded to triangle lists at draw time (native_gfx.c). */
    UINT topology_type = p->topology_type == 19 || p->mesh ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE : p->topology_type;
    if (topology_type < D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT ||
        topology_type > D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE) {
        static _Thread_local char buf[96];
        snprintf(buf, sizeof buf, "unsupported graphics topology class %u (IL %u, PS %zu B)", p->topology_type,
                 p->input_layout.NumElements, (size_t)p->stage[XPSO_PS].BytecodeLength);
        *why = buf;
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
    g.PrimitiveTopologyType = (D3D12_PRIMITIVE_TOPOLOGY_TYPE)topology_type;
    if (GetEnvironmentVariableA("VISPOT_GFX_NO_DEPTH", NULL, 0)) {
        /* A/B debugging (black UI): no depth or stencil test in any translated PSO. */
        g.DepthStencilState.DepthEnable = FALSE;
        g.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        g.DepthStencilState.StencilEnable = FALSE;
    }
    if (p->mesh) {
        /* Mesh programs fetch their own vertices; only the hybrid ABI lowers them. */
        g.InputLayout = (D3D12_INPUT_LAYOUT_DESC){0};
        if (!native_vs || (GetEnvironmentVariableA("VISPOT_GFX_BACKEND", env, sizeof env) == 1 && env[0] == '1')) {
            *why = "mesh stage needs the native hybrid path";
            return E_NOTIMPL;
        }
    }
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
    gfx_hybrid hybrid = {0};
    BOOL use_hybrid = !(GetEnvironmentVariableA("VISPOT_GFX_BACKEND", env, sizeof env) == 1 && env[0] == '1');
    if (native_vs && p->mesh && ready && use_hybrid && mesh_async_bytes()) {
        /* Minutes-long backend compiles of giant translated mesh programs
         * must not hold the title's PSO workers (story loading waits on
         * them): translate and compile on a worker; draws with it are
         * skipped meanwhile. The job keeps only the native programs: story
         * loading queues thousands of jobs, and holding their translated
         * stages exhausted host memory. */
        InitOnceExecuteOnce(&vspv_once, load_vspv, NULL, NULL);
        if (!(vkx_vspv_flags() & 8)) {
            *why = "backend root-data ABI unavailable";
            return E_NOTIMPL;
        }
        if (!translate_vspv || !free_vspv || !last_error || !translate_hybrid || !hybrid_info ||
            !hybrid_binding || !hybrid_sampler || !hybrid_free) {
            *why = "hybrid translator unavailable";
            return E_NOTIMPL;
        }
        D3D12_GRAPHICS_PIPELINE_STATE_DESC kd = g;
        kd.pRootSignature = NULL;
        kd.InputLayout = (D3D12_INPUT_LAYOUT_DESC){0};
        if (!native_ps) kd.PS = (D3D12_SHADER_BYTECODE){0};
        const uint64_t dkey = mesh_job_dkey(&kd, native_ps, rt_uint, rt_sint);
        if (mesh_job_join(dkey, ready, ctx)) {
            *out = NULL;
            *why = "deferred (joined)";
            return S_FALSE;
        }
        mesh_job *j = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *j);
        if (!j) {
            *why = "deferred mesh job allocation";
            return E_OUTOFMEMORY;
        }
        j->device = device;
        j->g = kd;
        j->native_ps = native_ps;
        j->rt_uint = rt_uint;
        j->rt_sint = rt_sint;
        j->ready = ready;
        j->ctx = ctx;
        j->dkey = dkey;
        /* Persist the input at request time and keep queued bytes file-backed
         * when possible. A missing or stale corpus entry falls back to RAM. */
        if (!mesh_job_record(j)) {
            HeapFree(GetProcessHeap(), 0, j);
            *why = "deferred mesh shader allocation";
            return E_OUTOFMEMORY;
        }
        ID3D12Device_AddRef(device);
        mesh_job_queue(j);
        *out = NULL;
        *why = "deferred";
        return S_FALSE; /* the job owns its programs and, later, the hybrid root */
    }
    if (native_vs) {
        hr = translate_stages(device, &g, native_ps, p->mesh, use_hybrid, rt_uint, rt_sint, bytecode, size,
                              &hybrid, why);
        if (FAILED(hr)) return hr;
    }
    if (p->mesh) {
        *why = "backend CreatePipelineState (mesh)";
        int slot = mesh_begin(&g.VS, &g.PS);
        hr = create_cached(device, &g, TRUE, out);
        mesh_end(slot);
        static volatile LONG ok, failed;
        if (SUCCEEDED(hr))
            VS_LOG_ONCE_PER_POW2(ok, "d3d12_xs: mesh PSO #%ld created (MS %zu B, PS %zu B, %u RTs)", ok,
                                 (size_t)g.VS.BytecodeLength, (size_t)g.PS.BytecodeLength, g.NumRenderTargets);
        else
            VS_LOG_ONCE_PER_POW2(failed, "d3d12_xs: mesh PSO creation failed #%ld: %#lx", failed, (unsigned long)hr);
    } else {
        *why = "backend CreateGraphicsPipelineState";
        hr = create_cached(device, &g, FALSE, out);
    }
    if (SUCCEEDED(hr) && g.InputLayout.NumElements && g.InputLayout.NumElements <= 16) {
        /* For RECTLIST expansion at draw time (native_gfx.c). */
        ngfx_rect_attr a[16];
        UINT n = 0;
        for (UINT i = 0; i < g.InputLayout.NumElements; ++i) {
            const D3D12_INPUT_ELEMENT_DESC *e = &g.InputLayout.pInputElementDescs[i];
            if (e->InputSlotClass != D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA || e->AlignedByteOffset == UINT_MAX) {
                n = 0;
                break;
            }
            a[n++] = (ngfx_rect_attr){e->Format, e->AlignedByteOffset, e->InputSlot};
        }
        if (n) ID3D12PipelineState_SetPrivateData(*out, &ngfx_rect_layout_key, n * sizeof *a, a);
    }
    if (hybrid.root) {
        if (SUCCEEDED(hr)) {
            *why = "hybrid PSO metadata";
            hr = ID3D12PipelineState_SetPrivateDataInterface(*out, &hybrid_root_key, (IUnknown *)hybrid.root);
            if (SUCCEEDED(hr)) hr = ID3D12PipelineState_SetPrivateData(*out, &hybrid_data_key, sizeof hybrid, &hybrid);
            if (FAILED(hr)) {
                ID3D12PipelineState_Release(*out);
                *out = NULL;
            }
        }
        ID3D12RootSignature_Release(hybrid.root);
    }
    if (native_vs) {
        free_vspv(bytecode[0], size[0]);
        free_vspv(bytecode[1], size[1]);
    }
    return hr;
}

/* ---- offline precompile (`vispot precompile`, VispotPrecompileMesh) -----
 * Compiles every corpus record into the pipeline store, outside the title:
 * translate, key, skip when stored, else create through the store. Workers
 * default to the logical processor count; cold heavy compiles pass the same
 * host-memory admission as in the title (VISPOT_COMPILE_RESERVE_PCT). */
typedef struct {
    ID3D12Device *device;
    char (*paths)[MAX_PATH + 64];
    LONG n;
    volatile LONG next, done, present, compiled, failed, untranslated;
    volatile LONG64 compile_ms;
    ULONGLONG t0;
    BOOL no_store; /* VISPOT_PRECOMPILE_NOSTORE=1: create every record without the store */
    char spv_dir[MAX_PATH]; /* VISPOT_PRECOMPILE_SPV=<dir>: translated stages of failures */
} precompile_ctx;
/* Diagnostics: writes the translated MS/PS of a failing record to
 * <dir>/<record>-{ms,ps}.spv (game-derived: under .cache only). */
static void precompile_dump(const precompile_ctx *c, const char *path, const void *const bc[2], const size_t sz[2]) {
    if (!c->spv_dir[0]) return;
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    for (int i = 0; i < 2; i++) {
        if (!bc[i] || !sz[i]) continue;
        char out[MAX_PATH + 96];
        snprintf(out, sizeof out, "%s/%.16s-%s.spv", c->spv_dir, base, i ? "ps" : "ms");
        HANDLE f = CreateFileA(out, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        DWORD w = 0;
        if (f != INVALID_HANDLE_VALUE) {
            WriteFile(f, bc[i], (DWORD)sz[i], &w, NULL);
            CloseHandle(f);
        }
    }
}
static int precompile_one(precompile_ctx *c, const char *path) {
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return -1;
    LARGE_INTEGER size;
    BYTE *buf = NULL;
    DWORD got = 0;
    if (GetFileSizeEx(f, &size) && size.QuadPart >= (LONGLONG)sizeof(mjob_record) && size.QuadPart < (1 << 26))
        buf = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)size.QuadPart);
    BOOL ok = buf && ReadFile(f, buf, (DWORD)size.QuadPart, &got, NULL) && got == (DWORD)size.QuadPart;
    CloseHandle(f);
    const mjob_record *r = (const mjob_record *)buf;
    if (!ok || r->magic != MJOB_MAGIC || r->version != 1 || r->desc_size != sizeof r->desc ||
        sizeof *r + (uint64_t)r->vs_len + r->ps_len != (uint64_t)got) {
        if (buf) HeapFree(GetProcessHeap(), 0, buf);
        return -1;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC g = r->desc;
    g.VS = (D3D12_SHADER_BYTECODE){buf + sizeof *r, r->vs_len};
    g.PS = (D3D12_SHADER_BYTECODE){r->ps_len ? buf + sizeof *r + r->vs_len : NULL, r->ps_len};
    void *bytecode[2] = {NULL, NULL};
    size_t sz[2] = {0, 0};
    gfx_hybrid hybrid = {0};
    const char *why = "translation";
    HRESULT hr = translate_stages(c->device, &g, r->native_ps, TRUE, TRUE, r->rt_uint, r->rt_sint, bytecode, sz,
                                  &hybrid, &why);
    int rc;
    if (FAILED(hr)) {
        InterlockedIncrement(&c->untranslated);
        rc = 0; /* the title logs the same failure and skips nothing it could draw */
    } else {
        uint64_t key[2];
        gfx_key(&g, TRUE, key);
        if (c->no_store) {
            ULONGLONG t = GetTickCount64();
            ID3D12PipelineState *pso = NULL;
            hr = create_mesh_pipeline(c->device, &g, &pso);
            InterlockedAdd64(&c->compile_ms, (LONG64)(GetTickCount64() - t));
            if (pso) ID3D12PipelineState_Release(pso);
            InterlockedIncrement(SUCCEEDED(hr) ? &c->compiled : &c->failed);
            rc = SUCCEEDED(hr) ? 0 : -1;
        } else if (pstore_exists(key)) {
            InterlockedIncrement(&c->present);
            rc = 0;
        } else {
            const size_t bytes = sz[0] + sz[1];
            const BOOL heavy = bytes >= pstore_min_bytes();
            const BOOL giant = bytes > (1u << 20);
            if (heavy) compile_admit(giant, bytes, NULL);
            ULONGLONG t = GetTickCount64();
            ID3D12PipelineState *pso = NULL;
            hr = create_cached(c->device, &g, TRUE, &pso);
            InterlockedAdd64(&c->compile_ms, (LONG64)(GetTickCount64() - t));
            if (heavy) compile_done(giant);
            if (pso) ID3D12PipelineState_Release(pso);
            InterlockedIncrement(SUCCEEDED(hr) ? &c->compiled : &c->failed);
            rc = SUCCEEDED(hr) ? 0 : -1;
        }
        if (rc) {
            vs_log("vispot precompile: FAILED %s: %#lx (MS %zu B, PS %zu B)", path, (unsigned long)hr, sz[0], sz[1]);
            precompile_dump(c, path, (const void *const[]){bytecode[0], bytecode[1]}, sz);
        }
        if (hybrid.root) ID3D12RootSignature_Release(hybrid.root);
        free_vspv(bytecode[0], sz[0]);
        free_vspv(bytecode[1], sz[1]);
    }
    HeapFree(GetProcessHeap(), 0, buf);
    return rc;
}
static void precompile_progress(precompile_ctx *c, const char *what) {
    char st[256];
    pstore_stats(st, sizeof st);
    vs_log("vispot precompile: %s %ld/%ld records in %.0f s: %ld already stored, %ld compiled (%.0f ms mean), %ld "
           "failed, %ld untranslated | %s", what, (long)c->done, (long)c->n, (GetTickCount64() - c->t0) / 1000.0,
           (long)c->present, (long)c->compiled, c->compiled ? (double)c->compile_ms / c->compiled : 0.0,
           (long)c->failed, (long)c->untranslated, st);
}
static DWORD WINAPI precompile_worker(void *arg) {
    precompile_ctx *c = arg;
    in_mesh_worker = 1;
    for (LONG i; (i = InterlockedIncrement(&c->next) - 1) < c->n;) {
        precompile_one(c, c->paths[i]);
        if (InterlockedIncrement(&c->done) % 256 == 0) precompile_progress(c, "progress");
    }
    return 0;
}
int pso_stream_precompile(ID3D12Device *device, int threads) {
    const char *dir = corpus_dir();
    if (!dir[0] || !pstore_enabled()) {
        vs_log("vispot precompile: corpus or pipeline store unavailable");
        return -1;
    }
    InitOnceExecuteOnce(&vspv_once, load_vspv, NULL, NULL);
    precompile_ctx c = {.device = device, .t0 = GetTickCount64()};
    const DWORD enum_error = corpus_collect(".mjob", &c.paths, &c.n);
    if (enum_error != ERROR_SUCCESS) {
        vs_log("vispot precompile: cannot enumerate corpus (Win32 error %lu)", (unsigned long)enum_error);
        return -1;
    }
    /* VISPOT_PRECOMPILE_RECORDS=<file>: only the records whose names (dkey,
     * one per line) the file lists (diagnosing a set of failing pipelines). */
    char lpath[MAX_PATH], e[8];
    if (GetEnvironmentVariableA("VISPOT_PRECOMPILE_RECORDS", lpath, sizeof lpath) - 1u < sizeof lpath - 1) {
        HANDLE f = CreateFileA(lpath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        LARGE_INTEGER size = {0};
        char *list = NULL;
        DWORD got = 0;
        if (f != INVALID_HANDLE_VALUE && GetFileSizeEx(f, &size) && size.QuadPart < (1 << 24) &&
            (list = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (SIZE_T)size.QuadPart + 1)))
            ReadFile(f, list, (DWORD)size.QuadPart, &got, NULL);
        if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
        LONG kept = 0;
        for (LONG i = 0; list && i < c.n; i++) {
            const char *base = strrchr(c.paths[i], '/');
            base = base ? base + 1 : c.paths[i];
            char k[17] = {0};
            if (strlen(base) >= 16 && (memcpy(k, base, 16), strstr(list, k)))
                memmove(c.paths[kept++], c.paths[i], sizeof *c.paths);
        }
        vs_log("vispot precompile: %ld of %ld records listed in %s", (long)kept, (long)c.n, lpath);
        c.n = kept;
        if (list) HeapFree(GetProcessHeap(), 0, list);
    }
    c.no_store = GetEnvironmentVariableA("VISPOT_PRECOMPILE_NOSTORE", e, sizeof e) == 1 && e[0] == '1';
    if (GetEnvironmentVariableA("VISPOT_PRECOMPILE_SPV", c.spv_dir, sizeof c.spv_dir) >= sizeof c.spv_dir)
        c.spv_dir[0] = 0;
    if (threads < 1) {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        threads = (int)si.dwNumberOfProcessors;
    }
    if (threads > 64) threads = 64;
    vs_log("vispot precompile: %ld corpus records in %s, %d workers", (long)c.n, dir, threads);
    HANDLE t[64];
    int nt = 0;
    for (int i = 0; i < threads; i++)
        if ((t[nt] = CreateThread(NULL, 0, precompile_worker, &c, 0, NULL))) nt++;
    for (int i = 0; i < nt; i++) {
        WaitForSingleObject(t[i], INFINITE);
        CloseHandle(t[i]);
    }
    precompile_progress(&c, "done");
    if (c.paths) HeapFree(GetProcessHeap(), 0, c.paths);
    return (int)c.failed;
}
