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
    uint8_t state[0x200];
    uint8_t *iface;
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
    if (q[3] && q[4] >= 0x50 && q[4] <= 0x50 + 16 * (4 + 31 + 24)) {
        g->iface = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)q[4]);
        if (g->iface) memcpy(g->iface, (const void *)(uintptr_t)q[3], (SIZE_T)q[4]);
    }
    if (g->state_len && GetEnvironmentVariableA("VISPOT_NATIVE_STATE_DUMP", NULL, 0)) {
        /* RE aid: each distinct register block once (title metadata, no code). */
        static uint64_t seen[1024];
        static volatile LONG nseen;
        static SRWLOCK lk = SRWLOCK_INIT;
        uint64_t hsh = 1469598103934665603ull;
        for (uint32_t i = 0; i < g->state_len; i++) hsh = (hsh ^ g->state[i]) * 1099511628211ull;
        int fresh = 1;
        AcquireSRWLockExclusive(&lk);
        for (LONG i = 0; i < nseen && fresh; i++) fresh = seen[i] != hsh;
        if (fresh && nseen < 1024) seen[nseen++] = hsh; else fresh = 0;
        ReleaseSRWLockExclusive(&lk);
        if (fresh) {
            char line[1000];
            int o = 0;
            for (uint32_t i = 0; i + 4 <= g->state_len && o < (int)sizeof line - 10; i += 4)
                o += snprintf(line + o, sizeof line - o, "%08x ", *(const uint32_t *)(g->state + i));
            vs_log("d3d12_xs: nstate %u %x ps=%d: %s", serial, g->state_len, q[5] != 0, line);
        }
    }
    /* q[9..10] VS code, q[5..6] PS code (analysis/native-pso.md). */
    g->has[0] = q[9] && q[10] && ngfx_code_digest(q[9], q[10], g->digest[0]);
    g->has[1] = q[5] && q[6] && ngfx_code_digest(q[5], q[6], g->digest[1]);
    InitializeSRWLock(&g->lk);
    ng_dev = dev;
    ng[serial] = g;
}

const uint64_t *ngfx_desc(uint32_t serial) { return ng && serial < NGFX_MAX && ng[serial] ? ng[serial]->q : NULL; }

uint64_t ngfx_stable_id(uint32_t serial) {
    const ngfx *g = ng && serial < NGFX_MAX ? ng[serial] : NULL;
    if (!g || !g->has[0]) return 0;
    uint64_t h = 1469598103934665603ull;
    for (int s = 0; s < 2; s++)
        for (int i = 0; i < 16; i++) h = (h ^ (g->has[s] ? g->digest[s][i] : 0)) * 1099511628211ull;
    return h;
}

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

/* Register block (0x17c..0x194 bytes; the fixed part up to +0xf0 is common):
 *   +0xa0 PA_SU_SC_MODE_CNTL   [0] cull front [1] cull back [2] FACE (0 = CCW front)
 *   +0xb8 DB_DEPTH_CONTROL     [0] stencil [1] Z [2] Z write [3] depth bounds [6:4] Z func
 *                              [7] back-face stencil [10:8] stencil func [22:20] back func
 *   +0xbc DB_STENCILCONTROL    fail/zpass/zfail, then the back-face triple (4 bits each)
 *   +0xc0 DB_STENCIL_REF_MASK  [15:8] read mask [23:16] write mask (+0xc4: back face)
 *   +0xcc CB_TARGET_MASK       4 bits per MRT (R G B A)
 *   +0xd0 CB_BLEND0..7_CONTROL
 * AMD compare functions (NEVER..ALWAYS) are D3D12_COMPARISON_FUNC - 1. */
