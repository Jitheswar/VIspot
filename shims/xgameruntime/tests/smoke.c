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

typedef struct {
    const char *name, *display_name;
    uint32_t blob_count;
    uint64_t total_size;
    int64_t modified;
    bool needs_sync;
} ContainerInfo;

static bool count_container(const ContainerInfo *info, void *context) {
    assert(!strcmp(info->name, "profile/slot") && info->blob_count == 1 &&
           info->total_size == sizeof "offline" && info->modified > 1600000000);
    ++*(unsigned *)context;
    return true;
}

typedef struct { const char *name; uint32_t size; } BlobInfo;

static bool count_blob(const BlobInfo *info, void *context) {
    assert(!strcmp(info->name, "state") && info->size == sizeof "offline");
    ++*(unsigned *)context;
    return true;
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
    typedef HRESULT (*EnumByName)(vs_tracer *, void *, const char *, void *,
                                  bool (*)(const ContainerInfo *, void *));
    typedef HRESULT (*EnumBlobs)(vs_tracer *, void *, void *, bool (*)(const BlobInfo *, void *));
    unsigned containers = 0, blobs = 0;
    OK(SLOT(save, 13, EnumByName)(save, provider_handle, "PROFILE", &containers, count_container));
    assert(containers == 1);
    OK(SLOT(save, 13, EnumByName)(save, provider_handle, "other", &containers, count_container));
    assert(containers == 1);
    OK(SLOT(save, 16, EnumBlobs)(save, container, &blobs, count_blob));
    assert(blobs == 1);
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

static void test_user(Query query, Queue *queue) {
    typedef HRESULT (*Add)(vs_tracer *, unsigned, AsyncBlock *);
    typedef HRESULT (*HandleResult)(vs_tracer *, AsyncBlock *, void **);
    typedef HRESULT (*U64)(vs_tracer *, void *, uint64_t *);
    typedef HRESULT (*Find)(vs_tracer *, uint64_t, void **);
    typedef HRESULT (*Flag)(vs_tracer *, void *, bool *);
    typedef HRESULT (*Enum)(vs_tracer *, void *, unsigned *);
    typedef int (*Compare)(vs_tracer *, void *, void *);
    typedef HRESULT (*Privilege)(vs_tracer *, void *, unsigned, unsigned, bool *, unsigned *);
    typedef HRESULT (*Tag)(vs_tracer *, void *, unsigned, size_t, char *, size_t *);
    static const GUID tag_id = {0xcef4fac0, 0x7676, 0x4a94, {0xa1,0x19,0x4c,0x43,0xf9,0xeb,0x5b,0x74}};

    vs_tracer *user, *tags;
    OK(query(&user_id, &user_id, (void **)&user));
    OK(query(&user_id, &tag_id, (void **)&tags));
    AsyncBlock block = {.queue = queue};
    void *account = NULL, *found = NULL;
    OK(SLOT(user, 7, Add)(user, 1 /* AddDefaultUserSilently */, &block));
    assert(SLOT(task, 16, Dispatch)(task, queue, 0, 0));
    OK(SLOT(user, 8, HandleResult)(user, &block, &account));
    assert(account);

    unsigned state = 99, age = 99, reason = 99;
    OK(SLOT(user, 14, Enum)(user, account, &state));
    assert(state == 0); /* SignedIn */
    bool guest = true, allowed = false;
    OK(SLOT(user, 13, Flag)(user, account, &guest));
    assert(!guest);
    OK(SLOT(user, 19, Enum)(user, account, &age));
    assert(age == 3); /* Adult */

    uint64_t local = 0, xuid = 0;
    OK(SLOT(user, 9, U64)(user, account, &local));
    OK(SLOT(user, 10, Find)(user, local, &found));
    assert(found == account);
    OK(SLOT(user, 11, U64)(user, account, &xuid));
    assert(xuid);
    found = NULL;
    OK(SLOT(user, 12, Find)(user, xuid, &found));
    assert(found == account);
    assert(SLOT(user, 5, Compare)(user, account, account) == 0);

    OK(SLOT(user, 20, Privilege)(user, account, 0, 254 /* Multiplayer */, &allowed, &reason));
    assert(!allowed && reason == 2);
    OK(SLOT(user, 20, Privilege)(user, account, 0, 198 /* GameDvr */, &allowed, &reason));
    assert(allowed && reason == 0);

    char tag[32];
    size_t used = 0;
    OK(SLOT(tags, 3, Tag)(tags, account, 0, sizeof tag, tag, &used));
    assert(!strcmp(tag, "Player") && used == sizeof "Player");
    assert(SLOT(tags, 3, Tag)(tags, account, 0, 3, tag, &used) == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER));

    /* Handles other than the local user are rejected. */
    assert(SLOT(user, 14, Enum)(user, &state, &state) == E_HANDLE);
}

