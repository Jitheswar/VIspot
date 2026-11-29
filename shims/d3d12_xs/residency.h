/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Texture residency policy (pure C, no D3D12): a 64 KiB tile allocator over
 * fixed-size memory pools, and the eviction choice. texture_upload.c applies
 * it to reserved (sparse) backend images; tests/win/residency_policy.c tests it.
 *
 * Lossless by construction: only "CPU-sourced" textures are evictable. Their
 * title memory is the source of truth and the backend image is a cache of it,
 * so an evicted texture is rebound and re-uploaded in full from title memory
 * before any submission that can reach it. */
#ifndef VISPOT_RESIDENCY_H
#define VISPOT_RESIDENCY_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define RZ_TILE 65536u

/* One pool = one backend heap of `tiles` tiles; bitmap of used tiles. */
typedef struct {
    uint32_t tiles, used;
    uint64_t *bits;
    void *heap; /* backend ID3D12Heap (opaque here) */
} rz_pool;

static inline int rz_bit(const rz_pool *p, uint32_t i) { return (int)(p->bits[i >> 6] >> (i & 63) & 1); }
static inline void rz_set(rz_pool *p, uint32_t first, uint32_t n, int on) {
    for (uint32_t i = first; i < first + n; i++) {
        if (on) p->bits[i >> 6] |= 1ull << (i & 63);
        else p->bits[i >> 6] &= ~(1ull << (i & 63));
    }
    p->used = on ? p->used + n : p->used - n;
}
static inline int rz_pool_init(rz_pool *p, uint32_t tiles, void *heap) {
    memset(p, 0, sizeof *p);
    p->bits = calloc((tiles + 63) / 64, sizeof(uint64_t));
    if (!p->bits) return 0;
    p->tiles = tiles;
    p->heap = heap;
    return 1;
}
static inline void rz_pool_free(rz_pool *p) { free(p->bits); memset(p, 0, sizeof *p); }

/* First-fit contiguous run of n tiles; returns the first tile or UINT32_MAX. */
static inline uint32_t rz_pool_alloc(rz_pool *p, uint32_t n) {
    if (!n || n > p->tiles - p->used) return UINT32_MAX;
    uint32_t run = 0;
    for (uint32_t i = 0; i < p->tiles; i++) {
        if ((i & 63) == 0 && run == 0 && p->bits[i >> 6] == UINT64_MAX) { i += 63; continue; }
        if (rz_bit(p, i)) { run = 0; continue; }
        if (++run == n) {
            uint32_t first = i + 1 - n;
            rz_set(p, first, n, 1);
            return first;
        }
    }
    return UINT32_MAX;
}
static inline void rz_pool_release(rz_pool *p, uint32_t first, uint32_t n) { rz_set(p, first, n, 0); }

/* Eviction candidates as seen by the policy. */
typedef struct {
    uint64_t last_used;   /* submission epoch the texture was last reachable */
    uint32_t tiles;
    unsigned resident : 1, reachable : 1, pinned : 1, evict : 1;
} rz_entry;

typedef struct { const rz_entry *e; uint32_t i; } rz_order;
static inline int rz_older(const void *a, const void *b) {
    const rz_entry *x = ((const rz_order *)a)->e, *y = ((const rz_order *)b)->e;
    if (x->last_used != y->last_used) return x->last_used < y->last_used ? -1 : 1;
    return x->tiles > y->tiles ? -1 : x->tiles < y->tiles; /* larger first at equal age */
}

/* Marks entries to evict so that resident tiles drop to `target` tiles or
 * below. Only resident, unpinned entries that are not reachable now and were
 * last reachable at least `min_age` epochs before `now` are candidates; the
 * least recently reachable go first. Returns the tiles marked. */
static inline uint64_t rz_choose_evictions(rz_entry *e, uint32_t n, uint64_t resident_tiles, uint64_t target,
                                           uint64_t now, uint64_t min_age) {
    for (uint32_t i = 0; i < n; i++) e[i].evict = 0;
    if (resident_tiles <= target) return 0;
    rz_order *o = malloc((size_t)n * sizeof *o + 1);
    if (!o) return 0;
    uint32_t m = 0;
    for (uint32_t i = 0; i < n; i++)
        if (e[i].resident && !e[i].pinned && !e[i].reachable && now - e[i].last_used >= min_age)
            o[m++] = (rz_order){&e[i], i};
    qsort(o, m, sizeof *o, rz_older);
    uint64_t freed = 0;
    for (uint32_t k = 0; k < m && resident_tiles - freed > target; k++) {
        e[o[k].i].evict = 1;
        freed += e[o[k].i].tiles;
    }
    free(o);
    return freed;
}
#endif
