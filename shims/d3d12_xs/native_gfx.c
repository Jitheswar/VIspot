/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Xbox-native graphics PSOs (device +0x1c8, slot 57; analysis/native-pso.md).
 *
 * The descriptor references resident ISA. Its stage programs are the same
 * programs as shaders.rpf containers (same hash-prologue digest), so the
 * DXBC is looked up by digest (vispot_rdna2.dll title index, read-only) and
 * translated by the slot-86 hybrid path (pso_stream_create_graphics). State
 * comes from the descriptor's blocks: input layout from the interface block,
 * blend from CB_BLEND*_CONTROL in the register block; raster/depth use safe
 * defaults (no cull, depth off). Render-target formats are not part of the
 * descriptor, so backend pipelines are created at draw time per format set. */
#define COBJMACROS
#include "vispot_shim.h"
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "pso_stream.h"
#include "d3d12_xs_internal.h"
#include "native_gfx.h"

#define NG_VARIANTS 4
typedef struct {
    uint64_t q[13];
    /* Creation-time copies: the blocks the descriptor points to are reused
     * by the title after the call (the code itself stays resident). */
    uint8_t state[0x200], iface[0xbc];
    uint32_t state_len;
    uint8_t digest[2][16]; /* [0] VS, [1] PS */
    int has[2];
    volatile LONG prepared; /* 0 not yet, 1 ok, -1 failed */
    SRWLOCK lk;
    char why[192];
    void *dxbc[2];          /* [0] VS, [1] PS (vr2 allocations) */
    size_t dxbc_len[2];
    D3D12_INPUT_ELEMENT_DESC el[16];
    char names[16][32];
    UINT nel;
    D3D12_BLEND_DESC blend;
    struct { uint64_t key; ID3D12PipelineState *pso; char why[160]; } var[NG_VARIANTS];
    UINT nvar;
} ngfx;

static ngfx **ng; /* by placeholder serial */
static ID3D12Device *ng_dev;

static struct {
    int64_t (*open)(const char *);
    uint8_t *(*dxbc)(const uint8_t *, size_t *);
    void (*free_vspv)(uint8_t *, size_t);
    const char *(*last_error)(void);
} vr2t;
static INIT_ONCE vr2t_once = INIT_ONCE_STATIC_INIT;
static int64_t title_count = -1;

static BOOL CALLBACK vr2t_init(INIT_ONCE *o, void *p, void **c) {
    HMODULE dll = LoadLibraryA("vispot_rdna2.dll");
    if (!dll) return TRUE;
    vr2t.open = (void *)GetProcAddress(dll, "vr2_title_open");
    vr2t.dxbc = (void *)GetProcAddress(dll, "vr2_title_dxbc");
    vr2t.free_vspv = (void *)GetProcAddress(dll, "vr2_free_vspv");
    vr2t.last_error = (void *)GetProcAddress(dll, "vr2_last_error");
    if (!vr2t.open || !vr2t.dxbc || !vr2t.free_vspv || !vr2t.last_error) return TRUE;
    /* The title's package root (G:) holds shaders.rpf next to the exe. */
    char path[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, path, sizeof path);
    char *slash = n && n < sizeof path ? strrchr(path, '\\') : NULL;
    if (!slash || (size_t)(slash - path) + 13 >= sizeof path) return TRUE;
    strcpy(slash + 1, "shaders.rpf");
    DWORD t = GetTickCount();
    title_count = vr2t.open(path);
    vs_log("d3d12_xs: title shader index %s: %lld digests (%lu ms)", path, (long long)title_count,
           (unsigned long)(GetTickCount() - t));
    return TRUE;
}