static void composite_work(void *context, bool canceled) {
    assert(!canceled);
    ++*(unsigned *)context;
}

static void test_composite(Queue *queue) {
    typedef HRESULT (*GetPort)(vs_tracer *, Queue *, unsigned, void **);
    typedef HRESULT (*Composite)(vs_tracer *, void *, void *, Queue **);
    typedef HRESULT (*Submit)(vs_tracer *, Queue *, unsigned, DWORD, void *, QueueCallback);
    typedef HRESULT (*Terminate)(vs_tracer *, Queue *, bool, void *, void (*)(void *));
    void *work = NULL, *completion = NULL;
    OK(SLOT(task, 14, GetPort)(task, queue, 0, &work));
    OK(SLOT(task, 14, GetPort)(task, queue, 1, &completion));
    assert(work && completion && work != completion);
    assert(SLOT(task, 13, Composite)(task, NULL, completion, &(Queue *){0}) == E_INVALIDARG);
    Queue *composite;
    OK(SLOT(task, 13, Composite)(task, work, completion, &composite));
    void *forwarded = NULL;
    OK(SLOT(task, 14, GetPort)(task, composite, 0, &forwarded));
    assert(forwarded == work);

    unsigned ran = 0, terminated = 0;
    OK(SLOT(task, 19, Submit)(task, composite, 0, 0, &ran, composite_work));
    OK(SLOT(task, 19, Submit)(task, composite, 1, 0, &ran, composite_work));
    /* Work lands on the manual ports of the original queue. */
    assert(SLOT(task, 16, Dispatch)(task, queue, 0, 0));
    assert(SLOT(task, 16, Dispatch)(task, composite, 1, 0));
    assert(ran == 2);
    OK(SLOT(task, 22, Terminate)(task, composite, false, &terminated, on_terminated));
    assert(SLOT(task, 19, Submit)(task, composite, 0, 0, &ran, composite_work) == E_ABORT);
    assert(SLOT(task, 16, Dispatch)(task, queue, 1, 0));
    assert(terminated == 1);
    SLOT(task, 17, Close)(task, composite);
}

/* XPersistentLocalStorageGetPath: a directory path ending in a backslash
 * (the title appends "settings\\settings.xml" directly). */
static void test_pls(Query query) {
    static const GUID provider = {0xf4faf4d4, 0x2d04, 0x4fce, {0xb3,0xe0,0x47,0x4a,0x71,0x3a,0x3e,0x84}};
    static const GUID iface = {0x41a4e10c, 0x5a7e, 0x41d9, {0x8c,0x37,0x37,0xbd,0xe6,0x2a,0x07,0xd6}};
    vs_tracer *pls;
    OK(query(&provider, &iface, (void **)&pls));
    typedef HRESULT (*Size)(vs_tracer *, size_t *);
    typedef HRESULT (*Path)(vs_tracer *, size_t, char *, size_t *);
    size_t need = 0, used = 0;
    OK(SLOT(pls, 3, Size)(pls, &need));
    char path[1024];
    assert(need > 1 && need <= sizeof path);
    OK(SLOT(pls, 4, Path)(pls, sizeof path, path, &used));
    size_t n = strlen(path);
    assert(used == need && n + 1 == need && path[n - 1] == '\\');
    DWORD attributes = GetFileAttributesA(path);
    assert(attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY));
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
    test_user(query, queue);
    test_composite(queue);
    test_pls(query);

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
    puts("xgameruntime queue, composite, async, signed-in local user and saves passed");
    return 0;
}
