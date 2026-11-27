/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "runtime.h"

enum { Manual, Pool, SerialPool, Immediate };

typedef struct Task Task;
typedef struct Monitor Monitor;
typedef struct Waiter Waiter;
typedef struct Port Port;
typedef void (*MonitorCallback)(void *, Queue *, unsigned);
typedef void (*TerminatedCallback)(void *);

struct Port {
    Queue *owner;
    unsigned index, mode;
    Task *head, *tail;
    unsigned running;
};

struct Queue {
    LONG refs, handles;
    SRWLOCK lock;
    CONDITION_VARIABLE changed;
    Port ports[2];
    Task *delayed;
    Monitor *monitors;
    Waiter *waiters;
    uint64_t next_token;
    bool terminating, done, termination_claimed, pulling_delayed;
    TerminatedCallback terminated;
    void *termination_context;
    /* Composite queues forward each port to a port of another queue. */
    Port *target[2];
};

struct Task {
    Task *next;
    Queue *queue;
    unsigned port;
    PTP_TIMER timer;
    bool cancel_timer;
    QueueCallback callback;
    void *context;
};

struct Monitor {
    Monitor *next;
    unsigned refs;
    uint64_t token;
    MonitorCallback callback;
    void *context;
};

struct Waiter {
    Waiter *next;
    Queue *queue;
    PTP_WAIT wait;
    HANDLE event;
    uint64_t token;
    unsigned port;
    LONG refs;
    bool removed;
    bool invoking;
    DWORD invoking_thread;
    QueueCallback callback;
    void *context;
};

static INIT_ONCE default_once = INIT_ONCE_STATIC_INIT;
static Queue *process_queue;
static SRWLOCK process_lock = SRWLOCK_INIT;
static __thread Queue *callback_queue;
static __thread Monitor *active_monitor;

Queue *queue_retain(Queue *queue) {
    if (queue) InterlockedIncrement(&queue->refs);
    return queue;
}

void queue_release(Queue *queue) {
    if (!queue || InterlockedDecrement(&queue->refs)) return;
    for (unsigned i = 0; i < 2; ++i)
        if (queue->target[i]) queue_release(queue->target[i]->owner);
    while (queue->monitors) {
        Monitor *monitor = queue->monitors;
        queue->monitors = monitor->next;
        free(monitor);
    }
    free(queue);
}

static Queue *new_queue(unsigned work, unsigned completion) {
    Queue *queue = calloc(1, sizeof *queue);
    if (queue) {
        queue->refs = queue->handles = 1;
        InitializeSRWLock(&queue->lock);
        InitializeConditionVariable(&queue->changed);
        queue->ports[0] = (Port){.owner = queue, .index = 0, .mode = work};
        queue->ports[1] = (Port){.owner = queue, .index = 1, .mode = completion};
    }
    return queue;
}

static BOOL CALLBACK init_default(PINIT_ONCE once, void *param, void **context) {
    process_queue = new_queue(Pool, Pool);
    return process_queue != NULL;
}

Queue *queue_default(void) {
    if (!InitOnceExecuteOnce(&default_once, init_default, NULL, NULL)) return NULL;
    AcquireSRWLockShared(&process_lock);
    Queue *queue = queue_retain(process_queue);
    ReleaseSRWLockShared(&process_lock);
    return queue;
}

static bool dispatch(Queue *queue, unsigned index, DWORD timeout);
static void notify_monitors(Queue *queue, unsigned index);

static void CALLBACK drain(PTP_CALLBACK_INSTANCE instance, void *context) {
    Port *port = context;
    while (dispatch(port->owner, port->index, 0)) {}
    queue_release(port->owner);
}

static void wake_port(Queue *queue, unsigned index) {
    switch (queue->ports[index].mode) {
    case Manual:
        break;
    case Immediate:
        while (dispatch(queue, index, 0)) {}
        break;
    default:
        queue_retain(queue);
        if (!TrySubmitThreadpoolCallback(drain, &queue->ports[index], NULL))
            drain(NULL, &queue->ports[index]);
        break;
    }
}

