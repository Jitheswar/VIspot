#ifndef VISPOT_BVH_BUILDER_H
#define VISPOT_BVH_BUILDER_H

#include <stdint.h>
#include <string.h>

#define BVH_BUILDER_SPACE 0x56535054u
#define BVH_BUILDER_REGISTER 0u
#define BVH_THREAD_LIMIT_SPACE 0x56495350u
#define BVH_THREAD_LIMIT_REGISTER 0u
#define BVH_THREAD_LIMIT_WORDS 3u
#define BVH_BUILDER_UNIQUE 52u
#define BVH_BUILDER_CREATIONS 53u

typedef struct {
    uint32_t root; /* one-based index of the hidden VA SRV */
    uint32_t group[3];
} bvh_builder_pso;

static inline uint32_t bvh_group_count(uint32_t threads, uint32_t local) {
    return threads / local + (threads % local != 0);
}

typedef struct {
    uint64_t hash;
    uint32_t bytes;
    uint32_t checksum[4];
} bvh_builder_shader;

typedef struct {
    bvh_builder_shader shaders[BVH_BUILDER_UNIQUE];
    unsigned unique, created;
    int failed;
} bvh_builder_batch;

static inline int bvh_builder_ready(const bvh_builder_batch *b) {
    return !b->failed && b->unique == BVH_BUILDER_UNIQUE && b->created == BVH_BUILDER_CREATIONS;
}

/* Each of the 53 CreateComputePipelineStateX calls must succeed, including
 * the duplicate. Invalid or extra entries disable the batch permanently. */
static inline void bvh_builder_add(bvh_builder_batch *b, const bvh_builder_shader *shader) {
    if (b->failed || !shader || b->created == BVH_BUILDER_CREATIONS) {
        b->failed = 1;
        return;
    }
    for (unsigned i = 0; i < b->unique; i++) {
        const bvh_builder_shader *old = &b->shaders[i];
        if (old->hash == shader->hash && old->bytes == shader->bytes &&
            !memcmp(old->checksum, shader->checksum, sizeof old->checksum)) {
            ++b->created;
            return;
        }
    }
    if (b->unique == BVH_BUILDER_UNIQUE) {
        b->failed = 1;
        return;
    }
    b->shaders[b->unique++] = *shader;
    ++b->created;
}

#endif
