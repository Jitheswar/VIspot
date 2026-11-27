# GDK runtime shim

The GDK loader calls `InitializeApiImplEx2` with title OS build 26100 and obtains IUnknown-derived interfaces through `QueryApiImpl`. Each thunk puts that interface in RCX, shifts its original arguments, calls one vtable entry and releases the interface. The displayed register values in an unimplemented-slot trace can contain unused registers. In particular, async/task-queue slot 29 takes zero title arguments despite its earlier trace showing `(0, 0x18, ptr)`. Its use as the precheck for blocking APIs matches `XThreadAssertNotTimeSensitive`.

## Local behavior

- Two task-queue ports support manual, thread pool, serialized thread pool and immediate execution. Submission supports timers, waiter handles and monitor notifications. Termination drains canceled work before completion and leaves a manually dispatched port under caller control. Composite queues and shared port handles still trace.
- Async providers run their Begin, DoWork, GetResult, Cancel and Cleanup stages through the caller's queue or the process queue. Queue completion callbacks run on the completion port. The caller can poll with `E_PENDING`, wait on work status, or retrieve a payload with the matching provider identity. Queue closure or submission failure can force delivery of a completion callback on the completing thread.
- A single deterministic offline profile (gamertag `Player`, local ID 1, fixed XUID `0x0009000000000001`) is signed in from process start: not a guest, age group Adult. Token retrieval fails offline. Privilege checks grant only offline-safe privileges (profile privacy, Game DVR, local cloud-save equivalent, UGC) and deny multiplayer, sessions, crossplay, clubs and broadcast with reason Restricted. The title calls XUserAddAsync(AddDefaultUserSilently), XUserAddResult, XUserGetId, XUserDuplicateHandle, XUserGetGamertag, XUserGetIsGuest, XUserGetAgeGroup and XUserCheckPrivilege(185, 188, 190, 207), then lands on its "PLAYER (A)" screen, which waits for a button press. User and connectivity registration tokens remain valid until unregistered. The shim does not generate sign-in or connectivity changes.
- Networking reports initialization complete with no connectivity and never opens sockets. Unimplemented HRESULT methods trace and return `E_NOTIMPL`. Known Boolean Store predicates trace and return false.
- Persistent local storage resolves to `.cache/saves`. An optional `VISPOT_SAVE_DIR` must resolve within that directory. Game Save has local providers and atomic container and blob transactions with synchronous and asynchronous reads. Container names are encoded case-insensitively, and commits use a flushed temporary file and atomic replacement under a per-container mutex shared by processes in the same Wine prefix. Cloud sync, container metadata and enumeration, and several async save methods remain unimplemented. The smoke test uses an isolated save directory and removes it.
- Title ID and package identity come from short read-only reads of the configured dump's metadata files. The current package can return the configured game directory as its mount path, be enumerated locally, and expose a completed installation snapshot. DLC enumeration returns no installed entries. Display initialization selects SDR. The launcher enforces read-only game access and isolates the network.
- The direct `XSystemGetDeviceType` export reports Series X, and analytics returns the same device family and form. The title has its own device-type thunk at `0x1455deb88` outside the dispatcher inventory. It reads the DWORD `HKLM\Software\Microsoft\Windows NT\CurrentVersion\OEM\ConsoleMode`, maps `0x64` to `XboxScarlettAnaconda` (7), and returns PC (1) if the lookup fails. To make that thunk report Series X, the private Wine prefix needs the DWORD set by the launcher or its setup. No launcher files were edited for this shim.

## Verification and next blocker

