/* gameinput.dll shim (MIT OR Apache-2.0), clean-room GameInput v0.
 *
 * Replaces Wine's builtin GameInput (whose GameInputCreate returns E_NOTIMPL).
 * The title imports ordinal #1 (GameInputCreate(IGameInput **)) and uses the
 * v0 vtables documented in analysis/input.md.
 *
 * Devices:
 *   - "keyboard": the Win32 keyboard of this Wine session (GetAsyncKeyState;
 *     Wine only feeds it from its own windows, so nothing outside the game
 *     window is observed).
 *   - "keyboard gamepad": a virtual gamepad driven by a configurable
 *     key map (VISPOT_INPUT_MAP / VISPOT_INPUT_MAP_FILE, see keymap.c).
 *   - "xinput N": up to four real gamepads through Wine's XInput (which in
 *     turn maps SDL / evdev / hidraw controllers). Hot-plug is polled.
 * Readings are snapshots kept in a short per-device history so that
 * GetNextReading / GetPreviousReading behave like the real API.
 */
#include "vispot_shim.h"
#include "gameinput.h"
#include "keymap.h"
#include <xinput.h>

#define DLL "gameinput.dll"
#define HISTORY 32
#define MAX_KEYS 32
#define MAX_PADS 4
#define MAX_CBS 64

typedef struct gi_dev gi_dev;
typedef struct gi_reading gi_reading;

enum { DEV_KEYBOARD, DEV_KBPAD, DEV_XINPUT };

struct gi_reading {
    void **vtbl;
    volatile LONG refs;
    gi_dev *dev;
    uint32_t kind;
    uint64_t ts, seq;
    gi_gamepad_state pad;
    uint32_t nkeys;
    gi_key_state keys[MAX_KEYS];
};

struct gi_dev {
    void **vtbl;
    gi_device_info info;
    int type, index;
    const char *label;
    uint32_t status; /* GI_STATUS_* */
    gi_reading *hist[HISTORY]; /* oldest first */
    int nhist;
    uint64_t seq;
};

typedef struct {
    uint64_t token;
    int type; /* 0 free, 1 device, 2 system button, 3 keyboard layout */
    gi_dev *dev;
    uint32_t kind, status_filter;
    void *ctx;
    gi_device_cb fn;
    volatile LONG active, inflight;
    DWORD inflight_tid;
    int pending_enum;
} gi_cb;

static CRITICAL_SECTION g_lock;
static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
static gi_dev g_devs[2 + MAX_PADS];
static int g_ndevs;
static gi_cb g_cbs[MAX_CBS];
static uint64_t g_next_token = 1;
static vs_keymap g_map;
static int g_trace;
static LARGE_INTEGER g_qpf;

static DWORD (WINAPI *p_XInputGetState)(DWORD, XINPUT_STATE *);
static DWORD (WINAPI *p_XInputSetState)(DWORD, XINPUT_VIBRATION *);

static uint64_t now_us(void) {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (uint64_t)((unsigned __int128)c.QuadPart * 1000000u / (uint64_t)g_qpf.QuadPart);
}

static int env_flag(const char *name, int def) {
    char b[8];
    DWORD n = GetEnvironmentVariableA(name, b, sizeof b);
    if (n == 0 || n >= sizeof b) return def;
    return b[0] != '0';
}

/* ---- unimplemented-slot logging --------------------------------------- */

#define GI_STUB(iface, name, ret)                                                          \
    static uint64_t iface##_##name(void *self, uint64_t a, uint64_t b, uint64_t c) {       \
        static volatile LONG calls;                                                        \
        LONG n = InterlockedIncrement(&calls);                                             \
        if (vs_should_log(n))                                                              \
            vs_log("UNIMPL " DLL "!" #iface "::" #name " #%ld (%#llx, %#llx, %#llx) caller=%p -> %#llx", \
                   n, (unsigned long long)a, (unsigned long long)b, (unsigned long long)c, \
                   __builtin_return_address(0), (unsigned long long)(ret));               \
        return (uint64_t)(ret);                                                            \
    }

/* ---- sampling ----------------------------------------------------------- */

static void sample_keys(uint8_t down[256]) {
    memset(down, 0, 256);
    for (int vk = 0x08; vk < 0xff; vk++) {
        /* Mouse buttons and the side-neutral modifiers (reported as L/R). */
        if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU) continue;
        if (GetAsyncKeyState(vk) & 0x8000) down[vk] = 1;
    }
}

/* Extended (0xE0-prefixed) keys; Wine's MAPVK_VK_TO_VSC_EX omits the prefix. */
static int vk_extended(int vk) {
    switch (vk) {
    case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: case VK_INSERT: case VK_DELETE:
    case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT: case VK_RCONTROL: case VK_RMENU:
    case VK_DIVIDE: case VK_LWIN: case VK_RWIN: case VK_APPS: case VK_SNAPSHOT:
        return 1;
    }
    return 0;
}

