/* SPDX-License-Identifier: MIT OR Apache-2.0
 * Draws on a slot-86 graphics PSO whose backend compile is still running
 * (story-loading 12.28). Before, binding a pending PSO skipped its draws until
 * the worker finished, so producer passes were silently lost. Now the bind
 * waits (bounded, logged) and the draw runs.
 *
 * VISPOT_TEST_DEFER_GFX_MS (d3d12_xs test hook) builds the slot-86 PSO from
 * its portable stages and attaches it to the pending wrapper that much later
 * from another thread, as the deferred mesh compile would.
 *   (default)   delivered after 1.5 s: the bind waits; the triangle is drawn.
 *   --fail      the compile fails: the bind returns; the draw is skipped (the
 *               only case allowed to skip) and nothing hangs.
 *   --timeout   delivered after 4 s with a 0.5 s wait bound: the first bind
 *               gives up at the bound and skips; a later bind, after the
 *               compile landed, draws. */
#define COBJMACROS
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "vs_xbox_list.h"

#define CHECK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { \
    printf("FAIL %s -> %#lx (line %d)\n", #x, (unsigned long)hr_, __LINE__); return 1; } } while (0)
#define REQUIRE(x) do { if (!(x)) { printf("FAIL %s (line %d)\n", #x, __LINE__); return 1; } } while (0)

typedef HRESULT (WINAPI *create_device_fn)(void *, const void *, REFIID, void **);
typedef HRESULT (WINAPI *compile_fn)(const void *, SIZE_T, const char *, const D3D_SHADER_MACRO *, ID3DInclude *,
                                     const char *, const char *, UINT, UINT, ID3DBlob **, ID3DBlob **);
typedef HRESULT (WINAPI *serialize_fn)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **,
                                       ID3DBlob **);
typedef HRESULT (WINAPI *stream_fn)(void *, const D3D12_PIPELINE_STATE_STREAM_DESC *, REFIID, void **);

static const char vs_src[] =
    "float4 main(uint id : SV_VertexID) : SV_Position {\n"
    "    float2 uv = float2((id << 1) & 2, id & 2);\n"
    "    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "}\n";
static const char ps_src[] = "float4 main() : SV_Target { return float4(0, 1, 0, 1); }\n";

/* Xbox slot-86 stream (pso_stream.c pso_stream_decode): 0x2b0 bytes, fixed tags. */
static void put32(uint8_t *s, unsigned o, uint32_t v) { memcpy(s + o, &v, 4); }
static void put64(uint8_t *s, unsigned o, uint64_t v) { memcpy(s + o, &v, 8); }
static void build_stream(uint8_t s[0x2b0], ID3D12RootSignature *root, ID3DBlob *vs, ID3DBlob *ps) {
    memset(s, 0, 0x2b0);
    static const struct { unsigned off, tag; } tags[] = {
        {0x00, 0x00}, {0x10, 0x01}, {0x28, 0x02}, {0x40, 0x03}, {0x58, 0x04}, {0x70, 0x05}, {0x88, 0x08},
        {0x1d8, 0x09}, {0x1e0, 0x0a}, {0x210, 0x15}, {0x250, 0x11}, {0x260, 0x0c}, {0x278, 0x0e},
        {0x280, 0x0f}, {0x2a8, 0x10}};
    for (unsigned i = 0; i < sizeof tags / sizeof *tags; i++) put32(s, tags[i].off, tags[i].tag);
    put64(s, 0x08, (uint64_t)(uintptr_t)root);
    put64(s, 0x18, (uint64_t)(uintptr_t)ID3D10Blob_GetBufferPointer(vs));
    put64(s, 0x20, ID3D10Blob_GetBufferSize(vs));
    put64(s, 0x30, (uint64_t)(uintptr_t)ID3D10Blob_GetBufferPointer(ps));
    put64(s, 0x38, ID3D10Blob_GetBufferSize(ps));
    D3D12_BLEND_DESC blend = {0};
    blend.RenderTarget[0].SrcBlend = blend.RenderTarget[0].SrcBlendAlpha = D3D12_BLEND_ONE;
    blend.RenderTarget[0].DestBlend = blend.RenderTarget[0].DestBlendAlpha = D3D12_BLEND_ZERO;
    blend.RenderTarget[0].BlendOp = blend.RenderTarget[0].BlendOpAlpha = D3D12_BLEND_OP_ADD;
    blend.RenderTarget[0].LogicOp = D3D12_LOGIC_OP_NOOP;
    blend.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    memcpy(s + 0x8c, &blend, sizeof blend);
    put32(s, 0x1dc, 0xffffffffu);
    D3D12_RASTERIZER_DESC raster = {.FillMode = D3D12_FILL_MODE_SOLID, .CullMode = D3D12_CULL_MODE_NONE,
                                    .DepthClipEnable = TRUE};
    memcpy(s + 0x1e4, &raster, sizeof raster);
    put32(s, 0x254, 1); /* samples */
    put32(s, 0x27c, D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE);
    put32(s, 0x284, DXGI_FORMAT_R8G8B8A8_UNORM);
    put32(s, 0x2a4, 1);
}

