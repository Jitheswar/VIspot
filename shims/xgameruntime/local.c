/* SPDX-License-Identifier: MIT OR Apache-2.0 */
#include "runtime.h"
#include <wchar.h>

#define COUNT(a) (sizeof(a) / sizeof(*(a)))
#define PATH_CAP XGR_PATH_CAP
#define OFFLINE HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE)
#define TOO_SMALL HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER)

typedef struct {
    uint16_t major, minor, build, revision;
} Version;

static HMODULE module;
static __thread bool time_sensitive;
static INIT_ONCE paths_once = INIT_ONCE_STATIC_INIT;
static WCHAR root[PATH_CAP], saves[PATH_CAP], game[PATH_CAP];
static char package_name[256], display_name[256], description[256], publisher[256], store_id[64];
static Version package_version;
static DWORD title_id;
static uint64_t runtime_os;

void runtime_set_module(HMODULE dll) {
    module = dll;
}

static bool trim_suffix(WCHAR *path, const WCHAR *suffix) {
    size_t len = wcslen(path), tail = wcslen(suffix);
    if (len <= tail || _wcsicmp(path + len - tail, suffix)) return false;
    path[len - tail] = 0;
    return true;
}

static bool path_join(WCHAR *out, const WCHAR *base, const WCHAR *tail) {
    size_t a = wcslen(base), b = wcslen(tail);
    if (a + b >= PATH_CAP) return false;
    memcpy(out, base, a * sizeof(WCHAR));
    memcpy(out + a, tail, (b + 1) * sizeof(WCHAR));
    return true;
}

/* Wine exposes absolute Unix paths through its Z: DOS device. */
static bool dos_path(WCHAR *out, const WCHAR *path) {
    size_t n = wcslen(path);
    if (!n || n + 2 >= PATH_CAP) return false;
    size_t prefix = 0;
    if (path[0] == L'/') {
        out[0] = L'Z';
        out[1] = L':';
        prefix = 2;
    } else if (n < 3 || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/')) {
        return false;
    }
    for (size_t i = 0; i <= n; ++i) out[prefix + i] = path[i] == L'/' ? L'\\' : path[i];
    return true;
}

static bool repo_path(WCHAR *candidate) {
    /* The runtime is usually loaded via a system32 symlink; Wine's launcher
     * also sets the process working directory to the repository's .cache/run. */
    DWORD n = GetModuleFileNameW(module, candidate, PATH_CAP);
    if (n && n < PATH_CAP) {
        if (trim_suffix(candidate, L"\\target\\win64-dlls\\xgameruntime.dll")) return true;
        HANDLE file = CreateFileW(candidate, FILE_READ_ATTRIBUTES,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 NULL, OPEN_EXISTING, 0, NULL);
        if (file != INVALID_HANDLE_VALUE) {
            n = GetFinalPathNameByHandleW(file, candidate, PATH_CAP, FILE_NAME_NORMALIZED);
            CloseHandle(file);
            if (n && n < PATH_CAP &&
                trim_suffix(candidate, L"\\target\\win64-dlls\\xgameruntime.dll")) return true;
        }
    }
    n = GetCurrentDirectoryW(PATH_CAP, candidate);
    return n && n < PATH_CAP && trim_suffix(candidate, L"\\.cache\\run");
}

static bool read_prefix(const WCHAR *base, const WCHAR *name, char *out, DWORD cap) {
    WCHAR *path = malloc(PATH_CAP * sizeof(WCHAR));
    if (!path) return false;
    HANDLE file = path_join(path, base, name)
        ? CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL)
        : INVALID_HANDLE_VALUE;
    free(path);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD size;
    BOOL ok = ReadFile(file, out, cap - 1, &size, NULL);
    CloseHandle(file);
    if (!ok) return false;
    out[size] = 0;
    return true;
}

static void xml_text(const char *xml, const char *start, const char *end, char *out, size_t cap) {
    const char *value = strstr(xml, start);
    if (!value) return;
    value += strlen(start);
    const char *stop = strstr(value, end);
    if (stop && (size_t)(stop - value) < cap) memcpy(out, value, (size_t)(stop - value));
}

