/* Tracing COM-style objects (MIT OR Apache-2.0).
 *
 * vs_tracer_new(dll, name) returns an object whose vtable slots 0..2 behave
 * like IUnknown (QI returns self) and whose remaining slots log
 * "UNIMPL <dll>!{<name>}[slot]" with the first three register args and the
 * caller, then return t->def_ret (default E_NOTIMPL). Each object owns its
 * vtable copy, so individual slots can be overridden with real
 * implementations: t->vtbl[k] = (void *)my_method. Used to discover which
 * interface methods the title calls before implementing them.
 */
#ifndef VS_TRACER_H
#define VS_TRACER_H
#include "vispot_shim.h"

#define VS_TRACE_SLOTS 128

typedef struct vs_tracer {
    void **vtbl; /* must be first: COM object layout */
    void *slots[VS_TRACE_SLOTS];
    const char *dll;
    char name[48];
    GUID provider, iid;
    uint64_t def_ret;
    volatile LONG refs;
    volatile LONG calls[VS_TRACE_SLOTS];
    void *user; /* implementation state */
} vs_tracer;

static inline void vs_fmt_guid(const GUID *g, char *out, size_t n) {
    if (!g) { snprintf(out, n, "(null)"); return; }
    snprintf(out, n, "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             (unsigned long)g->Data1, g->Data2, g->Data3, g->Data4[0], g->Data4[1],
             g->Data4[2], g->Data4[3], g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
}

static HRESULT vs_tr_qi(vs_tracer *t, const GUID *iid, void **ppv) {
    char b[40];
    vs_fmt_guid(iid, b, sizeof b);
    VS_INFO("%s: {%s}::QueryInterface({%s}) -> self", t->dll, t->name, b);
    if (!ppv) return E_POINTER;
    *ppv = t;
    InterlockedIncrement(&t->refs);
    return S_OK;
}
static ULONG vs_tr_addref(vs_tracer *t) { return (ULONG)InterlockedIncrement(&t->refs); }
static ULONG vs_tr_release(vs_tracer *t) {
    LONG r = InterlockedDecrement(&t->refs);
    return r > 0 ? (ULONG)r : 1; /* tracers are never freed: titles may hold stale pointers */
}

static uint64_t vs_tr_slot(vs_tracer *t, int slot, uint64_t a, uint64_t b, uint64_t c, void *ret) {
    LONG n = InterlockedIncrement(&t->calls[slot]);
    if (vs_should_log(n))
        vs_log("UNIMPL %s!{%s}[%d] #%ld (%#llx, %#llx, %#llx) caller=%p -> %#llx", t->dll, t->name,
               slot, n, (unsigned long long)a, (unsigned long long)b, (unsigned long long)c, ret,
               (unsigned long long)t->def_ret);
    return t->def_ret;
}

#define VS_TR_SLOT(n) \
    static uint64_t vs_tr_s##n(vs_tracer *t, uint64_t a, uint64_t b, uint64_t c) { \
        return vs_tr_slot(t, n, a, b, c, __builtin_return_address(0)); }
#define VS_TR_10(n) VS_TR_SLOT(n##0) VS_TR_SLOT(n##1) VS_TR_SLOT(n##2) VS_TR_SLOT(n##3) \
    VS_TR_SLOT(n##4) VS_TR_SLOT(n##5) VS_TR_SLOT(n##6) VS_TR_SLOT(n##7) VS_TR_SLOT(n##8) VS_TR_SLOT(n##9)
VS_TR_SLOT(3) VS_TR_SLOT(4) VS_TR_SLOT(5) VS_TR_SLOT(6) VS_TR_SLOT(7) VS_TR_SLOT(8) VS_TR_SLOT(9)
VS_TR_10(1) VS_TR_10(2) VS_TR_10(3) VS_TR_10(4) VS_TR_10(5) VS_TR_10(6) VS_TR_10(7) VS_TR_10(8)
VS_TR_10(9) VS_TR_10(10) VS_TR_10(11)
VS_TR_SLOT(120) VS_TR_SLOT(121) VS_TR_SLOT(122) VS_TR_SLOT(123) VS_TR_SLOT(124) VS_TR_SLOT(125)
VS_TR_SLOT(126) VS_TR_SLOT(127)

#define VS_TR_R10(n) (void *)vs_tr_s##n##0, (void *)vs_tr_s##n##1, (void *)vs_tr_s##n##2, \
    (void *)vs_tr_s##n##3, (void *)vs_tr_s##n##4, (void *)vs_tr_s##n##5, (void *)vs_tr_s##n##6, \
    (void *)vs_tr_s##n##7, (void *)vs_tr_s##n##8, (void *)vs_tr_s##n##9
static void *const vs_tr_default_vtbl[VS_TRACE_SLOTS] = {
    (void *)vs_tr_qi, (void *)vs_tr_addref, (void *)vs_tr_release, (void *)vs_tr_s3,
    (void *)vs_tr_s4, (void *)vs_tr_s5, (void *)vs_tr_s6, (void *)vs_tr_s7, (void *)vs_tr_s8,
    (void *)vs_tr_s9, VS_TR_R10(1), VS_TR_R10(2), VS_TR_R10(3), VS_TR_R10(4), VS_TR_R10(5),
    VS_TR_R10(6), VS_TR_R10(7), VS_TR_R10(8), VS_TR_R10(9), VS_TR_R10(10), VS_TR_R10(11),
    (void *)vs_tr_s120, (void *)vs_tr_s121, (void *)vs_tr_s122, (void *)vs_tr_s123,
    (void *)vs_tr_s124, (void *)vs_tr_s125, (void *)vs_tr_s126, (void *)vs_tr_s127,
};

static inline vs_tracer *vs_tracer_new(const char *dll, const char *name) {
    vs_tracer *t = (vs_tracer *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *t);
    if (!t) return NULL;
    memcpy(t->slots, vs_tr_default_vtbl, sizeof t->slots);
    t->vtbl = t->slots;
    t->dll = dll;
    snprintf(t->name, sizeof t->name, "%s", name);
    t->def_ret = VS_E_NOTIMPL;
    t->refs = 1;
    return t;
}

#endif