int ngfx_code_digest(uint64_t va, uint64_t len, uint8_t d[16]) {
    if (!va || len < 36) return 0;
    const uint32_t *w = (const uint32_t *)(uintptr_t)va;
    for (int h = 0; h < 2; h++) {
        uint32_t w0 = w[3 * h], w1 = w[3 * h + 1], w2 = w[3 * h + 2];
        if (w0 >> 16 != 0xd580) return 0;
        d[8 * h] = (uint8_t)w0;
        d[8 * h + 1] = (uint8_t)(w0 >> 8);
        d[8 * h + 2] = (uint8_t)w1;
        d[8 * h + 3] = (uint8_t)(w1 >> 9);
        memcpy(d + 8 * h + 4, &w2, 4);
    }
    return 1;
}

void ngfx_record(ID3D12Device *dev, uint32_t serial, const uint64_t q[13]) {
    if (serial >= NGFX_MAX) return;
    if (!ng) {
        void *m = VirtualAlloc(NULL, sizeof(ngfx *) * NGFX_MAX, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (InterlockedCompareExchangePointer((void **)&ng, m, NULL)) VirtualFree(m, 0, MEM_RELEASE);
    }
    ngfx *g = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *g);
    if (!ng || !g) return;
    memcpy(g->q, q, sizeof g->q);
    if (q[1] && q[2] && q[2] <= sizeof g->state) {
        memcpy(g->state, (const void *)(uintptr_t)q[1], (size_t)q[2]);
        g->state_len = (uint32_t)q[2];
    }
    if (q[3] && q[4] == sizeof g->iface) memcpy(g->iface, (const void *)(uintptr_t)q[3], sizeof g->iface);
    /* q[9..10] VS code, q[5..6] PS code (analysis/native-pso.md). */
    g->has[0] = q[9] && q[10] && ngfx_code_digest(q[9], q[10], g->digest[0]);
    g->has[1] = q[5] && q[6] && ngfx_code_digest(q[5], q[6], g->digest[1]);
    InitializeSRWLock(&g->lk);
    ng_dev = dev;
    ng[serial] = g;
}

const uint64_t *ngfx_desc(uint32_t serial) { return ng && serial < NGFX_MAX && ng[serial] ? ng[serial]->q : NULL; }

/* AMD CB_BLEND_CONTROL factor/function -> D3D12. */
static D3D12_BLEND blend_factor(uint32_t f, int alpha) {
    static const D3D12_BLEND map[21] = {
        D3D12_BLEND_ZERO, D3D12_BLEND_ONE, D3D12_BLEND_SRC_COLOR, D3D12_BLEND_INV_SRC_COLOR, D3D12_BLEND_SRC_ALPHA,
        D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_DEST_ALPHA, D3D12_BLEND_INV_DEST_ALPHA, D3D12_BLEND_DEST_COLOR,
        D3D12_BLEND_INV_DEST_COLOR, D3D12_BLEND_SRC_ALPHA_SAT, D3D12_BLEND_ONE, D3D12_BLEND_ONE,
        D3D12_BLEND_BLEND_FACTOR, D3D12_BLEND_INV_BLEND_FACTOR, D3D12_BLEND_SRC1_COLOR, D3D12_BLEND_INV_SRC1_COLOR,
        D3D12_BLEND_SRC1_ALPHA, D3D12_BLEND_INV_SRC1_ALPHA, D3D12_BLEND_BLEND_FACTOR, D3D12_BLEND_INV_BLEND_FACTOR,
    };
    D3D12_BLEND b = f < 21 ? map[f] : D3D12_BLEND_ONE;
    if (alpha) /* alpha factors may not name colour channels */
        switch (b) {
        case D3D12_BLEND_SRC_COLOR: return D3D12_BLEND_SRC_ALPHA;
        case D3D12_BLEND_INV_SRC_COLOR: return D3D12_BLEND_INV_SRC_ALPHA;
        case D3D12_BLEND_DEST_COLOR: return D3D12_BLEND_DEST_ALPHA;
        case D3D12_BLEND_INV_DEST_COLOR: return D3D12_BLEND_INV_DEST_ALPHA;
        case D3D12_BLEND_SRC1_COLOR: return D3D12_BLEND_SRC1_ALPHA;
        case D3D12_BLEND_INV_SRC1_COLOR: return D3D12_BLEND_INV_SRC1_ALPHA;
        default: break;
        }
    return b;
}
static D3D12_BLEND_OP blend_op(uint32_t f) {
    static const D3D12_BLEND_OP map[5] = {D3D12_BLEND_OP_ADD, D3D12_BLEND_OP_SUBTRACT, D3D12_BLEND_OP_MIN,
                                          D3D12_BLEND_OP_MAX, D3D12_BLEND_OP_REV_SUBTRACT};
    return f < 5 ? map[f] : D3D12_BLEND_OP_ADD;
}