static void load_identity(void) {
    char xml[4096];
    if (read_prefix(game, L"\\appxmanifest.xml", xml, sizeof xml)) {
        char *identity = strstr(xml, "<Identity ");
        char *end = identity ? strchr(identity, '>') : NULL;
        char *name = identity ? strstr(identity, " Name=\"") : NULL;
        if (name && end && name < end) {
            name += sizeof(" Name=\"") - 1;
            char *quote = strchr(name, '"');
            if (quote && quote < end && (size_t)(quote - name) < sizeof package_name)
                memcpy(package_name, name, (size_t)(quote - name));
        }
        const char *version = identity ? strstr(identity, " Version=\"") : NULL;
        if (version && end && version < end)
            sscanf(version, " Version=\"%hu.%hu.%hu.%hu\"", &package_version.major,
                   &package_version.minor, &package_version.build, &package_version.revision);
        xml_text(xml, "<DisplayName>", "</DisplayName>", display_name, sizeof display_name);
        xml_text(xml, "<Description>", "</Description>", description, sizeof description);
        xml_text(xml, "<PublisherDisplayName>", "</PublisherDisplayName>", publisher, sizeof publisher);
    }
    if (read_prefix(game, L"\\MicrosoftGame.Config", xml, sizeof xml)) {
        const char *tag = strstr(xml, "<TitleId>");
        if (tag) {
            tag += sizeof("<TitleId>") - 1;
            char *end;
            unsigned long id = strtoul(tag, &end, 16);
            if (end != tag && !strncmp(end, "</TitleId>", 10)) title_id = id;
        }
        xml_text(xml, "<StoreId>", "</StoreId>", store_id, sizeof store_id);
    }
}

static BOOL CALLBACK init_paths(PINIT_ONCE once, void *param, void **context) {
    WCHAR *path = malloc(PATH_CAP * sizeof(WCHAR));
    if (!path) return FALSE;

    if (repo_path(path)) {
        const WCHAR *plain = path;
        if (!wcsncmp(path, L"\\\\?\\", 4) && path[5] == L':') plain += 4;
        wcscpy(root, plain);
    }
    DWORD n = GetEnvironmentVariableW(L"VISPOT_GAME_DIR", path, PATH_CAP);
    if (n && n < PATH_CAP) {
        dos_path(game, path);
    } else if (!n && root[0]) {
        char config[4096];
        const char key[] = "VISPOT_GAME_DIR=";
        if (read_prefix(root, L"\\.vispot.local", config, sizeof config) &&
            !strncmp(config, key, sizeof key - 1)) {
            char *value = config + sizeof key - 1;
            value[strcspn(value, "\r\n")] = 0;
            if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value, -1, path, PATH_CAP))
                dos_path(game, path);
        }
    }
    if (game[0]) load_identity();
    n = GetEnvironmentVariableW(L"VISPOT_SAVE_DIR", path, PATH_CAP);
    bool have_root = root[0] && path_join(saves, root, L"\\.cache\\saves");
    if (n && have_root) {
        WCHAR *candidate = calloc(PATH_CAP, sizeof *candidate);
        WCHAR *resolved = malloc(PATH_CAP * sizeof *resolved);
        bool valid = false;
        if (n < PATH_CAP && candidate && resolved && dos_path(candidate, path)) {
            DWORD length = GetFullPathNameW(candidate, PATH_CAP, resolved, NULL);
            size_t prefix = wcslen(saves);
            if (length && length < PATH_CAP && !_wcsnicmp(resolved, saves, prefix) &&
                (!resolved[prefix] || resolved[prefix] == L'\\')) {
                wcscpy(saves, resolved);
                valid = true;
            }
        }
        if (!valid) saves[0] = 0;
        free(resolved);
        free(candidate);
    }
    free(path);
    return TRUE;
}

static bool paths_ready(void) {
    return InitOnceExecuteOnce(&paths_once, init_paths, NULL, NULL);
}

static HRESULT save_dir(void) {
    if (!paths_ready() || !saves[0]) return HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
    if (CreateDirectoryW(saves, NULL)) return S_OK;
    DWORD error = GetLastError();
    if (error == ERROR_ALREADY_EXISTS) {
        DWORD attributes = GetFileAttributesW(saves);
        if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) &&
            !(attributes & FILE_ATTRIBUTE_REPARSE_POINT))
            return S_OK;
    }
    return HRESULT_FROM_WIN32(error);
}

HRESULT runtime_save_directory(const WCHAR **out) {
    HRESULT hr = save_dir();
    *out = SUCCEEDED(hr) ? saves : NULL;
    return hr;
}