- Mingw-w64 builds with `-Werror`. The sandboxed Win64 smoke test exercises pending async status, payload delivery on a manual completion port, cancellation, delayed dispatch, monitors, waiter signals, automatic dispatch, termination, local-user creation, and a save write plus synchronous and asynchronous case-insensitive readback.
- Before the launcher mapped G:, the title reached `InitializeApiImplEx2`, `XTaskQueueCreate(1, 1)`, offline connectivity, `XUserRegisterForChangeEvent`, `DStorageGetFactory`, `XPersistentLocalStorageGetPath`, and the manifest-derived title ID. The boot stopped on a UCRT memory write with game frames `0x145b29847` and `0x142240efc`. [Original boot trace](../.cache/logs/xgameruntime-boot-final.log)
- A filtered Wine file trace shows a probe for `G:\appdata0.rpf` without a configured G: mapping, followed by a failed open of `platform:\data\gameconfig.zmt`. The latter falls through to Wine as a literal relative path and fails with `STATUS_OBJECT_PATH_NOT_FOUND`. The caller's config loader reports failure and reaches the soft assert at `0x142224517`. With the launcher’s read-only G: mapping in place, the title gets past both points. The latest trace reaches local package enumeration, installation monitoring, progress registration and SDR display initialization. The next blocker is `xmem.dll!XMemAllocatePhysicalPages` returning `E_NOTIMPL`, followed by a read of address `0x18` at `0x145eb24bf`. [File trace](../.cache/logs/xgameruntime-file.log) · [Mapped boot trace](../.cache/logs/xgameruntime-boot-mapped.log)
- REA 6.10.1 opened the PE in the Ghidra provider, but staging internally created a complete copy of the EXE. Ghidra rejected the dot-prefixed temp root and REA used `/tmp`. The sessions were stopped and their temporary directories were removed. The owner subsequently approved transient staging inside the repository, and the updated wrapper confined the retry to `target/rea/tmp`. Ghidra did not finish the full-image startup pass within the retry’s 15-minute budget. The batch was canceled, its binary session closed, and its staging directory removed. The inventory below uses bounded static observations collected before the REA requirement and the Wine trace.

Run the smoke test from the repository root.

```sh
shims/build.sh xgameruntime
mkdir -p target/xgr .cache/saves
x86_64-w64-mingw32-gcc -std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter \
    -Ishims/include shims/xgameruntime/tests/smoke.c -o target/xgr/smoke.exe
(
    scratch="$(mktemp -d "$PWD/.cache/saves/xgr-test.XXXXXXXX")"
    trap 'rm -r -- "$scratch"' EXIT
    VISPOT_SAVE_DIR="$scratch" scripts/run.sh --headless --timeout 45 -- "$PWD/target/xgr/smoke.exe"
)
```