void ngfx_decode_blend(uint32_t cb, D3D12_RENDER_TARGET_BLEND_DESC *rt) {
    memset(rt, 0, sizeof *rt);
    rt->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    rt->LogicOp = D3D12_LOGIC_OP_NOOP;
    rt->SrcBlend = rt->SrcBlendAlpha = D3D12_BLEND_ONE;
    rt->DestBlend = rt->DestBlendAlpha = D3D12_BLEND_ZERO;
    rt->BlendOp = rt->BlendOpAlpha = D3D12_BLEND_OP_ADD;
    if (!(cb >> 30 & 1)) return;
    rt->BlendEnable = TRUE;
    rt->SrcBlend = blend_factor(cb & 0x1f, 0);
    rt->BlendOp = blend_op(cb >> 5 & 7);
    rt->DestBlend = blend_factor(cb >> 8 & 0x1f, 0);
    int sep = cb >> 29 & 1;
    rt->SrcBlendAlpha = blend_factor(sep ? cb >> 16 & 0x1f : cb & 0x1f, 1);
    rt->BlendOpAlpha = blend_op(sep ? cb >> 21 & 7 : cb >> 5 & 7);
    rt->DestBlendAlpha = blend_factor(sep ? cb >> 24 & 0x1f : cb >> 8 & 0x1f, 1);
}

/* Interface block (0xbc): u32 count at +0x4c, then per element
 * {u32 name length (with NUL), name, u32 semantic index, format, slot,
 * byte offset, slot class, step rate} (unaligned). */
int ngfx_decode_input(const uint8_t *b, size_t n, D3D12_INPUT_ELEMENT_DESC *el, char names[][32], UINT max, UINT *count) {
    uint32_t k;
    if (n < 0x50) return 0;
    memcpy(&k, b + 0x4c, 4);
    if (k > max) return 0;
    size_t at = 0x50;
    for (uint32_t i = 0; i < k; i++) {
        uint32_t len, f[6];
        if (at + 4 > n) return 0;
        memcpy(&len, b + at, 4);
        at += 4;
        if (!len || len > 31 || at + len + 24 > n || b[at + len - 1]) return 0;
        memcpy(names[i], b + at, len);
        at += len;
        memcpy(f, b + at, sizeof f);
        at += sizeof f;
        el[i] = (D3D12_INPUT_ELEMENT_DESC){names[i], f[0], (DXGI_FORMAT)f[1], f[2], f[3],
                                           (D3D12_INPUT_CLASSIFICATION)f[4], f[5]};
    }
    *count = k;
    return 1;
}

