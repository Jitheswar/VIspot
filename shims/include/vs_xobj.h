/* Xbox-layout wrapper objects (MIT OR Apache-2.0).
 *
 * Memory layout:  [vs_xmeta (VS_XMETA_SIZE bytes)][vtbl*][body ... body_size]
 *                                                 ^ object pointer handed to the title
 * The title may read/write fields inside the object body (Xbox D3D12 records
 * commands inline through cursors at fixed offsets), so implementation state
 * lives in the metadata block *before* the object, never inside it.
 *
 * Each object owns a 192-slot vtable (meta->slots). Slot kinds:
 *   - forward:  register-preserving asm thunk that swaps `this` for meta->real
 *               and tail-jumps to the same slot of the real (desktop) object.
 *               The first call of each slot is logged ("FWD").
 *   - trace:    logs "UNIMPL dll!{name}[slot]" and returns meta->def_ret.
 *   - custom:   set meta->slots[k] to an implementation taking the Xbox object.
 */
#ifndef VS_XOBJ_H
#define VS_XOBJ_H
#include "vispot_shim.h"
#include <stddef.h>

#define VS_XSLOTS 192
#define VS_XMETA_SIZE 0x100
#define VS_XMETA_CLS_OFF 0x40

/* Per-class call counters shared by every wrapper with the same class name.
 * Keeping calls[] and shared vtables out of vs_xmeta shrinks PSO wrappers
 * from >4 KiB to ~368 B (story loading keeps ~85,000 PSO wrappers live). */
typedef struct vs_xclass {
    volatile LONG calls[VS_XSLOTS]; /* +0x00: indexed directly by VS_FWD(K) */
    char name[48];
} vs_xclass;

typedef struct vs_xmeta {
    void *real;            /* +0x00: wrapped desktop object (or NULL) */
    const char *dll;       /* +0x08 */
    uint64_t def_ret;      /* +0x10 */
    volatile LONG refs;    /* +0x18 */
    uint32_t body_size;    /* +0x1c */
    void *user;            /* +0x20: implementation state */
    uint64_t flags;        /* +0x28: implementation flags */
    void *texture_ops;     /* +0x30: D3D12.X list's recorded texture barriers */
    void *aux;             /* +0x38: implementation state (pending pipeline job) */
    vs_xclass *cls;        /* +0x40: per-class call counters and name */
    void **slots;          /* +0x48: vtable pointer (owned or shared) */
    void *block;           /* +0x50: heap block holding this wrapper (vs_xobj_free) */
    const char *name;      /* +0x58: class name (points into cls->name) */
    uint64_t own_slots;    /* +0x60: non-zero if vs_xobj_free frees slots */
} vs_xmeta;

_Static_assert(offsetof(vs_xmeta, cls) == VS_XMETA_CLS_OFF, "cls offset");
_Static_assert(offsetof(vs_xclass, calls) == 0, "calls at offset 0");
_Static_assert(sizeof(vs_xmeta) <= VS_XMETA_SIZE, "meta size");

static inline vs_xclass *vs_xobj_class(const char *name) {
    static vs_xclass table[64];
    static SRWLOCK lk = SRWLOCK_INIT;
    vs_xclass *out = &table[63];
    AcquireSRWLockExclusive(&lk);
    for (int i = 0; i < 64; i++) {
        if (!table[i].name[0]) {
            snprintf(table[i].name, sizeof table[i].name, "%s", name ? name : "?");
            out = &table[i];
            break;
        }
        if (!strcmp(table[i].name, name ? name : "?")) {
            out = &table[i];
            break;
        }
    }
    ReleaseSRWLockExclusive(&lk);
    return out;
}

