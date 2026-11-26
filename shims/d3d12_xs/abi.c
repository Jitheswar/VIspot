/* Xbox struct-return ABI adaptation for backend (vkd3d-proton) objects
 * (MIT OR Apache-2.0), clean-room.
 *
 * Titles built against the Xbox D3D12 headers call struct-returning methods
 * C-style: RCX = hidden return buffer, RDX = object (observed: device +0xd0
 * GetCustomHeapProperties called as (ret, device, 1, type)). Desktop
 * implementations expect RCX = object, RDX = return buffer.
 *
 * Objects the title receives directly from the backend (resources, heaps,
 * descriptor heaps, ...) keep their backend identity, so instead of wrapping
 * them, the few struct-returning slots of their vtables are replaced with
 * thunks that detect the convention per call: if [RDX] is the vtable and
 * [RCX] is not, RCX/RDX are swapped; otherwise the call is passed through
 * unchanged (desktop callers, including the backend itself, keep working).
 *
 * C returns aggregates of <= 8 bytes in RAX with no hidden pointer, so for
 * those methods (descriptor handles, LUID) the title calls f(this) and reads
 * RAX. "ret8" thunks supply a temporary return slot to the desktop
 * implementation and load it into RAX. These are title-convention only; the
 * backend never calls these getters through its vtables.
 */
#include "vispot_shim.h"
#include "d3d12_xs_internal.h"

#define MAX_PATCHES 32

typedef struct {
    void *vtbl; /* +0: backend vtable the slot belongs to */
    void *orig; /* +8: original implementation */
} patch_t;

__attribute__((used)) patch_t vs_abi_patches[MAX_PATCHES];
static LONG npatches;
static SRWLOCK lock = SRWLOCK_INIT;

