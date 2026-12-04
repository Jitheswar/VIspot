#ifndef VISPOT_BVH_BUILDER_H
#define VISPOT_BVH_BUILDER_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define BVH_BUILDER_SPACE 0x56535054u
#define BVH_BUILDER_REGISTER 0u
#define BVH_THREAD_LIMIT_SPACE 0x56495350u
#define BVH_THREAD_LIMIT_REGISTER 0u
#define BVH_THREAD_LIMIT_WORDS 3u
#define BVH_BUILDER_UNIQUE 52u
#define BVH_BUILDER_CREATIONS 53u

#define BVH_MAX_GROUP_THREADS 1024u

static inline uint32_t builder_word(const uint8_t *p) {
    uint32_t word;
    memcpy(&word, p, sizeof word);
    return word;
}

static inline int builder_dxil_group(const void *data, size_t len, uint32_t group[3]) {
    const uint8_t *p = data;
    if (!p || len < 32 || len > UINT32_MAX || memcmp(p, "DXBC", 4)) return 0;
    const uint32_t count = builder_word(p + 28);
    if (count > (len - 32) / 4) return 0;
    const uint32_t header_size = 32 + 4 * count;
    int dxil = 0, psv = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t off = builder_word(p + 32 + 4 * i);
        if (off < header_size || off > len - 8) return 0;
        uint32_t size = builder_word(p + off + 4);
        if (size > len - off - 8) return 0;
        if (!memcmp(p + off, "DXIL", 4)) {
            if (dxil || !size) return 0;
            dxil = 1;
        }
        if (memcmp(p + off, "PSV0", 4)) continue;
        if (psv || size < 52) return 0;
        const uint8_t *info = p + off + 8;
        /* PSVRuntimeInfo2/3 includes NumThreads at runtime-info offset 36. */
        uint32_t info_size = builder_word(info);
        if ((info_size != 48 && info_size != 52) || info_size > size - 4 || info[28] != 5)
            return 0;
        for (unsigned j = 0; j < 3; ++j) {
            group[j] = builder_word(info + 40 + 4 * j);
            if (!group[j] || group[j] > BVH_MAX_GROUP_THREADS) return 0;
        }
        if (group[0] * group[1] * group[2] > BVH_MAX_GROUP_THREADS) return 0;
        psv = 1;
    }
    return dxil && psv;
}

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