static D3D12_STENCIL_OP stencil_op(uint32_t op) {
    switch (op & 15) {
    case 0: return D3D12_STENCIL_OP_KEEP;
    case 1: return D3D12_STENCIL_OP_ZERO;
    case 2: case 3: case 4: return D3D12_STENCIL_OP_REPLACE; /* ONES has no D3D12 form */
    case 5: return D3D12_STENCIL_OP_INCR_SAT;
    case 6: return D3D12_STENCIL_OP_DECR_SAT;
    case 7: return D3D12_STENCIL_OP_INVERT;
    case 8: return D3D12_STENCIL_OP_INCR;
    case 9: return D3D12_STENCIL_OP_DECR;
    default: return D3D12_STENCIL_OP_KEEP;
    }
}
int ngfx_decode_state(const uint32_t *st, uint32_t len, D3D12_RASTERIZER_DESC *raster, D3D12_DEPTH_STENCIL_DESC1 *ds,
                      UINT8 write_mask[8]) {
    *raster = (D3D12_RASTERIZER_DESC){.FillMode = D3D12_FILL_MODE_SOLID, .CullMode = D3D12_CULL_MODE_NONE,
                                      .DepthClipEnable = TRUE};
    memset(ds, 0, sizeof *ds);
    for (int i = 0; i < 8; i++) write_mask[i] = D3D12_COLOR_WRITE_ENABLE_ALL;
    if (len < 0xf0) return 0;
    uint32_t sc = st[0xa0 / 4], dc = st[0xb8 / 4], sx = st[0xbc / 4], rm = st[0xc0 / 4], tm = st[0xcc / 4];
    int front = sc & 1, back = sc >> 1 & 1;
    raster->CullMode = front && !back ? D3D12_CULL_MODE_FRONT : back && !front ? D3D12_CULL_MODE_BACK
                                                                              : D3D12_CULL_MODE_NONE;
    raster->FrontCounterClockwise = !(sc >> 2 & 1);
    ds->DepthEnable = dc >> 1 & 1;
    ds->DepthWriteMask = dc >> 2 & 1 ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    ds->DepthFunc = (D3D12_COMPARISON_FUNC)((dc >> 4 & 7) + 1);
    ds->DepthBoundsTestEnable = dc >> 3 & 1;
    ds->StencilEnable = dc & 1;
    ds->StencilReadMask = (UINT8)(rm >> 8);
    ds->StencilWriteMask = (UINT8)(rm >> 16);
    const int bf = dc >> 7 & 1;
    ds->FrontFace = (D3D12_DEPTH_STENCILOP_DESC){stencil_op(sx), stencil_op(sx >> 8), stencil_op(sx >> 4),
                                                 (D3D12_COMPARISON_FUNC)((dc >> 8 & 7) + 1)};
    ds->BackFace = bf ? (D3D12_DEPTH_STENCILOP_DESC){stencil_op(sx >> 12), stencil_op(sx >> 20), stencil_op(sx >> 16),
                                                     (D3D12_COMPARISON_FUNC)((dc >> 20 & 7) + 1)}
                      : ds->FrontFace;
    for (int i = 0; i < 8; i++) write_mask[i] = (UINT8)(tm >> (4 * i) & 15);
    return 1;
}