static void keys_to_reading(const uint8_t down[256], gi_reading *r) {
    for (int vk = 0; vk < 256 && r->nkeys < MAX_KEYS; vk++) {
        if (!down[vk]) continue;
        gi_key_state *k = &r->keys[r->nkeys++];
        k->virtualKey = (uint8_t)vk;
        k->scanCode = MapVirtualKeyW((UINT)vk, 4 /* MAPVK_VK_TO_VSC_EX */);
        if (vk_extended(vk) && k->scanCode < 0x100) k->scanCode |= 0xe000;
        WCHAR ch = (WCHAR)MapVirtualKeyW((UINT)vk, MAPVK_VK_TO_CHAR);
        k->codePoint = ch & 0x7fff;
        k->isDeadKey = (ch & 0x8000) != 0;
    }
}

static float axis(SHORT v) { return v < 0 ? (float)v / 32768.0f : (float)v / 32767.0f; }

static void xinput_to_pad(const XINPUT_GAMEPAD *g, gi_gamepad_state *p) {
    static const struct { WORD x; uint32_t gi; } bmap[] = {
        {XINPUT_GAMEPAD_DPAD_UP, GI_PAD_DUP}, {XINPUT_GAMEPAD_DPAD_DOWN, GI_PAD_DDOWN},
        {XINPUT_GAMEPAD_DPAD_LEFT, GI_PAD_DLEFT}, {XINPUT_GAMEPAD_DPAD_RIGHT, GI_PAD_DRIGHT},
        {XINPUT_GAMEPAD_START, GI_PAD_MENU}, {XINPUT_GAMEPAD_BACK, GI_PAD_VIEW},
        {XINPUT_GAMEPAD_LEFT_THUMB, GI_PAD_LS}, {XINPUT_GAMEPAD_RIGHT_THUMB, GI_PAD_RS},
        {XINPUT_GAMEPAD_LEFT_SHOULDER, GI_PAD_LB}, {XINPUT_GAMEPAD_RIGHT_SHOULDER, GI_PAD_RB},
        {XINPUT_GAMEPAD_A, GI_PAD_A}, {XINPUT_GAMEPAD_B, GI_PAD_B},
        {XINPUT_GAMEPAD_X, GI_PAD_X}, {XINPUT_GAMEPAD_Y, GI_PAD_Y},
    };
    memset(p, 0, sizeof *p);
    for (size_t i = 0; i < sizeof bmap / sizeof bmap[0]; i++)
        if (g->wButtons & bmap[i].x) p->buttons |= bmap[i].gi;
    p->leftTrigger = g->bLeftTrigger / 255.0f;
    p->rightTrigger = g->bRightTrigger / 255.0f;
    p->leftThumbstickX = axis(g->sThumbLX);
    p->leftThumbstickY = axis(g->sThumbLY);
    p->rightThumbstickX = axis(g->sThumbRX);
    p->rightThumbstickY = axis(g->sThumbRY);
}

extern void *g_reading_vtbl[];
extern void *g_device_vtbl[];

static void reading_release_internal(gi_reading *r) {
    if (InterlockedDecrement(&r->refs) == 0) HeapFree(GetProcessHeap(), 0, r);
}

static int reading_same(const gi_reading *a, const gi_reading *b) {
    if (a->kind == GI_KIND_KEYBOARD)
        return a->nkeys == b->nkeys && !memcmp(a->keys, b->keys, a->nkeys * sizeof a->keys[0]);
    return !memcmp(&a->pad, &b->pad, sizeof a->pad);
}

/* Caller holds g_lock. Returns the device's newest reading after sampling
 * (no reference added), or NULL when the device is disconnected. */
/* ---- scripted presses (automated runs) ----------------------------------
 * VISPOT_INPUT_SCRIPT is a comma-separated list of entries, relative to when
 * gameinput.dll loads:
 *   SECS:BUTTON[:MS]                       hold BUTTON for MS ms (default 200)
 *   every:PERIOD:B1/B2/...:START:END[:MS]  press B1, B2, ... in turn every
 *                                          PERIOD s from START to END s
 * e.g. "60:A,75:A" or "every:4:A/DDOWN:55:1200:300". The repeating form drives
 * menus whose timing varies between boots (loading speed differs), without
 * host input or window-focus changes. Up to SCRIPT_MAX presses. */
#define SCRIPT_MAX 4096
static struct { uint64_t start_us, end_us; uint32_t button; } g_script[SCRIPT_MAX];
static int g_script_n;
static uint64_t g_load_us;

static void script_add(double secs, unsigned ms, uint32_t bit) {
    if (g_script_n >= SCRIPT_MAX || secs < 0) return;
    uint64_t st = g_load_us + (uint64_t)(secs * 1e6);
    g_script[g_script_n++] = (typeof(g_script[0])){st, st + (uint64_t)ms * 1000, bit};
}