/* Caller holds the queue lock. The completion port remains open while canceled
 * work drains so work callbacks can publish their asynchronous completions. */
static bool work_drained(Queue *queue) {
    if (queue->pulling_delayed || queue->ports[0].head || queue->ports[0].running) return false;
    for (Task *task = queue->delayed; task; task = task->next)
        if (task->port == 0) return false;
    return true;
}

static bool dispatch(Queue *queue, unsigned index, DWORD timeout) {
    Port *port = &queue->ports[index];
    ULONGLONG deadline = GetTickCount64() + timeout;
    AcquireSRWLockExclusive(&queue->lock);
    for (;;) {
        bool allowed = !queue->terminating || index == 0 || work_drained(queue);
        bool serialized = port->mode == SerialPool && port->running;
        if (allowed && port->head && !serialized) break;
        if (allowed && index == 1 && queue->terminating && !queue->delayed &&
            !port->running && !queue->termination_claimed) {
            queue->termination_claimed = true;
            TerminatedCallback callback = queue->terminated;
            void *context = queue->termination_context;
            ReleaseSRWLockExclusive(&queue->lock);
            Queue *previous = callback_queue;
            callback_queue = queue;
            if (callback) callback(context);
            callback_queue = previous;
            AcquireSRWLockExclusive(&queue->lock);
            queue->done = true;
            WakeAllConditionVariable(&queue->changed);
            ReleaseSRWLockExclusive(&queue->lock);
            return callback != NULL;
        }
        if (queue->done || (queue->terminating && index == 0 && work_drained(queue))) {
            ReleaseSRWLockExclusive(&queue->lock);
            return false;
        }
        ULONGLONG now = GetTickCount64();
        if (timeout != INFINITE && now >= deadline) {
            ReleaseSRWLockExclusive(&queue->lock);
            return false;
        }
        SleepConditionVariableSRW(&queue->changed, &queue->lock,
                                  timeout == INFINITE ? INFINITE : (DWORD)(deadline - now), 0);
    }

    Task *task = port->head;
    port->head = task->next;
    if (!port->head) port->tail = NULL;
    ++port->running;
    bool canceled = queue->terminating;
    ReleaseSRWLockExclusive(&queue->lock);

    Queue *previous = callback_queue;
    callback_queue = queue;
    task->callback(task->context, canceled);
    callback_queue = previous;

    AcquireSRWLockExclusive(&queue->lock);
    --port->running;
    bool advance = queue->terminating && index == 0 && work_drained(queue);
    WakeAllConditionVariable(&queue->changed);
    ReleaseSRWLockExclusive(&queue->lock);
    if (advance) {
        notify_monitors(queue, 1);
        wake_port(queue, 1);
    }
    queue_release(task->queue);
    free(task);
    return true;
}

static void notify_monitors(Queue *queue, unsigned index) {
    AcquireSRWLockExclusive(&queue->lock);
    uint64_t before = queue->next_token + 1;
    for (;;) {
        Monitor *monitor = queue->monitors;
        while (monitor && monitor->token >= before) monitor = monitor->next;
        if (!monitor) break;
        before = monitor->token;
        ++monitor->refs;
        ReleaseSRWLockExclusive(&queue->lock);
        Monitor *previous = active_monitor;
        Queue *previous_queue = callback_queue;
        active_monitor = monitor;
        callback_queue = queue;
        monitor->callback(monitor->context, queue, index);
        callback_queue = previous_queue;
        active_monitor = previous;
        AcquireSRWLockExclusive(&queue->lock);
        if (!--monitor->refs) free(monitor);
        WakeAllConditionVariable(&queue->changed);
    }
    ReleaseSRWLockExclusive(&queue->lock);
}

static void append(Port *port, Task *task) {
    task->next = NULL;
    if (port->tail) port->tail->next = task;
    else port->head = task;
    port->tail = task;
}

