/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "../runtime.h"
#include <assert.h>

#define SLOT(object, index, type) ((type)(object)->vtbl[index])
#define OK(expr) assert((expr) == S_OK)

static const GUID task_id = {0x073b7dcb, 0x1fcf, 0x4030, {0x94,0xbe,0xe3,0xc9,0xeb,0x62,0x34,0x28}};
static const GUID user_id = {0x01acd177, 0x91f9, 0x4763, {0xa3,0x8e,0xcc,0xbb,0x55,0xce,0x32,0xe0}};
static const GUID save_provider = {0x704c3f58, 0xe629, 0x4cc2, {0xb1,0x97,0x30,0x51,0x1b,0x99,0x6f,0xe2}};
static const GUID save_id = {0x1bfff3af, 0xf14a, 0x40a3, {0x8e,0x35,0x9a,0xda,0x90,0x65,0x93,0xf9}};

typedef HRESULT (*Query)(const GUID *, const GUID *, void **);
typedef HRESULT (*Create)(vs_tracer *, unsigned, unsigned, Queue **);
typedef bool (*Dispatch)(vs_tracer *, Queue *, unsigned, DWORD);
typedef void (*Close)(vs_tracer *, Queue *);
typedef HRESULT (*Begin)(vs_tracer *, AsyncBlock *, void *, const void *, const char *, AsyncProvider);
typedef HRESULT (*Status)(vs_tracer *, AsyncBlock *, bool);
typedef HRESULT (*Size)(vs_tracer *, AsyncBlock *, size_t *);
typedef HRESULT (*Result)(vs_tracer *, AsyncBlock *, const void *, size_t, void *, size_t *);
typedef HRESULT (*Schedule)(vs_tracer *, AsyncBlock *, DWORD);
typedef void (*Complete)(vs_tracer *, AsyncBlock *, HRESULT, size_t);
typedef void (*Cancel)(vs_tracer *, AsyncBlock *);

static vs_tracer *task;
static const char identity;
static unsigned completions, cleaned;
static HRESULT expected_result;

static HRESULT provider(AsyncOp op, ProviderData *data) {
    switch (op) {
    case AsyncBegin: return SLOT(task, 9, Schedule)(task, data->async, 0);
    case AsyncWork: SLOT(task, 10, Complete)(task, data->async, S_OK, sizeof(uint32_t)); break;
    case AsyncResult: *(uint32_t *)data->buffer = 42; break;
    case AsyncCancel: SLOT(task, 10, Complete)(task, data->async, E_ABORT, 0); break;
    case AsyncCleanup: ++cleaned; break;
    }
    return S_OK;
}

static void completed(AsyncBlock *block) {
    ++completions;
    uint32_t result = 0;
    size_t used = 0;
    assert(block->context == &completions);
    assert(SLOT(task, 11, Result)(task, block, &identity, sizeof result, &result, &used)
           == expected_result);
    if (expected_result == S_OK) assert(result == 42 && used == sizeof result);
}

static void increment(void *context, bool canceled) {
    assert(!canceled);
    ++*(unsigned *)context;
}

static void on_monitor(void *context, Queue *queue, unsigned port) {
    assert(queue && port == 0);
    ++*(unsigned *)context;
}

static void on_canceled(void *context, bool canceled) {
    assert(canceled);
    ++*(unsigned *)context;
}

static void on_terminated(void *context) {
    ++*(unsigned *)context;
}

static void signal(void *context, bool canceled) {
    assert(!canceled);
    assert(SetEvent(context));
}