static HRESULT wide_result(const WCHAR *src, size_t size, char *out, size_t *used) {
    int needed = WideCharToMultiByte(CP_UTF8, 0, src, -1, NULL, 0, NULL, NULL);
    if (used) *used = needed;
    if (!needed) return HRESULT_FROM_WIN32(GetLastError());
    if (!out) return size == 0 && used ? S_OK : E_POINTER;
    if (size < (size_t)needed) {
        if (size) *out = 0;
        return TOO_SMALL;
    }
    return WideCharToMultiByte(CP_UTF8, 0, src, -1, out, needed, NULL, NULL)
        ? S_OK : HRESULT_FROM_WIN32(GetLastError());
}

static HRESULT str_result(const char *src, size_t size, char *out, size_t *used) {
    size_t needed = strlen(src) + 1;
    if (used) *used = needed;
    if (!out) return E_POINTER;
    if (size < needed) {
        if (size) *out = 0;
        return TOO_SMALL;
    }
    memcpy(out, src, needed);
    return S_OK;
}

static void assert_thread(vs_tracer *iface) {
    if (time_sensitive) {
        static volatile LONG calls;
        VS_LOG_ONCE_PER_POW2(calls, "xgameruntime: XThreadAssertNotTimeSensitive on a marked thread");
    }
}

static void set_thread(vs_tracer *iface, bool sensitive) {
    time_sensitive = sensitive;
}

static bool get_thread(vs_tracer *iface) {
    return time_sensitive;
}

/* Persistent local storage lives in <saves>\local\. The title appends
 * folder names directly to the returned path ("settings\settings.xml"), so the
 * path carries a trailing backslash; without it the title wrote siblings such
 * as .cache\savessettings outside the save root. */
static WCHAR pls[PATH_CAP];
static HRESULT pls_dir(void) {
    HRESULT hr = save_dir();
    if (FAILED(hr)) return hr;
    if (!path_join(pls, saves, L"\\local")) return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);
    if (!CreateDirectoryW(pls, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) return HRESULT_FROM_WIN32(GetLastError());
    size_t n = wcslen(pls);
    if (n + 1 >= PATH_CAP) return HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE);
    pls[n] = L'\\';
    pls[n + 1] = 0;
    return S_OK;
}

static HRESULT pls_path(vs_tracer *iface, size_t size, char *out, size_t *used) {
    if (used) *used = 0;
    if (!out) return E_POINTER;
    HRESULT hr = pls_dir();
    if (FAILED(hr)) return hr;
    hr = wide_result(pls, size, out, used);
    if (hr == TOO_SMALL) return E_FAIL; /* Xbox contract. */
    if (SUCCEEDED(hr)) VS_INFO("xgameruntime: XPersistentLocalStorageGetPath -> %s", out);
    return hr;
}

static HRESULT pls_size(vs_tracer *iface, size_t *size) {
    if (!size) return E_POINTER;
    *size = 0;
    HRESULT hr = pls_dir();
    return FAILED(hr) ? hr : wide_result(pls, 0, NULL, size);
}

typedef struct {
    uint64_t available, free, used, total;
} SpaceInfo;

static HRESULT pls_space(vs_tracer *iface, SpaceInfo *out) {
    if (!out) return E_POINTER;
    HRESULT hr = save_dir();
    if (FAILED(hr)) return hr;
    ULARGE_INTEGER available, total, free;
    if (!GetDiskFreeSpaceExW(saves, &available, &total, &free))
        return HRESULT_FROM_WIN32(GetLastError());
    *out = (SpaceInfo){available.QuadPart, free.QuadPart,
                      total.QuadPart - free.QuadPart, total.QuadPart};
    return S_OK;
}

typedef struct {
    uint32_t level, cost, interface_type;
    bool initialized, approaching_limit, over_limit, roaming;
} Connectivity;

static HRESULT connectivity(vs_tracer *iface, Connectivity *hint) {
    if (!hint) return E_POINTER;
    *hint = (Connectivity){.initialized = true};
    static volatile LONG calls;
    LONG n = InterlockedIncrement(&calls);
    if (n == 1) VS_INFO("xgameruntime: XNetworkingGetConnectivityHint -> initialized, offline");
    return S_OK;
}

typedef struct Registration {
    struct Registration *next;
    uint64_t token;
    uintptr_t scope;
    Queue *queue;
} Registration;

static SRWLOCK registration_lock = SRWLOCK_INIT;
static uint64_t next_registration;
static Registration *registrations;

static HRESULT register_quiet(uintptr_t scope, Queue *queue, const void *callback, uint64_t *token) {
    if (!callback || !token) return E_INVALIDARG;
    Registration *registration = malloc(sizeof *registration);
    if (!registration) return E_OUTOFMEMORY;
    registration->scope = scope;
    registration->queue = queue_retain(queue);
    AcquireSRWLockExclusive(&registration_lock);
    registration->token = *token = ++next_registration;
    registration->next = registrations;
    registrations = registration;
    ReleaseSRWLockExclusive(&registration_lock);
    return S_OK;
}

