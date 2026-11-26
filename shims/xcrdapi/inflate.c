/* SPDX-License-Identifier: MIT OR Apache-2.0 */
/* Clean-room RFC 1950/1951 decoder. No preset dictionary support. */
#include "inflate.h"
#include <string.h>

typedef struct {
    const uint8_t *next, *end;
    uint32_t buffer;
    unsigned available;
    bool exhausted;
} bitstream;

typedef struct {
    unsigned count[16];
    uint16_t symbols[288];
} huffman;

static unsigned bits(bitstream *in, unsigned size) {
    while (in->available < size) {
        if (in->next == in->end) {
            in->exhausted = true;
            return 0;
        }
        in->buffer |= (uint32_t)*in->next++ << in->available;
        in->available += 8;
    }
    unsigned result = in->buffer & ((1u << size) - 1);
    in->buffer >>= size;
    in->available -= size;
    return result;
}

static bool make_tree(huffman *tree, const uint8_t *lengths, unsigned count,
                      bool allow_single_or_empty) {
    memset(tree->count, 0, sizeof tree->count);
    for (unsigned i = 0; i < count; ++i) ++tree->count[lengths[i]];
    unsigned offset[16] = {0};
    int unused = 1;
    for (unsigned size = 1; size <= 15; ++size) {
        unused = 2 * unused - (int)tree->count[size];
        if (unused < 0) return false;
        if (size < 15) offset[size + 1] = offset[size] + tree->count[size];
    }
    if (unused && !(allow_single_or_empty &&
                    (tree->count[0] == count || (tree->count[1] == 1 && tree->count[0] == count - 1))))
        return false;
    for (unsigned i = 0; i < count; ++i)
        if (lengths[i]) tree->symbols[offset[lengths[i]]++] = i;
    return true;
}

static int symbol(bitstream *in, const huffman *tree) {
    unsigned code = 0, first = 0, offset = 0;
    for (unsigned size = 1; size <= 15; ++size) {
        code = (code << 1) | bits(in, 1);
        if (in->exhausted) return -1;
        unsigned count = tree->count[size];
        if (code >= first && code - first < count)
            return tree->symbols[offset + code - first];
        first = (first + count) << 1;
        offset += count;
    }
    return -1;
}

static bool fixed_trees(huffman *literals, huffman *distances) {
    uint8_t lengths[288];
    memset(lengths, 8, 144);
    memset(lengths + 144, 9, 112);
    memset(lengths + 256, 7, 24);
    memset(lengths + 280, 8, 8);
    bool valid = make_tree(literals, lengths, 288, false);
    memset(lengths, 5, 32);
    return valid && make_tree(distances, lengths, 32, false);
}

static bool dynamic_trees(bitstream *in, huffman *literals, huffman *distances) {
    static const uint8_t order[] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    unsigned nlit = bits(in, 5) + 257;
    unsigned ndist = bits(in, 5) + 1;
    unsigned ncodes = bits(in, 4) + 4;
    if (nlit > 286 || ndist > 32) return false;

    uint8_t codes[19] = {0};
    for (unsigned i = 0; i < ncodes; ++i) codes[order[i]] = bits(in, 3);
    huffman code_tree;
    if (in->exhausted || !make_tree(&code_tree, codes, 19, false)) return false;

    uint8_t lengths[286 + 32];
    unsigned used = 0, total = nlit + ndist;
    while (used < total) {
        int code = symbol(in, &code_tree);
        if (code < 0) return false;
        if (code < 16) {
            lengths[used++] = code;
            continue;
        }

        unsigned repeat;
        uint8_t value = 0;
        if (code == 16) {
            if (!used) return false;
            value = lengths[used - 1];
            repeat = bits(in, 2) + 3;
        } else if (code == 17) {
            repeat = bits(in, 3) + 3;
        } else {
            repeat = bits(in, 7) + 11;
        }
        if (in->exhausted || repeat > total - used) return false;
        memset(lengths + used, value, repeat);
        used += repeat;
    }
    return lengths[256] && make_tree(literals, lengths, nlit, true) &&
           make_tree(distances, lengths + nlit, ndist, true);
}

static bool compressed_block(bitstream *in, const huffman *literals, const huffman *distances,
                             uint8_t *out, size_t capacity, size_t *written, unsigned window) {
    static const uint16_t length_base[] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258,
    };
    size_t pos = *written;
    for (;;) {
        int code = symbol(in, literals);
        if (code < 0 || code > 285) return false;
        if (code == 256) break;
        if (code < 256) {
            if (pos == capacity) return false;
            out[pos++] = code;
            continue;
        }

        unsigned index = code - 257;
        unsigned extra = index >= 8 && index < 28 ? (index - 4) / 4 : 0;
        unsigned length = length_base[index] + bits(in, extra);
        int dist = symbol(in, distances);
        if (dist < 0 || dist > 29) return false;
        extra = dist >= 4 ? dist / 2 - 1 : 0;
        unsigned base = dist < 4 ? dist + 1 : ((2 + (dist & 1)) << extra) + 1;
        unsigned back = base + bits(in, extra);
        if (in->exhausted || back > window || back > pos || length > capacity - pos) return false;
        while (length--) {
            out[pos] = out[pos - back];
            ++pos;
        }
    }
    *written = pos;
    return true;
}

static bool stored_block(bitstream *in, uint8_t *out, size_t capacity, size_t *written) {
    /* The bit reader buffers at most the rest of the current byte. */
    in->buffer = 0;
    in->available = 0;
    unsigned size = bits(in, 16);
    unsigned complement = bits(in, 16);
    if (in->exhausted || (size ^ complement) != 0xffff ||
        size > (size_t)(in->end - in->next) || size > capacity - *written) return false;
    memcpy(out + *written, in->next, size);
    in->next += size;
    *written += size;
    return true;
}

static uint32_t adler32(const uint8_t *data, size_t size) {
    uint32_t a = 1, b = 0;
    while (size) {
        /* 5552 bytes is the largest block that keeps b within uint32_t. */
        size_t block = size < 5552 ? size : 5552;
        size -= block;
        while (block--) {
            a += *data++;
            b += a;
        }
        a %= 65521;
        b %= 65521;
    }
    return (b << 16) | a;
}

bool ds_inflate_zlib(const void *src, size_t src_size, void *dst, size_t dst_size) {
    if (src_size < 6) return false;
    const uint8_t *data = src;
    const uint8_t *checksum = data + src_size - 4;
    if ((data[0] & 15) != 8 || data[0] >> 4 > 7 || (data[1] & 0x20) ||
        ((data[0] << 8) | data[1]) % 31) return false;

    unsigned window = 256u << (data[0] >> 4);
    bitstream in = {.next = data + 2, .end = checksum};
    size_t written = 0;
    bool final;
    do {
        final = bits(&in, 1);
        unsigned type = bits(&in, 2);
        if (in.exhausted || type == 3) return false;
        if (type == 0) {
            if (!stored_block(&in, dst, dst_size, &written)) return false;
        } else {
            huffman literals, distances;
            bool valid = type == 1 ? fixed_trees(&literals, &distances)
                                   : dynamic_trees(&in, &literals, &distances);
            if (!valid || !compressed_block(&in, &literals, &distances, dst, dst_size, &written, window))
                return false;
        }
    } while (!final);

    uint32_t expected = (uint32_t)checksum[0] << 24 | (uint32_t)checksum[1] << 16 |
                        (uint32_t)checksum[2] << 8 | checksum[3];
    return in.next == checksum && written == dst_size && adler32(dst, written) == expected;
}
