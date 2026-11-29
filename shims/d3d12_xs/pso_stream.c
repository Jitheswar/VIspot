/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Decoder for the title's slot-86 graphics PSO stream (analysis/pso-stream.md). */
#define COBJMACROS
#include <windows.h>
#include <stdio.h>
#include <string.h>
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
            if (b.sgpr >= GFX_USER_WORDS || b.param >= 64) return E_INVALIDARG;
            gfx_sgpr *slot = &data->stage[stage][b.sgpr];
            if (slot->kind_plus_one && slot->root_param != b.param) return E_NOTIMPL;
            slot->root_param = b.param;
            slot->kind_plus_one = b.kind + 1;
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
static HRESULT create_cached(ID3D12Device *device, const D3D12_GRAPHICS_PIPELINE_STATE_DESC *desc, BOOL mesh,
                             ID3D12PipelineState **out) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC g = *desc;
    uint64_t key[2] = {0, 0};
    void *blob = NULL;
    size_t len = 0;
    if (pcache_enabled()) {
        /* State bytes: the desc with pointers cleared, then the input layout. */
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
        st.d.StreamOutput = (D3D12_STREAM_OUTPUT_DESC){0};
        st.d.InputLayout.pInputElementDescs = NULL;
        st.d.CachedPSO = (D3D12_CACHED_PIPELINE_STATE){0};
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
        blob = pcache_load(key, &len);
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
    hr = mesh ? create_mesh_pipeline(device, &g, out)
              : ID3D12Device_CreateGraphicsPipelineState(device, &g, &IID_ID3D12PipelineState, (void **)out);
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
    /* Deferred translation: copies of the native MS and PS programs (one
     * block; g.VS/g.PS point into it until the worker translates them). */
    void *native;
    BOOL native_ps;
    uint32_t rt_uint, rt_sint;
} mesh_job;
/* FIFO of deferred compiles served by a fixed pool of workers (half the
 * logical processors, VISPOT_MESH_ASYNC_THREADS to override). */
static CRITICAL_SECTION mesh_q_lock;
static CONDITION_VARIABLE mesh_q_cv = CONDITION_VARIABLE_INIT;
static mesh_job *mesh_q_head, *mesh_q_tail;
static volatile LONG mesh_q_len;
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
        LeaveCriticalSection(&mesh_q_lock);
        InterlockedDecrement(&mesh_q_len);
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
    j->next = NULL;
    EnterCriticalSection(&mesh_q_lock);
    if (mesh_q_tail) mesh_q_tail->next = j;
    else mesh_q_head = j;
    mesh_q_tail = j;
    LeaveCriticalSection(&mesh_q_lock);
    LONG n = InterlockedIncrement(&mesh_q_len);
    WakeConditionVariable(&mesh_q_cv);
    static volatile LONG queued;
    LONG k = InterlockedIncrement(&queued);
    if (vs_should_log(k))
        vs_log("d3d12_xs: mesh PSO #%ld deferred to the compile workers (native MS %zu B, PS %zu B; %ld queued)",
               (long)k, (size_t)j->g.VS.BytecodeLength, (size_t)j->g.PS.BytecodeLength, (long)n);
}
/* The backend compiler's memory grows with the module: each giant (> 1 MiB of
 * translated stages) compile held hundreds of MiB of native heap. Eight in
 * parallel pushed the 15 GB host into NVRM out-of-memory during story
 * loading, so at most VISPOT_MESH_GIANT_COMPILES (default 2) run at once;
 * ordinary pipelines are not limited. */
static HANDLE giant_slots;
static BOOL CALLBACK giant_init(INIT_ONCE *o, void *p, void **c) {
    char e[8];
    DWORD n = GetEnvironmentVariableA("VISPOT_MESH_GIANT_COMPILES", e, sizeof e);
    LONG k = n && n < sizeof e ? atol(e) : 2;
    if (k < 1) k = 1;
    giant_slots = CreateSemaphoreA(NULL, k, k, NULL);
    return TRUE;
}
/* Moves a still-queued job to the front of the queue: the title has bound
 * its pending pipeline, so draws wait on it. ctx is compared, never read. */
