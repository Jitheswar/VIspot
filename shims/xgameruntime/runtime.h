/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#ifndef VISPOT_XGAMERUNTIME_H
#define VISPOT_XGAMERUNTIME_H

#include "vs_tracer.h"
#include <stdbool.h>

#define XGR_PATH_CAP 32768

typedef struct Queue Queue;
typedef void (*QueueCallback)(void *, bool);

Queue *queue_retain(Queue *queue);
void queue_release(Queue *queue);
Queue *queue_default(void);
HRESULT queue_submit(Queue *, unsigned port, DWORD delay, void *, QueueCallback);

typedef struct AsyncBlock AsyncBlock;
struct AsyncBlock {
    Queue *queue;
    void *context;
    void (*callback)(AsyncBlock *);
    /* Runtime-owned storage starts here. */
    union {
        void *state;
        uintptr_t words[4];
    } internal;
};

typedef enum { AsyncBegin, AsyncWork, AsyncResult, AsyncCancel, AsyncCleanup } AsyncOp;
typedef struct {
    AsyncBlock *async;
    size_t size;
    void *buffer;
    void *context;
} ProviderData;
typedef HRESULT (*AsyncProvider)(AsyncOp, ProviderData *);

HRESULT async_begin(AsyncBlock *, void *, const void *, AsyncProvider);
HRESULT async_begin_owned(AsyncBlock *, void *, const void *, AsyncProvider);
HRESULT async_schedule(AsyncBlock *, DWORD);
void async_complete(AsyncBlock *, HRESULT, size_t);
HRESULT async_result(AsyncBlock *, const void *, size_t, void *, size_t *);
HRESULT async_size(AsyncBlock *, size_t *);

void install_queue(vs_tracer *);
void install_async(vs_tracer *);
bool install_local(vs_tracer *, uint64_t os_version);
void runtime_set_module(HMODULE);
HRESULT runtime_save_directory(const WCHAR **out);
bool runtime_is_local_user(const void *user);
void install_saves(vs_tracer *);

#endif