static int prepare(ngfx *g) {
    InitOnceExecuteOnce(&vr2t_once, vr2t_init, NULL, NULL);
    if (title_count <= 0) { snprintf(g->why, sizeof g->why, "title shader index unavailable"); return 0; }
    /* Absent PS: depth-only pipeline. */
    for (int s = 0; s < 2; s++) {
        static const int code_word[2] = {9, 5};
        if (!g->q[code_word[s]] || !g->q[code_word[s] + 1]) {
            if (s == 0) { snprintf(g->why, sizeof g->why, "no vertex shader"); return 0; }
            continue;
        }
        if (!g->has[s]) { snprintf(g->why, sizeof g->why, "stage %d: no hash prologue", s); return 0; }
        const uint8_t *d = g->digest[s];
        g->dxbc[s] = vr2t.dxbc(d, &g->dxbc_len[s]);
        if (!g->dxbc[s]) {
            snprintf(g->why, sizeof g->why, "%s: %02x%02x%02x%02x..: %s", s ? "PS" : "VS", d[0], d[1], d[2], d[3],
                     vr2t.last_error());
            return 0;
        }
    }
    if (g->q[4] != sizeof g->iface || !ngfx_decode_input(g->iface, sizeof g->iface, g->el, g->names, 16, &g->nel)) {
        snprintf(g->why, sizeof g->why, "input layout block not decoded");
        if (GetEnvironmentVariableA("VISPOT_NATIVE_PROBE", NULL, 0) && g->q[4] == sizeof g->iface) {
            const uint8_t *b = g->iface;
            for (size_t o = 0; o < g->q[4]; o += 32) {
                char line[3 * 32 + 1];
                size_t m = g->q[4] - o < 32 ? (size_t)(g->q[4] - o) : 32;
                for (size_t i = 0; i < m; i++) snprintf(line + 3 * i, 4, "%02x ", b[o + i]);
                vs_log("d3d12_xs:   iface+%03zx %s", o, line);
            }
        }
        return 0;
    }
    g->blend.IndependentBlendEnable = TRUE;
    const uint32_t *st = (const uint32_t *)g->state;
    for (int i = 0; i < 8; i++) /* CB_BLEND0..7_CONTROL at +0xd0 (0x184-byte register block) */
        ngfx_decode_blend(g->state_len == 0x184 ? st[0xd0 / 4 + i] : 0, &g->blend.RenderTarget[i]);
    return 1;
}

