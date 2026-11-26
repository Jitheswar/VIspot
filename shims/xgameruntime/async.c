/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "runtime.h"

#define ASYNC_MARKER UINT64_C(0x565350544153594e)
#define INVALID_ASYNC_STATE ((HRESULT)0x8000000eL)

typedef struct {
    LONG refs;
    AsyncBlock *client;
    AsyncBlock provider_block;
    AsyncProvider provider;
    void *context;
    bool owns_context;
    const void *identity;
    HRESULT status;
    size_t size;
    bool scheduled, canceled, claimed, callback_started;
} AsyncState;

static SRWLOCK lock = SRWLOCK_INIT;
static CONDITION_VARIABLE changed = CONDITION_VARIABLE_INIT;

static AsyncState *state_of(AsyncBlock *block) {
    return block->internal.words[1] == ASYNC_MARKER ? block->internal.state : NULL;
}

static AsyncState *retain(AsyncState *state) {
    if (state) InterlockedIncrement(&state->refs);
    return state;
}

static HRESULT invoke(AsyncState *state, AsyncOp op, size_t size, void *buffer) {
    ProviderData data = {&state->provider_block, size, buffer, state->context};
    return state->provider(op, &data);
}

static void release(AsyncState *state) {
    if (!state || InterlockedDecrement(&state->refs)) return;
    invoke(state, AsyncCleanup, 0, NULL);
    if (state->owns_context) free(state->context);
    queue_release(state->provider_block.queue);
    free(state);
}

static HRESULT status_of(AsyncBlock *block, AsyncState *state) {
    if (state) return state->status;
    if (block->internal.words[1] != ASYNC_MARKER) return E_INVALIDARG;
    return (HRESULT)block->internal.words[2];
}

/* Called with lock held. The caller releases the client association afterward. */
static void detach(AsyncState *state) {
    AsyncBlock *block = state->client;
    block->internal.state = NULL;
    block->internal.words[2] = (uint32_t)state->status;
    state->client = NULL;
}

static void completion(void *context, bool canceled) {
    AsyncState *state = context;
    AcquireSRWLockExclusive(&lock);
    AsyncBlock *block = state->client;
    bool detached = block && !state->size;
    state->callback_started = true;
    if (detached) detach(state);
    ReleaseSRWLockExclusive(&lock);
    if (block) {
        if (detached) release(state);
        block->callback(block);
    }
    release(state);
}

/* The public completion callback still owns its slot on the completion port
 * when the work port is pumped manually or on an independent dispatcher. */
void async_complete(AsyncBlock *block, HRESULT status, size_t size) {
    if (!block || status == E_PENDING) return;
    AcquireSRWLockExclusive(&lock);
    AsyncState *state = state_of(block);
    if (!state || state->status != E_PENDING) {
        ReleaseSRWLockExclusive(&lock);
        return;
    }

    state->status = status;
    state->size = SUCCEEDED(status) ? size : 0;
    bool has_callback = state->client->callback != NULL;
    bool detached = !has_callback && !state->size;
    if (detached) detach(state);
    if (has_callback) retain(state);
    WakeAllConditionVariable(&changed);
    ReleaseSRWLockExclusive(&lock);

    if (detached) release(state);
    if (has_callback &&
        FAILED(queue_submit(state->provider_block.queue, 1, 0, state, completion))) {
        /* A closed completion port cannot dispatch any more work. */
        completion(state, true);
    }
}