static void test_queue(Queue *queue) {
    typedef HRESULT (*Submit)(vs_tracer *, Queue *, unsigned, DWORD, void *, QueueCallback);
    typedef HRESULT (*Waiter)(vs_tracer *, Queue *, unsigned, HANDLE, void *, QueueCallback, uint64_t *);
    typedef HRESULT (*Monitor)(vs_tracer *, Queue *, void *, void (*)(void *, Queue *, unsigned), uint64_t *);
    typedef void (*Unregister)(vs_tracer *, Queue *, uint64_t);
    typedef HRESULT (*Terminate)(vs_tracer *, Queue *, bool, void *, void (*)(void *));

    unsigned notified = 0, ran = 0;
    uint64_t token;
    OK(SLOT(task, 23, Monitor)(task, queue, &notified, on_monitor, &token));
    OK(SLOT(task, 19, Submit)(task, queue, 0, 0, &ran, increment));
    assert(notified == 1 && ran == 0);
    SLOT(task, 24, Unregister)(task, queue, token);
    assert(SLOT(task, 16, Dispatch)(task, queue, 0, 0));
    OK(SLOT(task, 19, Submit)(task, queue, 0, 15, &ran, increment));
    assert(SLOT(task, 16, Dispatch)(task, queue, 0, 2000));
    assert(ran == 2);

    HANDLE event = CreateEventW(NULL, FALSE, FALSE, NULL);
    assert(event);
    OK(SLOT(task, 20, Waiter)(task, queue, 0, event, &ran, increment, &token));
    assert(SetEvent(event));
    assert(SLOT(task, 16, Dispatch)(task, queue, 0, 2000));
    SLOT(task, 21, Unregister)(task, queue, token);
    CloseHandle(event);
    assert(ran == 3 && notified == 1);

    Queue *worker;
    OK(SLOT(task, 12, Create)(task, 1, 2, &worker));
    event = CreateEventW(NULL, FALSE, FALSE, NULL);
    assert(event);
    OK(SLOT(task, 19, Submit)(task, worker, 1, 0, event, signal));
    assert(WaitForSingleObject(event, 2000) == WAIT_OBJECT_0);
    OK(SLOT(task, 22, Terminate)(task, worker, true, NULL, NULL));
    SLOT(task, 17, Close)(task, worker);
    CloseHandle(event);
}

static void test_async(Queue *queue) {
    AsyncBlock block = { .queue = queue, .context = &completions, .callback = completed };
    OK(SLOT(task, 7, Begin)(task, &block, NULL, &identity, "smoke", provider));
    assert(SLOT(task, 3, Status)(task, &block, false) == E_PENDING);
    size_t size = 99;
    assert(SLOT(task, 4, Size)(task, &block, &size) == E_PENDING && size == 0);
    assert(!SLOT(task, 16, Dispatch)(task, queue, 1, 0));
    assert(SLOT(task, 16, Dispatch)(task, queue, 0, 0));
    OK(SLOT(task, 4, Size)(task, &block, &size));
    assert(size == sizeof(uint32_t) && completions == 0);
    assert(SLOT(task, 16, Dispatch)(task, queue, 1, 0));
    assert(completions == 1 && cleaned == 1);

    expected_result = E_ABORT;
    OK(SLOT(task, 7, Begin)(task, &block, NULL, &identity, "cancel", provider));
    SLOT(task, 5, Cancel)(task, &block);
    assert(SLOT(task, 3, Status)(task, &block, false) == E_ABORT);
    assert(SLOT(task, 16, Dispatch)(task, queue, 1, 0));
    assert(SLOT(task, 16, Dispatch)(task, queue, 0, 0));
    assert(completions == 2 && cleaned == 2);
}