ABI reference material comes from Microsoft Learn. [XAsync and task queues](https://learn.microsoft.com/en-us/gaming/gdk/docs/features/common/async/async-programming-model) · [XUser](https://learn.microsoft.com/en-us/gaming/gdk/docs/reference/system/xuser/xuser_members) · [XGameSave](https://learn.microsoft.com/en-us/gaming/gdk/docs/reference/system/xgamesave/xgamesave_members) · [XPackage](https://learn.microsoft.com/en-us/gaming/gdk/docs/reference/system/xpackage/xpackage_members) · [XSystem](https://learn.microsoft.com/en-us/gaming/gdk/docs/reference/system/xsystem/xsystem_members)

## Dispatcher inventory

The observed thunk region contains 161 direct dispatcher calls. The tables identify the ABI of 159 calls. The two late call sites at `0x1455e2dc2` and `0x1455e2e76` still need provider, interface and slot verification.
The dispatcher ultimately calls the pointer resolved from `xgameruntime.dll!QueryApiImpl`.
Tables group calls by provider and interface and use image VAs. Slot indices include the three IUnknown methods.

Widths show how the thunk forwards incoming RCX, RDX, R8 and R9, in order. `+N` counts stack arguments at the vtable call after insertion of the COM receiver. It includes any original R9 argument displaced to the stack. Width 64 can represent a pointer, integer, or small aggregate. `sret` denotes a hidden result buffer. EAX and AL indicate a preserved return value across Release. A void thunk discards the slot result.

Confidence is for API names. H means an identifiable signature, group or boot-time behavior. M means a plausible name from family order and argument shapes. L means several functions fit. Unresolved entries preserve the ABI observations without choosing a name.

### Runtime feature

Provider `8836fe87-edb9-4fe3-8dad-05f0d2cd5b40` and interface `8836fe87-edb9-4fe3-8dad-05f0d2cd5b40`.

| Slot | Thunk | Query call | Args | Return | API candidate | Confidence |
|---:|---|---|---|---|---|:---:|
| 3 | `0x1455dca58` | `0x1455dca82` | 32 | AL | XGameRuntimeIsFeatureAvailable | H |

### Async, task queue and thread

Provider `073b7dcb-1fcf-4030-94be-e3c9eb623428` and interface `073b7dcb-1fcf-4030-94be-e3c9eb623428`.

| Slot | Thunk | Query call | Args | Return | API candidate | Confidence |
|---:|---|---|---|---|---|:---:|
| 3 | `0x1455dcac0` | `0x1455dcaf1` | 64 8 | EAX | XAsyncGetStatus | H |
| 4 | `0x1455ddc5c` | `0x1455ddc8d` | 64 64 | EAX | XAsyncGetResultSize | H |
| 5 | `0x1455ddcd4` | `0x1455ddcfb` | 64 | void | XAsyncCancel | H |
| 6 | `0x1455ddd30` | `0x1455ddd61` | 64 64 | EAX | XAsyncRun | H |
| 7 | `0x1455ddda8` | `0x1455ddde8` | 64 64 64 64 +2 | EAX | XAsyncBegin | H |
| 9 | `0x1455dde50` | `0x1455dde80` | 64 32 | EAX | XAsyncSchedule | H |
| 10 | `0x1455ddec8` | `0x1455ddf01` | 64 32 64 | void | XAsyncComplete | H |
| 11 | `0x1455ddf48` | `0x1455ddf88` | 64 64 64 64 +2 | EAX | XAsyncGetResult | H |
| 12 | `0x1455dd794` | `0x1455dd7d0` | 32 32 64 | EAX | XTaskQueueCreate | H |
| 13 | `0x1455dd820` | `0x1455dd85e` | 64 64 64 | EAX | XTaskQueueCreateComposite (implemented) | H |
| 14 | `0x1455dd8b0` | `0x1455dd8e7` | 64 32 64 | EAX | XTaskQueueGetPort | H |
| 15 | `0x1455dd938` | `0x1455dd969` | 64 64 | EAX | XTaskQueueDuplicateHandle | H |
| 16 | `0x1455dd9b0` | `0x1455dd9e8` | 64 32 32 | AL | XTaskQueueDispatch | H |
| 17 | `0x1455dda38` | `0x1455dda5f` | 64 | void | XTaskQueueCloseHandle | H |
| 19 | `0x1455ddb3c` | `0x1455ddb7b` | 64 32 32 64 +2 | EAX | XTaskQueueSubmitDelayedCallback | H |
| 22 | `0x1455dda98` | `0x1455ddade` | 64 8 64 64 +1 | EAX | XTaskQueueTerminate | H |
| 25 | `0x1455ddbe8` | `0x1455ddc1a` | 64 | AL | XTaskQueueGetCurrentProcessTaskQueue | H |
| 29 | `0x1455ddff0` | `0x1455de012` | — | void | XThreadAssertNotTimeSensitive | H |

### User

Provider `01acd177-91f9-4763-a38e-ccbb55ce32e0` and interface `01acd177-91f9-4763-a38e-ccbb55ce32e0`.

| Slot | Thunk | Query call | Args | Return | API candidate | Confidence |
|---:|---|---|---|---|---|:---:|
| 3 | `0x1455dcb38` | `0x1455dcb69` | 64 64 | EAX | XUserDuplicateHandle | M |
| 4 | `0x1455dcbb0` | `0x1455dcbd7` | 64 | void | XUserCloseHandle | H |
| 5 | `0x1455de0c8` | `0x1455de0fa` | 64 64 | EAX | XUserCompare | M |
| 7 | `0x1455de140` | `0x1455de170` | 32 64 | EAX | XUserAddAsync | H |
| 8 | `0x1455de1b8` | `0x1455de1e9` | 64 64 | EAX | XUserAddResult | M |
| 9 | `0x1455dd0c4` | `0x1455dd0f5` | 64 64 | EAX | XUserGetLocalId | M |
| 10 | `0x1455de2b0` | `0x1455de2e7` | 64 64 | EAX | XUserFindUserByLocalId | M |
| 11 | `0x1455dd04c` | `0x1455dd07d` | 64 64 | EAX | XUserGetId | M |
| 12 | `0x1455de230` | `0x1455de267` | 64 64 | EAX | XUserFindUserById | M |
| 13 | `0x1455de330` | `0x1455de361` | 64 64 | EAX | XUserGetIsGuest (REA: `bool*` out, caller `0x143db13a0`) | H |
| 14 | `0x1455de3a8` | `0x1455de3d9` | 64 64 | EAX | XUserGetState | M |
| 19 | `0x1455de4cc` | `0x1455de4fd` | 64 64 | EAX | XUserGetAgeGroup (REA: enum out, caller keeps only 1..3) | H |
| 20 | `0x1455de548` | `0x1455de587` | 64 32 32 64 +2 | EAX | XUserCheckPrivilege | H |
| 21 | `0x1455de5f4` | `0x1455de633` | 64 32 32 64 +1 | EAX | XUserResolvePrivilegeWithUiAsync | H |
| 22 | `0x1455de690` | `0x1455de6ba` | 64 | EAX | XUserResolvePrivilegeWithUiResult | M |
| 23 | `0x1455de6fc` | `0x1455de73b` | 64 32 64 64 +6 | EAX | XUserGetTokenAndSignatureAsync | H |
| 24 | `0x1455de7dc` | `0x1455de80d` | 64 64 | EAX | XUserGetTokenAndSignatureResultSize | H |
| 25 | `0x1455de858` | `0x1455de898` | 64 64 64 64 +2 | EAX | XUserGetTokenAndSignatureResult | H |
| 33 | `0x1455dcd58` | `0x1455dcd9e` | 64 64 64 64 +1 | EAX | XUserRegisterForChangeEvent | H |
| 34 | `0x1455de904` | `0x1455de93c` | 64 8 | AL | XUserUnregisterForChangeEvent | H |

### Display

Provider `03f0fe74-fdd9-4e5c-b630-f9339c47acc5` and interface `35f07670-706e-4bfb-9476-090798c5ebf3`.

| Slot | Thunk | Query call | Args | Return | API candidate | Confidence |
|---:|---|---|---|---|---|:---:|
| 4 | `0x1455dcdfc` | `0x1455dce37` | 32 64 | EAX | XDisplayTryEnableHdrMode | H |

### Unidentified

Provider `3e241977-6237-41e9-8559-102c2d9983f1` and interface `d722b373-8c4d-4692-9e51-d6ad9b37aa7d`.

| Slot | Thunk | Query call | Args | Return | API candidate | Confidence |
|---:|---|---|---|---|---|:---:|
| 8 | `0x1455dcef0` | `0x1455dcf2b` | 64 64 | EAX | Unresolved | — |
| 9 | `0x1455dce7c` | `0x1455dceb1` | 64 | EAX | Create handle; likely XSpeechSynthesizerCreate (caller `0x145a75f80` then enumerates 0x290-byte voice records via slot 8). Failure is soft; left unimplemented | L |
| 10 | `0x1455ded5c` | `0x1455ded91` | 64 | EAX | Unresolved | — |
| 11 | `0x1455dedd0` | `0x1455dee05` | 64 | EAX | Unresolved | — |
| 12 | `0x1455dee44` | `0x1455dee7f` | 64 64 | EAX | Unresolved | — |
| 13 | `0x1455deec8` | `0x1455def0a` | 64 64 64 | EAX | Unresolved | — |
| 14 | `0x1455deff0` | `0x1455df025` | 64 | EAX | Unresolved | — |
| 15 | `0x1455df064` | `0x1455df09f` | 64 64 | EAX | Unresolved | — |
| 16 | `0x1455df0e8` | `0x1455df132` | 64 64 64 64 +1 | EAX | Unresolved | — |
| 21 | `0x1455def5c` | `0x1455def9e` | 64 64 64 | EAX | Unresolved | — |

### System identity

Provider `e349bd1a-fc20-4e40-b99c-4178cc6b409f` and interface `1861cf2e-e18b-4834-a9f5-b4a4e6efb4cf`.

| Slot | Thunk | Query call | Args | Return | API candidate | Confidence |
|---:|---|---|---|---|---|:---:|
| 3 | `0x1455dd13c` | `0x1455dd17e` | 64 64 64 | EAX | XSystemGetConsoleId | M |
| 4 | `0x1455deaf4` | `0x1455deb36` | 64 64 64 | EAX | XSystemGetXboxLiveSandboxId | H |
| 5 | `0x1455dd1d0` | `0x1455dd212` | 64 64 64 | EAX | XSystemGetAppSpecificDeviceId | M |

### Game identity

Provider `973a344e-24bf-4d0f-8457-56c534892b29` and interface `2549f142-6419-4a06-97b5-931aab7c2f34`.

| Slot | Thunk | Query call | Args | Return | API candidate | Confidence |
|---:|---|---|---|---|---|:---:|
| 3 | `0x1455dd264` | `0x1455dd299` | 64 | EAX | XGameGetXboxTitleId | H |

### Store

Provider `0dd112ac-7c24-448c-b92b-3960fb5bd30c` and interface `b09d803c-2414-4a05-82c6-66dfdc9e9a44`.

| Slot | Thunk | Query call | Args | Return | API candidate | Confidence |
|---:|---|---|---|---|---|:---:|
| 3 | `0x1455e0fcc` | `0x1455e1007` | 64 64 | EAX | XStoreCreateContext | M |
| 4 | `0x1455e1050` | `0x1455e107b` | 64 | void | XStoreCloseContextHandle | M |
| 5 | `0x1455e10b0` | `0x1455e10f3` | 64 32 32 64 +1 | EAX | Store product-query async | L |
| 6 | `0x1455e1150` | `0x1455e1185` | 64 64 | EAX | Unresolved | — |
| 9 | `0x1455e11cc` | `0x1455e120f` | 64 32 32 64 +1 | EAX | Store product-query async | L |
| 10 | `0x1455dd2d8` | `0x1455dd30d` | 64 64 | EAX | Unresolved | — |
| 15 | `0x1455e126c` | `0x1455e12a8` | 64 64 64 | EAX | XStoreEnumerateProductsQuery | M |
| 16 | `0x1455e12f8` | `0x1455e1327` | 64 | AL | Unresolved | — |
| 17 | `0x1455e1368` | `0x1455e139d` | 64 64 | EAX | Unresolved | — |
| 18 | `0x1455e13e8` | `0x1455e141d` | 64 64 | EAX | Unresolved | — |
| 19 | `0x1455e1468` | `0x1455e1493` | 64 | void | Unresolved | — |
| 20 | `0x1455e14cc` | `0x1455e1508` | 64 64 64 | EAX | Store callback or query | L |
| 21 | `0x1455e155c` | `0x1455e1591` | 64 64 | EAX | Unresolved | — |
| 22 | `0x1455e15dc` | `0x1455e160b` | 64 | AL | Unresolved | — |
| 23 | `0x1455e164c` | `0x1455e1677` | 64 | void | Unresolved | — |
| 28 | `0x1455e16b0` | `0x1455e16e5` | 64 64 | EAX | Unresolved | — |
| 29 | `0x1455e1730` | `0x1455e1765` | 64 64 | EAX | Unresolved | — |
| 33 | `0x1455e17b0` | `0x1455e17ec` | 64 64 64 | EAX | Store query or download | L |
| 34 | `0x1455e1840` | `0x1455e1875` | 64 64 | EAX | Unresolved | — |
| 35 | `0x1455e18c0` | `0x1455e1904` | 64 64 32 64 +7 | EAX | Unresolved | — |
| 37 | `0x1455e197c` | `0x1455e19c0` | 64 64 64 64 +1 | EAX | Store product query | L |
| 38 | `0x1455e1a20` | `0x1455e1a55` | 64 64 | EAX | Unresolved | — |
| 39 | `0x1455e1aa0` | `0x1455e1adc` | 64 64 64 | EAX | Unresolved | — |
| 40 | `0x1455e1b30` | `0x1455e1b74` | 64 64 64 64 +1 | EAX | Unresolved | — |
| 41 | `0x1455e1bd4` | `0x1455e1c09` | 64 64 | EAX | Unresolved | — |
| 42 | `0x1455e1c54` | `0x1455e1c90` | 64 64 64 | EAX | Unresolved | — |
| 49 | `0x1455e1ce4` | `0x1455e1d28` | 64 64 64 64 +2 | EAX | Unresolved | — |
| 53 | `0x1455e1e24` | `0x1455e1e68` | 64 64 64 64 +3 | EAX | Unresolved | — |
| 55 | `0x1455e1ee0` | `0x1455e1f15` | 64 64 | EAX | Unresolved | — |
| 56 | `0x1455e1f60` | `0x1455e1f95` | 64 64 | EAX | Unresolved | — |
| 57 | `0x1455e1fe0` | `0x1455e201b` | 64 32 64 | EAX | Unresolved | — |
| 60 | `0x1455e2070` | `0x1455e20b4` | 64 64 64 64 +1 | EAX | Store download or update | L |
| 61 | `0x1455e2114` | `0x1455e2142` | 64 | EAX | Unresolved | — |
| 62 | `0x1455e2184` | `0x1455e21c8` | 64 64 64 64 +1 | EAX | Store download or update | L |
| 63 | `0x1455e2228` | `0x1455e225d` | 64 64 | EAX | Unresolved | — |
| 64 | `0x1455e22a8` | `0x1455e22e3` | 64 32 64 | EAX | Unresolved | — |
| 65 | `0x1455e2338` | `0x1455e2374` | 64 64 64 | EAX | Unresolved | — |
| 66 | `0x1455e23c8` | `0x1455e240c` | 64 64 64 64 +2 | EAX | Unresolved | — |
| 67 | `0x1455e2478` | `0x1455e24bb` | 64 64 8 | AL | Store event unregistration | M |
| 68 | `0x1455e2510` | `0x1455e2554` | 64 64 64 64 +2 | EAX | Unresolved | — |
| 69 | `0x1455e25c0` | `0x1455e2603` | 64 64 8 | AL | Store event unregistration | M |
| 75 | `0x1455e1d94` | `0x1455e1dd0` | 64 64 64 | EAX | Unresolved | — |

### User gamertag extension

Provider `01acd177-91f9-4763-a38e-ccbb55ce32e0` and interface `cef4fac0-7676-4a94-a119-4c43f9eb5b74`.

| Slot | Thunk | Query call | Args | Return | API candidate | Confidence |
|---:|---|---|---|---|---|:---:|
| 3 | `0x1455de420` | `0x1455de463` | 64 32 64 64 +2 | EAX | XUserGetGamertag | H |

### Unidentified

Provider `a4f1aee2-4bf1-4485-b008-a7c26d52ac27` and interface `22e672d7-b4e3-406c-bd50-8f0d25236f9e`.

| Slot | Thunk | Query call | Args | Return | API candidate | Confidence |
|---:|---|---|---|---|---|:---:|
| 5 | `0x1455de988` | `0x1455de9c3` | 64 64 | EAX | Unresolved | — |

### System analytics

Provider `b884675d-b738-4a9c-815d-9a9a1e0c6c9b` and interface `b884675d-b738-4a9c-815d-9a9a1e0c6c9b`.

| Slot | Thunk | Query call | Args | Return | API candidate | Confidence |
|---:|---|---|---|---|---|:---:|
| 3 | `0x1455dea0c` | `0x1455dea5a` | sret | sret | XSystemGetAnalyticsInfo | H |

### Unidentified registration or handles

Provider `1b339674-328d-4283-a200-3171f18d3639` and interface `1b339674-328d-4283-a200-3171f18d3639`.

| Slot | Thunk | Query call | Args | Return | API candidate | Confidence |
|---:|---|---|---|---|---|:---:|
| 3 | `0x1455df190` | `0x1455df1c7` | 64 64 | EAX | Unresolved | — |
| 4 | `0x1455dec88` | `0x1455decb9` | 64 | EAX | Unresolved | — |
| 5 | `0x1455decf8` | `0x1455ded24` | 64 | void | Unresolved | — |

### GameSave

Provider `704c3f58-e629-4cc2-b197-30511b996fe2` and interface `1bfff3af-f14a-40a3-8e35-9ada906593f9`.

| Slot | Thunk | Query call | Args | Return | API candidate | Confidence |
|---:|---|---|---|---|---|:---:|
| 4 | `0x1455df210` | `0x1455df254` | 64 64 8 64 +1 | EAX | XGameSaveInitializeProviderAsync | M |
| 5 | `0x1455df2b0` | `0x1455df2e5` | 64 64 | EAX | XGameSaveInitializeProviderResult | M |
| 6 | `0x1455df32c` | `0x1455df35c` | 64 | void | XGameSaveCloseProvider | M |
| 8 | `0x1455df394` | `0x1455df3c9` | 64 64 | EAX | XGameSaveGetRemainingQuotaResult | M |
| 9 | `0x1455df410` | `0x1455df445` | 64 64 | EAX | XGameSaveGetRemainingQuota | M |
| 11 | `0x1455df48c` | `0x1455df4c8` | 64 64 64 | EAX | XGameSaveCreateContainer | M |
| 12 | `0x1455df518` | `0x1455df546` | 64 | EAX | Unresolved | — |
| 13 | `0x1455df588` | `0x1455df5d2` | 64 64 64 64 +1 | EAX | XGameSaveEnumerateContainerInfoByName (REA: prefix, context, found-flag callback from `0x1428d2e50`) | H |
| 14 | `0x1455df62c` | `0x1455df66e` | 64 64 64 | EAX | XGameSaveEnumerateContainerInfo | L |
| 16 | `0x1455df6c0` | `0x1455df702` | 64 64 64 | EAX | XGameSaveEnumerateBlobInfo | L |
| 17 | `0x1455df754` | `0x1455df784` | 64 | void | XGameSaveCloseContainer | M |
| 19 | `0x1455df7bc` | `0x1455df806` | 64 64 64 64 +1 | EAX | XGameSaveSubmitBlobWrite or XGameSaveReadBlobDataResult | L |
| 20 | `0x1455df864` | `0x1455df8ae` | 64 64 64 64 +2 | EAX | XGameSaveReadBlobData | M |
| 21 | `0x1455df918` | `0x1455df95c` | 64 64 32 64 +1 | EAX | XGameSaveReadBlobDataAsync | H |
| 22 | `0x1455df9bc` | `0x1455dfa00` | 64 64 64 64 +1 | EAX | XGameSaveReadBlobDataResult | M |
| 23 | `0x1455dfa60` | `0x1455dfaa2` | 64 64 64 | EAX | XGameSaveCreateUpdate | M |
| 24 | `0x1455dfaf4` | `0x1455dfb24` | 64 | void | XGameSaveCloseUpdate | M |
| 25 | `0x1455dfb5c` | `0x1455dfba6` | 64 64 64 64 +1 | EAX | Unresolved | — |
| 28 | `0x1455dfc04` | `0x1455dfc39` | 64 64 | EAX | XGameSaveSubmitBlobDelete | M |
| 29 | `0x1455dfc84` | `0x1455dfcb2` | 64 | EAX | XGameSaveSubmitUpdate | M |

### Game UI

Provider `dfcd4649-4ff8-4043-ba07-35d607df98b0` and interface `eaf669df-5542-4590-99a3-8dc061f837cc`.

| Slot | Thunk | Query call | Args | Return | API candidate | Confidence |
|---:|---|---|---|---|---|:---:|
| 7 | `0x1455dfcf4` | `0x1455dfd30` | 64 64 64 | EAX | XGameUiShowErrorAsync | L |
| 8 | `0x1455dfd80` | `0x1455dfdae` | 64 | EAX | XGameUiShowErrorResult | L |
| 17 | `0x1455dfdf0` | `0x1455dfe34` | 64 64 64 64 +3 | EAX | Game UI text input | L |
| 18 | `0x1455dfea8` | `0x1455dfedd` | 64 64 | EAX | Game UI async result or size | L |
| 19 | `0x1455dff28` | `0x1455dff6b` | 64 32 64 64 +1 | EAX | Game UI dialog result | L |

### Package

Provider `af406016-e850-4aa8-a88d-2f3dcb9dac7e` and interface `0b9d556e-ab70-43f4-baa0-9999ac4cb040`.

| Slot | Thunk | Query call | Args | Return | API candidate | Confidence |
|---:|---|---|---|---|---|:---:|
| 3 | `0x1455dffc8` | `0x1455dfffd` | 64 64 | EAX | XPackageGetCurrentProcessPackageIdentifier | H |
| 4 | `0x1455e0044` | `0x1455e006d` | — | AL | XPackageIsPackagedProcess | H |
| 5 | `0x1455e00a4` | `0x1455e00ed` | 64 32 64 32 +3 | EAX | XPackageCreateInstallationMonitor | H |
| 6 | `0x1455e0160` | `0x1455e018b` | 64 | void | XPackageCloseInstallationMonitorHandle | M |
| 7 | `0x1455e01c0` | `0x1455e01f1` | 64 64 | void | XPackageGetInstallationProgress | M |
| 9 | `0x1455e0230` | `0x1455e0274` | 64 64 64 64 +1 | EAX | XPackageRegisterInstallationProgressChanged | H |
| 12 | `0x1455e02d0` | `0x1455e0319` | 64 32 64 64 +1 | EAX | XPackageEnumeratePackages or XPackageFindChunkAvailability | L |
| 14 | `0x1455e0374` | `0x1455e03b5` | 64 32 64 | EAX | Unresolved | — |
| 16 | `0x1455e0404` | `0x1455e0447` | 64 32 64 32 +3 | EAX | Unresolved | — |
| 17 | `0x1455e04bc` | `0x1455e04f1` | 64 64 | EAX | XPackageMount | M |
| 18 | `0x1455e053c` | `0x1455e0585` | 64 32 64 64 +2 | EAX | Unresolved | — |
| 19 | `0x1455e05f0` | `0x1455e0631` | 64 32 64 | EAX | Unresolved | — |
| 25 | `0x1455e082c` | `0x1455e086e` | 64 64 64 | EAX | XPackageGetMountPath | M |
| 26 | `0x1455e08c0` | `0x1455e08f0` | 64 | void | XPackageCloseMountHandle | M |
| 34 | `0x1455e0928` | `0x1455e095e` | 64 | AL | Package availability predicate | L |
| 37 | `0x1455e072c` | `0x1455e0761` | 64 64 | EAX | Unresolved | — |
| 38 | `0x1455e07ac` | `0x1455e07e1` | 64 64 | EAX | Unresolved | — |
| 39 | `0x1455e0684` | `0x1455e06cd` | 32 32 64 64 +1 | EAX | XPackageEnumeratePackages | H |

### Persistent local storage

Provider `f4faf4d4-2d04-4fce-b3e0-474a713a3e84` and interface `41a4e10c-5a7e-41d9-8c37-37bde62a07d6`.

| Slot | Thunk | Query call | Args | Return | API candidate | Confidence |
|---:|---|---|---|---|---|:---:|
| 4 | `0x1455e09a0` | `0x1455e09e2` | 64 64 64 | EAX | XPersistentLocalStorageGetPath | H |
| 5 | `0x1455e0a34` | `0x1455e0a69` | 64 | EAX | XPersistentLocalStorageGetSpaceInfo | M |

### Networking

Provider `37e56907-2f10-41e8-b72f-36edb185331a` and interface `bf2346b2-39af-4658-b5ea-44713c7e83b3`.

| Slot | Thunk | Query call | Args | Return | API candidate | Confidence |
|---:|---|---|---|---|---|:---:|
| 3 | `0x1455e0aa8` | `0x1455e0add` | 64 | EAX | Unresolved | — |
| 4 | `0x1455e0b1c` | `0x1455e0b4a` | 64 | EAX | Unresolved | — |
| 5 | `0x1455e0b8c` | `0x1455e0bc1` | 64 64 | EAX | Unresolved | — |
| 8 | `0x1455e0c08` | `0x1455e0c3d` | 64 64 | EAX | Unresolved | — |
| 9 | `0x1455e0c84` | `0x1455e0cb9` | 64 64 | EAX | Unresolved | — |
| 10 | `0x1455e0d00` | `0x1455e0d44` | 64 64 64 64 +2 | EAX | XNetworkingVerifyServerCertificate | L |
| 14 | `0x1455e0dac` | `0x1455e0de7` | 64 64 | EAX | Unresolved | — |
| 15 | `0x1455e0e30` | `0x1455e0e5e` | 64 | EAX | XNetworkingGetConnectivityHint | H |
| 16 | `0x1455e0ea0` | `0x1455e0ee4` | 64 64 64 64 +1 | EAX | XNetworkingRegisterConnectivityHintChanged | H |
| 17 | `0x1455e0f44` | `0x1455e0f80` | 64 8 | AL | XNetworkingUnregisterConnectivityHintChanged | H |

### Store extension

Provider `0dd112ac-7c24-448c-b92b-3960fb5bd30c` and interface `2d42fea5-e71d-4b76-97cd-c50afbb3ae5d`.

| Slot | Thunk | Query call | Args | Return | API candidate | Confidence |
|---:|---|---|---|---|---|:---:|
| 71 | `0x1455e2658` | `0x1455e2694` | 64 64 64 | EAX | Unresolved | — |
| 72 | `0x1455e26e8` | `0x1455e271d` | 64 64 | EAX | Unresolved | — |

### Late dispatcher calls

| Query call | Provider and interface | Slot and ABI |
|---|---|---|
| `0x1455e2dc2` | Unresolved | Unresolved |
| `0x1455e2e76` | Unresolved | Unresolved |
