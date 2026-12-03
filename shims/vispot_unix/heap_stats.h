/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef VISPOT_UNIX_HEAP_STATS_H
#define VISPOT_UNIX_HEAP_STATS_H
#include <stdint.h>

typedef struct {
    uint64_t arena_used;
    uint64_t arena_free;
    uint64_t direct_mappings;
    uint64_t top_free;
} vispot_unix_heap_stats;

#endif
