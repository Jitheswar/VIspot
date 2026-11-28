/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Test helper: call d3d12_xs Xbox command-list wrappers at their Xbox vtable
 * slots (official GDKX order, analysis/d3d12x-command-list.md: desktop 0..27 keep
 * their slots, Xbox 32..54 = desktop 28..50).
 * Include after <d3d12.h>; set vs_xbox_list = 1 when the list is an Xbox wrapper.
 * Only methods the tests use are remapped; same-slot methods keep the macros. */
#ifndef VS_XBOX_LIST_H
#define VS_XBOX_LIST_H
#include <d3d12.h>

static int vs_xbox_list;
static inline void *vs_xl_fn(void *o, unsigned d) {
    return (*(void ***)o)[vs_xbox_list && d >= 28 && d <= 50 ? d + 4 : d];
}
static inline void vs_xl_barrier(ID3D12GraphicsCommandList *l, UINT n, const D3D12_RESOURCE_BARRIER *b) {
    ((void(WINAPI *)(void *, UINT, const D3D12_RESOURCE_BARRIER *))vs_xl_fn(l, 26))(l, n, b);
}
static inline void vs_xl_heaps(ID3D12GraphicsCommandList *l, UINT n, ID3D12DescriptorHeap *const *h) {
    ((void(WINAPI *)(void *, UINT, ID3D12DescriptorHeap *const *))vs_xl_fn(l, 28))(l, n, h);
}
static inline void vs_xl_cs_rs(ID3D12GraphicsCommandList *l, ID3D12RootSignature *r) {
    ((void(WINAPI *)(void *, ID3D12RootSignature *))vs_xl_fn(l, 29))(l, r);
}
static inline void vs_xl_cs_table(ID3D12GraphicsCommandList *l, UINT p, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    ((void(WINAPI *)(void *, UINT, D3D12_GPU_DESCRIPTOR_HANDLE))vs_xl_fn(l, 31))(l, p, h);
}
static inline void vs_xl_cs_cbv(ID3D12GraphicsCommandList *l, UINT p, D3D12_GPU_VIRTUAL_ADDRESS va) {
    ((void(WINAPI *)(void *, UINT, D3D12_GPU_VIRTUAL_ADDRESS))vs_xl_fn(l, 37))(l, p, va);
}
static inline void vs_xl_clear_uav_uint(ID3D12GraphicsCommandList *l, D3D12_GPU_DESCRIPTOR_HANDLE g,
                                        D3D12_CPU_DESCRIPTOR_HANDLE c, ID3D12Resource *r, const UINT v[4], UINT n,
                                        const D3D12_RECT *rc) {
    ((void(WINAPI *)(void *, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, ID3D12Resource *, const UINT *,
                     UINT, const D3D12_RECT *))vs_xl_fn(l, 49))(l, g, c, r, v, n, rc);
}
/* Xbox ID3D12CommandQueue: Xbox adds InsertGpuMarker/InsertTimingMarker at 14/15,
 * so desktop Signal 14 / Wait 15 sit at 16/17 (only those two are remapped). */
static inline void *vs_xq_fn(void *o, unsigned d) {
    return (*(void ***)o)[vs_xbox_list && d >= 11 && d <= 18 ? d + 2 : d];
}
static inline HRESULT vs_xq_signal(ID3D12CommandQueue *q, ID3D12Fence *f, UINT64 v) {
    return ((HRESULT(WINAPI *)(void *, ID3D12Fence *, UINT64))vs_xq_fn(q, 14))(q, f, v);
}
static inline HRESULT vs_xq_wait(ID3D12CommandQueue *q, ID3D12Fence *f, UINT64 v) {
    return ((HRESULT(WINAPI *)(void *, ID3D12Fence *, UINT64))vs_xq_fn(q, 15))(q, f, v);
}
#undef ID3D12CommandQueue_Signal
#define ID3D12CommandQueue_Signal vs_xq_signal
#undef ID3D12CommandQueue_Wait
#define ID3D12CommandQueue_Wait vs_xq_wait

#undef ID3D12GraphicsCommandList_ResourceBarrier
#define ID3D12GraphicsCommandList_ResourceBarrier vs_xl_barrier
#undef ID3D12GraphicsCommandList_SetDescriptorHeaps
#define ID3D12GraphicsCommandList_SetDescriptorHeaps vs_xl_heaps
#undef ID3D12GraphicsCommandList_SetComputeRootSignature
#define ID3D12GraphicsCommandList_SetComputeRootSignature vs_xl_cs_rs
#undef ID3D12GraphicsCommandList_SetComputeRootDescriptorTable
#define ID3D12GraphicsCommandList_SetComputeRootDescriptorTable vs_xl_cs_table
#undef ID3D12GraphicsCommandList_SetComputeRootConstantBufferView
#define ID3D12GraphicsCommandList_SetComputeRootConstantBufferView vs_xl_cs_cbv
#undef ID3D12GraphicsCommandList_ClearUnorderedAccessViewUint
#define ID3D12GraphicsCommandList_ClearUnorderedAccessViewUint vs_xl_clear_uav_uint
#endif