void pso_stream_prioritize(void *ctx) {
    InitOnceExecuteOnce(&mesh_pool_once, mesh_pool_init, NULL, NULL);
    BOOL moved = FALSE;
    EnterCriticalSection(&mesh_q_lock);
    for (mesh_job *prev = NULL, *j = mesh_q_head; j; prev = j, j = j->next) {
        if (j->ctx != ctx) continue;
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

/* Host-memory admission for backend compiles: each one (translation plus the
 * driver compiler) holds native heap while it runs, and thousands queue in
 * story loading on ncpu/2 workers; in run g2 that took the game's anonymous
 * RSS from 5.3 to 7.3 GB in 30 s with 2.3 GB left on the host. A worker starts
 * only while host available memory stays above a reserve, unless no compile
 * runs at all (so compiling never stops). Reserve: VISPOT_COMPILE_RESERVE_PCT
 * (default 20) % of host memory; 0 disables. */
static volatile LONG compiles_running;
static volatile LONG64 compile_waits;
static void compile_admit(void) {
    static int pct = -1;
    static uint64_t reserve;
    if (pct < 0) {
        char e[8];
        DWORD n = GetEnvironmentVariableA("VISPOT_COMPILE_RESERVE_PCT", e, sizeof e);
        int v = n && n < sizeof e ? atoi(e) : 20;
        MEMORYSTATUSEX m = {.dwLength = sizeof m};
        if (GlobalMemoryStatusEx(&m)) reserve = m.ullTotalPhys / 100 * (uint64_t)(v > 0 ? v : 0);
        pct = v;
    }
    BOOL waited = FALSE;
    for (;;) {
        LONG c = compiles_running;
        MEMORYSTATUSEX m = {.dwLength = sizeof m};
        BOOL room = !pct || !reserve || c == 0 || (GlobalMemoryStatusEx(&m) && m.ullAvailPhys > reserve);
        if (room) {
            if (InterlockedCompareExchange(&compiles_running, c + 1, c) == c) break;
            continue;
        }
        if (!waited) {
            waited = TRUE;
            LONG64 k = InterlockedIncrement64(&compile_waits);
            if (vs_should_log((LONG)k))
                vs_log("d3d12_xs: compile #%lld waits for host memory (%.0f MiB available, reserve %.0f MiB, %ld "
                       "compiling)", (long long)k, m.ullAvailPhys / 1048576.0, reserve / 1048576.0, (long)c);
        }
        Sleep(20);
    }
}
static void compile_done(void) { InterlockedDecrement(&compiles_running); }

static void mesh_job_run(mesh_job *j) {
    compile_admit();
    ID3D12PipelineState *pso = NULL;
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(&once, giant_init, NULL, NULL);
    if (j->native) {
        /* Translated stages are several times larger than the native
         * programs and thousands of jobs queue during story loading, so
         * translation happens here, right before the backend compile. */
        const char *why = "translation";
        HRESULT hr = translate_stages(j->device, &j->g, j->native_ps, TRUE, TRUE, j->rt_uint, j->rt_sint,
                                      j->bytecode, j->size, &j->hybrid, &why);
        HeapFree(GetProcessHeap(), 0, j->native);
        j->native = NULL;
        if (FAILED(hr)) {
            static volatile LONG failed;
            VS_LOG_ONCE_PER_POW2(failed, "d3d12_xs: async mesh PSO not translated #%ld: %s (%#lx)", failed,
                                 why ? why : "?", (unsigned long)hr);
            ID3D12Device_Release(j->device);
            compile_done();
            j->ready(j->ctx, NULL);
            HeapFree(GetProcessHeap(), 0, j);
            return;
        }
    }
    BOOL giant = j->size[0] + j->size[1] > (1u << 20) && giant_slots;
    if (giant) WaitForSingleObject(giant_slots, INFINITE);
    int slot = mesh_begin(&j->g.VS, &j->g.PS);
    HRESULT hr = create_cached(j->device, &j->g, TRUE, &pso);
    mesh_end(slot);
    if (giant) ReleaseSemaphore(giant_slots, 1, NULL);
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
    else VS_LOG_ONCE_PER_POW2(failed, "d3d12_xs: async mesh PSO failed #%ld: %#lx", failed, (unsigned long)hr);
    if (j->hybrid.root) ID3D12RootSignature_Release(j->hybrid.root);
    free_vspv(j->bytecode[0], j->size[0]);
    free_vspv(j->bytecode[1], j->size[1]);
    ID3D12Device_Release(j->device);
    compile_done();
    j->ready(j->ctx, pso);
    HeapFree(GetProcessHeap(), 0, j);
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
        if (!translate_hybrid || !hybrid_info || !hybrid_binding || !hybrid_sampler || !hybrid_free) {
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
        size_t vs_len = g.VS.BytecodeLength, ps_len = native_ps ? g.PS.BytecodeLength : 0;
        mesh_job *j = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *j);
        BYTE *native = j ? HeapAlloc(GetProcessHeap(), 0, vs_len + ps_len) : NULL;
        if (!native) {
            if (j) HeapFree(GetProcessHeap(), 0, j);
            *why = "deferred mesh job allocation";
            return E_OUTOFMEMORY;
        }
        memcpy(native, g.VS.pShaderBytecode, vs_len);
        if (ps_len) memcpy(native + vs_len, g.PS.pShaderBytecode, ps_len);
        j->device = device;
        j->g = g;
        j->g.pRootSignature = NULL; /* replaced by the synthesized hybrid root */
        j->g.VS = (D3D12_SHADER_BYTECODE){native, vs_len};
        j->g.PS = (D3D12_SHADER_BYTECODE){ps_len ? native + vs_len : NULL, ps_len};
        j->g.InputLayout = (D3D12_INPUT_LAYOUT_DESC){0}; /* mesh: no vertex input */
        j->native = native;
        j->native_ps = native_ps;
        j->rt_uint = rt_uint;
        j->rt_sint = rt_sint;
        j->ready = ready;
        j->ctx = ctx;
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