static HRESULT begin_operation(AsyncBlock *block, void *context, const void *identity,
                               AsyncProvider provider, bool owns_context) {
    if (!block || !provider) {
        if (owns_context) free(context);
        return E_INVALIDARG;
    }
    Queue *queue = block->queue ? queue_retain(block->queue) : queue_default();
    if (!queue) {
        if (owns_context) free(context);
        return HRESULT_FROM_WIN32(ERROR_NOT_READY);
    }
    AsyncState *state = calloc(1, sizeof *state);
    if (!state) {
        queue_release(queue);
        if (owns_context) free(context);
        return E_OUTOFMEMORY;
    }
    state->refs = 2;
    state->status = E_PENDING;
    state->client = block;
    state->context = context;
    state->owns_context = owns_context;
    state->identity = identity;
    state->provider = provider;
    state->provider_block.queue = queue;
    state->provider_block.context = block->context;
    state->provider_block.internal.state = state;
    state->provider_block.internal.words[1] = ASYNC_MARKER;

    AcquireSRWLockExclusive(&lock);
    if (state_of(block)) {
        ReleaseSRWLockExclusive(&lock);
        queue_release(queue);
        free(state);
        if (owns_context) free(context);
        return HRESULT_FROM_WIN32(ERROR_BUSY);
    }
    block->internal.state = state;
    block->internal.words[1] = ASYNC_MARKER;
    ReleaseSRWLockExclusive(&lock);

    HRESULT hr = invoke(state, AsyncBegin, 0, NULL);
    if (FAILED(hr) && hr != E_PENDING) {
        AcquireSRWLockExclusive(&lock);
        bool detach_failed = state->status == E_PENDING;
        if (detach_failed) {
            state->status = hr;
            detach(state);
            WakeAllConditionVariable(&changed);
        }
        ReleaseSRWLockExclusive(&lock);
        if (detach_failed) release(state);
    }
    release(state);
    return hr == E_PENDING ? S_OK : hr;
}

HRESULT async_begin(AsyncBlock *block, void *context, const void *identity,
                    AsyncProvider provider) {
    return begin_operation(block, context, identity, provider, false);
}

HRESULT async_begin_owned(AsyncBlock *block, void *context, const void *identity,
                          AsyncProvider provider) {
    return begin_operation(block, context, identity, provider, true);
}

static void work(void *context, bool canceled) {
    AsyncState *state = context;
    AcquireSRWLockExclusive(&lock);
    state->scheduled = false;
    bool pending = state->status == E_PENDING;
    ReleaseSRWLockExclusive(&lock);
    if (pending) {
        HRESULT hr = canceled ? E_ABORT : invoke(state, AsyncWork, 0, NULL);
        if (FAILED(hr) && hr != E_PENDING) async_complete(&state->provider_block, hr, 0);
    }
    release(state);
}

HRESULT async_schedule(AsyncBlock *block, DWORD delay) {
    if (!block) return E_INVALIDARG;
    AcquireSRWLockExclusive(&lock);
    AsyncState *state = state_of(block);
    if (!state || state->status != E_PENDING || state->scheduled) {
        ReleaseSRWLockExclusive(&lock);
        return INVALID_ASYNC_STATE;
    }
    state->scheduled = true;
    retain(state);
    ReleaseSRWLockExclusive(&lock);

    HRESULT hr = queue_submit(state->provider_block.queue, 0, delay, state, work);
    if (FAILED(hr)) {
        AcquireSRWLockExclusive(&lock);
        state->scheduled = false;
        ReleaseSRWLockExclusive(&lock);
        release(state);
    }
    return hr;
}

static HRESULT async_status(vs_tracer *iface, AsyncBlock *block, bool wait) {
    if (!block) return E_INVALIDARG;
    AcquireSRWLockExclusive(&lock);
    AsyncState *state = retain(state_of(block));
    while (wait && state && state->status == E_PENDING)
        SleepConditionVariableSRW(&changed, &lock, INFINITE, 0);
    HRESULT hr = status_of(block, state);
    ReleaseSRWLockExclusive(&lock);
    release(state);
    return hr;
}

HRESULT async_size(AsyncBlock *block, size_t *size) {
    if (!block || !size) return E_INVALIDARG;
    AcquireSRWLockShared(&lock);
    AsyncState *state = state_of(block);
    HRESULT hr = status_of(block, state);
    *size = SUCCEEDED(hr) && state ? state->size : 0;
    ReleaseSRWLockShared(&lock);
    return hr;
}