static void test_save(Query query, Queue *queue) {
    typedef HRESULT (*Add)(vs_tracer *, unsigned, AsyncBlock *);
    typedef HRESULT (*HandleResult)(vs_tracer *, AsyncBlock *, void **);
    typedef HRESULT (*Init)(vs_tracer *, void *, const char *, bool, AsyncBlock *);
    typedef HRESULT (*Open)(vs_tracer *, void *, const char *, void **);
    typedef HRESULT (*Write)(vs_tracer *, void *, const char *, const void *, size_t);
    typedef HRESULT (*Submit)(vs_tracer *, void *);
    typedef void (*CloseHandleSlot)(vs_tracer *, void *);
    typedef struct { const char *name; uint32_t size; uint8_t *data; } Blob;
    typedef HRESULT (*Read)(vs_tracer *, void *, const char **, uint32_t *, size_t, Blob *);
    typedef HRESULT (*ReadAsync)(vs_tracer *, void *, const char **, uint32_t, AsyncBlock *);
    typedef HRESULT (*ReadResult)(vs_tracer *, AsyncBlock *, size_t, Blob *, uint32_t *);

    vs_tracer *user, *save;
    OK(query(&user_id, &user_id, (void **)&user));
    OK(query(&save_provider, &save_id, (void **)&save));
    AsyncBlock block = {.queue = queue};
    void *account, *provider_handle, *container, *update;
    OK(SLOT(user, 7, Add)(user, 1, &block));
    assert(SLOT(task, 16, Dispatch)(task, queue, 0, 0));
    OK(SLOT(user, 8, HandleResult)(user, &block, &account));
    OK(SLOT(save, 4, Init)(save, account, "test", false, &block));
    assert(SLOT(task, 16, Dispatch)(task, queue, 0, 0));
    OK(SLOT(save, 5, HandleResult)(save, &block, &provider_handle));
    OK(SLOT(save, 11, Open)(save, provider_handle, "Profile/Slot", &container));
    OK(SLOT(save, 23, Open)(save, container, "Test", &update));
    OK(SLOT(save, 27, Write)(save, update, "state", "offline", sizeof "offline"));
    OK(SLOT(save, 29, Submit)(save, update));
    SLOT(save, 24, CloseHandleSlot)(save, update);
    SLOT(save, 17, CloseHandleSlot)(save, container);
    OK(SLOT(save, 11, Open)(save, provider_handle, "profile/slot", &container));
    const char *names[] = {"State"};
    uint32_t count = 1;
    union { Blob blob; uint8_t bytes[128]; } data;
    OK(SLOT(save, 20, Read)(save, container, names, &count, sizeof data, &data.blob));
    assert(count == 1 && data.blob.size == sizeof "offline");
    assert(!memcmp(data.blob.data, "offline", sizeof "offline"));
    OK(SLOT(save, 21, ReadAsync)(save, container, names, 1, &block));
    assert(SLOT(task, 3, Status)(task, &block, false) == E_PENDING);
    assert(SLOT(task, 16, Dispatch)(task, queue, 0, 0));
    size_t needed;
    OK(SLOT(task, 4, Size)(task, &block, &needed));
    assert(needed <= sizeof data);
    OK(SLOT(save, 22, ReadResult)(save, &block, needed, &data.blob, &count));
    assert(count == 1 && data.blob.size == sizeof "offline");
    assert(!memcmp(data.blob.data, "offline", sizeof "offline"));
    SLOT(save, 17, CloseHandleSlot)(save, container);
    SLOT(save, 6, CloseHandleSlot)(save, provider_handle);
    SLOT(user, 4, CloseHandleSlot)(user, account);
}

int main(void) {
    HMODULE library = LoadLibraryW(L"xgameruntime.dll");
    assert(library);
    Query query = (Query)(void *)GetProcAddress(library, "QueryApiImpl");
    assert(query);
    OK(query(&task_id, &task_id, (void **)&task));
    Queue *queue;
    OK(SLOT(task, 12, Create)(task, 0, 0, &queue));
    test_queue(queue);
    test_async(queue);
    test_save(query, queue);

    unsigned canceled = 0, terminated = 0;
    typedef HRESULT (*Submit)(vs_tracer *, Queue *, unsigned, DWORD, void *, QueueCallback);
    typedef HRESULT (*Terminate)(vs_tracer *, Queue *, bool, void *, void (*)(void *));
    OK(SLOT(task, 19, Submit)(task, queue, 0, 60000, &canceled, on_canceled));
    OK(SLOT(task, 22, Terminate)(task, queue, false, &terminated, on_terminated));
    assert(!SLOT(task, 16, Dispatch)(task, queue, 1, 0));
    assert(SLOT(task, 16, Dispatch)(task, queue, 0, 0));
    assert(SLOT(task, 16, Dispatch)(task, queue, 1, 0));
    assert(canceled == 1 && terminated == 1);
    SLOT(task, 17, Close)(task, queue);
    puts("xgameruntime queue, async, local user and saves passed");
    return 0;
}
