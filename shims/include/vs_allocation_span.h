/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef VS_ALLOCATION_SPAN_H
#define VS_ALLOCATION_SPAN_H

#include <stdint.h>

/* Read-only backend GetPrivateData extension for committed resources.
 * Block identifiers are opaque and meaningful only while resources live. */
static const GUID vs_allocation_span_id = {0x900cccd6, 0xb06d, 0x4e53,
    {0xac, 0x3d, 0xf4, 0x84, 0xb7, 0xdc, 0x89, 0x31}};
typedef struct {
    uint64_t block, offset, size;
} vs_allocation_span;

#endif