static void script_load(void) {
    g_load_us = now_us();
    DWORD n = GetEnvironmentVariableA("VISPOT_INPUT_SCRIPT", NULL, 0);
    if (!n) return;
    char *b = HeapAlloc(GetProcessHeap(), 0, n);
    if (!b) return;
    if (GetEnvironmentVariableA("VISPOT_INPUT_SCRIPT", b, n) != n - 1) { HeapFree(GetProcessHeap(), 0, b); return; }
    char *save = NULL;
    for (char *e = strtok_s(b, ",", &save); e; e = strtok_s(NULL, ",", &save)) {
        if (!strncmp(e, "every:", 6)) {
            double period = 0, from = 0, to = 0;
            unsigned ms = 200;
            char buttons[64] = {0};
            int got = sscanf(e + 6, "%lf:%63[^:]:%lf:%lf:%u", &period, buttons, &from, &to, &ms);
            uint32_t bits[16];
            int nb = 0;
            char *bsave = NULL;
            for (char *t = strtok_s(buttons, "/", &bsave); t && nb < 16; t = strtok_s(NULL, "/", &bsave)) {
                uint32_t bit = vs_keymap_button(t, strlen(t));
                if (bit) bits[nb++] = bit;
            }
            if (got < 4 || period <= 0 || !nb || to < from) {
                vs_log("gameinput: bad VISPOT_INPUT_SCRIPT entry '%s'", e);
                continue;
            }
            int k = 0;
            for (double t = from; t <= to && g_script_n < SCRIPT_MAX; t += period) script_add(t, ms, bits[k++ % nb]);
            continue;
        }
        char *c1 = strchr(e, ':');
        if (!c1) continue;
        char *c2 = strchr(c1 + 1, ':');
        size_t len = c2 ? (size_t)(c2 - c1 - 1) : strlen(c1 + 1);
        uint32_t bit = vs_keymap_button(c1 + 1, len);
        double secs = atof(e);
        if (!bit || secs < 0) { vs_log("gameinput: bad VISPOT_INPUT_SCRIPT entry '%s'", e); continue; }
        script_add(secs, c2 ? (unsigned)atoi(c2 + 1) : 200, bit);
    }
    HeapFree(GetProcessHeap(), 0, b);
    vs_log("gameinput: %d scripted presses loaded", g_script_n);
}

static uint32_t script_buttons(void) {
    uint32_t b = 0;
    if (!g_script_n) return 0;
    uint64_t t = now_us();
    for (int i = 0; i < g_script_n; i++)
        if (t >= g_script[i].start_us && t < g_script[i].end_us) b |= g_script[i].button;
    return b;
}

static gi_reading *dev_sample(gi_dev *d) {
    if (!(d->status & GI_STATUS_CONNECTED)) return NULL;
    gi_reading tmp;
    memset(&tmp, 0, sizeof tmp);
    tmp.dev = d;
    if (d->type == DEV_XINPUT) {
        XINPUT_STATE st;
        tmp.kind = GI_KIND_GAMEPAD;
        if (!p_XInputGetState || p_XInputGetState((DWORD)d->index, &st) != ERROR_SUCCESS) {
            d->status = 0; /* reported by the poll thread */
            return NULL;
        }
        xinput_to_pad(&st.Gamepad, &tmp.pad);
    } else {
        uint8_t down[256];
        sample_keys(down);
        if (d->type == DEV_KEYBOARD) {
            tmp.kind = GI_KIND_KEYBOARD;
            keys_to_reading(down, &tmp);
        } else {
            tmp.kind = GI_KIND_GAMEPAD;
            vs_keymap_apply(&g_map, down, &tmp.pad);
            tmp.pad.buttons |= script_buttons();
        }
    }
    gi_reading *last = d->nhist ? d->hist[d->nhist - 1] : NULL;
    if (last && reading_same(last, &tmp)) return last;
    gi_reading *r = HeapAlloc(GetProcessHeap(), 0, sizeof *r);
    if (!r) return last;
    *r = tmp;
    r->vtbl = g_reading_vtbl;
    r->refs = 1; /* history reference */
    r->ts = now_us();
    r->seq = ++d->seq;
    if (d->nhist == HISTORY) {
        reading_release_internal(d->hist[0]);
        memmove(d->hist, d->hist + 1, (HISTORY - 1) * sizeof d->hist[0]);
        d->nhist--;
    }
    d->hist[d->nhist++] = r;
    if (g_trace || r->seq == 1) {
        if (r->kind == GI_KIND_KEYBOARD) {
            char b[256] = ""; int o = 0;
            for (uint32_t i = 0; i < r->nkeys && o < 240; i++)
                o += snprintf(b + o, sizeof b - (size_t)o, " %02x/%x", r->keys[i].virtualKey, r->keys[i].scanCode);
            vs_log("gameinput: %s reading #%llu keys=%u%s", d->label, (unsigned long long)r->seq, r->nkeys, b);
        } else {
            vs_log("gameinput: %s reading #%llu buttons=%#x L=(%.2f,%.2f) R=(%.2f,%.2f) T=(%.2f,%.2f)",
                   d->label, (unsigned long long)r->seq, r->pad.buttons, r->pad.leftThumbstickX,
                   r->pad.leftThumbstickY, r->pad.rightThumbstickX, r->pad.rightThumbstickY,
                   r->pad.leftTrigger, r->pad.rightTrigger);
        }
    }
    return r;
}

static int hist_find(gi_dev *d, gi_reading *r) {
    for (int i = 0; i < d->nhist; i++)
        if (d->hist[i] == r) return i;
    return -1;
}

static gi_dev *as_dev(void *p) {
    for (int i = 0; i < g_ndevs; i++)
        if (p == &g_devs[i]) return &g_devs[i];
    return NULL;
}

