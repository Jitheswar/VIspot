/* gameinput.dll smoke test (MIT OR Apache-2.0).
 * Creates IGameInput through ordinal #1 like the title, enumerates devices with
 * a blocking RegisterDeviceCallback, synthesizes key presses with SendInput and
 * checks both the keyboard reading and the keyboard-driven virtual gamepad.
 * Prints "PASS gameinput" on success. */
#include <windows.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../../shims/gameinput/gameinput.h"

typedef struct { void **vtbl; } obj;
#define CALL(o, slot, type, ...) ((type)((obj *)(o))->vtbl[slot])((o), ##__VA_ARGS__)

typedef HRESULT (*create_fn)(void **);
typedef HRESULT (*get_current_fn)(void *, uint32_t, void *, void **);
typedef HRESULT (*step_fn)(void *, void *, uint32_t, void *, void **);
typedef HRESULT (*reg_dev_fn)(void *, void *, uint32_t, uint32_t, uint32_t, void *, gi_device_cb, uint64_t *);
typedef bool (*unreg_fn)(void *, uint64_t, uint64_t);
typedef HRESULT (*find_fn)(void *, const gi_device_id *, void **);
typedef uint64_t (*ts_fn)(void *);
typedef ULONG (*release_fn)(void *);
typedef const gi_device_info *(*info_fn)(void *);
typedef uint32_t (*key_count_fn)(void *);
typedef uint32_t (*key_state_fn)(void *, uint32_t, gi_key_state *);
typedef bool (*pad_fn)(void *, gi_gamepad_state *);
typedef uint32_t (*kind_fn)(void *);

static int failures;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); failures++; } } while (0)

static void *kbd_dev, *pad_dev;
static int enum_calls;

static void __stdcall on_device(uint64_t token, void *ctx, void *dev, uint64_t ts, uint32_t cur, uint32_t prev) {
    (void)ts;
    const gi_device_info *info = CALL(dev, 3, info_fn);
    enum_calls++;
    printf("device cb token=%llu dev=%p kinds=%#x id=%.32s status %#x->%#x\n", (unsigned long long)token,
           dev, info->supportedInput, (const char *)info->deviceId.value, prev, cur);
    if (info->supportedInput & GI_KIND_KEYBOARD) kbd_dev = dev;
    if ((info->supportedInput & GI_KIND_GAMEPAD) && strstr((const char *)info->deviceId.value, "keyboard-gamepad"))
        pad_dev = dev;
    *(int *)ctx += 1;
}

static void key(WORD vk, bool up) {
    INPUT in = {0};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = (WORD)MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    in.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0;
    if (vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT) in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
    UINT n = SendInput(1, &in, sizeof in);
    if (n != 1) printf("SendInput(%#x) failed: %lu\n", vk, GetLastError());
}

static bool wait_key(WORD vk, bool down) {
    for (int i = 0; i < 200; i++) {
        if (((GetAsyncKeyState(vk) & 0x8000) != 0) == down) return true;
        Sleep(5);
    }
    return false;
}

