/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Xbox (Scarlett) slot-86 graphics PSO stream: 0x2b0 bytes, 15 fixed subobjects
 * (analysis/pso-stream.md). Decoded into desktop-shaped fields for translation. */
#ifndef VS_PSO_STREAM_H
#define VS_PSO_STREAM_H
#include <d3d12.h>
#include <stdint.h>

enum { XPSO_VS, XPSO_PS, XPSO_DS, XPSO_HS, XPSO_GS, XPSO_STAGES };

typedef struct {
    void *root_signature;                 /* Xbox/backend root signature object */
    D3D12_SHADER_BYTECODE stage[XPSO_STAGES];
    int mesh, amplification;              /* VS slot tagged MS (0x18), HS slot tagged AS (0x17) */
    D3D12_BLEND_DESC blend;
    UINT sample_mask;
    D3D12_RASTERIZER_DESC raster;
    uint8_t depth_stencil1[0x38];         /* D3D12_DEPTH_STENCIL_DESC1 */
    DXGI_SAMPLE_DESC samples;
    D3D12_INPUT_LAYOUT_DESC input_layout; /* elements point into title memory (call-scoped) */
    UINT topology_type;
    UINT num_rts;
    DXGI_FORMAT rtv[8];
    DXGI_FORMAT dsv;
} xbox_gfx_pso;

/* Returns 0 if the stream is not the expected 15-tag layout. */
int pso_stream_decode(const void *stream, size_t size, xbox_gfx_pso *out);
/* VISPOT_PSO_DUMP helpers (d3d12_xs.c, diagnostics): is `id` in the hex id
 * list of `var`; write the stages to .cache/pso-dump/<id>-<stage>.bin. */
int id_listed(const char *var, uint64_t id);
void pso_dump_stages(const xbox_gfx_pso *x, uint64_t id);
/* One-line summary (stages, container FourCCs, formats) for logs. */
void pso_stream_describe(const xbox_gfx_pso *p, char *buf, size_t n);
int pso_dxil_has_bitcode(const D3D12_SHADER_BYTECODE *b);
int pso_dxbc_kind(const D3D12_SHADER_BYTECODE *b);
void pso_stream_to_desktop(const xbox_gfx_pso *p, D3D12_GRAPHICS_PIPELINE_STATE_DESC *d);
HRESULT pso_stream_create_graphics(ID3D12Device *device, const xbox_gfx_pso *p,
                                  ID3D12PipelineState **out, const char **why);
/* As above; a native mesh pipeline (hybrid ABI) is translated and compiled
 * on a worker thread instead (VISPOT_MESH_ASYNC_BYTES=0 disables): returns
 * S_FALSE with *out NULL, and later calls ready(ctx, pso) from the worker
 * (pso NULL on failure; the callee owns the reference). Story loading
 * creates ~9,000 mesh PSOs, some with ~3 MB translated stages that the
 * backend compiles for about a minute; the title's PSO workers must not wait
 * for those. Queued jobs keep only the native programs. */
typedef void (*pso_ready_fn)(void *ctx, ID3D12PipelineState *pso);
/* Moves the queued job created with `ctx` to the front of the compile queue
 * (no-op if it already started; ctx is only compared). */
void pso_stream_prioritize(void *ctx);
/* The title waits for the job of `ctx`: compiles it on the calling thread if
 * still queued (TRUE: its ready callback has run), else marks it urgent. */
BOOL pso_stream_run_now(void *ctx);
/* Inside a ready callback: why the job failed (thread-local). */
const char *pso_stream_failure(void);
HRESULT pso_stream_create_graphics_async(ID3D12Device *device, const xbox_gfx_pso *p, ID3D12PipelineState **out,
                                        const char **why, pso_ready_fn ready, void *ctx);
/* ABI v1 graphics data plus two mirror lengths and optional VISPOT_ADDR_CHECK
 * control-block BDA: resource BDA, sampler BDA, VS user[24], PS user[24],
 * resource bytes, sampler bytes, addr_check BDA (u64). Slots in the
 * synthetic root are constants, the resource heap, and the sampler heap. */
enum { GFX_USER_WORDS = 24, GFX_PUSH_WORDS = 56 };
/* vr2_binding kinds (crates/vispot-rdna2-capi). GFX_SAMPLER_HEAP (abi.rs
 * ABI 5): the title's bindless sampler heap, read with no binding record;
 * the host writes the graphics sampler-window base (0x80000000). */
enum { GFX_SRV_TABLE, GFX_UAV_TABLE, GFX_ROOT_CBV, GFX_STATIC_SAMPLER,
       GFX_OTHER, GFX_CBV_TABLE, GFX_ROOT_VSHARP, GFX_SAMPLER_TABLE, GFX_SAMPLER_HEAP };
/* Raw descriptor tables (title memory, vkexec.c raw_table / cs_raw_table)
 * are copied in 32-byte slots, as far as the pipeline's descriptor fetches
 * from that table reach (vr2_table_bytes, abi.rs ABI 5): at least MIN, at
 * most MAX (the title corpus reaches 0x2090 bytes: examples/
 * table_extent_report.rs); DEFAULT when not known. */
enum { RAW_TABLE_MIN_SLOTS = 8, RAW_TABLE_DEFAULT_SLOTS = 32, RAW_TABLE_MAX_SLOTS = 512 };
/* Copy size in slots for a vr2_table_bytes value: UINT32_MAX (a run-time
 * offset, no static bound) copies MAX. */
static inline uint16_t raw_table_slots(uint32_t bytes) {
    uint32_t n = bytes == UINT32_MAX ? RAW_TABLE_MAX_SLOTS : (bytes + 31) / 32;
    return (uint16_t)(n < RAW_TABLE_MIN_SLOTS ? RAW_TABLE_MIN_SLOTS : n > RAW_TABLE_MAX_SLOTS ? RAW_TABLE_MAX_SLOTS : n);
}
typedef struct {
    uint8_t kind_plus_one, root_param;
    /* GFX_ROOT_VSHARP: first root-constant word the binding loads
     * (binding-record table offset / 4). */
    uint8_t word;
} gfx_sgpr;
typedef struct {
    ID3D12RootSignature *root;
    gfx_sgpr stage[2][GFX_USER_WORDS];
    /* Per root parameter: raw-table copy slots (max over both stages); 0 = not known. */
    uint16_t table_slots[64];
} gfx_hybrid;
HRESULT pso_get_hybrid(ID3D12PipelineState *pso, gfx_hybrid *data);
extern const GUID pso_root_blob_key;
/* Offline precompile of the mesh PSO corpus (d3d12_xs VispotPrecompileMesh). */
int pso_stream_precompile(ID3D12Device *device, int threads);
/* Backend-compile host-memory admission (keeps MemAvailable above
 * VISPOT_COMPILE_FLOOR_MIB after charging each running compile its expected
 * peak, `bytes` of SPIR-V x a measured per-byte cost; see pso_stream.c) and the
 * giant-compile limit (VISPOT_MESH_GIANT_COMPILES), shared by mesh PSO jobs
 * and RDNA2 compute pipelines. Pass the same giant flag to admit and done. A
 * nonzero priority promotes a waiter without bypassing either resource limit. */
void compile_admit(BOOL giant, size_t bytes, volatile LONG *priority);
void compile_done(BOOL giant);
#endif