static inline void vs_fmt_guid_ext(const GUID *g, char *out, size_t n) {
    if (!g) { snprintf(out, n, "(null)"); return; }
    snprintf(out, n, "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             (unsigned long)g->Data1, g->Data2, g->Data3, g->Data4[0], g->Data4[1],
             g->Data4[2], g->Data4[3], g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
}

static inline vs_xmeta *vs_meta(void *obj) { return (vs_xmeta *)((char *)obj - VS_XMETA_SIZE); }
static inline void *vs_real(void *obj) { return vs_meta(obj)->real; }

/* Called by forward thunks on the first call of a slot (all arg regs preserved). */
/* First call of a forwarded slot is logged once per (class name, slot) across
 * all objects of that class. */
__attribute__((used)) static void vs_xobj_log_first(void *obj, uint32_t slot, void *ret) {
    vs_xmeta *m = vs_meta(obj);
    static struct { char name[48]; uint64_t seen[(VS_XSLOTS + 63) / 64]; } cls[32];
    static SRWLOCK lk = SRWLOCK_INIT;
    int first = 1;
    AcquireSRWLockExclusive(&lk);
    for (int i = 0; i < 32; i++) {
        if (!cls[i].name[0]) snprintf(cls[i].name, sizeof cls[i].name, "%s", m->name);
        if (strcmp(cls[i].name, m->name)) continue;
        first = !(cls[i].seen[slot / 64] & (1ull << (slot % 64)));
        cls[i].seen[slot / 64] |= 1ull << (slot % 64);
        break;
    }
    ReleaseSRWLockExclusive(&lk);
    if (first) VS_INFO("FWD %s!{%s}[%u] (+%#x) first call, caller=%p", m->dll, m->name, slot, slot * 8, ret);
}

#define VS_STR_(x) #x
#define VS_STR(x) VS_STR_(x)

/* Forward thunk for slot K (see header comment). Entry rsp%16==8; after 4
 * pushes and sub 0x68, rsp%16==0 with 32 bytes shadow space + xmm0-3 saves. */
#define VS_FWD(K)                                                                    \
    __asm__(".text\n.p2align 4\nvs_fwd_" #K ":\n"                                     \
            "  movq (" VS_STR(VS_XMETA_CLS_OFF) "-" VS_STR(VS_XMETA_SIZE) ")(%rcx), %r10\n" \
            "  movl $1, %eax\n"                                                       \
            "  lock xaddl %eax, (4*" #K ")(%r10)\n"                                   \
            "  testl %eax, %eax\n  jnz 1f\n"                                          \
            "  pushq %rcx\n  pushq %rdx\n  pushq %r8\n  pushq %r9\n  subq $0x68, %rsp\n" \
            "  movdqu %xmm0, 0x20(%rsp)\n  movdqu %xmm1, 0x30(%rsp)\n"               \
            "  movdqu %xmm2, 0x40(%rsp)\n  movdqu %xmm3, 0x50(%rsp)\n"               \
            "  movl $" #K ", %edx\n  movq 0x88(%rsp), %r8\n"                          \
            "  call vs_xobj_log_first\n"                                              \
            "  movdqu 0x20(%rsp), %xmm0\n  movdqu 0x30(%rsp), %xmm1\n"               \
            "  movdqu 0x40(%rsp), %xmm2\n  movdqu 0x50(%rsp), %xmm3\n"               \
            "  addq $0x68, %rsp\n  popq %r9\n  popq %r8\n  popq %rdx\n  popq %rcx\n"  \
            "1:\n  movq -" VS_STR(VS_XMETA_SIZE) "(%rcx), %rcx\n"                     \
            "  movq (%rcx), %rax\n  jmpq *(8*" #K ")(%rax)\n");                      \
    extern char vs_fwd_##K[];

/* Swap-forward thunk for struct-returning slot K. Xbox titles declare D3D12
 * struct returns C-style (ret = f(this, ...)): hidden return pointer in RCX,
 * object in RDX. Desktop implementations expect this=RCX, ret=RDX. Swap,
 * replace the wrapper with the real object and tail-jump (RAX = ret in both). */
#define VS_FWDSWAP(K)                                                                \
    __asm__(".text\n.p2align 4\nvs_fwdswap_" #K ":\n"                              \
            "  xchgq %rcx, %rdx\n"                                                  \
            "  movq -" VS_STR(VS_XMETA_SIZE) "(%rcx), %rcx\n"                        \
            "  movq (%rcx), %rax\n  jmpq *(8*" #K ")(%rax)\n");                     \
    extern char vs_fwdswap_##K[];

/* Forward thunk for a slot returning an aggregate <= 8 bytes: the title's
 * C-style call passes only `this` and reads RAX; the desktop implementation
 * wants a hidden return pointer in RDX. */
#define VS_FWDRET8(K)                                                                \
    __asm__(".text\n.p2align 4\nvs_fwdret8_" #K ":\n"                              \
            "  subq $0x38, %rsp\n  leaq 0x28(%rsp), %rdx\n"                          \
            "  movq -" VS_STR(VS_XMETA_SIZE) "(%rcx), %rcx\n"                        \
            "  movq (%rcx), %rax\n  callq *(8*" #K ")(%rax)\n"                      \
            "  movq 0x28(%rsp), %rax\n  addq $0x38, %rsp\n  ret\n");                \
    extern char vs_fwdret8_##K[];

/* Trace slot K. */
#define VS_XTR(K)                                                                    \
    static uint64_t vs_xtr_##K(void *obj, uint64_t a, uint64_t b, uint64_t c) {       \
        vs_xmeta *m = vs_meta(obj);                                                   \
        LONG n = InterlockedIncrement(&m->cls->calls[K]);                             \
        if (vs_should_log(n))                                                         \
            vs_log("UNIMPL %s!{%s}[%d] (+%#x) #%ld (%#llx, %#llx, %#llx) caller=%p -> %#llx", \
                   m->dll, m->name, K, K * 8, n, (unsigned long long)a,               \
                   (unsigned long long)b, (unsigned long long)c,                      \
                   __builtin_return_address(0), (unsigned long long)m->def_ret);      \
        return m->def_ret;                                                            \
    }

#define VS_X10(M, n) M(n##0) M(n##1) M(n##2) M(n##3) M(n##4) M(n##5) M(n##6) M(n##7) M(n##8) M(n##9)
#define VS_XALL(M) M(0) M(1) M(2) M(3) M(4) M(5) M(6) M(7) M(8) M(9) VS_X10(M, 1) VS_X10(M, 2) \
    VS_X10(M, 3) VS_X10(M, 4) VS_X10(M, 5) VS_X10(M, 6) VS_X10(M, 7) VS_X10(M, 8) VS_X10(M, 9) \
    VS_X10(M, 10) VS_X10(M, 11) VS_X10(M, 12) VS_X10(M, 13) VS_X10(M, 14) VS_X10(M, 15) \
    VS_X10(M, 16) VS_X10(M, 17) VS_X10(M, 18) M(190) M(191)

VS_XALL(VS_FWD)
VS_XALL(VS_XTR)

#define VS_FWD_PTR(K) (void *)vs_fwd_##K,
#define VS_XTR_PTR(K) (void *)vs_xtr_##K,
static void *const vs_fwd_table[VS_XSLOTS] = { VS_XALL(VS_FWD_PTR) };
static void *const vs_xtr_table[VS_XSLOTS] = { VS_XALL(VS_XTR_PTR) };

/* Initializes a shared vtable: slots [0, nfwd) forward, the rest trace. */
static inline void vs_xobj_init_vtable(void *slots[VS_XSLOTS], unsigned nfwd) {
    for (unsigned k = 0; k < VS_XSLOTS; k++)
        slots[k] = k < nfwd ? vs_fwd_table[k] : vs_xtr_table[k];
}

/* Creates a wrapper sharing an immutable vtable (zero per-object vtable RAM). */
#define VS_XOBJ_ALIGN 64
static inline void *vs_xobj_new_shared(const char *dll, const char *name, void *real, void **shared_slots,
                                       uint32_t body_size) {
    char *block = (char *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                    VS_XOBJ_ALIGN + VS_XMETA_SIZE + 8 + body_size);
    if (!block) return NULL;
    char *base = (char *)(((uintptr_t)block + VS_XOBJ_ALIGN - 1) & ~(uintptr_t)(VS_XOBJ_ALIGN - 1));
    vs_xmeta *m = (vs_xmeta *)base;
    vs_xclass *cls = vs_xobj_class(name);
    m->block = block;
    m->real = real;
    m->dll = dll;
    m->def_ret = VS_E_NOTIMPL;
    m->refs = 1;
    m->body_size = body_size;
    m->cls = cls;
    m->name = cls->name;
    m->slots = shared_slots;
    m->own_slots = 0;
    void *obj = base + VS_XMETA_SIZE;
    *(void ***)obj = m->slots;
    return obj;
}

/* Creates a wrapper with its own mutable vtable. Slots [0, nfwd) forward to
 * `real` (if non-NULL); the rest trace. */
static inline void *vs_xobj_new(const char *dll, const char *name, void *real, unsigned nfwd,
                                uint32_t body_size) {
    void **slots = (void **)HeapAlloc(GetProcessHeap(), 0, VS_XSLOTS * sizeof(void *));
    if (!slots) return NULL;
    vs_xobj_init_vtable(slots, real ? nfwd : 0);
    void *obj = vs_xobj_new_shared(dll, name, real, slots, body_size);
    if (!obj) {
        HeapFree(GetProcessHeap(), 0, slots);
        return NULL;
    }
    vs_meta(obj)->own_slots = 1;
    return obj;
}

/* Frees a wrapper from vs_xobj_new / vs_xobj_new_shared, given its metadata. */
static inline void vs_xobj_free(vs_xmeta *m) {
    if (!m) return;
    void *slots = m->own_slots ? (void *)m->slots : NULL;
    void *block = m->block;
    if (slots) HeapFree(GetProcessHeap(), 0, slots);
    HeapFree(GetProcessHeap(), 0, block);
}

#endif