static void CALLBACK timer_ready(PTP_CALLBACK_INSTANCE instance, void *context, PTP_TIMER timer) {
    Task *task = context;
    Queue *queue = queue_retain(task->queue);
    unsigned index = task->port;
    AcquireSRWLockExclusive(&queue->lock);
    if (task->cancel_timer) {
        ReleaseSRWLockExclusive(&queue->lock);
        queue_release(queue);
        return;
    }
    Task **link = &queue->delayed;
    while (*link != task) link = &(*link)->next;
    *link = task->next;
    CloseThreadpoolTimer(timer);
    append(&queue->ports[index], task);
    WakeAllConditionVariable(&queue->changed);
    ReleaseSRWLockExclusive(&queue->lock);
    notify_monitors(queue, index);
    wake_port(queue, index);
    queue_release(queue);
}

HRESULT queue_submit(Queue *queue, unsigned index, DWORD delay, void *context,
                     QueueCallback callback) {
    if (!queue || index > 1 || !callback) return E_INVALIDARG;
    if (queue->target[index]) {
        AcquireSRWLockShared(&queue->lock);
        bool terminating = queue->terminating;
        ReleaseSRWLockShared(&queue->lock);
        if (terminating) return E_ABORT;
        Port *port = queue->target[index];
        return queue_submit(port->owner, port->index, delay, context, callback);
    }
    Task *task = calloc(1, sizeof *task);
    if (!task) return E_OUTOFMEMORY;
    task->queue = queue;
    task->port = index;
    task->callback = callback;
    task->context = context;
    AcquireSRWLockExclusive(&queue->lock);
    if (queue->terminating && (!index || work_drained(queue))) {
        ReleaseSRWLockExclusive(&queue->lock);
        free(task);
        return E_ABORT;
    }
    if (delay) {
        task->timer = CreateThreadpoolTimer(timer_ready, task, NULL);
        if (!task->timer) {
            ReleaseSRWLockExclusive(&queue->lock);
            free(task);
            return E_OUTOFMEMORY;
        }
        task->next = queue->delayed;
        queue->delayed = task;
        LARGE_INTEGER offset = {.QuadPart = -(LONGLONG)delay * 10000};
        FILETIME due = {offset.LowPart, (DWORD)offset.HighPart};
        SetThreadpoolTimer(task->timer, &due, 0, 0);
    } else {
        append(&queue->ports[index], task);
        WakeAllConditionVariable(&queue->changed);
    }
    queue_retain(queue); /* pending item */
    queue_retain(queue); /* submission may run arbitrary client code */
    ReleaseSRWLockExclusive(&queue->lock);
    if (!delay) {
        notify_monitors(queue, index);
        wake_port(queue, index);
    }
    queue_release(queue);
    return S_OK;
}

static HRESULT task_create(vs_tracer *iface, unsigned work, unsigned completion, Queue **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (work > Immediate || completion > Immediate) return E_INVALIDARG;
    *out = new_queue(work, completion);
    if (!*out) return E_OUTOFMEMORY;
    VS_INFO("xgameruntime: XTaskQueueCreate(%u, %u) -> %p", work, completion, *out);
    return S_OK;
}

/* A port handle is the address of the port inside its (retained) queue. */
static HRESULT task_get_port(vs_tracer *iface, Queue *queue, unsigned port, Port **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (!queue || port > 1) return E_INVALIDARG;
    *out = queue->target[port] ? queue->target[port] : &queue->ports[port];
    return S_OK;
}

static HRESULT task_create_composite(vs_tracer *iface, Port *work, Port *completion, Queue **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (!work || !completion) return E_INVALIDARG;
    Queue *queue = new_queue(Manual, Manual);
    if (!queue) return E_OUTOFMEMORY;
    queue->target[0] = work;
    queue->target[1] = completion;
    queue_retain(work->owner);
    queue_retain(completion->owner);
    *out = queue;
    VS_INFO("xgameruntime: XTaskQueueCreateComposite(%p:%u, %p:%u) -> %p", work->owner,
            work->index, completion->owner, completion->index, queue);
    return S_OK;
}