#define ABI_THUNK(N)                                                                  \
    __asm__(".text\n.p2align 4\nvs_abi_thunk_" #N ":\n"                               \
            "  movq vs_abi_patches+16*" #N "(%rip), %rax\n"                           \
            "  cmpq %rax, (%rdx)\n  jne 1f\n"                                         \
            "  cmpq %rax, (%rcx)\n  je 1f\n"                                          \
            "  xchgq %rcx, %rdx\n"                                                    \
            "1:\n  jmpq *vs_abi_patches+16*" #N "+8(%rip)\n");                        \
    extern char vs_abi_thunk_##N[];

ABI_THUNK(0) ABI_THUNK(1) ABI_THUNK(2) ABI_THUNK(3) ABI_THUNK(4) ABI_THUNK(5) ABI_THUNK(6)
ABI_THUNK(7) ABI_THUNK(8) ABI_THUNK(9) ABI_THUNK(10) ABI_THUNK(11) ABI_THUNK(12) ABI_THUNK(13)
ABI_THUNK(14) ABI_THUNK(15) ABI_THUNK(16) ABI_THUNK(17) ABI_THUNK(18) ABI_THUNK(19) ABI_THUNK(20)
ABI_THUNK(21) ABI_THUNK(22) ABI_THUNK(23) ABI_THUNK(24) ABI_THUNK(25) ABI_THUNK(26) ABI_THUNK(27)
ABI_THUNK(28) ABI_THUNK(29) ABI_THUNK(30) ABI_THUNK(31)

/* ret8 thunk N: entry rsp%16==8; sub 0x38 -> aligned, 32 B shadow + slot at 0x28. */
#define RET8_THUNK(N)                                                                 \
    __asm__(".text\n.p2align 4\nvs_abi_ret8_" #N ":\n"                              \
            "  subq $0x38, %rsp\n  leaq 0x28(%rsp), %rdx\n"                          \
            "  callq *vs_abi_patches+16*" #N "+8(%rip)\n"                            \
            "  movq 0x28(%rsp), %rax\n  addq $0x38, %rsp\n  ret\n");                \
    extern char vs_abi_ret8_##N[];

RET8_THUNK(0) RET8_THUNK(1) RET8_THUNK(2) RET8_THUNK(3) RET8_THUNK(4) RET8_THUNK(5) RET8_THUNK(6)
RET8_THUNK(7) RET8_THUNK(8) RET8_THUNK(9) RET8_THUNK(10) RET8_THUNK(11) RET8_THUNK(12)
RET8_THUNK(13) RET8_THUNK(14) RET8_THUNK(15) RET8_THUNK(16) RET8_THUNK(17) RET8_THUNK(18)
RET8_THUNK(19) RET8_THUNK(20) RET8_THUNK(21) RET8_THUNK(22) RET8_THUNK(23) RET8_THUNK(24)
RET8_THUNK(25) RET8_THUNK(26) RET8_THUNK(27) RET8_THUNK(28) RET8_THUNK(29) RET8_THUNK(30)
RET8_THUNK(31)

static void *const ret8_thunks[MAX_PATCHES] = {
    vs_abi_ret8_0, vs_abi_ret8_1, vs_abi_ret8_2, vs_abi_ret8_3, vs_abi_ret8_4, vs_abi_ret8_5,
    vs_abi_ret8_6, vs_abi_ret8_7, vs_abi_ret8_8, vs_abi_ret8_9, vs_abi_ret8_10, vs_abi_ret8_11,
    vs_abi_ret8_12, vs_abi_ret8_13, vs_abi_ret8_14, vs_abi_ret8_15, vs_abi_ret8_16, vs_abi_ret8_17,
    vs_abi_ret8_18, vs_abi_ret8_19, vs_abi_ret8_20, vs_abi_ret8_21, vs_abi_ret8_22, vs_abi_ret8_23,
    vs_abi_ret8_24, vs_abi_ret8_25, vs_abi_ret8_26, vs_abi_ret8_27, vs_abi_ret8_28, vs_abi_ret8_29,
    vs_abi_ret8_30, vs_abi_ret8_31,
};

static void *const thunks[MAX_PATCHES] = {
    vs_abi_thunk_0, vs_abi_thunk_1, vs_abi_thunk_2, vs_abi_thunk_3, vs_abi_thunk_4,
    vs_abi_thunk_5, vs_abi_thunk_6, vs_abi_thunk_7, vs_abi_thunk_8, vs_abi_thunk_9,
    vs_abi_thunk_10, vs_abi_thunk_11, vs_abi_thunk_12, vs_abi_thunk_13, vs_abi_thunk_14,
    vs_abi_thunk_15, vs_abi_thunk_16, vs_abi_thunk_17, vs_abi_thunk_18, vs_abi_thunk_19,
    vs_abi_thunk_20, vs_abi_thunk_21, vs_abi_thunk_22, vs_abi_thunk_23, vs_abi_thunk_24,
    vs_abi_thunk_25, vs_abi_thunk_26, vs_abi_thunk_27, vs_abi_thunk_28, vs_abi_thunk_29,
    vs_abi_thunk_30, vs_abi_thunk_31,
};

int abi_patch_object(void *obj, const abi_slot *slots, unsigned nslots, const char *what) {
    if (!obj) return 0;
    void **vtbl = *(void ***)obj;
    AcquireSRWLockExclusive(&lock);
    int ok = 1;
    for (unsigned i = 0; i < nslots && ok; i++) {
        void **entry = &vtbl[slots[i].slot];
        int already = 0;
        for (LONG k = 0; k < npatches; k++)
            if (*entry == thunks[k] || *entry == ret8_thunks[k]) { already = 1; break; }
        if (already) continue;
        if (npatches >= MAX_PATCHES) { ok = 0; break; }
        LONG k = npatches;
        vs_abi_patches[k].vtbl = vtbl;
        vs_abi_patches[k].orig = *entry;
        DWORD old;
        if (!VirtualProtect(entry, sizeof(void *), PAGE_READWRITE, &old)) { ok = 0; break; }
        InterlockedExchangePointer(entry, slots[i].ret8 ? ret8_thunks[k] : thunks[k]);
        VirtualProtect(entry, sizeof(void *), old, &old);
        npatches = k + 1;
        VS_INFO("d3d12_xs: ABI patch %s vtbl %p slot %u%s (orig %p)", what, (void *)vtbl, slots[i].slot,
                slots[i].ret8 ? " ret8" : "",
                vs_abi_patches[k].orig);
    }
    ReleaseSRWLockExclusive(&lock);
    if (!ok) vs_log("d3d12_xs: ABI patching of %s failed (patches=%ld)", what, npatches);
    return ok;
}

/* Original implementation behind a patched slot (NULL if not patched). */
void *abi_original(void **vtbl, unsigned slot) {
    void *cur = vtbl[slot];
    for (LONG k = 0; k < npatches; k++)
        if (cur == thunks[k] || cur == ret8_thunks[k]) return vs_abi_patches[k].orig;
    return NULL;
}