/* ---- callbacks ------------------------------------------------------ */

typedef struct { gi_cb *cb; uint64_t token; void *ctx; gi_device_cb fn; gi_dev *dev; uint32_t cur, prev; } gi_call;

static int cb_matches(const gi_cb *c, const gi_dev *d) {
    return c->type == 1 && c->active && (!c->dev || c->dev == d) &&
           (!c->kind || (c->kind & d->info.supportedInput));
}

/* Runs prepared calls without holding g_lock (the title takes its own locks
 * in its callbacks and also calls back into this DLL). */
static void run_calls(gi_call *calls, int n) {
    for (int i = 0; i < n; i++) {
        gi_call *k = &calls[i];
        if (k->cb->active)
            k->fn(k->token, k->ctx, k->dev, now_us(), k->cur, k->prev);
        k->cb->inflight_tid = 0;
        InterlockedDecrement(&k->cb->inflight);
    }
}

static int prep_call(gi_call *calls, int n, int max, gi_cb *c, gi_dev *d, uint32_t cur, uint32_t prev) {
    if (n >= max) return n;
    InterlockedIncrement(&c->inflight);
    c->inflight_tid = GetCurrentThreadId();
    calls[n] = (gi_call){c, c->token, c->ctx, c->fn, d, cur, prev};
    return n + 1;
}

/* Caller holds g_lock; queues the initial enumeration of callback c. */
static int prep_enum(gi_call *calls, int n, int max, gi_cb *c) {
    for (int i = 0; i < g_ndevs; i++) {
        gi_dev *d = &g_devs[i];
        if (cb_matches(c, d) && (d->status & c->status_filter))
            n = prep_call(calls, n, max, c, d, d->status, 0);
    }
    return n;
}

static void poll_xinput(gi_call *calls, int *n, int max) {
    for (int i = 0; i < g_ndevs; i++) {
        gi_dev *d = &g_devs[i];
        if (d->type != DEV_XINPUT) continue;
        XINPUT_STATE st;
        uint32_t prev = d->status;
        uint32_t cur = p_XInputGetState((DWORD)d->index, &st) == ERROR_SUCCESS
                           ? GI_STATUS_CONNECTED | GI_STATUS_INPUT_ENABLED | GI_STATUS_OUTPUT_ENABLED : 0;
        if (cur == prev) continue;
        d->status = cur;
        VS_INFO("gameinput: %s %s", d->label, cur ? "connected" : "disconnected");
        for (int k = 0; k < MAX_CBS; k++)
            if (cb_matches(&g_cbs[k], d) && ((cur ^ prev) & g_cbs[k].status_filter))
                *n = prep_call(calls, *n, max, &g_cbs[k], d, cur, prev);
    }
}

static DWORD WINAPI poll_thread(void *arg) {
    for (;;) {
        gi_call calls[MAX_CBS];
        int n = 0;
        EnterCriticalSection(&g_lock);
        if (p_XInputGetState) poll_xinput(calls, &n, MAX_CBS);
        for (int k = 0; k < MAX_CBS; k++)
            if (g_cbs[k].active && g_cbs[k].pending_enum) {
                g_cbs[k].pending_enum = 0;
                n = prep_enum(calls, n, MAX_CBS, &g_cbs[k]);
            }
        LeaveCriticalSection(&g_lock);
        run_calls(calls, n);
        Sleep(250);
    }
    return 0;
}

/* ---- devices ------------------------------------------------------------ */

static void dev_init(gi_dev *d, int type, int index, const char *label, uint32_t kinds) {
    memset(d, 0, sizeof *d);
    d->vtbl = g_device_vtbl;
    d->type = type;
    d->index = index;
    d->label = label;
    d->info.infoSize = sizeof d->info;
    d->info.supportedInput = kinds;
    /* Stable, non-zero app-local IDs (the title treats an all-zero ID as no device). */
    snprintf((char *)d->info.deviceId.value, sizeof d->info.deviceId.value, "vispot-gi:%s", label);
    d->info.deviceRootId = d->info.deviceId;
    if (type == DEV_XINPUT) {
        d->info.vendorId = 0x045e; /* reported as an Xbox controller */
        d->info.deviceFamily = 1;  /* GameInputFamilyXboxOne */
        d->info.usagePage = 0x01; d->info.usageId = 0x05;
        d->info.supportedRumbleMotors = 0x3; /* low + high frequency */
    } else {
        d->info.deviceFamily = type == DEV_KEYBOARD ? 3 /* Hid */ : -1 /* Virtual */;
        d->info.usagePage = 0x01; d->info.usageId = type == DEV_KEYBOARD ? 0x06 : 0x05;
        d->status = GI_STATUS_CONNECTED | GI_STATUS_INPUT_ENABLED;
    }
}