/* Interface block: u32 count at +0x4c, then per element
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
    if (!g->iface || !ngfx_decode_input(g->iface, (size_t)g->q[4], g->el, g->names, 16, &g->nel)) {
        snprintf(g->why, sizeof g->why, "input layout block not decoded (%llu bytes)", (unsigned long long)g->q[4]);
        if (GetEnvironmentVariableA("VISPOT_NATIVE_PROBE", NULL, 0) && g->iface) {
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
    for (int i = 0; i < 8; i++) /* CB_BLEND0..7_CONTROL at +0xd0 (common to all block sizes) */
        ngfx_decode_blend(g->state_len >= 0xf0 ? st[0xd0 / 4 + i] : 0, &g->blend.RenderTarget[i]);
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
    x.mesh = pso_dxbc_kind(&x.stage[XPSO_VS]) == 13; /* a mesh program in the VS block */
    x.blend = g->blend;
    char dbg_id[24] = "";
    int dbg = GetEnvironmentVariableA("VISPOT_NATIVE_BLEND_DEBUG", NULL, 0) != 0;
    if (!dbg && GetEnvironmentVariableA("VISPOT_NATIVE_BLEND_DEBUG_ID", dbg_id, sizeof dbg_id)) {
        /* Only the PSO whose VS digest starts with this hex prefix. */
        char hex[33];
        for (int i = 0; i < 16; i++) snprintf(hex + 2 * i, 3, "%02x", g->digest[0][i]);
        dbg = g->has[0] && !strncmp(hex, dbg_id, strlen(dbg_id));
    }
    if (dbg) {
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
    D3D12_DEPTH_STENCIL_DESC1 ds;
    UINT8 wm[8];
    ngfx_decode_state((const uint32_t *)g->state, g->state_len, &x.raster, &ds, wm);
    if (GetEnvironmentVariableA("VISPOT_NATIVE_SAFE_STATE", NULL, 0)) {
        /* A/B debugging: no cull, depth/stencil off, all channels written. */
        x.raster.CullMode = D3D12_CULL_MODE_NONE;
        memset(&ds, 0, sizeof ds);
        memset(wm, D3D12_COLOR_WRITE_ENABLE_ALL, sizeof wm);
    }
    if (!dsv) { /* no depth/stencil target bound: the tests cannot apply */
        ds.DepthEnable = ds.StencilEnable = ds.DepthBoundsTestEnable = FALSE;
        ds.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    }
    _Static_assert(sizeof ds == sizeof x.depth_stencil1, "DEPTH_STENCIL_DESC1");
    memcpy(x.depth_stencil1, &ds, sizeof ds);
    int wm_all = GetEnvironmentVariableA("VISPOT_NATIVE_WM_ALL", NULL, 0) != 0; /* A/B (black UI) */
    for (int i = 0; i < 8; i++)
        if (!GetEnvironmentVariableA("VISPOT_NATIVE_BLEND_DEBUG", NULL, 0))
            x.blend.RenderTarget[i].RenderTargetWriteMask = wm_all ? D3D12_COLOR_WRITE_ENABLE_ALL : wm[i];
    if (GetEnvironmentVariableA("VISPOT_NATIVE_STATE_LOG", NULL, 0) && !g->nvar) {
        /* Per-PSO decoded output state (compare across boots by VS digest). */
        uint64_t h = 1469598103934665603ull;
        for (uint32_t i = 0; i < g->state_len; i++) h = (h ^ g->state[i]) * 1099511628211ull;
        const D3D12_RENDER_TARGET_BLEND_DESC *b0 = &x.blend.RenderTarget[0];
        vs_log("d3d12_xs: nstate PSO #%u VS %02x%02x%02x%02x PS %02x%02x%02x%02x: block %#x hash %016llx "
               "CB_TARGET_MASK %08x CB_BLEND0 %08x wm0 %x blend0 %d %d/%d/%d", serial, g->digest[0][0],
               g->digest[0][1], g->digest[0][2], g->digest[0][3], g->digest[1][0], g->digest[1][1], g->digest[1][2],
               g->digest[1][3], g->state_len, (unsigned long long)h,
               g->state_len >= 0xd4 ? *(const uint32_t *)(g->state + 0xcc) : 0,
               g->state_len >= 0xd4 ? *(const uint32_t *)(g->state + 0xd0) : 0, wm[0], b0->BlendEnable,
               b0->SrcBlend, b0->DestBlend, b0->BlendOp);
    }
    x.samples.Count = 1;
    x.input_layout = (D3D12_INPUT_LAYOUT_DESC){g->el, g->nel};
    x.topology_type = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    x.num_rts = g->dxbc[1] ? (nrt > 8 ? 8 : nrt) : 0;
    for (UINT i = 0; i < x.num_rts; i++) x.rtv[i] = rtv[i];
    x.dsv = dsv;
    ID3D12PipelineState *pso = NULL;
    const char *reason = "";
    if (!g->nvar && GetEnvironmentVariableA("VISPOT_PSO_DUMP", NULL, 0) && id_listed("VISPOT_PSO_DUMP", ngfx_stable_id(serial)))
        pso_dump_stages(&x, ngfx_stable_id(serial));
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
        vs_log("d3d12_xs: native graphics PSO #%u id %016llx %s #%ld (%u RTs fmt %d, dsv %d, %u inputs): %s", serial,
               (unsigned long long)ngfx_stable_id(serial), SUCCEEDED(hr) ? "created" : "FAILED", k, nrt,
               nrt ? rtv[0] : 0, dsv, g->nel, *why);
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

static int rect_ring_ready(void) {
    if (rect_map) return 1;
    if (!ng_dev) return 0;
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
        return rect_map != NULL;
    }
    rect_gpu = ID3D12Resource_GetGPUVirtualAddress(r);
    rect_map = m;
    return 1;
}

