/* Persistent backend pipeline cache (pipeline_cache.c). */
#ifndef VISPOT_PIPELINE_CACHE_H
#define VISPOT_PIPELINE_CACHE_H
#include <d3d12.h>
#include <stdint.h>

void pcache_init(void); /* before the backend loads: selects vkd3d app-cache mode */
int pcache_enabled(void);
/* 128-bit key over the translated stages and the pointer-free state bytes. */
void pcache_key(uint64_t key[2], const D3D12_SHADER_BYTECODE *stages, unsigned nstages, const void *state,
                size_t state_len);
void *pcache_load(const uint64_t key[2], size_t *len); /* NULL on a miss; pcache_free */
void pcache_free(void *blob);
void pcache_reject(const uint64_t key[2], HRESULT hr);
void pcache_store(const uint64_t key[2], ID3D12PipelineState *pso, ULONGLONG compile_ms);
#endif