static void composite_terminated(void *context, bool canceled) {
    Queue *queue = context;
    AcquireSRWLockExclusive(&queue->lock);
    TerminatedCallback callback = queue->terminated;
    void *termination_context = queue->termination_context;
    ReleaseSRWLockExclusive(&queue->lock);
    if (callback) callback(termination_context);
    AcquireSRWLockExclusive(&queue->lock);
    queue->done = true;
    WakeAllConditionVariable(&queue->changed);
    ReleaseSRWLockExclusive(&queue->lock);
    queue_release(queue);
}

static HRESULT task_duplicate(vs_tracer *iface, Queue *queue, Queue **out) {
    if (!out) return E_POINTER;
    *out = queue_retain(queue);
    if (!queue) return E_INVALIDARG;
    InterlockedIncrement(&queue->handles);
    return S_OK;
}

static bool task_dispatch(vs_tracer *iface, Queue *queue, unsigned port, DWORD timeout) {
    if (!queue || port > 1) return false;
    if (queue->target[port]) {
        Port *target = queue->target[port];
        return task_dispatch(iface, target->owner, target->index, timeout);
    }
    queue_retain(queue);
    bool ran = dispatch(queue, port, timeout);
    queue_release(queue);
    return ran;
}

static HRESULT task_submit_now(vs_tracer *iface, Queue *queue, unsigned port,
                               void *context, QueueCallback callback) {
    return queue_submit(queue, port, 0, context, callback);
}

static HRESULT task_submit(vs_tracer *iface, Queue *queue, unsigned port, DWORD delay,
                           void *context, QueueCallback callback) {
    return queue_submit(queue, port, delay, context, callback);
}

static void waiter_release(Waiter *waiter) {
    if (InterlockedDecrement(&waiter->refs)) return;
    CloseHandle(waiter->event);
    queue_release(waiter->queue);
    free(waiter);
}

static void waiter_run(void *context, bool canceled) {
    Waiter *waiter = context;
    Queue *queue = waiter->queue;
    AcquireSRWLockExclusive(&queue->lock);
    bool invoke = !waiter->removed;
    if (invoke) {
        waiter->invoking = true;
        waiter->invoking_thread = GetCurrentThreadId();
    }
    ReleaseSRWLockExclusive(&queue->lock);
    if (invoke) waiter->callback(waiter->context, canceled);
    AcquireSRWLockExclusive(&queue->lock);
    waiter->invoking = false;
    if (!waiter->removed && !queue->terminating)
        SetThreadpoolWait(waiter->wait, waiter->event, NULL);
    WakeAllConditionVariable(&queue->changed);
    ReleaseSRWLockExclusive(&queue->lock);
    waiter_release(waiter);
}

static void CALLBACK waiter_ready(PTP_CALLBACK_INSTANCE instance, void *context,
                                  PTP_WAIT wait, TP_WAIT_RESULT result) {
    Waiter *waiter = context;
    InterlockedIncrement(&waiter->refs);
    /* Unregister may be called from the callback on an immediate port. */
    DisassociateCurrentThreadFromCallback(instance);
    if (FAILED(queue_submit(waiter->queue, waiter->port, 0, waiter, waiter_run)))
        waiter_release(waiter);
}

