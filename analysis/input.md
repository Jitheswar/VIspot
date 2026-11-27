# Input: `gameinput.dll` (GameInput v0)

The title imports `gameinput.dll` ordinal #1 (`GameInputCreate(IGameInput **)`).
Wine's builtin returns `E_NOTIMPL`, so `shims/gameinput/` provides a clean-room
GameInput v0 implementation (MIT OR Apache-2.0) written from the public GDK API
semantics. No GameInput, Wine or WinDurango source was copied.

## Title call sites (REA / Ghidra)

The title caches one `IGameInput` (getter `0x1459258a0`, which calls ordinal #1
once and `__debugbreak`s on failure) and uses these vtable offsets:

| Offset | Slot | v0 method | Title call site | Arguments seen |
|---|---|---|---|---|
| `0x20` | 4 | `GetCurrentReading` | `0x142211b40` (gamepad), `0x1443a1c30` (keyboard) | `(Gamepad 0x40000, dev, &r)`, `(Keyboard 0x10, dev, &r)` |
| `0x28` | 5 | `GetNextReading` | `0x1443a1c30` | `(ref, Keyboard, dev, &r)`: walks forward until it fails |
| `0x30` | 6 | `GetPreviousReading` | `0x142211be0` | `(ref, Gamepad, dev, &r)`: previous pad state, used for edge detection |
| `0x48` | 9 | `RegisterDeviceCallback` | `0x14592586e`, `0x1443a10a3` | `(NULL, Gamepad or Keyboard, Connected, BlockingEnumeration, ctx, cb, &token)` |
| `0x68` | 13 | `UnregisterCallback` | `0x142211010`, `0x1443a1b50` | `(token, 5000)` and `(token, UINT64_MAX)` |
| `0x80` | 16 | `FindDeviceFromId` | `0x142212780` | `(&APP_LOCAL_DEVICE_ID, &dev)`: the title re-resolves pads by ID |

`IGameInputReading`: `0x70` slot 14 `GetKeyCount`, `0x78` slot 15 `GetKeyState`
(12-byte `GameInputKeyState` stride: `scanCode` at +0, `virtualKey` at +8;
`0x1443a1f60` keys mostly on the VK and uses `0xE0xx` scan codes for extended
keys), `0xb0` slot 22 `GetGamepadState` (returns `bool`).

`IGameInputDevice`: `0x18` slot 3 `GetDeviceInfo`. The device callbacks
(`0x142211cc0` gamepad, `0x1443a11d0` keyboard) read only the 32-byte
`deviceId` at `info+0x20` and test `currentStatus & Connected`. An all-zero
device ID is treated as "no device" (`0x1406aec50`), so IDs must be non-zero.

Before this shim, slot 9 returned `E_NOTIMPL` and the title retried the keyboard
registration from many threads.

## Implementation

All three interfaces implement every v0 slot. Slots with no host equivalent log
`UNIMPL gameinput.dll!<Interface>::<Method>` by exact name (rate-limited to the
1st, 2nd, 4th, ... call) and return a documented error:

- `IGameInput`: `RegisterReadingCallback`, `CreateDispatcher`,
  `CreateAggregateDevice`, `EnableOemDeviceSupport` return `E_NOTIMPL`;
  `FindDeviceFromObject/PlatformHandle/PlatformString` return
  `GAMEINPUT_E_DEVICE_NOT_FOUND`.
- `IGameInputDevice`: force-feedback effects, haptics and raw-device I/O.

Implemented: `GetCurrentTimestamp` (QPC, µs), `GetCurrentReading`,
`GetNextReading`, `GetPreviousReading`, `GetTemporalReading`,
`RegisterDeviceCallback` (blocking, async and no enumeration, plus hot-plug
connect/disconnect notifications), `RegisterSystemButtonCallback` and
`RegisterKeyboardLayoutCallback` (registered, never fire), `StopCallback`,
`UnregisterCallback` (waits for an in-flight callback up to the timeout,
capped at 10 s, but not when called from inside that callback),
`FindDeviceFromId`, `SetFocusPolicy` (accepted); readings: `GetInputKind`,
`GetSequenceNumber`, `GetTimestamp`, `GetDevice`, `GetKeyCount`, `GetKeyState`,
`GetGamepadState` (the other kinds report no data); devices: `GetDeviceInfo`,
`GetDeviceStatus`, `GetBatteryState` (not present), `SetRumbleState` (forwarded
to `XInputSetState`).

