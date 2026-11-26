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
#include "vispot_shim.h"
#include "vs_tracer.h"

#define MAX_TRACERS 128
static vs_tracer *tracers[MAX_TRACERS];
static LONG ntracers;
static SRWLOCK tracer_lock = SRWLOCK_INIT;

#define E_NOINTERFACE_ ((HRESULT)0x80004002L)


__declspec(dllexport) HRESULT InitializeApiImpl(uint64_t gdk_version, uint64_t os_version) {
    VS_INFO("xgameruntime: InitializeApiImpl(%#llx, %#llx)", (unsigned long long)gdk_version,
            (unsigned long long)os_version);
    return S_OK;
}

__declspec(dllexport) HRESULT InitializeApiImplEx(uint64_t gdk_version, uint64_t os_version,
                                                  uint64_t flags) {
    VS_INFO("xgameruntime: InitializeApiImplEx(%#llx, %#llx, flags=%#llx)",
            (unsigned long long)gdk_version, (unsigned long long)os_version,
            (unsigned long long)flags);
    return S_OK;
}

__declspec(dllexport) HRESULT InitializeApiImplEx2(uint64_t gdk_version, uint64_t os_version,
                                                   uint64_t flags, void *options) {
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
            tracers[ntracers++] = t;
            vs_log("UNIMPL xgameruntime.dll!QueryApiImpl provider={%s} iface={%s}: tracer issued", a, b);
        }
    }
    ReleaseSRWLockExclusive(&tracer_lock);
    return t;
}

__declspec(dllexport) HRESULT QueryApiImpl(const GUID *provider, const GUID *iface, void **ppv) {
    if (!provider || !iface || !ppv) return E_POINTER;
    vs_tracer *t = get_tracer(provider, iface);
    *ppv = t;
    return t ? S_OK : E_NOINTERFACE_;
}

VS_STUB("xgameruntime.dll", XErrorReport, 0)