static bool unregister_quiet(uintptr_t scope, uint64_t token) {
    AcquireSRWLockExclusive(&registration_lock);
    Registration **entry = &registrations;
    while (*entry && ((*entry)->token != token || (*entry)->scope != scope))
        entry = &(*entry)->next;
    Registration *found = *entry;
    if (found) *entry = found->next;
    ReleaseSRWLockExclusive(&registration_lock);
    if (!found) return false;
    queue_release(found->queue);
    free(found);
    return true;
}

enum { UserChange = 1, ConnectivityChange };

static HRESULT register_user(vs_tracer *iface, Queue *queue, void *context,
                             const void *callback, uint64_t *token) {
    HRESULT hr = register_quiet(UserChange, queue, callback, token);
    if (SUCCEEDED(hr)) VS_INFO("xgameruntime: XUserRegisterForChangeEvent -> token %llu",
                               (unsigned long long)*token);
    return hr;
}

static bool unregister_user(vs_tracer *iface, uint64_t token, bool wait) {
    return unregister_quiet(UserChange, token);
}

static HRESULT register_connectivity(vs_tracer *iface, Queue *queue, void *context,
                                     const void *callback, uint64_t *token) {
    return register_quiet(ConnectivityChange, queue, callback, token);
}

static bool unregister_connectivity(vs_tracer *iface, uint64_t token, bool wait) {
    return unregister_quiet(ConnectivityChange, token);
}

typedef struct {
    Version os, host;
    char family[64], form[64];
} Analytics;

_Static_assert(sizeof(Analytics) == 0x90, "analytics return ABI");

static Analytics *analytics(vs_tracer *iface, Analytics *out) {
    Version os = {10, 0, (uint16_t)(runtime_os >> 32), (uint16_t)runtime_os};
    *out = (Analytics){.os = os, .host = os, .family = "Xbox", .form = "Xbox Series X"};
    return out;
}

static HRESULT get_title_id(vs_tracer *iface, DWORD *out) {
    if (!out) return E_POINTER;
    *out = 0;
    if (!paths_ready() || !title_id) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    *out = title_id;
    VS_INFO("xgameruntime: XGameGetXboxTitleId -> %08lx", (unsigned long)*out);
    return S_OK;
}

/* XSystemDeviceType from the OEM ConsoleMode DWORD that scripts/run.sh writes
 * (VISPOT_CONSOLE=s|x), mapped as the title's own probe maps it, so both
 * agree: 0x60 Series S (Lockhart, 6), 0x64 Series X (Anaconda, 7). */
__declspec(dllexport) uint32_t XSystemGetDeviceType(void) {
    static volatile LONG cached = -1;
    LONG type = cached;
    if (type >= 0) return (uint32_t)type;
    DWORD mode = 0, size = sizeof mode, kind = 0;
    HKEY key;
    type = 1; /* Pc: no ConsoleMode value */
    if (!RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows NT\\CurrentVersion\\OEM", 0,
                       KEY_QUERY_VALUE, &key)) {
        if (!RegQueryValueExW(key, L"ConsoleMode", NULL, &kind, (BYTE *)&mode, &size) && kind == REG_DWORD) {
            switch (mode) {
            case 0x10: case 0x20: case 0x21: case 0x30: case 0x31: type = 2; break; /* XboxOne */
            case 0x40: type = 3; break; /* XboxOneS */
            case 0x50: type = 4; break; /* XboxOneX */
            case 0x58: type = 5; break; /* XboxOneXDevkit */
            case 0x60: type = 6; break; /* XboxScarlettLockhart */
            case 0x64: type = 7; break; /* XboxScarlettAnaconda */
            case 0x68: type = 8; break; /* XboxScarlettDevkit */
            default: type = 0; break;   /* Unknown */
            }
        }
        RegCloseKey(key);
    }
    InterlockedExchange(&cached, type);
    return (uint32_t)type;
}

static bool available(vs_tracer *iface, unsigned feature) {
    switch (feature) {
    case 2:  /* XAsync */
    case 3:  /* XAsyncProvider */
    case 4:  /* XDisplay */
    case 5:  /* XGame */
    case 7:  /* XGameSave */
    case 10: /* XNetworking */
    case 11: /* XPackage */
    case 12: /* XPersistentLocalStorage */
    case 15: /* XSystem */
    case 16: /* XTaskQueue */
    case 17: /* XThread */
    case 18: /* XUser */
        return true;
    default:
        return false;
    }
}