static int committed(const void *p, uint64_t n) {
    MEMORY_BASIC_INFORMATION mbi;
    const uint8_t *a = p, *end = a + n;
    while (a < end) {
        if (!VirtualQuery(a, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
            return 0;
        a = (const uint8_t *)mbi.BaseAddress + mbi.RegionSize;
    }
    return 1;
}

/* Reserve a contiguous aligned span. Wrapping must advance the shared cursor
 * past the tail padding because different draws reserve different sizes. */
static uint64_t rect_reserve(uint64_t bytes) {
    LONG64 cursor = InterlockedCompareExchange64(&rect_next, 0, 0);
    for (;;) {
        uint64_t start = (uint64_t)cursor % RECT_RING_BYTES;
        uint64_t padding = start + bytes > RECT_RING_BYTES ? RECT_RING_BYTES - start : 0;
        LONG64 next = cursor + (LONG64)(padding + bytes);
        LONG64 previous = InterlockedCompareExchange64(&rect_next, next, cursor);
        if (previous == cursor) return padding ? 0 : start;
        cursor = previous;
    }
}

UINT ngfx_rect_expand(const ngfx_rect_attr *attr, UINT nattr, const D3D12_VERTEX_BUFFER_VIEW *vb,
                      const D3D12_INDEX_BUFFER_VIEW *ib, UINT count, UINT first, INT base_vertex,
                      D3D12_VERTEX_BUFFER_VIEW *out) {
    if (!vb || !vb->BufferLocation || !vb->StrideInBytes || count < 3 || !nattr) return 0;
    for (UINT i = 0; i < nattr; i++)
        if (attr[i].slot != 0) return 0;
    UINT stride = vb->StrideInBytes, rects = count / 3, nverts = vb->SizeInBytes / stride;
    uint64_t need = (uint64_t)6 * rects * stride;
    if (need > RECT_RING_BYTES / 4) return 0;
    const uint8_t *src = (const uint8_t *)(uintptr_t)vb->BufferLocation;
    if (!committed(src, vb->SizeInBytes)) return 0;
    const uint8_t *idx = NULL;
    UINT isz = 0;
    if (ib) {
        isz = ib->Format == DXGI_FORMAT_R16_UINT ? 2 : ib->Format == DXGI_FORMAT_R32_UINT ? 4 : 0;
        idx = (const uint8_t *)(uintptr_t)ib->BufferLocation;
        if (!isz || !idx || ((uint64_t)first + 3ull * rects) * isz > ib->SizeInBytes ||
            !committed(idx + (uint64_t)first * isz, (uint64_t)3 * rects * isz))
            return 0;
    } else if ((uint64_t)first + 3 * rects > nverts) {
        return 0;
    }
    if (!rect_ring_ready()) return 0;
    uint64_t step = (need + 255) & ~255ull;
    uint64_t at = rect_reserve(step);
    uint8_t *dst = rect_map + at;
    for (UINT r = 0; r < rects; r++) {
        const uint8_t *v[3];
        for (UINT k = 0; k < 3; k++) {
            UINT e = first + 3 * r + k;
            int64_t vi = e;
            if (idx) {
                vi = isz == 2 ? ((const uint16_t *)idx)[e] : ((const uint32_t *)idx)[e];
                vi += base_vertex;
            }
            if (vi < 0 || vi >= nverts) return 0;
            v[k] = src + (uint64_t)vi * stride;
        }
        uint8_t *o = dst + (uint64_t)6 * r * stride, *v3 = o + 5 * stride;
        memcpy(o, v[0], stride);
        memcpy(o + stride, v[1], stride);
        memcpy(o + 2 * stride, v[2], stride);
        memcpy(o + 3 * stride, v[0], stride);
        memcpy(o + 4 * stride, v[2], stride);
        memcpy(v3, v[0], stride);
        for (UINT i = 0; i < nattr; i++) rect_corner(attr[i].format, v[0], v[1], v[2], v3, attr[i].offset, stride);
    }
    *out = (D3D12_VERTEX_BUFFER_VIEW){rect_gpu + at, (UINT)need, stride};
    return 6 * rects;
}

UINT ngfx_expand_rects(uint32_t serial, const D3D12_VERTEX_BUFFER_VIEW *vb, const D3D12_INDEX_BUFFER_VIEW *ib,
                       UINT count, UINT first, INT base_vertex, D3D12_VERTEX_BUFFER_VIEW *out) {
    ngfx *g = ng && serial < NGFX_MAX ? ng[serial] : NULL;
    if (!g || g->prepared <= 0 || g->nel > 16) return 0;
    ngfx_rect_attr a[16];
    for (UINT i = 0; i < g->nel; i++) {
        if (g->el[i].InputSlotClass != D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA) return 0;
        a[i] = (ngfx_rect_attr){mem_format_to_desktop(g->el[i].Format), g->el[i].AlignedByteOffset, g->el[i].InputSlot};
    }
    return ngfx_rect_expand(a, g->nel, vb, ib, count, first, base_vertex, out);
}

/* Slot-86 pipelines keep their (per-vertex) input layout with the backend PSO. */
const GUID ngfx_rect_layout_key = {0x5b1e04a2, 0x1c3d, 0x4f7e, {0x9a, 0x11, 0x3e, 0x52, 0x60, 0x0d, 0x7b, 0x86}};
UINT ngfx_expand_rects_pso(ID3D12PipelineState *pso, const D3D12_VERTEX_BUFFER_VIEW *vb,
                           const D3D12_INDEX_BUFFER_VIEW *ib, UINT count, UINT first, INT base_vertex,
                           D3D12_VERTEX_BUFFER_VIEW *out) {
    ngfx_rect_attr a[16];
    UINT size = sizeof a;
    if (!pso || FAILED(ID3D12PipelineState_GetPrivateData(pso, &ngfx_rect_layout_key, &size, a)) || !size) return 0;
    return ngfx_rect_expand(a, size / sizeof *a, vb, ib, count, first, base_vertex, out);
}

/* One line of a native PSO's state for draw comparisons (VISPOT_UI_PROBE). */
void ngfx_describe(uint32_t serial, char *out, size_t n) {
    ngfx *g = ng && serial < NGFX_MAX ? ng[serial] : NULL;
    if (!g) { snprintf(out, n, "unknown native PSO #%u", serial); return; }
    const D3D12_RENDER_TARGET_BLEND_DESC *b = &g->blend.RenderTarget[0];
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < g->state_len && i < sizeof g->state; i++) h = (h ^ g->state[i]) * 1099511628211ull;
    snprintf(out, n, "PSO #%u VS %02x%02x%02x%02x PS %02x%02x%02x%02x prepared %ld blend0 en %d %d/%d op %d a %d/%d op %d "
             "mask %#x state %016llx (%u B)", serial, g->digest[0][0], g->digest[0][1], g->digest[0][2],
             g->digest[0][3], g->digest[1][0], g->digest[1][1], g->digest[1][2], g->digest[1][3], (long)g->prepared,
             b->BlendEnable, b->SrcBlend, b->DestBlend, b->BlendOp, b->SrcBlendAlpha, b->DestBlendAlpha, b->BlendOpAlpha,
             b->RenderTargetWriteMask, (unsigned long long)h, g->state_len);
}
/* Diagnosis: the decoded input layout of a slot-57 PSO, once per PSO. */
void ngfx_log_layout(uint32_t serial) {
    ngfx *g = ng && serial < NGFX_MAX ? ng[serial] : NULL;
    static volatile LONG seen[NGFX_MAX / 32];
    if (!g || g->prepared <= 0 || (InterlockedOr(&seen[serial / 32], 1L << (serial % 32)) & (1L << (serial % 32))))
        return;
    char line[512];
    int o = snprintf(line, sizeof line, "d3d12_xs: layout PSO #%u (VS %02x%02x%02x%02x):", serial, g->digest[0][0],
                     g->digest[0][1], g->digest[0][2], g->digest[0][3]);
    for (UINT i = 0; i < g->nel && o < (int)sizeof line - 48; i++)
        o += snprintf(line + o, sizeof line - o, " %s%u fmt %d +%u slot %u;", g->el[i].SemanticName,
                      g->el[i].SemanticIndex, g->el[i].Format, g->el[i].AlignedByteOffset, g->el[i].InputSlot);
    vs_log("%s", line);
}

