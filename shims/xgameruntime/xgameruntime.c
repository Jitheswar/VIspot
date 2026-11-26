/* xgameruntime.dll shim (MIT OR Apache-2.0), clean-room.
 *
 * The title's statically linked GDK loader LoadLibraryW("xgameruntime.dll")s
 * this module and resolves QueryApiImpl / InitializeApiImpl{,Ex,Ex2} /
 * UninitializeApiImpl / XErrorReport. Every X* API then calls
 * QueryApiImpl(&providerGuid, &interfaceGuid, &ppv) and dispatches through
 * the returned interface vtable.
 *
 * Observed init (title loader @0x1455e2a70): InitializeApiImplEx2(
 *   0x633600002712 (GDK 25398/10002), 0x65f400001edd (OS 26100/7901), flags, ptr).
 */
#include "runtime.h"

#define MAX_TRACERS 128
static vs_tracer *tracers[MAX_TRACERS];
static LONG ntracers;
static volatile LONG64 os;
static SRWLOCK tracer_lock = SRWLOCK_INIT;

static const GUID unknown = {0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};

static ULONG add_ref(vs_tracer *object) {
    return (ULONG)InterlockedIncrement(&object->refs);
}

static ULONG release(vs_tracer *object) {
    /* The table owns the initial reference for the process lifetime. */
    LONG refs = InterlockedCompareExchange(&object->refs, 0, 0);
    while (refs > 1) {
        LONG old = InterlockedCompareExchange(&object->refs, refs - 1, refs);
        if (old == refs) return (ULONG)(refs - 1);
        refs = old;
    }
    return 1;
}

static HRESULT query_interface(vs_tracer *object, const GUID *iid, void **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (!iid) return E_POINTER;
    if (!IsEqualGUID(iid, &unknown) && !IsEqualGUID(iid, &object->iid)) return E_NOINTERFACE;
    *out = object;
    add_ref(object);
    return S_OK;
}

__declspec(dllexport) HRESULT InitializeApiImpl(uint64_t gdk_version, uint64_t os_version) {
    InterlockedExchange64(&os, os_version);
    VS_INFO("xgameruntime: InitializeApiImpl(%#llx, %#llx)", (unsigned long long)gdk_version,
            (unsigned long long)os_version);
    return S_OK;
}

__declspec(dllexport) HRESULT InitializeApiImplEx(uint64_t gdk_version, uint64_t os_version,
                                                  uint64_t flags) {
    InterlockedExchange64(&os, os_version);
    VS_INFO("xgameruntime: InitializeApiImplEx(%#llx, %#llx, flags=%#llx)",
            (unsigned long long)gdk_version, (unsigned long long)os_version,
            (unsigned long long)flags);
    return S_OK;
}

__declspec(dllexport) HRESULT InitializeApiImplEx2(uint64_t gdk_version, uint64_t os_version,
                                                   uint64_t flags, void *options) {
    InterlockedExchange64(&os, os_version);
    VS_INFO("xgameruntime: InitializeApiImplEx2(%#llx, %#llx, flags=%#llx, %p)",
            (unsigned long long)gdk_version, (unsigned long long)os_version,
            (unsigned long long)flags, options);
    return S_OK;
}

__declspec(dllexport) HRESULT UninitializeApiImpl(void) {
    VS_INFO("xgameruntime: UninitializeApiImpl()");
    return S_OK;
}

static vs_tracer *get_tracer(const GUID *provider, const GUID *iface) {
    AcquireSRWLockExclusive(&tracer_lock);
    vs_tracer *t = NULL;
    for (LONG i = 0; i < ntracers; i++)
        if (IsEqualGUID(&tracers[i]->provider, provider) && IsEqualGUID(&tracers[i]->iid, iface)) {
            t = tracers[i];
            break;
        }
    if (!t && ntracers < MAX_TRACERS) {
        char a[40], b[40];
        vs_fmt_guid(provider, a, sizeof a);
        vs_fmt_guid(iface, b, sizeof b);
        t = vs_tracer_new("xgameruntime.dll", b);
        if (t) {
            t->provider = *provider;
            t->iid = *iface;
            t->slots[0] = query_interface;
            t->slots[1] = add_ref;
            t->slots[2] = release;
            tracers[ntracers++] = t;
            if (install_local(t, InterlockedCompareExchange64(&os, 0, 0)))
                VS_INFO("xgameruntime: QueryApiImpl provider={%s} iface={%s}: local", a, b);
            else
                vs_log("UNIMPL xgameruntime.dll!QueryApiImpl provider={%s} iface={%s}: tracer issued", a, b);
        }
    }
    ReleaseSRWLockExclusive(&tracer_lock);
    return t;
}

__declspec(dllexport) HRESULT QueryApiImpl(const GUID *provider, const GUID *iface, void **ppv) {
    if (!ppv) return E_POINTER;
    *ppv = NULL;
    if (!provider || !iface) return E_POINTER;
    vs_tracer *t = get_tracer(provider, iface);
    if (!t) return E_NOINTERFACE;
    *ppv = t;
    add_ref(t);
    return S_OK;
}

VS_STUB("xgameruntime.dll", XErrorReport, 0)

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void *reserved) {
    if (reason == DLL_PROCESS_ATTACH) runtime_set_module(instance);
    return TRUE;
}