static BOOL CALLBACK gi_init(PINIT_ONCE once, void *p, void **ctx) {
    static const char *pad_labels[MAX_PADS] = {"xinput0", "xinput1", "xinput2", "xinput3"};
    InitializeCriticalSection(&g_lock);
    QueryPerformanceFrequency(&g_qpf);
    g_trace = env_flag("VISPOT_INPUT_TRACE", 0);
    vs_keymap_load(&g_map);
    script_load();
    dev_init(&g_devs[g_ndevs++], DEV_KEYBOARD, 0, "keyboard", GI_KIND_KEYBOARD);
    if (env_flag("VISPOT_INPUT_KBPAD", 1))
        dev_init(&g_devs[g_ndevs++], DEV_KBPAD, 0, "keyboard-gamepad", GI_KIND_GAMEPAD);
    if (env_flag("VISPOT_INPUT_XINPUT", 1)) {
        static const char *libs[] = {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"};
        for (size_t i = 0; i < 3 && !p_XInputGetState; i++) {
            HMODULE m = LoadLibraryA(libs[i]);
            if (!m) continue;
            p_XInputGetState = (void *)GetProcAddress(m, "XInputGetState");
            p_XInputSetState = (void *)GetProcAddress(m, "XInputSetState");
        }
        if (p_XInputGetState)
            for (int i = 0; i < MAX_PADS; i++)
                dev_init(&g_devs[g_ndevs++], DEV_XINPUT, i, pad_labels[i], GI_KIND_GAMEPAD);
        else
            vs_log("gameinput: XInput unavailable; keyboard devices only");
    }
    if (p_XInputGetState) {
        gi_call calls[1]; int n = 0;
        EnterCriticalSection(&g_lock);
        poll_xinput(calls, &n, 0); /* initial connection state, no callbacks yet */
        LeaveCriticalSection(&g_lock);
    }
    HANDLE t = CreateThread(NULL, 0, poll_thread, NULL, 0, NULL);
    if (t) CloseHandle(t);
    VS_INFO("gameinput: %d devices (keyboard-gamepad %s, xinput %s)", g_ndevs,
            env_flag("VISPOT_INPUT_KBPAD", 1) ? "on" : "off", p_XInputGetState ? "on" : "off");
    return TRUE;
}

/* ---- IGameInputDevice ---------------------------------------------------- */

static HRESULT dev_qi(gi_dev *d, const GUID *iid, void **out) {
    if (!out) return E_POINTER;
    *out = d;
    return S_OK;
}
static ULONG dev_addref(gi_dev *d) { return 2; } /* devices live for the process */
static ULONG dev_release(gi_dev *d) { return 1; }
static const gi_device_info *dev_get_info(gi_dev *d) { return &d->info; }
static uint32_t dev_get_status(gi_dev *d) { return d->status; }
static void dev_get_battery(gi_dev *d, gi_battery_state *s) {
    if (!s) return;
    memset(s, 0, sizeof *s);
    s->status = 0; /* GameInputBatteryNotPresent (wired / virtual) */
}
static bool dev_ff_powered(gi_dev *d, uint32_t motor) { return false; }
static void dev_ff_gain(gi_dev *d, uint32_t motor, float gain) {}
static void dev_set_rumble(gi_dev *d, const gi_rumble_params *p) {
    if (d->type != DEV_XINPUT || !p_XInputSetState || !p) return;
    XINPUT_VIBRATION v;
    float lo = p->lowFrequency, hi = p->highFrequency;
    v.wLeftMotorSpeed = (WORD)((lo < 0 ? 0 : lo > 1 ? 1 : lo) * 65535.0f);
    v.wRightMotorSpeed = (WORD)((hi < 0 ? 0 : hi > 1 ? 1 : hi) * 65535.0f);
    p_XInputSetState((DWORD)d->index, &v);
}
static void dev_set_sync(gi_dev *d, bool enabled) {}
static void dev_sync_hint(gi_dev *d) {}
static void dev_power_off(gi_dev *d) {}
GI_STUB(IGameInputDevice, CreateForceFeedbackEffect, E_NOTIMPL)
GI_STUB(IGameInputDevice, SetHapticMotorState, E_NOTIMPL)
GI_STUB(IGameInputDevice, CreateRawDeviceReport, E_NOTIMPL)
GI_STUB(IGameInputDevice, GetRawDeviceFeature, E_NOTIMPL)
GI_STUB(IGameInputDevice, SetRawDeviceFeature, E_NOTIMPL)
GI_STUB(IGameInputDevice, SendRawDeviceOutput, E_NOTIMPL)
GI_STUB(IGameInputDevice, SendRawDeviceOutputWithResponse, E_NOTIMPL)
GI_STUB(IGameInputDevice, ExecuteRawDeviceIoControl, E_NOTIMPL)
GI_STUB(IGameInputDevice, AcquireExclusiveRawDeviceAccess, E_NOTIMPL)
GI_STUB(IGameInputDevice, ReleaseExclusiveRawDeviceAccess, 0)

void *g_device_vtbl[] = {
    dev_qi, dev_addref, dev_release,
    dev_get_info,                                   /* 3 GetDeviceInfo */
    dev_get_status,                                 /* 4 GetDeviceStatus */
    dev_get_battery,                                /* 5 GetBatteryState */
    IGameInputDevice_CreateForceFeedbackEffect,     /* 6 */
    dev_ff_powered,                                 /* 7 IsForceFeedbackMotorPoweredOn */
    dev_ff_gain,                                    /* 8 SetForceFeedbackMotorGain */
    IGameInputDevice_SetHapticMotorState,           /* 9 */
    dev_set_rumble,                                 /* 10 SetRumbleState */
    dev_set_sync,                                   /* 11 SetInputSynchronizationState */
    dev_sync_hint,                                  /* 12 SendInputSynchronizationHint */
    dev_power_off,                                  /* 13 PowerOff */
    IGameInputDevice_CreateRawDeviceReport,         /* 14 */
    IGameInputDevice_GetRawDeviceFeature,           /* 15 */
    IGameInputDevice_SetRawDeviceFeature,           /* 16 */
    IGameInputDevice_SendRawDeviceOutput,           /* 17 */
    IGameInputDevice_SendRawDeviceOutputWithResponse, /* 18 */
    IGameInputDevice_ExecuteRawDeviceIoControl,     /* 19 */
    IGameInputDevice_AcquireExclusiveRawDeviceAccess, /* 20 */
    IGameInputDevice_ReleaseExclusiveRawDeviceAccess, /* 21 */
};

/* ---- IGameInputReading ---------------------------------------------------- */

static HRESULT rd_qi(gi_reading *r, const GUID *iid, void **out) {
    if (!out) return E_POINTER;
    InterlockedIncrement(&r->refs);
    *out = r;
    return S_OK;
}
static ULONG rd_addref(gi_reading *r) { return (ULONG)InterlockedIncrement(&r->refs); }
static ULONG rd_release(gi_reading *r) {
    LONG n = InterlockedDecrement(&r->refs);
    if (n == 0) HeapFree(GetProcessHeap(), 0, r);
    return n > 0 ? (ULONG)n : 0;
}
static uint32_t rd_kind(gi_reading *r) { return r->kind; }
static uint64_t rd_seq(gi_reading *r, uint32_t kind) { return (kind & r->kind) ? r->seq : 0; }
static uint64_t rd_ts(gi_reading *r) { return r->ts; }
static void rd_device(gi_reading *r, void **out) { if (out) *out = r->dev; }
static bool rd_raw(gi_reading *r, void **out) { if (out) *out = NULL; return false; }
static uint32_t rd_zero(gi_reading *r) { return 0; }
static uint32_t rd_zero_n(gi_reading *r, uint32_t n, void *p) { return 0; }
static bool rd_false(gi_reading *r, void *p) { return false; }
static uint32_t rd_key_count(gi_reading *r) { return r->nkeys; }
static uint32_t rd_key_state(gi_reading *r, uint32_t n, gi_key_state *out) {
    uint32_t k = n < r->nkeys ? n : r->nkeys;
    if (out && k) memcpy(out, r->keys, k * sizeof *out);
    return out ? k : 0;
}
static bool rd_gamepad(gi_reading *r, gi_gamepad_state *out) {
    if (!out) return false;
    if (r->kind != GI_KIND_GAMEPAD) { memset(out, 0, sizeof *out); return false; }
    *out = r->pad;
    return true;
}

void *g_reading_vtbl[] = {
    rd_qi, rd_addref, rd_release,
    rd_kind,      /* 3 GetInputKind */
    rd_seq,       /* 4 GetSequenceNumber */
    rd_ts,        /* 5 GetTimestamp */
    rd_device,    /* 6 GetDevice */
    rd_raw,       /* 7 GetRawReport */
    rd_zero,      /* 8 GetControllerAxisCount */
    rd_zero_n,    /* 9 GetControllerAxisState */
    rd_zero,      /* 10 GetControllerButtonCount */
    rd_zero_n,    /* 11 GetControllerButtonState */
    rd_zero,      /* 12 GetControllerSwitchCount */
    rd_zero_n,    /* 13 GetControllerSwitchState */
    rd_key_count, /* 14 GetKeyCount */
    rd_key_state, /* 15 GetKeyState */
    rd_false,     /* 16 GetMouseState */
    rd_zero,      /* 17 GetTouchCount */
    rd_zero_n,    /* 18 GetTouchState */
    rd_false,     /* 19 GetMotionState */
    rd_false,     /* 20 GetArcadeStickState */
    rd_false,     /* 21 GetFlightStickState */
    rd_gamepad,   /* 22 GetGamepadState */
    rd_false,     /* 23 GetRacingWheelState */
    rd_false,     /* 24 GetUiNavigationState */
};

/* ---- IGameInput ------------------------------------------------------- */

static struct { void **vtbl; volatile LONG refs; } g_gi;

static HRESULT gi_qi(void *self, const GUID *iid, void **out) {
    if (!out) return E_POINTER;
    InterlockedIncrement(&g_gi.refs);
    *out = &g_gi;
    return S_OK;
}
static ULONG gi_addref(void *self) { return (ULONG)InterlockedIncrement(&g_gi.refs); }
static ULONG gi_release(void *self) {
    LONG n = InterlockedDecrement(&g_gi.refs);
    return n > 0 ? (ULONG)n : 1; /* singleton */
}

static uint64_t gi_timestamp(void *self) { return now_us(); }

static HRESULT ret_reading(gi_reading *r, void **out) {
    InterlockedIncrement(&r->refs);
    *out = r;
    return S_OK;
}

static HRESULT gi_current(void *self, uint32_t kind, void *device, void **out) {
    static volatile LONG logged[2];
    if (!out) return E_POINTER;
    *out = NULL;
    if (!InterlockedExchange(&logged[kind == GI_KIND_KEYBOARD], 1))
        VS_INFO("gameinput: GetCurrentReading(kind=%#x, dev=%p) first call", kind, device);
    HRESULT hr = GI_E_READING_NOT_FOUND;
    EnterCriticalSection(&g_lock);
    if (device) {
        gi_dev *d = as_dev(device);
        if (!d) hr = E_INVALIDARG;
        else if (!(d->status & GI_STATUS_CONNECTED)) hr = GI_E_DEVICE_DISCONNECTED;
        else if (kind && !(kind & d->info.supportedInput)) hr = GI_E_READING_NOT_FOUND;
        else {
            gi_reading *r = dev_sample(d);
            hr = r ? ret_reading(r, out) : GI_E_DEVICE_DISCONNECTED;
        }
    } else {
        gi_reading *best = NULL;
        for (int i = 0; i < g_ndevs; i++) {
            gi_dev *d = &g_devs[i];
            if (kind && !(kind & d->info.supportedInput)) continue;
            gi_reading *r = dev_sample(d);
            if (r && (!best || r->ts > best->ts)) best = r;
        }
        if (best) hr = ret_reading(best, out);
    }
    LeaveCriticalSection(&g_lock);
    return hr;
}

static HRESULT gi_step(gi_reading *ref, uint32_t kind, void *device, void **out, int dir) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (!ref) return E_INVALIDARG;
    HRESULT hr;
    EnterCriticalSection(&g_lock);
    gi_dev *d = device ? as_dev(device) : ref->dev;
    if (!d || d != ref->dev) hr = E_INVALIDARG;
    else {
        int i = hist_find(d, ref);
        if (i < 0) hr = GI_E_REFERENCE_READING_TOO_OLD;
        else if (i + dir < 0 || i + dir >= d->nhist) hr = GI_E_READING_NOT_FOUND;
        else hr = ret_reading(d->hist[i + dir], out);
    }
    LeaveCriticalSection(&g_lock);
    return hr;
}
static HRESULT gi_next(void *self, gi_reading *ref, uint32_t kind, void *device, void **out) {
    return gi_step(ref, kind, device, out, +1);
}
static HRESULT gi_prev(void *self, gi_reading *ref, uint32_t kind, void *device, void **out) {
    return gi_step(ref, kind, device, out, -1);
}
static HRESULT gi_temporal(void *self, uint64_t ts, void *device, void **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (!device) return E_INVALIDARG;
    HRESULT hr = GI_E_READING_NOT_FOUND;
    EnterCriticalSection(&g_lock);
    gi_dev *d = as_dev(device);
    if (d) {
        dev_sample(d);
        for (int i = d->nhist - 1; i >= 0; i--)
            if (d->hist[i]->ts <= ts) { hr = ret_reading(d->hist[i], out); break; }
    } else hr = E_INVALIDARG;
    LeaveCriticalSection(&g_lock);
    return hr;
}