Readings are snapshots. Each device keeps its last 32 distinct readings, and a
new reading is created only when its state changes. So `GetNextReading` on the
newest reading returns `GAMEINPUT_E_READING_NOT_FOUND`, and a reference that
falls out of the history returns `GAMEINPUT_E_REFERENCE_READING_TOO_OLD`.
`GetCurrentReading(kind, NULL)` returns the most recent reading among devices
of that kind. Callbacks run without the shim's lock held, because the title's
callbacks take their own locks and call back into the shim.

### Devices

| Device | Kind | Source |
|---|---|---|
| `keyboard` | Keyboard | `GetAsyncKeyState` for VK 0x08 to 0xFE. L/R modifiers are reported separately, and side-neutral `VK_SHIFT/CONTROL/MENU` are skipped. Wine feeds this state only from its own windows, so nothing typed into other apps is observed. |
| `keyboard-gamepad` | Gamepad | A virtual pad built from the same key state and the key map below (`VISPOT_INPUT_KBPAD=0` disables it). |
| `xinput0..3` | Gamepad | Real controllers through Wine's XInput (`xinput1_4`, falling back to `1_3` / `9_1_0`). Wine maps SDL, evdev and hidraw pads. Connection is polled every 250 ms and reported through the device callbacks (`VISPOT_INPUT_XINPUT=0` disables it). Sticks and triggers are raw, with no dead zone (the title applies its own). |

`VISPOT_INPUT_TRACE=1` logs every new reading (pad state or pressed VK/scan codes).

## Keyboard to gamepad map

Defaults:

| Pad | Keys | Pad | Keys |
|---|---|---|---|
| Left stick | W A S D | Right stick | arrow keys |
| A | Enter, Space | B | Esc |
| X | E | Y | Y |
| LB / RB | Q / R | LT / RT | Z / C |
| View | Tab | Menu | Backspace |
| LS click | Left Shift | RS click | V |
| D-pad up/down/left/right | 1 / 2 / 3 / 4 | | |

There is no mouse-to-stick mapping yet.

Override with `VISPOT_INPUT_MAP_FILE=<path>` (for example
`.cache/input/keymap.txt`; Unix paths are reached via Wine's `Z:` drive)
and/or `VISPOT_INPUT_MAP=<spec>`. They are applied in that order on top of the
defaults. A spec is a list of entries separated by `;` or newlines, and `#`
starts a comment:

```text
clear                 # optional: unbind everything first
A=ENTER|SPACE         # TARGET=KEY[|KEY...] (up to 4); "A=" unbinds A
LY+=W                 # stick half-axes: LX- LX+ LY- LY+ RX- RX+ RY- RY+ (Y+ is up)
RT=0x01               # raw virtual-key codes are accepted
```

Targets: `A B X Y LB RB LT RT VIEW MENU LS RS DUP DDOWN DLEFT DRIGHT` and the
stick half-axes. Keys: letters, digits, `F1`-`F24`, `NUM0`-`NUM9`, `ENTER ESC
SPACE TAB BACKSPACE UP DOWN LEFT RIGHT LSHIFT RSHIFT LCTRL RCTRL LALT RALT
INSERT DELETE HOME END PGUP PGDN CAPSLOCK MINUS EQUALS COMMA PERIOD SLASH
SEMICOLON QUOTE LBRACKET RBRACKET BACKSLASH GRAVE`, or `0xNN`. Bad entries are
logged and ignored.

## Scripted input (test runs)

`VISPOT_INPUT_SCRIPT="SECS:BUTTON[:MS],..."` holds BUTTON on the virtual
keyboard gamepad for MS milliseconds (default 200), starting SECS seconds after
`gameinput.dll` loads. BUTTON is a gamepad target name from the key map (`A`, `B`,
`MENU`, `DDOWN`, ...). Example: `"55:A,62:A,90:DDOWN:150"`. Automated runs use it to
drive menus without sending host input or changing window focus.

## Tests

`tests/win/gameinput_smoke.c` (run by `tests/win/run.sh` as `gameinput` and
`gameinput_remap`) creates `IGameInput` through ordinal #1 and repeats the
title's blocking `RegisterDeviceCallback` calls. It then synthesizes W + Enter
+ Right with `SendInput` and checks:

- the virtual pad reading (A, left stick up, right stick right);
- `GetPreviousReading` / `GetNextReading` linkage;
- the keyboard reading (3 keys, extended `0xE04D` scan code for Right);
- `FindDeviceFromId`;
- `UnregisterCallback`.

The remap variant runs with `VISPOT_INPUT_MAP='clear;Y=ENTER;LX+=W'`.
