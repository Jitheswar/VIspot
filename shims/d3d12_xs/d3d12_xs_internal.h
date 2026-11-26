/* d3d12_xs internal interfaces (MIT OR Apache-2.0). */
#ifndef D3D12_XS_INTERNAL_H
#define D3D12_XS_INTERNAL_H
/* Replaces struct-returning vtable slots of a backend object's vtable with
 * convention-detecting thunks (see abi.c). Idempotent per vtable slot. */
typedef struct {
    unsigned slot;
    int ret8; /* 1: aggregate <= 8 bytes returned in RAX by the title's C-style call */
} abi_slot;
int abi_patch_object(void *obj, const abi_slot *slots, unsigned nslots, const char *what);
void *abi_original(void **vtbl, unsigned slot);

/* d3d12_xs.c: backend object behind an Xbox wrapper. */
void *xobj_real(void *obj);

/* memory.c */
void mem_init(void *real_device);
uint64_t mem_translate_va(uint64_t va);
#ifdef __d3d12_h__
ID3D12Resource *mem_resource_at(uint64_t va, uint64_t *base);
/* descriptors.c */
void desc_init(void *real_device);
HRESULT desc_create_heap(const D3D12_DESCRIPTOR_HEAP_DESC *desc, void **out);
int desc_is_heap(void *obj);
void *desc_backend_heap(void *obj);
void desc_create_cbv(const D3D12_CONSTANT_BUFFER_VIEW_DESC *d, uint64_t h);
void desc_create_srv(void *res, const D3D12_SHADER_RESOURCE_VIEW_DESC *d, uint64_t h);
void desc_create_uav(void *res, void *ctr, const D3D12_UNORDERED_ACCESS_VIEW_DESC *d, uint64_t h);
void desc_create_rtv(void *res, const D3D12_RENDER_TARGET_VIEW_DESC *d, uint64_t h);
void desc_create_dsv(void *res, const D3D12_DEPTH_STENCIL_VIEW_DESC *d, uint64_t h);
void desc_create_sampler(const D3D12_SAMPLER_DESC *d, uint64_t h);
uint64_t desc_resolve_cpu(uint64_t h);
void desc_copy_simple(UINT n, uint64_t dst, uint64_t src);
void desc_copy(UINT ndst, const D3D12_CPU_DESCRIPTOR_HANDLE *dst, const UINT *dsz, UINT nsrc,
               const D3D12_CPU_DESCRIPTOR_HANDLE *src, const UINT *ssz);
void desc_sync(void);
HRESULT WINAPI dev_create_placed_resource_x(void *obj, uint64_t va, const D3D12_RESOURCE_DESC *desc,
                                            UINT state, const D3D12_CLEAR_VALUE *clear,
                                            const GUID *iid, void **out);
#endif
#endif