GI_STUB(IGameInput, RegisterReadingCallback, E_NOTIMPL)

static gi_cb *cb_alloc(int type) { /* caller holds g_lock */
    for (int k = 0; k < MAX_CBS; k++)
        if (!g_cbs[k].type && !g_cbs[k].inflight) {
            gi_cb *c = &g_cbs[k];
            memset(c, 0, sizeof *c);
            c->type = type;
            c->token = g_next_token++;
            c->active = 1;
            return c;
        }
    return NULL;
}

static HRESULT gi_reg_device(void *self, void *device, uint32_t kind, uint32_t status_filter,
                             uint32_t enum_kind, void *ctx, gi_device_cb fn, uint64_t *token) {
    if (!fn) return E_INVALIDARG;
    gi_call calls[2 + MAX_PADS];
    int n = 0;
    EnterCriticalSection(&g_lock);
    gi_cb *c = cb_alloc(1);
    if (!c) { LeaveCriticalSection(&g_lock); return E_OUTOFMEMORY; }
    c->dev = device ? as_dev(device) : NULL;
    c->kind = kind;
    c->status_filter = status_filter;
    c->ctx = ctx;
    c->fn = fn;
    if (token) *token = c->token;
    if (enum_kind == GI_ENUM_BLOCKING) n = prep_enum(calls, 0, 2 + MAX_PADS, c);
    else if (enum_kind == GI_ENUM_ASYNC) c->pending_enum = 1;
    uint64_t tok = c->token;
    LeaveCriticalSection(&g_lock);
    VS_INFO("gameinput: RegisterDeviceCallback(dev=%p, kind=%#x, status=%#x, enum=%u) -> token %llu, %d initial",
            device, kind, status_filter, enum_kind, (unsigned long long)tok, n);
    run_calls(calls, n);
    return S_OK;
}