static HRESULT task_register_waiter(vs_tracer *iface, Queue *queue, unsigned port, HANDLE event,
                                    void *context, QueueCallback callback, uint64_t *token) {
    if (!queue || port > 1 || !event || !callback || !token) return E_INVALIDARG;
    Waiter *waiter = calloc(1, sizeof *waiter);
    if (!waiter) return E_OUTOFMEMORY;
    if (!DuplicateHandle(GetCurrentProcess(), event, GetCurrentProcess(), &waiter->event,
                         SYNCHRONIZE, FALSE, 0)) {
        HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
        free(waiter);
        return hr;
    }
    waiter->refs = 1;
    waiter->queue = queue_retain(queue);
    waiter->port = port;
    waiter->callback = callback;
    waiter->context = context;
    waiter->wait = CreateThreadpoolWait(waiter_ready, waiter, NULL);
    if (!waiter->wait) {
        waiter_release(waiter);
        return E_OUTOFMEMORY;
    }

    AcquireSRWLockExclusive(&queue->lock);
    bool terminating = queue->terminating;
    if (!terminating) {
        waiter->token = *token = ++queue->next_token;
        waiter->next = queue->waiters;
        queue->waiters = waiter;
        SetThreadpoolWait(waiter->wait, waiter->event, NULL);
    }
    ReleaseSRWLockExclusive(&queue->lock);
    if (terminating) {
        CloseThreadpoolWait(waiter->wait);
        waiter_release(waiter);
        return E_ABORT;
    }
    return S_OK;
}

static void task_unregister_waiter(vs_tracer *iface, Queue *queue, uint64_t token) {
    if (!queue) return;
    AcquireSRWLockExclusive(&queue->lock);
    Waiter **link = &queue->waiters;
    while (*link && (*link)->token != token) link = &(*link)->next;
    Waiter *waiter = *link;
    if (waiter) {
        *link = waiter->next;
        waiter->removed = true;
        SetThreadpoolWait(waiter->wait, NULL, NULL);
        while (waiter->invoking && waiter->invoking_thread != GetCurrentThreadId())
            SleepConditionVariableSRW(&queue->changed, &queue->lock, INFINITE, 0);
    }
    ReleaseSRWLockExclusive(&queue->lock);
    if (!waiter) return;
    WaitForThreadpoolWaitCallbacks(waiter->wait, TRUE);
    CloseThreadpoolWait(waiter->wait);
    waiter_release(waiter);
}

static HRESULT task_register_monitor(vs_tracer *iface, Queue *queue, void *context,
                                     MonitorCallback callback, uint64_t *token) {
    if (!queue || !token || !callback) return E_INVALIDARG;
    Monitor *monitor = calloc(1, sizeof *monitor);
    if (!monitor) return E_OUTOFMEMORY;
    monitor->refs = 1;
    monitor->context = context;
    monitor->callback = callback;

    AcquireSRWLockExclusive(&queue->lock);
    monitor->token = *token = ++queue->next_token;
    monitor->next = queue->monitors;
    queue->monitors = monitor;
    ReleaseSRWLockExclusive(&queue->lock);
    return S_OK;
}

static void task_unregister_monitor(vs_tracer *iface, Queue *queue, uint64_t token) {
    if (!queue) return;
    AcquireSRWLockExclusive(&queue->lock);
    Monitor **link = &queue->monitors;
    while (*link && (*link)->token != token) link = &(*link)->next;
    Monitor *monitor = *link;
    if (monitor) {
        *link = monitor->next;
        while (monitor->refs > 1 && !active_monitor)
            SleepConditionVariableSRW(&queue->changed, &queue->lock, INFINITE, 0);
        if (!--monitor->refs) free(monitor);
    }
    ReleaseSRWLockExclusive(&queue->lock);
}