typedef struct {
    ID3D12Device *dev;
    ID3D12CommandQueue *q;
    ID3D12CommandAllocator *alloc;
    ID3D12GraphicsCommandList *list;
    ID3D12Fence *fence;
    UINT64 fence_value;
    HANDLE ev;
    ID3D12RootSignature *root;
    ID3D12Resource *rt, *readback;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
} ctx;

/* Clears the target red, binds pso and draws one full-screen triangle, then
 * reads pixel (1,1). Returns the bind's duration in ms in *bind_ms. */
static int draw_once(ctx *c, ID3D12PipelineState *pso, uint32_t *pixel, DWORD *bind_ms) {
    CHECK(ID3D12CommandAllocator_Reset(c->alloc));
    CHECK(ID3D12GraphicsCommandList_Reset(c->list, c->alloc, NULL));
    ID3D12GraphicsCommandList *l = c->list;
    static const float red[4] = {1, 0, 0, 1};
    ((void(WINAPI *)(void *, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT *, UINT, const D3D12_RECT *))vs_xl_fn(l, 48))(
        l, c->rtv, red, 0, NULL);
    ((void(WINAPI *)(void *, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE *))
         vs_xl_fn(l, 46))(l, 1, &c->rtv, FALSE, NULL);
    ((void(WINAPI *)(void *, ID3D12RootSignature *))vs_xl_fn(l, 30))(l, c->root);
    D3D12_VIEWPORT vp = {0, 0, 4, 4, 0, 1};
    D3D12_RECT sc = {0, 0, 4, 4};
    ID3D12GraphicsCommandList_RSSetViewports(l, 1, &vp);
    ID3D12GraphicsCommandList_RSSetScissorRects(l, 1, &sc);
    ID3D12GraphicsCommandList_IASetPrimitiveTopology(l, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    DWORD t0 = GetTickCount();
    ID3D12GraphicsCommandList_SetPipelineState(l, pso);
    *bind_ms = GetTickCount() - t0;
    ID3D12GraphicsCommandList_DrawInstanced(l, 3, 1, 0, 0);
    D3D12_RESOURCE_BARRIER b = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
                                .Transition = {c->rt, 0, D3D12_RESOURCE_STATE_RENDER_TARGET,
                                               D3D12_RESOURCE_STATE_COPY_SOURCE}};
    ID3D12GraphicsCommandList_ResourceBarrier(l, 1, &b);
    D3D12_TEXTURE_COPY_LOCATION dst = {.pResource = c->readback, .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
                                       .PlacedFootprint = {0, {DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256}}};
    D3D12_TEXTURE_COPY_LOCATION src = {.pResource = c->rt, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    ID3D12GraphicsCommandList_CopyTextureRegion(l, &dst, 0, 0, 0, &src, NULL);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    ID3D12GraphicsCommandList_ResourceBarrier(l, 1, &b);
    CHECK(ID3D12GraphicsCommandList_Close(l));
    ID3D12CommandList *lists[] = {(ID3D12CommandList *)l};
    ID3D12CommandQueue_ExecuteCommandLists(c->q, 1, lists);
    CHECK(ID3D12CommandQueue_Signal(c->q, c->fence, ++c->fence_value));
    CHECK(ID3D12Fence_SetEventOnCompletion(c->fence, c->fence_value, c->ev));
    REQUIRE(WaitForSingleObject(c->ev, 10000) == WAIT_OBJECT_0);
    uint8_t *m = NULL;
    D3D12_RANGE rr = {0, 1024};
    CHECK(ID3D12Resource_Map(c->readback, 0, &rr, (void **)&m));
    memcpy(pixel, m + 256 + 4, 4);
    ID3D12Resource_Unmap(c->readback, 0, NULL);
    return 0;
}

enum { RED = 0xff0000ffu, GREEN = 0xff00ff00u };

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const char *mode = argc > 1 ? argv[1] : "";
    const BOOL fail = !strcmp(mode, "--fail"), timeout = !strcmp(mode, "--timeout");
    SetEnvironmentVariableA("VISPOT_TEST_DEFER_GFX_MS", timeout ? "4000" : fail ? "300" : "1500");
    if (fail) SetEnvironmentVariableA("VISPOT_TEST_DEFER_GFX_FAIL", "1");
    if (timeout) SetEnvironmentVariableA("VISPOT_GFX_PSO_WAIT_MS", "500");

    HMODULE d3d = LoadLibraryA("d3d12_xs.dll");
    REQUIRE(d3d);
    create_device_fn create = (create_device_fn)(void *)GetProcAddress(d3d, "D3D12XboxCreateDevice");
    HMODULE backend = LoadLibraryA("d3d12.dll");
    serialize_fn serialize = backend ? (serialize_fn)(void *)GetProcAddress(backend, "D3D12SerializeRootSignature") : NULL;
    HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
    compile_fn compile = dc ? (compile_fn)(void *)GetProcAddress(dc, "D3DCompile") : NULL;
    REQUIRE(create && serialize && compile);
    UINT params[20] = {0x00020004, 0, 0x00100000};
    ctx c = {0};
    CHECK(create(NULL, params, &IID_ID3D12Device, (void **)&c.dev));
    vs_xbox_list = 1;

    D3D12_COMMAND_QUEUE_DESC qd = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
    CHECK(ID3D12Device_CreateCommandQueue(c.dev, &qd, &IID_ID3D12CommandQueue, (void **)&c.q));
    CHECK(ID3D12Device_CreateCommandAllocator(c.dev, qd.Type, &IID_ID3D12CommandAllocator, (void **)&c.alloc));
    CHECK(ID3D12Device_CreateCommandList(c.dev, 0, qd.Type, c.alloc, NULL, &IID_ID3D12GraphicsCommandList,
                                         (void **)&c.list));
    CHECK(ID3D12GraphicsCommandList_Close(c.list));
    CHECK(ID3D12Device_CreateFence(c.dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&c.fence));
    c.ev = CreateEventA(NULL, FALSE, FALSE, NULL);

    D3D12_ROOT_SIGNATURE_DESC rsd = {0};
    ID3DBlob *blob = NULL, *err = NULL, *vs = NULL, *ps = NULL;
    CHECK(serialize(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err));
    CHECK(ID3D12Device_CreateRootSignature(c.dev, 0, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
                                           &IID_ID3D12RootSignature, (void **)&c.root));
    CHECK(compile(vs_src, sizeof vs_src - 1, "vs", NULL, NULL, "main", "vs_5_0", 0, 0, &vs, &err));
    CHECK(compile(ps_src, sizeof ps_src - 1, "ps", NULL, NULL, "main", "ps_5_0", 0, 0, &ps, &err));

    D3D12_HEAP_PROPERTIES def = {.Type = D3D12_HEAP_TYPE_DEFAULT}, rb = {.Type = D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC td = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 4, .Height = 4,
                              .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
                              .SampleDesc.Count = 1, .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    CHECK(ID3D12Device_CreateCommittedResource(c.dev, &def, D3D12_HEAP_FLAG_NONE, &td,
                                               D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, &IID_ID3D12Resource,
                                               (void **)&c.rt));
    D3D12_RESOURCE_DESC bd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = 1024, .Height = 1,
                              .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                              .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    CHECK(ID3D12Device_CreateCommittedResource(c.dev, &rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                               NULL, &IID_ID3D12Resource, (void **)&c.readback));
    D3D12_DESCRIPTOR_HEAP_DESC hd = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 1};
    ID3D12DescriptorHeap *heap;
    CHECK(ID3D12Device_CreateDescriptorHeap(c.dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&heap));
    c.rtv.ptr = (SIZE_T)((UINT64(WINAPI *)(void *))(*(void ***)heap)[9])(heap); /* RAX (Xbox ABI) */
    ID3D12Device_CreateRenderTargetView(c.dev, c.rt, NULL, c.rtv);

    uint8_t stream[0x2b0];
    build_stream(stream, c.root, vs, ps);
    D3D12_PIPELINE_STATE_STREAM_DESC sd = {sizeof stream, stream};
    ID3D12PipelineState *pso = NULL;
    CHECK(((stream_fn)(*(void ***)c.dev)[86])(c.dev, &sd, &IID_ID3D12PipelineState, (void **)&pso));
    REQUIRE(pso);

    uint32_t px = 0;
    DWORD ms = 0;
    if (draw_once(&c, pso, &px, &ms)) return 1;
    if (fail) {
        if (px != RED) { printf("FAIL failed pipeline drew (pixel %#x)\n", px); return 1; }
        printf("PASS d3d12 pending PSO: a failed deferred compile is skipped after %lu ms\n", (unsigned long)ms);
        return 0;
    }
    if (timeout) {
        if (ms < 400 || ms > 3500) { printf("FAIL bind past the bound took %lu ms (bound 500)\n", (unsigned long)ms); return 1; }
        if (px != RED) { printf("FAIL timed-out bind drew (pixel %#x)\n", px); return 1; }
        Sleep(4500); /* the compile lands */
        DWORD ms2 = 0;
        if (draw_once(&c, pso, &px, &ms2)) return 1;
        if (px != GREEN) { printf("FAIL draw after the compile landed: pixel %#x\n", px); return 1; }
        printf("PASS d3d12 pending PSO: bind gave up at the bound (%lu ms), later bind drew\n", (unsigned long)ms);
        return 0;
    }
    if (ms < 1000) { printf("FAIL bind did not wait for the pending compile (%lu ms)\n", (unsigned long)ms); return 1; }
    if (px != GREEN) { printf("FAIL draw on a pending PSO was skipped (pixel %#x)\n", px); return 1; }
    /* Rebind of the now-attached PSO: no wait. */
    if (draw_once(&c, pso, &px, &ms)) return 1;
    if (px != GREEN || ms > 100) { printf("FAIL rebind (pixel %#x, %lu ms)\n", px, (unsigned long)ms); return 1; }
    printf("PASS d3d12 pending PSO: bind waited for the deferred compile and the draw ran\n");
    return 0;
}
