/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef VISPOT_XCRDAPI_INFLATE_H
#define VISPOT_XCRDAPI_INFLATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Decode one RFC 1950 stream into an exactly-sized destination. */
bool ds_inflate_zlib(const void *src, size_t src_size, void *dst, size_t dst_size);

#endif