/* System-button (Guide/Share) and keyboard-layout callbacks: registered, never
 * fired (no such events exist on this host). */
static HRESULT gi_reg_quiet(int type, const char *what, uint64_t *token) {
    EnterCriticalSection(&g_lock);
    gi_cb *c = cb_alloc(type);
    if (c && token) *token = c->token;
    LeaveCriticalSection(&g_lock);
    VS_INFO("gameinput: %s registered (never fires)", what);
    return c ? S_OK : E_OUTOFMEMORY;
}
static HRESULT gi_reg_sysbtn(void *self, void *device, uint32_t buttons, void *ctx, void *fn, uint64_t *token) {
    return gi_reg_quiet(2, "RegisterSystemButtonCallback", token);
}
static HRESULT gi_reg_layout(void *self, void *device, void *ctx, void *fn, uint64_t *token) {
    return gi_reg_quiet(3, "RegisterKeyboardLayoutCallback", token);
}

static gi_cb *cb_find(uint64_t token) { /* caller holds g_lock */
    for (int k = 0; k < MAX_CBS; k++)
        if (g_cbs[k].type && g_cbs[k].token == token) return &g_cbs[k];
    return NULL;
}
static void gi_stop(void *self, uint64_t token) {
    EnterCriticalSection(&g_lock);
    gi_cb *c = cb_find(token);
    if (c) c->active = 0;
    LeaveCriticalSection(&g_lock);
}
static bool gi_unregister(void *self, uint64_t token, uint64_t timeout_us) {
    EnterCriticalSection(&g_lock);
    gi_cb *c = cb_find(token);
    if (c) c->active = 0;
    LeaveCriticalSection(&g_lock);
    if (!c) return false;
    /* Wait for an in-flight invocation unless it is this very thread. */
    uint64_t deadline = now_us() + (timeout_us > 10000000u ? 10000000u : timeout_us);
    while (c->inflight && c->inflight_tid != GetCurrentThreadId() && now_us() < deadline) Sleep(1);
    EnterCriticalSection(&g_lock);
    bool done = !c->inflight || c->inflight_tid == GetCurrentThreadId();
    c->type = 0;
    LeaveCriticalSection(&g_lock);
    VS_INFO("gameinput: UnregisterCallback(%llu) -> %d", (unsigned long long)token, done);
    return done;
}