ID3D12PipelineState *ngfx_resolve(uint32_t serial, UINT nrt, const DXGI_FORMAT rtv[8], DXGI_FORMAT dsv,
                                  const char **why) {
    ngfx *g = ng && serial < NGFX_MAX ? ng[serial] : NULL;
    if (!g || !ng_dev) { *why = "unknown native graphics PSO"; return NULL; }
    if (!g->prepared) {
        AcquireSRWLockExclusive(&g->lk);
        if (!g->prepared) g->prepared = prepare(g) ? 1 : -1;
        ReleaseSRWLockExclusive(&g->lk);
    }
    if (g->prepared < 0) { *why = g->why; return NULL; }
    uint64_t key = (uint64_t)dsv << 56 | (uint64_t)nrt << 48;
    for (UINT i = 0; i < nrt && i < 8; i++) key = key * 1099511628211ull ^ (uint64_t)rtv[i];
    AcquireSRWLockShared(&g->lk);
    for (UINT i = 0; i < g->nvar; i++)
        if (g->var[i].key == key) {
            ID3D12PipelineState *p = g->var[i].pso;
            *why = g->var[i].why;
            ReleaseSRWLockShared(&g->lk);
            return p;
        }
    ReleaseSRWLockShared(&g->lk);

    xbox_gfx_pso x;
    memset(&x, 0, sizeof x);
    x.root_signature = (void *)(uintptr_t)g->q[0];
    x.stage[XPSO_VS] = (D3D12_SHADER_BYTECODE){g->dxbc[0], g->dxbc_len[0]};
    x.stage[XPSO_PS] = (D3D12_SHADER_BYTECODE){g->dxbc[1], g->dxbc_len[1]};
    x.blend = g->blend;
    if (GetEnvironmentVariableA("VISPOT_NATIVE_BLEND_DEBUG", NULL, 0)) {
        /* Debug: every covered pixel becomes the blend factor (geometry test). */
        for (int i = 0; i < 8; i++) {
            D3D12_RENDER_TARGET_BLEND_DESC *rt = &x.blend.RenderTarget[i];
            rt->BlendEnable = TRUE;
            rt->SrcBlend = rt->SrcBlendAlpha = D3D12_BLEND_BLEND_FACTOR;
            rt->DestBlend = rt->DestBlendAlpha = D3D12_BLEND_ZERO;
            rt->BlendOp = rt->BlendOpAlpha = D3D12_BLEND_OP_ADD;
            rt->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        }
    }
    x.sample_mask = UINT_MAX;
    x.raster = (D3D12_RASTERIZER_DESC){.FillMode = D3D12_FILL_MODE_SOLID, .CullMode = D3D12_CULL_MODE_NONE,
                                       .DepthClipEnable = TRUE};
    /* depth_stencil1 zero: depth and stencil off. */
    x.samples.Count = 1;
    x.input_layout = (D3D12_INPUT_LAYOUT_DESC){g->el, g->nel};
    x.topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    x.num_rts = g->dxbc[1] ? (nrt > 8 ? 8 : nrt) : 0;
    for (UINT i = 0; i < x.num_rts; i++) x.rtv[i] = rtv[i];
    x.dsv = dsv;
    ID3D12PipelineState *pso = NULL;
    const char *reason = "";
    HRESULT hr = pso_stream_create_graphics(ng_dev, &x, &pso, &reason);
    AcquireSRWLockExclusive(&g->lk);
    UINT slot = g->nvar < NG_VARIANTS ? g->nvar++ : (UINT)(key % NG_VARIANTS);
    if (g->var[slot].pso) ID3D12PipelineState_Release(g->var[slot].pso);
    g->var[slot].key = key;
    g->var[slot].pso = SUCCEEDED(hr) ? pso : NULL;
    snprintf(g->var[slot].why, sizeof g->var[slot].why, "%s (%#lx)", SUCCEEDED(hr) ? "ok" : reason, (unsigned long)hr);
    *why = g->var[slot].why;
    ReleaseSRWLockExclusive(&g->lk);
    static volatile LONG made, failed;
    LONG k = InterlockedIncrement(SUCCEEDED(hr) ? &made : &failed);
    if (vs_should_log(k))
        vs_log("d3d12_xs: native graphics PSO #%u %s #%ld (%u RTs fmt %d, dsv %d, %u inputs): %s", serial,
               SUCCEEDED(hr) ? "created" : "FAILED", k, nrt, nrt ? rtv[0] : 0, dsv, g->nel, *why);
    return SUCCEEDED(hr) ? pso : NULL;
}

/* ---- RECTLIST expansion -----------------------------------------------------
 * Xbox D3D_PRIMITIVE_TOPOLOGY 0x11 (rectangle list): three vertices per
 * rectangle; the fourth corner is v3 = v0 + v2 - v1 (component-wise, per
 * attribute). Each rectangle becomes two triangles (v0 v1 v2, v0 v2 v3) in a
 * persistently mapped upload ring. */
#define RECT_RING_BYTES (32u << 20)
static ID3D12Resource *rect_ring;
static uint8_t *rect_map;
static uint64_t rect_gpu;
static volatile LONG64 rect_next;

/* v3 for one attribute of `fmt` (desktop DXGI) at byte offset `off`. */
static void rect_corner(DXGI_FORMAT fmt, const uint8_t *v0, const uint8_t *v1, const uint8_t *v2, uint8_t *v3,
                        UINT off, UINT stride) {
    UINT nf = 0, nb = 0;
    switch (fmt) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT: nf = 4; break;
    case DXGI_FORMAT_R32G32B32_FLOAT: nf = 3; break;
    case DXGI_FORMAT_R32G32_FLOAT: nf = 2; break;
    case DXGI_FORMAT_R32_FLOAT: nf = 1; break;
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM: nb = 4; break;
    default: break; /* other formats: v0's value */
    }
    for (UINT i = 0; i < nf && off + 4 * (i + 1) <= stride; i++) {
        float a, b, c, r;
        memcpy(&a, v0 + off + 4 * i, 4);
        memcpy(&b, v1 + off + 4 * i, 4);
        memcpy(&c, v2 + off + 4 * i, 4);
        r = a + c - b;
        memcpy(v3 + off + 4 * i, &r, 4);
    }
    for (UINT i = 0; i < nb && off + i < stride; i++) {
        int r = (int)v0[off + i] + v2[off + i] - v1[off + i];
        v3[off + i] = (uint8_t)(r < 0 ? 0 : r > 255 ? 255 : r);
    }
}

