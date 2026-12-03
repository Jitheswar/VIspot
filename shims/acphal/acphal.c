/* acphal shim (MIT OR Apache-2.0).
 *
 * APU memory API (GDK apu.h signatures):
 *   HRESULT ApuCreateHeap(UINT32 cachedBytes, UINT32 nonCachedBytes);
 *   HRESULT ApuAlloc(void **va, APU_ADDRESS *apu, UINT32 size, UINT32 align, UINT32 flags);
 *   HRESULT ApuFree(void *va);
 *   BOOL ApuIsVirtualAddressValid(const void *va, BOOL cached);
 *   APU_ADDRESS ApuMapVirtualAddress(const void *va);   void *ApuMapApuAddress(APU_ADDRESS);
 * APU_ADDRESS is a 32-bit address in the audio processor's space. There is no
 * audio coprocessor here: the heaps are plain process memory and APU addresses
 * are offsets into one 32-bit window (cached heap first, then non-cached).
 * Title evidence: ApuCreateHeap(cachedMiB << 20, 0x226e00) from 0x1443ad938,
 * on the "Fake Audio Mixer" path. SHAPE hardware contexts (AcpHal*) stay
 * logged stubs until the title shows it requires them. */
#include "vispot_shim.h"
#include <stdint.h>

#define APU_BASE 0x10000u   /* APU address of the first heap byte (0 stays invalid) */
#define APU_FLAG_CACHED 1u  /* ApuAlloc flags bit: allocate from the cached heap (assumed) */
#define MAX_BLOCKS 65536

typedef struct { uint32_t off, size; int used; } block;
typedef struct {
    uint8_t *base;
    uint32_t size, apu, used_end;
    block *b;
    unsigned n;
} heap_t;

static SRWLOCK lock = SRWLOCK_INIT;
static heap_t heaps[2]; /* 0 = cached, 1 = non-cached */
static int created;
static int eager_zero;

static int heap_init(heap_t *h, uint32_t size, uint32_t apu) {
    h->size = size;
    h->apu = apu;
    if (!size) return 1;
    h->base = VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    h->b = HeapAlloc(GetProcessHeap(), 0, MAX_BLOCKS * sizeof *h->b);
    if (!h->base || !h->b) return 0;
    h->b[0] = (block){0, size, 0};
    h->n = 1;
    return 1;
}

__declspec(dllexport) HRESULT WINAPI ApuCreateHeap(UINT32 cached, UINT32 noncached) {
    AcquireSRWLockExclusive(&lock);
    HRESULT hr = S_OK;
    if (created) hr = HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);
    else if ((uint64_t)cached + noncached + APU_BASE > UINT32_MAX) hr = E_INVALIDARG;
    else if (!heap_init(&heaps[0], cached, APU_BASE) || !heap_init(&heaps[1], noncached, APU_BASE + cached))
        hr = E_OUTOFMEMORY;
    else {
        char mode[2];
        eager_zero = GetEnvironmentVariableA("VISPOT_APU_EAGER_ZERO", mode, sizeof mode) == 1 && mode[0] == '1';
        created = 1;
    }
    ReleaseSRWLockExclusive(&lock);
    vs_log("acphal: ApuCreateHeap(cached=%#x, noncached=%#x) -> %#lx", cached, noncached, (unsigned long)hr);
    return hr;
}

static heap_t *heap_of(const void *va) {
    for (int i = 0; i < 2; i++) {
        const uint8_t *p = va;
        if (heaps[i].base && p >= heaps[i].base && p < heaps[i].base + heaps[i].size) return &heaps[i];
    }
    return NULL;
}

