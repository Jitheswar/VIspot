/* GameInput v0 ABI subset used by gameinput.dll (MIT OR Apache-2.0), clean-room.
 *
 * Layouts follow the public GDK GameInput v0 documentation. The vtable order
 * was confirmed against the title's call sites (analysis/input.md). Only the
 * fields the title or the tests read are relied upon; every struct the shim
 * hands out is zero-filled beyond what it sets.
 */
#ifndef VS_GAMEINPUT_H
#define VS_GAMEINPUT_H
#include <stdbool.h>
#include <stdint.h>

/* GameInputKind */
#define GI_KIND_UNKNOWN 0x0u
#define GI_KIND_CONTROLLER_AXIS 0x2u
#define GI_KIND_CONTROLLER_BUTTON 0x4u
#define GI_KIND_CONTROLLER_SWITCH 0x8u
#define GI_KIND_KEYBOARD 0x10u
#define GI_KIND_MOUSE 0x20u
#define GI_KIND_GAMEPAD 0x40000u

/* GameInputDeviceStatus */
#define GI_STATUS_CONNECTED 0x1u
#define GI_STATUS_INPUT_ENABLED 0x2u
#define GI_STATUS_OUTPUT_ENABLED 0x4u

/* GameInputEnumerationKind */
#define GI_ENUM_NONE 0
#define GI_ENUM_ASYNC 1
#define GI_ENUM_BLOCKING 2

/* GameInputGamepadButtons */
#define GI_PAD_MENU 0x1u
#define GI_PAD_VIEW 0x2u
#define GI_PAD_A 0x4u
#define GI_PAD_B 0x8u
#define GI_PAD_X 0x10u
#define GI_PAD_Y 0x20u
#define GI_PAD_DUP 0x40u
#define GI_PAD_DDOWN 0x80u
#define GI_PAD_DLEFT 0x100u
#define GI_PAD_DRIGHT 0x200u
#define GI_PAD_LB 0x400u
#define GI_PAD_RB 0x800u
#define GI_PAD_LS 0x1000u
#define GI_PAD_RS 0x2000u

/* HRESULTs (FACILITY 0x38A) */
#define GI_E_DEVICE_DISCONNECTED ((HRESULT)0x838A0001)
#define GI_E_DEVICE_NOT_FOUND ((HRESULT)0x838A0002)
#define GI_E_READING_NOT_FOUND ((HRESULT)0x838A0003)
#define GI_E_REFERENCE_READING_TOO_OLD ((HRESULT)0x838A0004)

typedef struct { uint8_t value[32]; } gi_device_id; /* APP_LOCAL_DEVICE_ID */

typedef struct {
    uint32_t buttons;
    float leftTrigger, rightTrigger;
    float leftThumbstickX, leftThumbstickY;
    float rightThumbstickX, rightThumbstickY;
} gi_gamepad_state; /* GameInputGamepadState, 28 bytes */

typedef struct {
    uint32_t scanCode;
    uint32_t codePoint;
    uint8_t virtualKey;
    bool isDeadKey;
} gi_key_state; /* GameInputKeyState, 12 bytes (title strides by 0xc) */

typedef struct {
    float lowFrequency, highFrequency, leftTrigger, rightTrigger;
} gi_rumble_params;

typedef struct {
    float chargeRate, maxChargeRate, remainingCapacity, fullChargeCapacity;
    int32_t status; /* GameInputBatteryStatus: -1 unknown, 0 not present */
} gi_battery_state;

/* GameInputDeviceInfo head. deviceId at +0x20 is read by the title. The
 * remainder (counts and info pointers) is left zero: no per-kind info blocks. */
typedef struct {
    uint32_t infoSize;          /* 0x00 */
    uint16_t vendorId;          /* 0x04 */
    uint16_t productId;         /* 0x06 */
    uint16_t revisionNumber;    /* 0x08 */
    uint8_t interfaceNumber;    /* 0x0a */
    uint8_t collectionNumber;   /* 0x0b */
    uint16_t usagePage, usageId;/* 0x0c */
    uint16_t hwVersion[4];      /* 0x10 */
    uint16_t fwVersion[4];      /* 0x18 */
    gi_device_id deviceId;      /* 0x20 */
    gi_device_id deviceRootId;  /* 0x40 */
    int32_t deviceFamily;       /* 0x60 */
    uint32_t capabilities;      /* 0x64 */
    uint32_t supportedInput;    /* 0x68 */
    uint32_t supportedRumbleMotors; /* 0x6c */
    uint8_t tail[512];          /* counts / info pointers: all zero */
} gi_device_info;

typedef void (__stdcall *gi_device_cb)(uint64_t token, void *ctx, void *device, uint64_t timestamp,
                                       uint32_t current, uint32_t previous);

#endif