UINT ngfx_expand_rects(uint32_t serial, const D3D12_VERTEX_BUFFER_VIEW *vb, UINT count, UINT first,
                       D3D12_VERTEX_BUFFER_VIEW *out) {
    ngfx *g = ng && serial < NGFX_MAX ? ng[serial] : NULL;
    if (!g || g->prepared <= 0 || !vb || !vb->BufferLocation || !vb->StrideInBytes || count < 3 || !ng_dev) return 0;
    UINT stride = vb->StrideInBytes, rects = count / 3;
    for (UINT i = 0; i < g->nel; i++)
        if (g->el[i].InputSlot != 0 || g->el[i].InputSlotClass != D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA) return 0;
    uint64_t src_bytes = (uint64_t)(first + 3 * rects) * stride, need = (uint64_t)6 * rects * stride;
    if (src_bytes > vb->SizeInBytes || need > RECT_RING_BYTES / 4) return 0;
    MEMORY_BASIC_INFORMATION mbi;
    const uint8_t *src = (const uint8_t *)(uintptr_t)vb->BufferLocation;
    if (!VirtualQuery(src, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT ||
        (const uint8_t *)mbi.BaseAddress + mbi.RegionSize < src + src_bytes)
        return 0;
    if (!rect_ring) {
        const D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_UPLOAD};
        const D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = RECT_RING_BYTES,
                                        .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                                        .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
        ID3D12Resource *r = NULL;
        void *m = NULL;
        if (FAILED(ID3D12Device_CreateCommittedResource(ng_dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                        D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource,
                                                        (void **)&r)) ||
            FAILED(ID3D12Resource_Map(r, 0, NULL, &m))) {
            if (r) ID3D12Resource_Release(r);
            return 0;
        }
        if (InterlockedCompareExchangePointer((void **)&rect_ring, r, NULL)) {
            ID3D12Resource_Release(r);
        } else {
            rect_map = m;
            rect_gpu = ID3D12Resource_GetGPUVirtualAddress(r);
        }
    }
    if (!rect_map) return 0;
    uint64_t at = (uint64_t)InterlockedAdd64(&rect_next, (LONG64)((need + 255) & ~255ull)) - ((need + 255) & ~255ull);
    at %= RECT_RING_BYTES - need;
    at &= ~255ull;
    uint8_t *dst = rect_map + at;
    src += (uint64_t)first * stride;
    for (UINT r = 0; r < rects; r++) {
        const uint8_t *v0 = src + (3 * r) * stride, *v1 = v0 + stride, *v2 = v1 + stride;
        uint8_t *o = dst + (uint64_t)6 * r * stride, *v3 = o + 5 * stride;
        memcpy(o, v0, stride);
        memcpy(o + stride, v1, stride);
        memcpy(o + 2 * stride, v2, stride);
        memcpy(o + 3 * stride, v0, stride);
        memcpy(o + 4 * stride, v2, stride);
        memcpy(v3, v0, stride);
        for (UINT i = 0; i < g->nel; i++)
            rect_corner(mem_format_to_desktop(g->el[i].Format), v0, v1, v2, v3, g->el[i].AlignedByteOffset, stride);
    }
    *out = (D3D12_VERTEX_BUFFER_VIEW){rect_gpu + at, (UINT)need, stride};
    return 6 * rects;
}