static HRESULT get_sandbox_id(vs_tracer *iface, size_t size, char *out, size_t *used) {
    if (out && size) *out = 0;
    if (used) *used = 0;
    return OFFLINE;
}

static HRESULT get_console_id(vs_tracer *iface, size_t size, char *out, size_t *used) {
    return str_result("00000000.00000000.00000000.00000000.00", size, out, used);
}

static HRESULT get_device_id(vs_tracer *iface, size_t size, char *out, size_t *used) {
    return str_result("00000000000000000000000000000000000000000000", size, out, used);
}

static HRESULT get_package(vs_tracer *iface, size_t size, char *out) {
    if (!paths_ready() || !package_name[0]) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    return str_result(package_name, size, out, NULL);
}

static bool is_packaged(vs_tracer *iface) {
    return paths_ready() && package_name[0];
}

typedef struct {
    const char *identifier;
    Version version;
    uint32_t kind;
    const char *display, *description, *publisher, *store_id;
    bool installing;
    uint32_t index, count;
    bool age_restricted;
    const char *title_id;
} PackageDetails;

typedef bool (*PackageCallback)(void *, const PackageDetails *);

static HRESULT enumerate_packages(vs_tracer *iface, unsigned kind, unsigned scope,
                                  void *context, PackageCallback callback) {
    if (kind > 2 || scope > 2 || !callback) return E_INVALIDARG;
    if (!is_packaged(iface)) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    if (kind == 0) {
        char hex_title[9] = "";
        if (title_id) snprintf(hex_title, sizeof hex_title, "%08lx", (unsigned long)title_id);
        PackageDetails details = {
            .identifier = package_name, .version = package_version,
            .display = display_name, .description = description,
            .publisher = publisher, .store_id = store_id, .count = 1, .title_id = hex_title,
        };
        callback(context, &details);
    }
    VS_INFO("xgameruntime: XPackageEnumeratePackages(%u, %u) -> %u", kind, scope, kind == 0);
    return S_OK;
}

typedef struct {
    Queue *queue;
} InstallationMonitor;

typedef struct {
    uint64_t total, installed, launch;
    bool launchable, completed;
} InstallationProgress;

static HRESULT create_installation_monitor(vs_tracer *iface, const char *identifier,
                                           unsigned selector_count, const void *selectors,
                                           unsigned interval, Queue *queue,
                                           InstallationMonitor **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (!identifier || (selector_count && !selectors)) return E_INVALIDARG;
    if (!is_packaged(iface) || strcmp(identifier, package_name))
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    /* Only the complete, locally installed current package is available. */
    if (selector_count) return E_NOTIMPL;
    InstallationMonitor *monitor = calloc(1, sizeof *monitor);
    if (!monitor) return E_OUTOFMEMORY;
    monitor->queue = queue_retain(queue);
    *out = monitor;
    VS_INFO("xgameruntime: XPackageCreateInstallationMonitor -> local snapshot");
    return S_OK;
}

static void close_installation_monitor(vs_tracer *iface, InstallationMonitor *monitor) {
    if (!monitor) return;
    AcquireSRWLockExclusive(&registration_lock);
    Registration **entry = &registrations;
    while (*entry) {
        if ((*entry)->scope == (uintptr_t)monitor) {
            Registration *found = *entry;
            *entry = found->next;
            queue_release(found->queue);
            free(found);
        } else {
            entry = &(*entry)->next;
        }
    }
    ReleaseSRWLockExclusive(&registration_lock);
    queue_release(monitor->queue);
    free(monitor);
}

static HRESULT register_installation(vs_tracer *iface, InstallationMonitor *monitor,
                                     void *context, const void *callback, uint64_t *token) {
    if (!monitor) return E_HANDLE;
    HRESULT hr = register_quiet((uintptr_t)monitor, monitor->queue, callback, token);
    if (SUCCEEDED(hr)) VS_INFO("xgameruntime: XPackageRegisterInstallationProgressChanged -> token %llu",
                               (unsigned long long)*token);
    return hr;
}

static bool unregister_installation(vs_tracer *iface, InstallationMonitor *monitor,
                                    uint64_t token, bool wait) {
    return monitor && unregister_quiet((uintptr_t)monitor, token);
}

static void installation_progress(vs_tracer *iface, InstallationMonitor *monitor,
                                 InstallationProgress *progress) {
    if (progress)
        *progress = (InstallationProgress){.launchable = monitor != NULL, .completed = monitor != NULL};
}