int main(int argc, char **argv) {
    /* --remap: run with VISPOT_INPUT_MAP="clear;Y=ENTER;LX+=W" (Right arrow unbound). */
    bool remap = argc > 1 && !strcmp(argv[1], "--remap");
    uint32_t want_buttons = remap ? GI_PAD_Y : GI_PAD_A;
    float want_lx = remap ? 1.0f : 0.0f, want_ly = remap ? 0.0f : 1.0f, want_rx = remap ? 0.0f : 1.0f;
    HMODULE m = LoadLibraryA("gameinput.dll");
    CHECK(m, "LoadLibrary(gameinput.dll) failed");
    if (!m) return 1;
    create_fn create = (create_fn)(void *)GetProcAddress(m, (LPCSTR)1);
    CHECK(create, "ordinal #1 missing");
    if (!create) return 1;
    void *gi = NULL;
    CHECK(create(&gi) == S_OK && gi, "GameInputCreate failed");

    uint64_t t0 = CALL(gi, 3, ts_fn), t1;
    Sleep(2);
    t1 = CALL(gi, 3, ts_fn);
    CHECK(t1 > t0, "GetCurrentTimestamp not monotonic (%llu, %llu)", (unsigned long long)t0, (unsigned long long)t1);

    /* Same calls as the title: (dev=0, kind, Connected, BlockingEnumeration). */
    int ctx_kbd = 0, ctx_pad = 0;
    uint64_t tok_kbd = 0, tok_pad = 0;
    HRESULT hr = CALL(gi, 9, reg_dev_fn, NULL, GI_KIND_KEYBOARD, GI_STATUS_CONNECTED, GI_ENUM_BLOCKING, &ctx_kbd, on_device, &tok_kbd);
    CHECK(hr == S_OK && tok_kbd, "RegisterDeviceCallback(keyboard) hr=%#lx", hr);
    hr = CALL(gi, 9, reg_dev_fn, NULL, GI_KIND_GAMEPAD, GI_STATUS_CONNECTED, GI_ENUM_BLOCKING, &ctx_pad, on_device, &tok_pad);
    CHECK(hr == S_OK && tok_pad && tok_pad != tok_kbd, "RegisterDeviceCallback(gamepad) hr=%#lx", hr);
    CHECK(ctx_kbd == 1, "keyboard enumeration count %d", ctx_kbd);
    CHECK(ctx_pad >= 1, "gamepad enumeration count %d", ctx_pad);
    CHECK(kbd_dev && pad_dev, "keyboard / keyboard-gamepad device missing");
    if (!kbd_dev || !pad_dev) { printf("FAIL gameinput (no devices)\n"); return 1; }

    /* FindDeviceFromId round trip (the title re-resolves devices by ID). */
    void *found = NULL;
    const gi_device_info *pinfo = CALL(pad_dev, 3, info_fn);
    CHECK(CALL(gi, 16, find_fn, &pinfo->deviceId, &found) == S_OK && found == pad_dev, "FindDeviceFromId");
    gi_device_id bogus = {{1}};
    CHECK(CALL(gi, 16, find_fn, &bogus, &found) == (HRESULT)0x838A0002, "FindDeviceFromId(bogus)");

    /* Idle reading. */
    void *r0 = NULL, *r1 = NULL, *tmp = NULL;
    CHECK(CALL(gi, 4, get_current_fn, GI_KIND_GAMEPAD, pad_dev, &r0) == S_OK && r0, "GetCurrentReading(idle)");
    gi_gamepad_state ps;
    CHECK(CALL(r0, 22, pad_fn, &ps) && ps.buttons == 0 && ps.leftThumbstickY == 0.0f, "idle gamepad not neutral");
    CHECK(CALL(gi, 5, step_fn, r0, GI_KIND_GAMEPAD, pad_dev, &tmp) == (HRESULT)0x838A0003, "GetNextReading(newest) should be READING_NOT_FOUND");

    /* W (left stick up) + Enter (A) + Right arrow (right stick right). */
    key('W', false); key(VK_RETURN, false); key(VK_RIGHT, false);
    bool seen = wait_key('W', true) && wait_key(VK_RETURN, true) && wait_key(VK_RIGHT, true);
    CHECK(seen, "SendInput did not reach GetAsyncKeyState");

    CHECK(CALL(gi, 4, get_current_fn, GI_KIND_GAMEPAD, pad_dev, &r1) == S_OK && r1 && r1 != r0, "GetCurrentReading(pressed)");
    if (r1) {
        CHECK(CALL(r1, 22, pad_fn, &ps), "GetGamepadState");
        printf("pad: buttons=%#x L=(%.1f,%.1f) R=(%.1f,%.1f)\n", ps.buttons, ps.leftThumbstickX, ps.leftThumbstickY,
               ps.rightThumbstickX, ps.rightThumbstickY);
        CHECK(ps.buttons == want_buttons, "buttons %#x != %#x", ps.buttons, want_buttons);
        CHECK(ps.leftThumbstickY == want_ly && ps.leftThumbstickX == want_lx, "left stick");
        CHECK(ps.rightThumbstickX == want_rx && ps.rightThumbstickY == 0.0f, "right stick");
        CHECK(CALL(gi, 6, step_fn, r1, GI_KIND_GAMEPAD, pad_dev, &tmp) == S_OK && tmp == r0, "GetPreviousReading != idle reading");
        if (tmp) CALL(tmp, 2, release_fn);
        tmp = NULL;
        CHECK(CALL(gi, 5, step_fn, r0, GI_KIND_GAMEPAD, pad_dev, &tmp) == S_OK && tmp == r1, "GetNextReading(idle) != pressed reading");
        if (tmp) CALL(tmp, 2, release_fn);
    }

    /* Keyboard reading: same call pattern as the title (GetKeyCount, GetKeyState). */
    void *kr = NULL;
    CHECK(CALL(gi, 4, get_current_fn, GI_KIND_KEYBOARD, NULL, &kr) == S_OK && kr, "GetCurrentReading(keyboard)");
    if (kr) {
        CHECK(CALL(kr, 3, kind_fn) == GI_KIND_KEYBOARD, "reading kind");
        uint32_t n = CALL(kr, 14, key_count_fn);
        gi_key_state ks[16];
        uint32_t got = CALL(kr, 15, key_state_fn, 16, ks);
        bool w = false, ret = false, right = false;
        for (uint32_t i = 0; i < got; i++) {
            printf("key vk=%#x scan=%#x cp=%#x\n", ks[i].virtualKey, ks[i].scanCode, ks[i].codePoint);
            w |= ks[i].virtualKey == 'W';
            ret |= ks[i].virtualKey == VK_RETURN;
            right |= ks[i].virtualKey == VK_RIGHT && (ks[i].scanCode & 0xff00) == 0xe000;
        }
        CHECK(n == 3 && got == 3, "key count %u/%u != 3", n, got);
        CHECK(w && ret && right, "missing W/Enter/extended Right");
        CALL(kr, 2, release_fn);
    }

    key('W', true); key(VK_RETURN, true); key(VK_RIGHT, true);
    wait_key('W', false); wait_key(VK_RETURN, false); wait_key(VK_RIGHT, false);
    void *r2 = NULL;
    CHECK(CALL(gi, 4, get_current_fn, GI_KIND_GAMEPAD, pad_dev, &r2) == S_OK && r2 && r2 != r1, "GetCurrentReading(released)");
    if (r2) { CHECK(CALL(r2, 22, pad_fn, &ps) && ps.buttons == 0, "released buttons %#x", ps.buttons); CALL(r2, 2, release_fn); }
    if (r1) CALL(r1, 2, release_fn);
    if (r0) CALL(r0, 2, release_fn);

    CHECK(CALL(gi, 13, unreg_fn, tok_kbd, 5000), "UnregisterCallback(keyboard)");
    CHECK(CALL(gi, 13, unreg_fn, tok_pad, (uint64_t)-1), "UnregisterCallback(gamepad)");
    CHECK(!CALL(gi, 13, unreg_fn, tok_pad, 0), "double UnregisterCallback should fail");
    CALL(gi, 2, release_fn);

    if (failures) { printf("FAIL gameinput (%d failures)\n", failures); return 1; }
    printf("PASS gameinput%s (%d device callbacks)\n", remap ? " remap" : "", enum_calls);
    return 0;
}
