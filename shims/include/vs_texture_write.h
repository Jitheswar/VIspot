/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef VS_TEXTURE_WRITE_H
#define VS_TEXTURE_WRITE_H
#include <windows.h>
#include <stdint.h>
#include "../xg_xs/xg_xs.h"

/* Optional consumer of storage writes to Xbox memory. A transaction is
 * linked only until the producer publishes completion or failure. */
typedef struct vs_texture_io {
    struct vs_texture_io *next;
    const void *address;
    uint64_t size;
} vs_texture_io;

enum { VS_TEXTURE_IO_BEGIN, VS_TEXTURE_IO_COMPLETE, VS_TEXTURE_IO_FAILED };
typedef void (WINAPI *vs_texture_io_fn)(vs_texture_io *, UINT);

static inline vs_texture_io_fn vs_texture_io_callback(void) {
    HMODULE module = GetModuleHandleA("d3d12_xs.dll");
    return module ? (vs_texture_io_fn)(void *)GetProcAddress(module, "VispotTextureStorageWrite") : NULL;
}

static inline void vs_notify_texture_subresource(const void *address, const VispotXGComputer *computer,
                                                 UINT subresource) {
    HMODULE module = GetModuleHandleA("d3d12_xs.dll");
    typedef void (WINAPI *notify_fn)(const void *, const VispotXGComputer *, UINT);
    notify_fn notify = module ? (notify_fn)(void *)GetProcAddress(module, "VispotTextureSubresourceWritten") : NULL;
    if (notify) notify(address, computer, subresource);
}
#endif