GI_STUB(IGameInput, CreateDispatcher, E_NOTIMPL)
GI_STUB(IGameInput, CreateAggregateDevice, E_NOTIMPL)

static HRESULT gi_find_id(void *self, const gi_device_id *id, void **out) {
    if (!out || !id) return E_POINTER;
    *out = NULL;
    for (int i = 0; i < g_ndevs; i++)
        if (!memcmp(id, &g_devs[i].info.deviceId, sizeof *id)) {
            if (!(g_devs[i].status & GI_STATUS_CONNECTED)) return GI_E_DEVICE_DISCONNECTED;
            *out = &g_devs[i];
            return S_OK;
        }
    return GI_E_DEVICE_NOT_FOUND;
}

GI_STUB(IGameInput, FindDeviceFromObject, GI_E_DEVICE_NOT_FOUND)
GI_STUB(IGameInput, FindDeviceFromPlatformHandle, GI_E_DEVICE_NOT_FOUND)
GI_STUB(IGameInput, FindDeviceFromPlatformString, GI_E_DEVICE_NOT_FOUND)
GI_STUB(IGameInput, EnableOemDeviceSupport, E_NOTIMPL)
static void gi_focus_policy(void *self, uint32_t policy) {
    VS_INFO("gameinput: SetFocusPolicy(%#x) accepted", policy);
}

static void *g_gi_vtbl[] = {
    gi_qi, gi_addref, gi_release,
    gi_timestamp,                          /* 3 GetCurrentTimestamp */
    gi_current,                            /* 4 GetCurrentReading */
    gi_next,                               /* 5 GetNextReading */
    gi_prev,                               /* 6 GetPreviousReading */
    gi_temporal,                           /* 7 GetTemporalReading */
    IGameInput_RegisterReadingCallback,    /* 8 */
    gi_reg_device,                         /* 9 RegisterDeviceCallback */
    gi_reg_sysbtn,                         /* 10 RegisterSystemButtonCallback */
    gi_reg_layout,                         /* 11 RegisterKeyboardLayoutCallback */
    gi_stop,                               /* 12 StopCallback */
    gi_unregister,                         /* 13 UnregisterCallback */
    IGameInput_CreateDispatcher,           /* 14 */
    IGameInput_CreateAggregateDevice,      /* 15 */
    gi_find_id,                            /* 16 FindDeviceFromId */
    IGameInput_FindDeviceFromObject,       /* 17 */
    IGameInput_FindDeviceFromPlatformHandle, /* 18 */
    IGameInput_FindDeviceFromPlatformString, /* 19 */
    IGameInput_EnableOemDeviceSupport,     /* 20 */
    gi_focus_policy,                       /* 21 SetFocusPolicy */
};

__declspec(dllexport) HRESULT GameInputCreate(void **out) {
    if (!out) return E_POINTER;
    InitOnceExecuteOnce(&g_once, gi_init, NULL, NULL);
    g_gi.vtbl = g_gi_vtbl;
    InterlockedIncrement(&g_gi.refs);
    *out = &g_gi;
    VS_INFO("gameinput: GameInputCreate -> %p", (void *)&g_gi);
    return S_OK;
}
