/* xmem physical-page backend interface (MIT OR Apache-2.0). */
#ifndef VISPOT_PHYSMEM_H
#define VISPOT_PHYSMEM_H
#include <windows.h>
#include <stdint.h>

#define PHYS_NO_PAGE (~(uint64_t)0)

void *phys_reserve(void *addr, uint64_t size);                /* MEM_PHYSICAL reservation */
int phys_alloc_pages(uint64_t *count, uint64_t *pfns);         /* all-or-short; returns 1 if all */
int phys_free_pages(uint64_t *count, const uint64_t *pfns);
int phys_map(void *va, uint64_t count, const uint64_t *pfns);  /* pfns NULL => unmap */
int phys_map_scatter(void *const *vas, uint64_t count, const uint64_t *pfns);
uint64_t phys_pages_in_use(void);
BOOL phys_resident_bytes(uint64_t *bytes);
void phys_stats(uint64_t *used_pages, uint64_t *total_pages, uint64_t *pending_free_pages);
uint64_t phys_backing_span(const void *va, BOOL *mapped);
int phys_mapped_run(const void *va, void **base, uint64_t *size);
int phys_pages_unaliased(const void *va, uint64_t size);
/* Map-change log: ranges changed since *seq (advanced); SIZE_MAX if the log overflowed. */
size_t phys_map_changes(uint64_t *seq, uintptr_t *va, uint64_t *len, size_t cap);
int phys_contig_run(const void *va, void **chunk_view, uint64_t *chunk_bytes, void **run_va, uint64_t *run_len,
                    uint64_t *run_chunk_off);
/* Perform a GPU host-pointer import with physical mappings held stable. */
typedef HRESULT (WINAPI *vispot_xmem_import_callback)(void *context);
typedef HRESULT (WINAPI *vispot_xmem_import_fn)(const void *base, uint64_t size,
                                               vispot_xmem_import_callback import, void *context);
HRESULT phys_import(const void *base, uint64_t size, vispot_xmem_import_callback import, void *context);
int phys_alias(void *dst, const void *src, uint64_t count);  /* src NULL => unmap */
/* Stale-placement tracking (VIspot-internal, d3d12_xs). */
uint64_t phys_map_generation(void);                             /* changes with every map change */
uint64_t phys_pages_of(const void *va, uint64_t pages, uint32_t *pfns); /* UINT32_MAX = unmapped */
void phys_gpu_ref(const uint32_t *pfns, uint64_t n, int delta); /* live GPU placements per page */
uint32_t phys_page_state(uint64_t pfn);

typedef struct {
    size_t page_index;
    void *address;
} vispot_xmem_alias;

/* The callback sees backing pages in request order and all their mapped
 * aliases. Addresses are valid during the callback, which must not reenter
 * xmem. A page may have no aliases and still have writable backing. */
typedef HRESULT (WINAPI *vispot_xmem_page_callback)(void *context, void *const *pages,
                                                   const vispot_xmem_alias *aliases, size_t alias_count);
typedef HRESULT (WINAPI *vispot_xmem_access_pages_fn)(const uint64_t *frames, size_t count,
                                                    vispot_xmem_page_callback callback, void *context);
HRESULT phys_access_pages(const uint64_t *indices, size_t count,
                          vispot_xmem_page_callback callback, void *context);

/* Reclaim guards (VIspot-internal, d3d12_xs). */
typedef void (WINAPI *vispot_xmem_guard_hook)(const uint32_t *owners, size_t count);
void phys_set_guard_hook(vispot_xmem_guard_hook hook);
BOOL phys_guard_available(void);
HRESULT phys_guard(void *va, uint64_t pages, uint32_t owner, uint64_t *pfns, void **views);
HRESULT phys_guard_discard(const uint64_t *pfns, uint64_t n);
HRESULT phys_guard_release(const uint64_t *pfns, uint64_t n, const uint8_t *data);
#define PHYS_ZERO_DATA ((const uint8_t *)(uintptr_t)1) /* release: discarded pages were all zero */
uint64_t phys_distinct_pages(const void *const *vas, const uint64_t *sizes, size_t n, uint64_t *stats);
size_t phys_guard_owners(const void *va, uint64_t len, uint32_t *owners, size_t cap);
#endif