static unsigned hdr_disabled(vs_tracer *iface, unsigned preference, void *info) {
    VS_INFO("xgameruntime: XDisplayTryEnableHdrMode -> SDR");
    return preference <= 1 ? 2 : 0; /* Disabled or Unknown. */
}

static char mount_handle;

static HRESULT mount_package(vs_tracer *iface, const char *identifier, void **out) {
    if (!identifier || !out) return E_POINTER;
    *out = NULL;
    if (!is_packaged(iface) || strcmp(identifier, package_name))
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    *out = &mount_handle;
    return S_OK;
}

static HRESULT mount_size(vs_tracer *iface, void *handle, size_t *size) {
    if (handle != &mount_handle || !size) return E_INVALIDARG;
    return wide_result(game, 0, NULL, size);
}

static HRESULT mount_path(vs_tracer *iface, void *handle, size_t size, char *out) {
    if (handle != &mount_handle || !out) return E_INVALIDARG;
    return wide_result(game, size, out, NULL);
}

static void mount_close(vs_tracer *iface, void *handle) {}

/* One deterministic offline profile, signed in from process start. The XUID is
 * a fixed local value with a non-Live prefix; it never reaches a network. */
static char local_user;
#define LOCAL_ID 1ull
#define LOCAL_XUID 0x0009000000000001ull
#define GAMERTAG "Player"

/* Logs the first call and every power of two afterwards (verbose runs). */
#define USER_TRACE(t, slot, ...) do { LONG n_ = InterlockedIncrement(&(t)->calls[slot]); \
        if (vs_should_log(n_)) VS_INFO(__VA_ARGS__); } while (0)

bool runtime_is_local_user(const void *user) {
    return user == &local_user;
}
static const char user_add_identity;

static HRESULT add_provider(AsyncOp op, ProviderData *data) {
    switch (op) {
    case AsyncBegin: return async_schedule(data->async, 0);
    case AsyncWork: async_complete(data->async, S_OK, sizeof(void *)); break;
    case AsyncCancel: async_complete(data->async, E_ABORT, 0); break;
    case AsyncResult: *(void **)data->buffer = &local_user; break;
    default: break;
    }
    return S_OK;
}

static HRESULT add_user(vs_tracer *iface, unsigned options, AsyncBlock *block) {
    USER_TRACE(iface, 7, "xgameruntime: XUserAddAsync(options=%#x) -> local user \"" GAMERTAG "\"",
               options);
    if ((options & ~7u) || (options & 3u) == 3u || (options & 5u) == 5u)
        return E_INVALIDARG;
    return async_begin(block, NULL, &user_add_identity, add_provider);
}

static HRESULT add_user_result(vs_tracer *iface, AsyncBlock *block, void **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    HRESULT hr = async_result(block, &user_add_identity, sizeof *out, out, NULL);
    USER_TRACE(iface, 8, "xgameruntime: XUserAddResult -> %#lx %p", (unsigned long)hr, *out);
    return hr;
}

static HRESULT duplicate_user(vs_tracer *iface, void *user, void **out) {
    if (!out) return E_POINTER;
    *out = user == &local_user ? user : NULL;
    USER_TRACE(iface, 3, "xgameruntime: XUserDuplicateHandle(%p)", user);
    return *out ? S_OK : E_HANDLE;
}

static void close_user(vs_tracer *iface, void *user) {}

/* XUserCompare returns an ordering, not an HRESULT. */
static int compare_users(vs_tracer *iface, void *a, void *b) {
    return a == b ? 0 : (uintptr_t)a < (uintptr_t)b ? -1 : 1;
}

static HRESULT user_local_id(vs_tracer *iface, void *user, uint64_t *out) {
    if (!out) return E_POINTER;
    *out = 0;
    if (user != &local_user) return E_HANDLE;
    *out = LOCAL_ID;
    return S_OK;
}

static HRESULT find_local_user(vs_tracer *iface, uint64_t id, void **out) {
    if (!out) return E_POINTER;
    *out = id == LOCAL_ID ? &local_user : NULL;
    return *out ? S_OK : HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
}

static HRESULT find_xuid(vs_tracer *iface, uint64_t id, void **out) {
    if (!out) return E_POINTER;
    *out = id == LOCAL_XUID ? &local_user : NULL;
    return *out ? S_OK : HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
}