__declspec(dllexport) HRESULT WINAPI ApuAlloc(void **va, UINT32 *apu, UINT32 size, UINT32 align, UINT32 flags) {
    if (!va || !size) return E_INVALIDARG;
    if (!align) align = 16;
    if (align & (align - 1)) return E_INVALIDARG;
    AcquireSRWLockExclusive(&lock);
    heap_t *h = &heaps[(flags & APU_FLAG_CACHED) ? 0 : 1];
    if (!h->base) h = &heaps[h == &heaps[0] ? 1 : 0]; /* only one heap configured */
    HRESULT hr = E_OUTOFMEMORY;
    for (unsigned i = 0; h->base && i < h->n; i++) {
        block *b = &h->b[i];
        if (b->used) continue;
        uint32_t start = (b->off + align - 1) & ~(align - 1), pad = start - b->off;
        if (pad > b->size || b->size - pad < size) continue;
        if (h->n + 2 > MAX_BLOCKS) break;
        uint32_t tail = b->size - pad - size;
        if (pad) { /* keep the alignment gap free */
            memmove(&h->b[i + 1], &h->b[i], (h->n - i) * sizeof *b);
            h->n++;
            h->b[i].size = pad;
            b = &h->b[++i];
            b->off = start;
        }
        b->size = size;
        b->used = 1;
        if (tail) {
            memmove(&h->b[i + 2], &h->b[i + 1], (h->n - i - 1) * sizeof *b);
            h->n++;
            h->b[i + 1] = (block){start + size, tail, 0};
        }
        /* VirtualAlloc already supplies zeroes for bytes never handed out.
         * Keep those pages demand-zero until the caller accesses them, and
         * explicitly clear the part of the block that could have been used. */
        uint32_t end = start + size;
        uint32_t clear_end = eager_zero || end < h->used_end ? end : h->used_end;
        if (clear_end > start) memset(h->base + start, 0, clear_end - start);
        if (end > h->used_end) h->used_end = end;
        *va = h->base + start;
        if (apu) *apu = h->apu + start;
        hr = S_OK;
        break;
    }
    ReleaseSRWLockExclusive(&lock);
    static volatile LONG n;
    if (FAILED(hr) || vs_should_log(InterlockedIncrement(&n)))
        vs_log("acphal: ApuAlloc(size=%#x, align=%#x, flags=%#x) -> %#lx", size, align, flags, (unsigned long)hr);
    return hr;
}

__declspec(dllexport) HRESULT WINAPI ApuFree(void *va) {
    AcquireSRWLockExclusive(&lock);
    heap_t *h = heap_of(va);
    HRESULT hr = E_INVALIDARG;
    if (h) {
        uint32_t off = (uint32_t)((uint8_t *)va - h->base);
        for (unsigned i = 0; i < h->n; i++) {
            if (h->b[i].off != off || !h->b[i].used) continue;
            h->b[i].used = 0;
            if (i + 1 < h->n && !h->b[i + 1].used) { /* merge with next */
                h->b[i].size += h->b[i + 1].size;
                memmove(&h->b[i + 1], &h->b[i + 2], (h->n - i - 2) * sizeof *h->b);
                h->n--;
            }
            if (i > 0 && !h->b[i - 1].used) { /* merge with previous */
                h->b[i - 1].size += h->b[i].size;
                memmove(&h->b[i], &h->b[i + 1], (h->n - i - 1) * sizeof *h->b);
                h->n--;
            }
            hr = S_OK;
            break;
        }
    }
    ReleaseSRWLockExclusive(&lock);
    if (FAILED(hr)) vs_log("acphal: ApuFree(%p) of unknown block", va);
    return hr;
}

__declspec(dllexport) BOOL WINAPI ApuIsVirtualAddressValid(const void *va, BOOL cached) {
    heap_t *h = heap_of(va);
    return h && (h == &heaps[0]) == !!cached;
}

__declspec(dllexport) UINT32 WINAPI ApuMapVirtualAddress(const void *va) {
    heap_t *h = heap_of(va);
    return h ? h->apu + (uint32_t)((const uint8_t *)va - h->base) : 0;
}

__declspec(dllexport) void *WINAPI ApuMapApuAddress(UINT32 apu) {
    for (int i = 0; i < 2; i++)
        if (heaps[i].base && apu >= heaps[i].apu && apu - heaps[i].apu < heaps[i].size)
            return heaps[i].base + (apu - heaps[i].apu);
    return NULL;
}

/* ---- SHAPE contexts and the AcpHal object -------------------------------
 * There is no SHAPE coprocessor (XMA decode, SRC, EQ/compressor); the title's
 * software mixer path only needs the bookkeeping to succeed.
 * AcpHalAllocateShapeContexts(SHAPE_CONTEXTS *s) (title 0x1443aec40): u32
 * context counts at +0x00..+0x10 (the title asks for 350 at +0x10) and the
 * matching context-array pointers at +0x18 + 8*i, which the title zeroes as
 * count * 64 bytes. Arrays are allocated generously (256 B per context). */