HRESULT async_result(AsyncBlock *block, const void *identity, size_t size,
                     void *buffer, size_t *used) {
    if (!block) return E_INVALIDARG;
    if (used) *used = 0;
    AcquireSRWLockExclusive(&lock);
    AsyncState *state = state_of(block);
    HRESULT hr = status_of(block, state);
    if (FAILED(hr) || !state || !state->size) {
        ReleaseSRWLockExclusive(&lock);
        return SUCCEEDED(hr) ? INVALID_ASYNC_STATE : hr;
    }
    if (state->claimed || (state->identity && identity != state->identity) ||
        block != state->client || !buffer) {
        ReleaseSRWLockExclusive(&lock);
        return E_INVALIDARG;
    }
    if (size < state->size) {
        ReleaseSRWLockExclusive(&lock);
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }
    state->claimed = true;
    size_t required = state->size;
    retain(state);
    ReleaseSRWLockExclusive(&lock);

    hr = invoke(state, AsyncResult, size, buffer);
    if (SUCCEEDED(hr) && used) *used = required;
    AcquireSRWLockExclusive(&lock);
    /* A polled result may race a queued, still pending completion callback.
     * The callback needs the original block even after the result is claimed. */
    bool detached = !block->callback || state->callback_started;
    if (detached) detach(state);
    else state->size = 0;
    ReleaseSRWLockExclusive(&lock);
    if (detached) release(state);
    release(state);
    return hr;
}

static void cancel(vs_tracer *iface, AsyncBlock *block) {
    if (!block) return;
    AcquireSRWLockExclusive(&lock);
    AsyncState *state = state_of(block);
    if (state && state->status == E_PENDING && !state->canceled) {
        state->canceled = true;
        retain(state);
    } else {
        state = NULL;
    }
    ReleaseSRWLockExclusive(&lock);
    if (state) {
        invoke(state, AsyncCancel, 0, NULL);
        release(state);
    }
}

typedef HRESULT (*AsyncFunction)(AsyncBlock *);

static HRESULT run_provider(AsyncOp op, ProviderData *data) {
    AsyncFunction function = (AsyncFunction)data->context;
    switch (op) {
    case AsyncBegin:
        return async_schedule(data->async, 0);
    case AsyncWork: {
        HRESULT hr = function(data->async);
        if (hr != E_PENDING) async_complete(data->async, hr, 0);
        return hr;
    }
    default:
        break;
    }
    return S_OK;
}

static HRESULT run(vs_tracer *iface, AsyncBlock *block, AsyncFunction function) {
    if (!block || !function) return E_INVALIDARG;
    return async_begin(block, (void *)function, NULL, run_provider);
}

static HRESULT begin(vs_tracer *iface, AsyncBlock *block, void *context, const void *identity,
                     const char *name, AsyncProvider provider) {
    return async_begin(block, context, identity, provider);
}

static HRESULT schedule(vs_tracer *iface, AsyncBlock *block, DWORD delay) {
    return async_schedule(block, delay);
}

static void complete(vs_tracer *iface, AsyncBlock *block, HRESULT hr, size_t size) {
    async_complete(block, hr, size);
}

static HRESULT get_size(vs_tracer *iface, AsyncBlock *block, size_t *size) {
    return async_size(block, size);
}

static HRESULT get_result(vs_tracer *iface, AsyncBlock *block, const void *identity, size_t size,
                          void *buffer, size_t *used) {
    return async_result(block, identity, size, buffer, used);
}

void install_async(vs_tracer *iface) {
    iface->slots[3] = async_status;
    iface->slots[4] = get_size;
    iface->slots[5] = cancel;
    iface->slots[6] = run;
    iface->slots[7] = begin;
    iface->slots[9] = schedule;
    iface->slots[10] = complete;
    iface->slots[11] = get_result;
}
