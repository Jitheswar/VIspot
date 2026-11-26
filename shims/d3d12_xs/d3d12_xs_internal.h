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
#endif