static HRESULT user_xuid(vs_tracer *iface, void *user, uint64_t *out) {
    if (!out) return E_POINTER;
    *out = 0;
    if (user != &local_user) return E_HANDLE;
    *out = LOCAL_XUID;
    USER_TRACE(iface, 11, "xgameruntime: XUserGetId -> %#llx", (unsigned long long)*out);
    return S_OK;
}

static HRESULT user_is_guest(vs_tracer *iface, void *user, bool *out) {
    if (!out) return E_POINTER;
    *out = false;
    USER_TRACE(iface, 13, "xgameruntime: XUserGetIsGuest -> false");
    return user == &local_user ? S_OK : E_HANDLE;
}

enum { SignedIn, SigningOut, SignedOut };

static HRESULT user_state(vs_tracer *iface, void *user, unsigned *out) {
    if (!out) return E_POINTER;
    *out = SignedOut;
    if (user != &local_user) return E_HANDLE;
    *out = SignedIn;
    USER_TRACE(iface, 14, "xgameruntime: XUserGetState -> SignedIn");
    return S_OK;
}

enum { AgeUnknown, AgeChild, AgeTeen, AgeAdult };

static HRESULT user_age_group(vs_tracer *iface, void *user, unsigned *out) {
    if (!out) return E_POINTER;
    *out = AgeUnknown;
    if (user != &local_user) return E_HANDLE;
    *out = AgeAdult;
    USER_TRACE(iface, 19, "xgameruntime: XUserGetAgeGroup -> Adult");
    return S_OK;
}

static HRESULT gamertag(vs_tracer *iface, void *user, unsigned component, size_t size,
                       char *out, size_t *used) {
    if (user != &local_user || component > 3) return E_INVALIDARG;
    /* Classic, modern and unique modern forms are the same; no #suffix. */
    HRESULT hr = str_result(component == 2 ? "" : GAMERTAG, size, out, used);
    USER_TRACE(iface, 3, "xgameruntime: XUserGetGamertag(%u) -> %#lx", component, (unsigned long)hr);
    return hr;
}

/* XUserPrivilege values that need no online service or other players. */
static bool offline_privilege(unsigned privilege) {
    switch (privilege) {
    case 196: /* ManageProfilePrivacy */
    case 198: /* GameDvr */
    case 209: /* CloudSavedGames: backed by local storage */
    case 247: /* UserGeneratedContent (local) */
        return true;
    default: /* Multiplayer, parties, sessions, crossplay, communications, social. */
        return false;
    }
}

static HRESULT check_privilege(vs_tracer *iface, void *user, unsigned options,
                               unsigned privilege, bool *allowed, unsigned *reason) {
    if (!allowed) return E_POINTER;
    *allowed = false;
    if (reason) *reason = UINT32_MAX;
    if (user != &local_user) return E_HANDLE;
    *allowed = offline_privilege(privilege);
    if (reason) *reason = *allowed ? 0 /* None */ : 2 /* Restricted */;
    USER_TRACE(iface, 20, "xgameruntime: XUserCheckPrivilege(%u) -> %s", privilege,
               *allowed ? "allowed" : "restricted");
    return S_OK;
}

static HRESULT token_async(vs_tracer *iface, void *user, unsigned options, const char *method,
                           const char *url, size_t count, const void *headers, size_t body_size,
                           const void *body, AsyncBlock *block) {
    return user == &local_user ? OFFLINE : E_HANDLE;
}

static HRESULT token_size(vs_tracer *iface, AsyncBlock *block, size_t *out) {
    if (out) *out = 0;
    return OFFLINE;
}

static HRESULT token_result(vs_tracer *iface, AsyncBlock *block, size_t size,
                            void *buffer, void **out, size_t *used) {
    if (out) *out = NULL;
    if (used) *used = 0;
    return OFFLINE;
}

/* These slots preserve AL, so an HRESULT stub could appear to succeed. */
#define OFFLINE_PREDICATE(slot) \
    static bool offline_predicate_##slot(vs_tracer *t, uint64_t a, uint64_t b, uint64_t c) { \
        VS_LOG_ONCE_PER_POW2(t->calls[slot], \
            "UNIMPL %s!{%s}[%d] caller=%p -> false", t->dll, t->name, slot, \
            __builtin_return_address(0)); \
        return false; \
    }

OFFLINE_PREDICATE(16)
OFFLINE_PREDICATE(22)
OFFLINE_PREDICATE(34)
OFFLINE_PREDICATE(67)
OFFLINE_PREDICATE(69)

#define MATCH(provider, iid) (!strcmp(p, provider) && !strcmp(t->name, iid))

