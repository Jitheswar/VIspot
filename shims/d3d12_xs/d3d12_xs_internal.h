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
HRESULT WINAPI dev_create_placed_resource_x(void *obj, uint64_t va, const D3D12_RESOURCE_DESC *desc,
                                            UINT state, const D3D12_CLEAR_VALUE *clear,
                                            const GUID *iid, void **out);
#endif
#endif