static HRESULT task_terminate(vs_tracer *iface, Queue *queue, bool wait, void *context,
                              TerminatedCallback callback) {
    if (!queue || (wait && callback_queue == queue)) return E_INVALIDARG;
    queue_retain(queue);
    AcquireSRWLockExclusive(&queue->lock);
    if (queue->terminating) {
        ReleaseSRWLockExclusive(&queue->lock);
        queue_release(queue);
        return E_ABORT;
    }
    queue->termination_context = context;
    queue->terminated = callback;
    queue->terminating = true;
    if (queue->target[1]) {
        /* Work already forwarded belongs to the target queues; the composite
         * only stops accepting submissions and reports on its completion port. */
        ReleaseSRWLockExclusive(&queue->lock);
        Port *port = queue->target[1];
        queue_retain(queue);
        HRESULT hr = queue_submit(port->owner, port->index, 0, queue, composite_terminated);
        if (FAILED(hr)) composite_terminated(queue, true);
        if (wait) {
            AcquireSRWLockExclusive(&queue->lock);
            while (!queue->done)
                SleepConditionVariableSRW(&queue->changed, &queue->lock, INFINITE, 0);
            ReleaseSRWLockExclusive(&queue->lock);
        }
        queue_release(queue);
        return S_OK;
    }
    Task *delayed = queue->delayed;
    queue->delayed = NULL;
    queue->pulling_delayed = delayed != NULL;
    for (Task *task = delayed; task; task = task->next) task->cancel_timer = true;
    ReleaseSRWLockExclusive(&queue->lock);

    for (Task *task = delayed; task; task = task->next) {
        SetThreadpoolTimer(task->timer, NULL, 0, 0);
        WaitForThreadpoolTimerCallbacks(task->timer, TRUE);
        CloseThreadpoolTimer(task->timer);
    }
    AcquireSRWLockExclusive(&queue->lock);
    while (delayed) {
        Task *task = delayed;
        delayed = task->next;
        append(&queue->ports[task->port], task);
    }
    queue->pulling_delayed = false;
    bool pending_work = queue->ports[0].head != NULL;
    bool allow_completion = work_drained(queue);
    WakeAllConditionVariable(&queue->changed);
    ReleaseSRWLockExclusive(&queue->lock);
    if (pending_work) notify_monitors(queue, 0);
    if (allow_completion) notify_monitors(queue, 1);
    wake_port(queue, 0);
    wake_port(queue, 1);

    if (wait) {
        AcquireSRWLockExclusive(&queue->lock);
        while (!queue->done)
            SleepConditionVariableSRW(&queue->changed, &queue->lock, INFINITE, 0);
        ReleaseSRWLockExclusive(&queue->lock);
    }
    queue_release(queue);
    return S_OK;
}

static void task_close(vs_tracer *iface, Queue *queue) {
    if (queue && InterlockedDecrement(&queue->handles) == 0) {
        for (;;) {
            AcquireSRWLockShared(&queue->lock);
            uint64_t token = queue->waiters ? queue->waiters->token : 0;
            ReleaseSRWLockShared(&queue->lock);
            if (!token) break;
            task_unregister_waiter(iface, queue, token);
        }
    }
    queue_release(queue);
}

static bool task_get_process(vs_tracer *iface, Queue **out) {
    if (!out) return false;
    *out = NULL;
    if (!InitOnceExecuteOnce(&default_once, init_default, NULL, NULL)) return false;
    AcquireSRWLockShared(&process_lock);
    HRESULT hr = task_duplicate(iface, process_queue, out);
    ReleaseSRWLockShared(&process_lock);
    return SUCCEEDED(hr);
}

static void task_set_process(vs_tracer *iface, Queue *queue) {
    if (!InitOnceExecuteOnce(&default_once, init_default, NULL, NULL)) return;
    Queue *next;
    task_duplicate(iface, queue, &next);
    AcquireSRWLockExclusive(&process_lock);
    Queue *previous = process_queue;
    process_queue = next;
    ReleaseSRWLockExclusive(&process_lock);
    task_close(iface, previous);
}

void install_queue(vs_tracer *iface) {
    iface->slots[12] = task_create;
    iface->slots[13] = task_create_composite;
    iface->slots[14] = task_get_port;
    iface->slots[15] = task_duplicate;
    iface->slots[16] = task_dispatch;
    iface->slots[17] = task_close;
    iface->slots[18] = task_submit_now;
    iface->slots[19] = task_submit;
    iface->slots[20] = task_register_waiter;
    iface->slots[21] = task_unregister_waiter;
    iface->slots[22] = task_terminate;
    iface->slots[23] = task_register_monitor;
    iface->slots[24] = task_unregister_monitor;
    iface->slots[25] = task_get_process;
    iface->slots[26] = task_set_process;
}