bool install_local(vs_tracer *t, uint64_t os_version) {
    char p[40];
    vs_fmt_guid(&t->provider, p, sizeof p);
    if (MATCH("073b7dcb-1fcf-4030-94be-e3c9eb623428", "073b7dcb-1fcf-4030-94be-e3c9eb623428")) {
        install_queue(t);
        install_async(t);
        t->slots[27] = set_thread;
        t->slots[28] = get_thread;
        t->slots[29] = assert_thread;
    } else if (MATCH("01acd177-91f9-4763-a38e-ccbb55ce32e0", "01acd177-91f9-4763-a38e-ccbb55ce32e0")) {
        t->slots[3] = duplicate_user;
        t->slots[4] = close_user;
        t->slots[5] = compare_users;
        t->slots[7] = add_user;
        t->slots[8] = add_user_result;
        t->slots[9] = user_local_id;
        t->slots[10] = find_local_user;
        t->slots[11] = user_xuid;
        t->slots[12] = find_xuid;
        t->slots[13] = user_is_guest;
        t->slots[14] = user_state;
        t->slots[19] = user_age_group;
        t->slots[20] = check_privilege;
        t->slots[23] = token_async;
        t->slots[24] = token_size;
        t->slots[25] = token_result;
        t->slots[33] = register_user;
        t->slots[34] = unregister_user;
    } else if (MATCH("01acd177-91f9-4763-a38e-ccbb55ce32e0", "cef4fac0-7676-4a94-a119-4c43f9eb5b74")) {
        t->slots[3] = gamertag;
    } else if (MATCH("f4faf4d4-2d04-4fce-b3e0-474a713a3e84", "41a4e10c-5a7e-41d9-8c37-37bde62a07d6")) {
        t->slots[3] = pls_size;
        t->slots[4] = pls_path;
        t->slots[5] = pls_space;
    } else if (MATCH("973a344e-24bf-4d0f-8457-56c534892b29", "2549f142-6419-4a06-97b5-931aab7c2f34")) {
        t->slots[3] = get_title_id;
    } else if (MATCH("b884675d-b738-4a9c-815d-9a9a1e0c6c9b", "b884675d-b738-4a9c-815d-9a9a1e0c6c9b")) {
        runtime_os = os_version;
        t->slots[3] = analytics;
    } else if (MATCH("e349bd1a-fc20-4e40-b99c-4178cc6b409f", "1861cf2e-e18b-4834-a9f5-b4a4e6efb4cf")) {
        t->slots[3] = get_console_id;
        t->slots[4] = get_sandbox_id;
        t->slots[5] = get_device_id;
    } else if (MATCH("37e56907-2f10-41e8-b72f-36edb185331a", "bf2346b2-39af-4658-b5ea-44713c7e83b3")) {
        t->slots[15] = connectivity;
        t->slots[16] = register_connectivity;
        t->slots[17] = unregister_connectivity;
    } else if (MATCH("af406016-e850-4aa8-a88d-2f3dcb9dac7e", "0b9d556e-ab70-43f4-baa0-9999ac4cb040")) {
        t->slots[3] = get_package;
        t->slots[4] = is_packaged;
        t->slots[5] = create_installation_monitor;
        t->slots[6] = close_installation_monitor;
        t->slots[7] = installation_progress;
        t->slots[9] = register_installation;
        t->slots[10] = unregister_installation;
        t->slots[17] = mount_package;
        t->slots[24] = mount_size;
        t->slots[25] = mount_path;
        t->slots[26] = mount_close;
        t->slots[34] = offline_predicate_34;
        t->slots[39] = enumerate_packages;
    } else if (MATCH("03f0fe74-fdd9-4e5c-b630-f9339c47acc5", "35f07670-706e-4bfb-9476-090798c5ebf3")) {
        t->slots[4] = hdr_disabled;
    } else if (MATCH("8836fe87-edb9-4fe3-8dad-05f0d2cd5b40", "8836fe87-edb9-4fe3-8dad-05f0d2cd5b40")) {
        t->slots[3] = available;
    } else if (MATCH("704c3f58-e629-4cc2-b197-30511b996fe2", "1bfff3af-f14a-40a3-8e35-9ada906593f9")) {
        install_saves(t);
    } else if (MATCH("0dd112ac-7c24-448c-b92b-3960fb5bd30c", "b09d803c-2414-4a05-82c6-66dfdc9e9a44")) {
        t->slots[16] = offline_predicate_16;
        t->slots[22] = offline_predicate_22;
        t->slots[67] = offline_predicate_67;
        t->slots[69] = offline_predicate_69;
    } else {
        return false;
    }
    return true;
}
