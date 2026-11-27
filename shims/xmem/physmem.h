/* xmem physical-page backend interface (MIT OR Apache-2.0). */
#ifndef VISPOT_PHYSMEM_H
#define VISPOT_PHYSMEM_H
#include <stdint.h>

#define PHYS_NO_PAGE (~(uint64_t)0)

void *phys_reserve(void *addr, uint64_t size);                /* MEM_PHYSICAL reservation */
int phys_alloc_pages(uint64_t *count, uint64_t *pfns);         /* all-or-short; returns 1 if all */
int phys_free_pages(uint64_t *count, const uint64_t *pfns);
int phys_map(void *va, uint64_t count, const uint64_t *pfns);  /* pfns NULL => unmap */
int phys_map_scatter(void *const *vas, uint64_t count, const uint64_t *pfns);
uint64_t phys_pages_in_use(void);
int phys_mapped_run(const void *va, void **base, uint64_t *size);
int phys_alias(void *dst, const void *src, uint64_t count);  /* src NULL => unmap */
#endif