#define SHAPE_TYPES 5
#define SHAPE_CTX_BYTES 256
static void *shape_arrays[SHAPE_TYPES];

__declspec(dllexport) HRESULT WINAPI AcpHalAllocateShapeContexts(uint8_t *s) {
    if (!s) return E_INVALIDARG;
    for (int i = 0; i < SHAPE_TYPES; i++) {
        uint32_t n = *(uint32_t *)(s + 4 * i);
        void *a = NULL;
        if (n) {
            a = VirtualAlloc(NULL, (SIZE_T)n * SHAPE_CTX_BYTES, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (!a) return E_OUTOFMEMORY;
        }
        shape_arrays[i] = a;
        *(void **)(s + 0x18 + 8 * i) = a;
    }
    vs_log("acphal: AcpHalAllocateShapeContexts(counts %u %u %u %u %u) -> S_OK (no SHAPE hardware)",
           *(uint32_t *)s, *(uint32_t *)(s + 4), *(uint32_t *)(s + 8), *(uint32_t *)(s + 12), *(uint32_t *)(s + 16));
    return S_OK;
}

__declspec(dllexport) HRESULT WINAPI AcpHalReleaseShapeContexts(void) {
    for (int i = 0; i < SHAPE_TYPES; i++)
        if (shape_arrays[i]) { VirtualFree(shape_arrays[i], 0, MEM_RELEASE); shape_arrays[i] = NULL; }
    return S_OK;
}

/* IAcpHal (AcpHalCreate(&hal)): the title calls slot 0 as (0x1000, 0x1000) and
 * slot 2 as (2, 0xf0f0f0f0, -1, &u32, 0), both checked as HRESULTs. Without a
 * coprocessor every method accepts and reports success; first calls are logged
 * with their arguments so the interface can be filled in as the title uses it. */
#define HAL_SLOTS 32
static uint64_t hal_call(unsigned slot, uint64_t a, uint64_t b, uint64_t c) {
    static volatile LONG seen[HAL_SLOTS];
    if (slot < HAL_SLOTS && !InterlockedExchange(&seen[slot], 1))
        vs_log("acphal: IAcpHal[%u] first call (%#llx, %#llx, %#llx) -> S_OK", slot, (unsigned long long)a,
               (unsigned long long)b, (unsigned long long)c);
    return S_OK;
}
#define HAL_FN(k) static uint64_t WINAPI hal_##k(void *t, uint64_t a, uint64_t b, uint64_t c) { (void)t; return hal_call(k, a, b, c); }
HAL_FN(0) HAL_FN(1) HAL_FN(2) HAL_FN(3) HAL_FN(4) HAL_FN(5) HAL_FN(6) HAL_FN(7)
HAL_FN(8) HAL_FN(9) HAL_FN(10) HAL_FN(11) HAL_FN(12) HAL_FN(13) HAL_FN(14) HAL_FN(15)
HAL_FN(16) HAL_FN(17) HAL_FN(18) HAL_FN(19) HAL_FN(20) HAL_FN(21) HAL_FN(22) HAL_FN(23)
HAL_FN(24) HAL_FN(25) HAL_FN(26) HAL_FN(27) HAL_FN(28) HAL_FN(29) HAL_FN(30) HAL_FN(31)
static void *const hal_vtbl[HAL_SLOTS] = {
    hal_0, hal_1, hal_2, hal_3, hal_4, hal_5, hal_6, hal_7, hal_8, hal_9, hal_10, hal_11, hal_12, hal_13, hal_14, hal_15,
    hal_16, hal_17, hal_18, hal_19, hal_20, hal_21, hal_22, hal_23, hal_24, hal_25, hal_26, hal_27, hal_28, hal_29, hal_30, hal_31,
};
static struct { void *const *vtbl; uint8_t body[0x100]; } hal = {hal_vtbl, {0}};

__declspec(dllexport) HRESULT WINAPI AcpHalCreate(void **out) {
    if (!out) return E_POINTER;
    *out = &hal;
    vs_log("acphal: AcpHalCreate -> %p (software-mixer object, no SHAPE hardware)", (void *)&hal);
    return S_OK;
}
