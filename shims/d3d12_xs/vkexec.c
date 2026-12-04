/* d3d12_xs RDNA2 compute executor (MIT OR Apache-2.0), clean-room.
 * See vkexec.h and analysis/rdna2-translator.md ("In-title execution").
 *
 * - Interop: vkd3d-proton's ID3D12DXVKInteropDevice1 (QueryInterface on the
 *   backend device). Only the interface IDs and vtable order are used (no
 *   vkd3d-proton header is included). Vulkan is called through vulkan-1.dll
 *   (Wine's winevulkan) on vkd3d-proton's own VkDevice.
 * - Translation: vispot_rdna2.dll (cache-first, .cache/shaders). Shader bytes
 *   are only passed in memory; nothing but the derived SPIR-V cache is written.
 * - Descriptors: every shader-visible CBV_SRV_UAV shadow heap gets an "AMD
 *   slot" mirror (32 B per slot, same index): buffer views hold a raw V# whose
 *   base is the backend GPU VA (vkd3d-proton VAs are Vulkan buffer device
 *   addresses; verified at first use), and image views are written into a
 *   bindless descriptor set (abi.rs set 0) at the slot index. Mirrors are
 *   materialised on the first translated dispatch that references the heap.
 * - Dispatch: recorded into the backend list's VkCommandBuffer between
 *   BeginVkCommandBufferInterop / EndVkCommandBufferInterop, which make
 *   vkd3d-proton end any render pass and re-emit its own state afterwards.
 */
#define COBJMACROS
#define VK_NO_PROTOTYPES
#include "vispot_shim.h"
#include <d3d12.h>
#include <vulkan/vulkan.h>
#include "vs_xobj.h"
#include "d3d12_xs_internal.h"
#include "vkexec.h"
#include "pso_stream.h"
#include "native_gfx.h"
#include "pipeline_cache.h"

#define SLOT 32u
#define MAX_ROOT 64u
/* Safety ceiling on per-PSO binding-record allocations (corrupt header guard);
 * the actual limit is g.max_bindings, queried from Vulkan device limits. */
#define MAX_BINDINGS_CAP 65536u

/* ---- vispot_rdna2.dll C ABI (crates/vispot-rdna2-capi) ------------------ */
#define VR2_ABI 12u
/* abi.rs ABI 6: compute table-window size at PC_TABLE_BYTES (pc[23]) and the
 * bindless resource-heap SGPR reported as VR2_BIND_RESOURCE_HEAP.
 * abi.rs ABI 4: push constants, compute sampler heap (set 2), sampler window.
 * ABI 5: graphics sampler window in 16-byte slots, graphics sampler-heap
 * records, vr2_table_bytes (raw descriptor-table copy sizes).
 * ABI 9: 2-dword root descriptor backing sizes at PC_ROOT_SIZES (pc[24..32]).
 * ABI 10: thread-count dispatch limits at PC_THREAD_LIMIT (pc[32..35], 0 =
 * unbounded); vr2_info.group_size is the console group size. */
#define PC_BYTES 152u
#define PC_VA_MAP_WORD 36u
#define PC_THREAD_LIMIT_WORD 32u
#define PC_WORDS (PC_BYTES / 4)
#define SAMPLER_SLOT 16u
#define SAMPLER_HEAP_SLOTS 2048u
#define BINDLESS_IMAGE_CAP (1u << 19) /* abi.rs BINDLESS_IMAGE_CAP */
enum { VR2_OK = 0, VR2_NOT_ACCC = 1, VR2_PARSE_ERROR = 2, VR2_UNSUPPORTED = 3 };
enum { VR2_BIND_SRV_TABLE, VR2_BIND_UAV_TABLE, VR2_BIND_ROOT_CBV, VR2_BIND_STATIC_SAMPLER, VR2_BIND_OTHER,
       VR2_BIND_CBV_TABLE, VR2_BIND_ROOT_VSHARP, VR2_BIND_SAMPLER_TABLE, VR2_BIND_SAMPLER_HEAP,
       VR2_BIND_RESOURCE_HEAP /* ABI 6 */ };
typedef struct vr2_module vr2_module;
typedef struct {
    uint32_t local_size[3], subgroup_size, wave_size, lanes_per_invocation, lds_bytes, user_sgprs, nbindings,
        nsamplers, from_cache, fourcc[8];
    uint32_t group_size[3]; /* ABI 10 */
    uint32_t uses_title_va_map; /* ABI 11 */
} vr2_info;
typedef struct {
    uint32_t kind, user_sgpr, root_param, reg, table_byte_offset, dimension;
} vr2_binding;
static struct {
    uint32_t (*abi_version)(void);
    uint32_t (*emitter_revision)(void);
    const char *(*last_error)(void);
    int (*translate)(const void *, size_t, int, const char *, vr2_module **);
    int (*translate_parts)(const void *, size_t, const void *, size_t, const void *, size_t, const void *, size_t,
                           int, const char *, vr2_module **);
    int (*sampler)(const vr2_module *, uint32_t, uint32_t *);
    int (*native_compute_desc)(const uint64_t *, size_t, uint64_t *);
    void (*info)(const vr2_module *, vr2_info *);
    const uint32_t *(*words)(const vr2_module *, size_t *);
    int (*binding)(const vr2_module *, uint32_t, vr2_binding *);
    uint32_t (*table_bytes)(const vr2_module *, uint32_t);
    void (*free)(vr2_module *);
} vr2;

/* ---- vkd3d-proton interop (interface IDs + vtable order only) ----------- */
static const GUID IID_DXVKInteropDevice1 = {0x902d8115, 0x59eb, 0x4406, {0x95, 0x18, 0xfe, 0x00, 0xf9, 0x91, 0xee, 0x65}};
enum { IOP_GET_DEVICE_FEATURES = 6, IOP_GET_VULKAN_HANDLES = 7, IOP_GET_IMAGE_LAYOUT = 9,
       IOP_GET_RESOURCE_INFO1 = 13, IOP_BEGIN_CB = 16, IOP_END_CB = 17 };
typedef HRESULT(WINAPI *PFN_IopFeatures)(void *, const VkPhysicalDeviceFeatures2 **);
typedef HRESULT(WINAPI *PFN_IopHandles)(void *, VkInstance *, VkPhysicalDevice *, VkDevice *);
typedef void(WINAPI *PFN_IopLayout)(void *, ID3D12Resource *, D3D12_RESOURCE_STATES, VkImageLayout *);
typedef HRESULT(WINAPI *PFN_IopResInfo1)(void *, ID3D12Resource *, UINT64 *, UINT64 *, VkFormat *);
typedef HRESULT(WINAPI *PFN_IopBegin)(void *, ID3D12CommandList *, VkCommandBuffer *);
typedef HRESULT(WINAPI *PFN_IopEnd)(void *, ID3D12CommandList *);
#define IOP(T, slot) ((T)(*(void ***)g.interop)[slot])

/* ---- global state ------------------------------------------------------- */
#define VK_DEVICE_FNS(X)                                                                                        \
    X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) \
    X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) X(vkCreateComputePipelines) X(vkDestroyPipeline)       \
    X(vkCreatePipelineCache) X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) X(vkAllocateDescriptorSets)   \
    X(vkUpdateDescriptorSets) X(vkCreateImageView) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets)              \
    X(vkCmdPushConstants) X(vkCmdDispatch) X(vkCmdPipelineBarrier) X(vkGetBufferDeviceAddress)                  \
    X(vkCreateSampler) X(vkGetPipelineCacheData) X(vkDestroyPipelineCache) X(vkCmdDispatchIndirect)
#define DECL_FN(f) PFN_##f f;
static struct {
    int ok;
    ID3D12Device *dev;
    void *interop;
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice vk;
    PFN_vkGetPhysicalDeviceProperties2 vkGetPhysicalDeviceProperties2;
    PFN_vkGetPhysicalDeviceMemoryProperties2 vkGetPhysicalDeviceMemoryProperties2;
    VK_DEVICE_FNS(DECL_FN)
    /* VK_EXT_conditional_rendering (optional; enabled by vkd3d-proton when
     * supported): ExecuteIndirect count buffers of single-command dispatches. */
    PFN_vkCmdBeginConditionalRenderingEXT vkCmdBeginConditionalRenderingEXT;
    PFN_vkCmdEndConditionalRenderingEXT vkCmdEndConditionalRenderingEXT;
    int ftz32, subgroup_ctl, full_subgroups, pipeline_cache_control;
    uint32_t vspv_flags;
    uint32_t subgroup_size, max_images, max_bindings, max_static_samplers, max_sampler_heap;
    UINT inc;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    /* abi.rs ABI 4: sampler heap set 2 (sdsl), an empty set 1 and
     * {dsl, empty, sdsl} for pipelines without static samplers. */
    VkDescriptorSetLayout sdsl, empty_dsl;
    VkPipelineLayout layout_sh;
    VkSampler default_sampler;
    pstore_driver_id drv_id;
    uint32_t emitter_rev;
    char cache_dir[1024];
    vkx_heap *null_heap;
    int va_checked;
} g;

static volatile LONG n_translated, n_placeholder, n_dispatched, n_skipped;

/* ---- views (indexed by descriptors.c view id; chunked, never moves) ----- */
typedef struct {
    uint32_t w[8];               /* AMD slot image (V# for buffer views) */
    VkImageView view[3];         /* abi.rs bindings 0 sampled, 1 storage, 2 storage r32ui */
    VkImageLayout layout[3];
    uint32_t image_class, image, structured_stride;
    VkSampler sampler; /* sampler views (compute sampler heap, ABI 4) */
    uint64_t title_va; /* CBVs: the title's BufferLocation (diagnostics: VISPOT_CS_PROBE) */
    const uint8_t *cpu; /* buffer SRV/UAV: CPU bytes of the view's first element, if mappable (VISPOT_CS_PROBE) */
} vview;
#define VCHUNK 65536u
static vview *vchunk[65536];
static SRWLOCK vlock = SRWLOCK_INIT;

static vview *view_get(uint32_t id, int create) {
    uint32_t c = id / VCHUNK;
    if (c >= sizeof vchunk / sizeof vchunk[0]) return NULL;
    vview *p = vchunk[c];
    if (!p && create) {
        AcquireSRWLockExclusive(&vlock);
        if (!vchunk[c])
            vchunk[c] = VirtualAlloc(NULL, VCHUNK * sizeof(vview), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        p = vchunk[c];
        ReleaseSRWLockExclusive(&vlock);
    }
    return p ? &p[id % VCHUNK] : NULL;
}

/* ---- heaps --------------------------------------------------------------- */
struct vkx_heap {
    uint64_t gpu_start;
    uint32_t n;
    uint32_t *slot_id; /* view id per slot */
    SRWLOCK lk;
    int live, failed, sampler;
    ID3D12Resource *gfx_mirror;
    uint32_t *gfx_map;
    uint64_t gfx_va;
    volatile LONG gfx_ring_next; /* per-draw data after the n heap slots (resource heaps) */
    volatile LONG64 gfx_wrap_ms, ring_wrap_ms; /* last wrap of each raw-table ring */
    ID3D12Resource *mirror;
    uint8_t *map;
    uint64_t mirror_va;
    VkDescriptorPool pool;
    VkDescriptorSet set;
    volatile LONG ring_next;     /* compute raw-table ring after the n mirror slots */
    SRWLOCK raw_lk;              /* raw-table image indices (top of the image arrays) */
    uint32_t raw_used;
    struct { uint32_t id, index; } raw_img[4096];
};
static vkx_heap *heaps[1024];
static volatile LONG nheaps;
static volatile LONG64 heap_va_gen;

static vkx_heap *heap_for(uint64_t gpu) {
    LONG n = nheaps;
    for (LONG i = 0; i < n; i++) {
        vkx_heap *h = heaps[i];
        if (h && !h->sampler && h != g.null_heap && gpu >= h->gpu_start && gpu < h->gpu_start + (uint64_t)h->n * g.inc) return h;
    }
    return NULL;
}

/* ---- per-list root state (open-addressing map keyed by list object) ----- */
typedef struct vpso vpso;
typedef struct va_submission {
    ID3D12Resource *cell, *table, *debug;
    struct { uint32_t count, bytes; uint64_t va; } *debug_map;
    mem_va_snapshot snapshot;
    struct va_submission *next;
} va_submission;
typedef struct {
    void *list;
    vpso *pso;
    vpso **recorded_psos;
    size_t nrecorded_psos, recorded_pso_cap;
    ID3D12Resource *va_cell;
    uint64_t *va_cell_map;
    BOOL builder_va_recorded;
    va_submission *va_pending; /* prepared immediately before queue submission */
    uint64_t table[MAX_ROOT], cbv[MAX_ROOT], cbv_title[MAX_ROOT];
    ID3D12RootSignature *gfx_root;
    gfx_hybrid gfx;
    vkx_heap *gfx_heaps[2];
    /* bytes: backend memory behind a root CBV/SRV/UAV VA (0 = unknown; abi.rs ABI 8) */
    struct { uint64_t value, written, bytes; uint32_t words[64]; unsigned type; } gfx_args[MAX_ROOT];
    int gfx_active;
    /* Compute root 32-bit constants (SetComputeRoot32BitConstant(s)) and
     * whether each root parameter last received constants (vs a root VA). */
    uint32_t cs_words[MAX_ROOT][64];
    uint8_t cs_constants[MAX_ROOT];
    /* Raw descriptor tables this recording reads, translated when the list
     * is executed (vkx_list_submit), not when it is recorded. */
    struct raw_pend *pend;
    uint32_t npend, pend_cap;
    /* VISPOT_CS_PROBE: probed slots, logged again at submit. */
    struct probe_later *probes[32];
    uint32_t nprobes;
} lstate;
static lstate **lmap;
static uint32_t lcap, lcount;
static SRWLOCK llock = SRWLOCK_INIT;

static uint32_t lhash(void *p, uint32_t cap) { return (uint32_t)(((uintptr_t)p >> 4) * 0x9e3779b1u) & (cap - 1); }

static lstate *list_state(void *list, int create) {
    AcquireSRWLockShared(&llock);
    lstate *found = NULL;
    for (uint32_t i = lcap ? lhash(list, lcap) : 0, k = 0; k < lcap; k++, i = (i + 1) & (lcap - 1)) {
        if (!lmap[i]) break;
        if (lmap[i]->list == list) { found = lmap[i]; break; }
    }
    ReleaseSRWLockShared(&llock);
    if (found || !create) return found;
    lstate *s = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *s);
    if (!s) return NULL;
    s->list = list;
    AcquireSRWLockExclusive(&llock);
    if ((lcount + 1) * 2 > lcap) {
        uint32_t cap = lcap ? lcap * 2 : 256;
        lstate **m = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, cap * sizeof *m);
        if (!m) { ReleaseSRWLockExclusive(&llock); HeapFree(GetProcessHeap(), 0, s); return NULL; }
        for (uint32_t i = 0; i < lcap; i++)
            if (lmap[i]) {
                uint32_t j = lhash(lmap[i]->list, cap);
                while (m[j]) j = (j + 1) & (cap - 1);
                m[j] = lmap[i];
            }
        HeapFree(GetProcessHeap(), 0, lmap);
        lmap = m;
        lcap = cap;
    }
    uint32_t j = lhash(list, lcap);
    while (lmap[j] && lmap[j]->list != list) j = (j + 1) & (lcap - 1);
    if (lmap[j]) { HeapFree(GetProcessHeap(), 0, s); s = lmap[j]; }
    else { lmap[j] = s; lcount++; }
    ReleaseSRWLockExclusive(&llock);
    return s;
}


/* Pipeline caches on the backend's VkDevice for pipeline_cache.c (per-pipeline
 * store of backend mesh PSOs and RDNA2 compute PSOs). Handles travel as
 * uint64_t. The legacy monolithic vkexec.pcache (which grew past 1.4 GiB and
 * still missed giant modules on NVIDIA) is retired in favor of the per-pipeline
 * compute store (<VKD3D_SHADER_CACHE_PATH>/compute-store/<key>.vkpc). */
int vkx_pipeline_cache_header_valid(const void *data, size_t len) {
    VkPipelineCacheHeaderVersionOne header;
    if (len < sizeof header) return 0;
    memcpy(&header, data, sizeof header);
    return header.headerSize == sizeof header &&
           header.headerVersion == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
           header.vendorID == g.drv_id.vendor_id && header.deviceID == g.drv_id.device_id &&
           !memcmp(header.pipelineCacheUUID, g.drv_id.cache_uuid, sizeof header.pipelineCacheUUID);
}

int vkx_pipeline_cache_create(const void *data, size_t len, uint64_t *cache) {
    *cache = 0;
    if (!g.vk || !g.vkCreatePipelineCache || !g.vkDestroyPipelineCache || !g.vkGetPipelineCacheData) return 0;
    if (data && !vkx_pipeline_cache_header_valid(data, len)) return 0;
    VkPipelineCacheCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
                                    .initialDataSize = data ? len : 0, .pInitialData = data};
    VkPipelineCache c = VK_NULL_HANDLE;
    if (g.vkCreatePipelineCache(g.vk, &ci, NULL, &c) != VK_SUCCESS) return 0;
    *cache = (uint64_t)c;
    return 1;
}
/* Serialize directly into the temporary file's pages. Publish the file only
 * after the driver has produced a complete cache blob and the view is gone. */
size_t vkx_pipeline_cache_store(uint64_t handle, const char *path) {
    VkPipelineCache cache = (VkPipelineCache)handle;
    size_t size = 0;
    if (!cache || g.vkGetPipelineCacheData(g.vk, cache, &size, NULL) != VK_SUCCESS ||
        !size || size >= (1ull << 31)) return 0;
    char tmp[1140];
    snprintf(tmp, sizeof tmp, "%s.%lx.%lx.tmp", path, (unsigned long)GetCurrentProcessId(),
             (unsigned long)GetCurrentThreadId());
    HANDLE file = CreateFileA(tmp, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return 0;

    size_t got = size;
    BOOL ok = FALSE;
    HANDLE mapping = CreateFileMappingA(file, NULL, PAGE_READWRITE, 0, (DWORD)size, NULL);
    if (mapping) {
        void *data = MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, size);
        if (data) {
            ok = g.vkGetPipelineCacheData(g.vk, cache, &got, data) == VK_SUCCESS && got > 0 && got <= size;
            UnmapViewOfFile(data);
        }
        CloseHandle(mapping);
    }
    if (ok && got != size) {
        LARGE_INTEGER end = {.QuadPart = (LONGLONG)got};
        ok = SetFilePointerEx(file, end, NULL, FILE_BEGIN) && SetEndOfFile(file);
    }
    CloseHandle(file);
    if (ok && MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) return got;
    DeleteFileA(tmp);
    return 0;
}

void *vkx_pipeline_cache_data(uint64_t cache, size_t *len) {
    *len = 0;
    size_t n = 0;
    if (!cache || g.vkGetPipelineCacheData(g.vk, (VkPipelineCache)cache, &n, NULL) != VK_SUCCESS || !n) return NULL;
    void *data = HeapAlloc(GetProcessHeap(), 0, n);
    if (data && g.vkGetPipelineCacheData(g.vk, (VkPipelineCache)cache, &n, data) == VK_SUCCESS) {
        *len = n;
        return data;
    }
    if (data) HeapFree(GetProcessHeap(), 0, data);
    return NULL;
}
void vkx_pipeline_cache_destroy(uint64_t cache) {
    if (cache) g.vkDestroyPipelineCache(g.vk, (VkPipelineCache)cache, NULL);
}

/* ---- init ---------------------------------------------------------------- */
static void cache_dir_init(void) {
    char v[900];
    DWORD n = GetEnvironmentVariableA("VISPOT_SHADER_CACHE", v, sizeof v);
    if (n && n < sizeof v) { snprintf(g.cache_dir, sizeof g.cache_dir, "%s", v); return; }
    /* Launcher sets VKD3D_SHADER_CACHE_PATH=<repo>/.cache/pipelines (Unix path):
     * the SPIR-V cache is its sibling .cache/shaders, reached through Z:. */
    n = GetEnvironmentVariableA("VKD3D_SHADER_CACHE_PATH", v, sizeof v);
    if (!n || n >= sizeof v) { g.cache_dir[0] = 0; return; }
    char *slash = strrchr(v, '/');
    if (slash) *slash = 0;
    snprintf(g.cache_dir, sizeof g.cache_dir, "%s%s/shaders", v[0] == '/' ? "Z:" : "", v);
    for (char *p = g.cache_dir; *p; p++) if (*p == '/') *p = '\\';
}

static int load_vr2(void) {
    HMODULE m = LoadLibraryA("vispot_rdna2.dll");
    if (!m) { vs_log("d3d12_xs: RDNA2 executor: vispot_rdna2.dll not found (%lu)", GetLastError()); return 0; }
#define LOAD(field, name) if (!(*(void **)&vr2.field = (void *)GetProcAddress(m, name))) return 0;
    LOAD(abi_version, "vr2_abi_version") LOAD(last_error, "vr2_last_error") LOAD(translate, "vr2_translate")
    LOAD(info, "vr2_info") LOAD(words, "vr2_words") LOAD(binding, "vr2_binding") LOAD(free, "vr2_free")
    LOAD(translate_parts, "vr2_translate_parts") LOAD(sampler, "vr2_sampler")
    LOAD(native_compute_desc, "vr2_native_compute_desc") LOAD(table_bytes, "vr2_table_bytes")
#undef LOAD
    *(void **)&vr2.emitter_revision = (void *)GetProcAddress(m, "vr2_emitter_revision");
    if (vr2.abi_version() != VR2_ABI) {
        vs_log("d3d12_xs: RDNA2 executor: vispot_rdna2.dll translator ABI %u, expected %u", vr2.abi_version(), VR2_ABI);
        return 0;
    }
    g.emitter_rev = vr2.emitter_revision ? vr2.emitter_revision() : 0;
    return 1;
}

/* Walks the enabled-feature chain vkd3d-proton created its device with. */
static void scan_features(const VkPhysicalDeviceFeatures2 *f, int *uab, int *bda) {
    *uab = *bda = 0;
    for (const VkBaseInStructure *s = f ? (const VkBaseInStructure *)f->pNext : NULL; s; s = s->pNext) {
        switch ((int)s->sType) {
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES: {
            const VkPhysicalDeviceVulkan13Features *v = (const void *)s;
            g.subgroup_ctl |= !!v->subgroupSizeControl;
            g.full_subgroups |= !!v->computeFullSubgroups;
            g.pipeline_cache_control |= !!v->pipelineCreationCacheControl;
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES: {
            const VkPhysicalDevicePipelineCreationCacheControlFeatures *v = (const void *)s;
            g.pipeline_cache_control |= !!v->pipelineCreationCacheControl;
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES: {
            const VkPhysicalDeviceSubgroupSizeControlFeatures *v = (const void *)s;
            g.subgroup_ctl |= !!v->subgroupSizeControl;
            g.full_subgroups |= !!v->computeFullSubgroups;
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES: {
            const VkPhysicalDeviceVulkan12Features *v = (const void *)s;
            *uab |= v->descriptorBindingPartiallyBound && v->descriptorBindingSampledImageUpdateAfterBind &&
                    v->descriptorBindingStorageImageUpdateAfterBind && v->runtimeDescriptorArray;
            *bda |= !!v->bufferDeviceAddress;
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES: {
            const VkPhysicalDeviceDescriptorIndexingFeatures *v = (const void *)s;
            *uab |= v->descriptorBindingPartiallyBound && v->descriptorBindingSampledImageUpdateAfterBind &&
                    v->descriptorBindingStorageImageUpdateAfterBind && v->runtimeDescriptorArray;
            break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES: {
            *bda |= !!((const VkPhysicalDeviceBufferDeviceAddressFeatures *)(const void *)s)->bufferDeviceAddress;
            break;
        }
        default: break;
        }
    }
}

/* Mirror the pinned vkd3d legacy root-layout policy using Vulkan driver IDs. */
static uint32_t vspv_layout(const VkPhysicalDeviceVulkan12Properties *p12,
                            const VkPhysicalDeviceFeatures2 *features) {
    int descriptor_buffer = 0, uniform_uab = 0;
    for (const VkBaseInStructure *s = features ? (const void *)features->pNext : NULL; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT)
            descriptor_buffer = ((const VkPhysicalDeviceDescriptorBufferFeaturesEXT *)s)->descriptorBuffer;
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
            const VkPhysicalDeviceVulkan12Features *v = (const void *)s;
            uniform_uab = v->descriptorBindingUniformBufferUpdateAfterBind && v->shaderUniformBufferArrayNonUniformIndexing;
        }
    }
    const VkDriverId driver = p12->driverID;
    const int push_cbv = driver == VK_DRIVER_ID_NVIDIA_PROPRIETARY || driver == VK_DRIVER_ID_MESA_NVK ||
        driver == VK_DRIVER_ID_QUALCOMM_PROPRIETARY || driver == VK_DRIVER_ID_MESA_TURNIP;
    char config[1024];
    DWORD n = GetEnvironmentVariableA("VKD3D_CONFIG", config, sizeof config);
    const int force_raw = n && n < sizeof config && strstr(config, "force_raw_va_cbv");
    const int raw_cbv = force_raw || !push_cbv;
    const int table_cbv_ssbo = !descriptor_buffer && (!uniform_uab ||
        p12->maxPerStageDescriptorUpdateAfterBindUniformBuffers < D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_2);
    return (p12->shaderDenormFlushToZeroFloat32 ? 1u : 0u) | (raw_cbv ? 2u : 0u) | (table_cbv_ssbo ? 4u : 0u) | 8u;
}

uint32_t vkx_vspv_flags(void) {
    return g.vspv_flags;
}

static uint32_t umin(uint32_t a, uint32_t b) { return a < b ? a : b; }

static void crumbs_init(void);
static void addr_check_init(void);
static void addr_check_refresh(void);
static void addr_check_poll(void);
static uint64_t addr_check_va(void);
void vkx_init(void *real_device) {
    char v[8];
    if (GetEnvironmentVariableA("VISPOT_RDNA2", v, sizeof v) == 1 && v[0] == '0') {
        vs_log("d3d12_xs: RDNA2 executor disabled (VISPOT_RDNA2=0)");
        return;
    }
    g.dev = real_device;
    g.inc = ID3D12Device_GetDescriptorHandleIncrementSize(g.dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (FAILED(ID3D12Device_QueryInterface(g.dev, &IID_DXVKInteropDevice1, &g.interop))) {
        vs_log("d3d12_xs: RDNA2 executor: backend has no ID3D12DXVKInteropDevice1 (needs vkd3d-proton >= 2.13)");
        return;
    }
    if (FAILED(IOP(PFN_IopHandles, IOP_GET_VULKAN_HANDLES)(g.interop, &g.inst, &g.phys, &g.vk)) || !g.vk) {
        vs_log("d3d12_xs: RDNA2 executor: GetVulkanHandles failed");
        return;
    }
    HMODULE vkm = GetModuleHandleA("vulkan-1.dll");
    if (!vkm) vkm = LoadLibraryA("vulkan-1.dll");
    PFN_vkGetInstanceProcAddr gipa = vkm ? (PFN_vkGetInstanceProcAddr)(void *)GetProcAddress(vkm, "vkGetInstanceProcAddr") : NULL;
    PFN_vkGetDeviceProcAddr gdpa = gipa ? (PFN_vkGetDeviceProcAddr)(void *)gipa(g.inst, "vkGetDeviceProcAddr") : NULL;
    if (!gdpa) { vs_log("d3d12_xs: RDNA2 executor: vulkan-1.dll entry points unavailable"); return; }
    g.vkGetPhysicalDeviceMemoryProperties2 = (void *)gipa(g.inst, "vkGetPhysicalDeviceMemoryProperties2");
    g.vkGetPhysicalDeviceProperties2 = (PFN_vkGetPhysicalDeviceProperties2)(void *)gipa(g.inst, "vkGetPhysicalDeviceProperties2");
#define LOAD_FN(f) if (!(g.f = (PFN_##f)(void *)gdpa(g.vk, #f))) { vs_log("d3d12_xs: RDNA2 executor: no " #f); return; }
    VK_DEVICE_FNS(LOAD_FN)
#undef LOAD_FN
    g.vkCmdBeginConditionalRenderingEXT =
        (PFN_vkCmdBeginConditionalRenderingEXT)(void *)gdpa(g.vk, "vkCmdBeginConditionalRenderingEXT");
    g.vkCmdEndConditionalRenderingEXT =
        (PFN_vkCmdEndConditionalRenderingEXT)(void *)gdpa(g.vk, "vkCmdEndConditionalRenderingEXT");
    if (!g.vkCmdEndConditionalRenderingEXT) g.vkCmdBeginConditionalRenderingEXT = NULL;
    if (!g.vkGetPhysicalDeviceProperties2) return;
    VkPhysicalDeviceVulkan13Properties p13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES};
    VkPhysicalDeviceVulkan12Properties p12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES, .pNext = &p13};
    VkPhysicalDeviceVulkan11Properties p11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES, .pNext = &p12};
    VkPhysicalDeviceProperties2 p = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p11};
    g.vkGetPhysicalDeviceProperties2(g.phys, &p);
    g.drv_id.vendor_id = p.properties.vendorID;
    g.drv_id.device_id = p.properties.deviceID;
    g.drv_id.driver_version = p.properties.driverVersion;
    memcpy(g.drv_id.cache_uuid, p.properties.pipelineCacheUUID, sizeof g.drv_id.cache_uuid);
    const VkPhysicalDeviceFeatures2 *feat = NULL;
    IOP(PFN_IopFeatures, IOP_GET_DEVICE_FEATURES)(g.interop, &feat);
    g.vspv_flags = p11.subgroupSize == 32 ? vspv_layout(&p12, feat) : 0;
    int uab = 0, bda = 0;
    scan_features(feat, &uab, &bda);
    if (!(p13.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT)) g.subgroup_ctl = 0;
    g.subgroup_size = p11.subgroupSize;
    g.ftz32 = !!p12.shaderDenormFlushToZeroFloat32;
    /* Bindless image arrays: as large as the device allows, capped at the
     * desktop D3D12 shader-visible heap size (the shadow heaps' own limit). */
    g.max_images = umin(umin(p12.maxDescriptorSetUpdateAfterBindSampledImages,
                             p12.maxDescriptorSetUpdateAfterBindStorageImages / 2),
                        umin(umin(p12.maxPerStageDescriptorUpdateAfterBindSampledImages,
                                  p12.maxPerStageDescriptorUpdateAfterBindStorageImages / 2),
                             umin((p12.maxPerStageUpdateAfterBindResources - 1) / 3, 1000000u)));
    /* abi.rs BINDLESS_IMAGE_CAP: translated code clamps image indices to the
     * cap, so the arrays must hold exactly that many elements to make every
     * clamped index valid. */
    if (g.max_images > BINDLESS_IMAGE_CAP) g.max_images = BINDLESS_IMAGE_CAP;
    if (g.max_images < BINDLESS_IMAGE_CAP)
        vs_log("d3d12_xs: RDNA2 executor: device allows %u bindless images, below the translator cap %u: an out-of-range "
               "index can still reach past the arrays", g.max_images, BINDLESS_IMAGE_CAP);
    {
        uint32_t res_lim = p12.maxPerStageUpdateAfterBindResources ? p12.maxPerStageUpdateAfterBindResources
                                                                   : p.properties.limits.maxPerStageResources;
        g.max_bindings = umin(res_lim, MAX_BINDINGS_CAP);
        uint32_t smp_lim = umin(p.properties.limits.maxPerStageDescriptorSamplers,
                                p.properties.limits.maxDescriptorSetSamplers);
        if (p.properties.limits.maxSamplerAllocationCount)
            smp_lim = umin(smp_lim, p.properties.limits.maxSamplerAllocationCount);
        g.max_static_samplers = umin(smp_lim, 4096u);
        uint32_t uab_smp = umin(p12.maxDescriptorSetUpdateAfterBindSamplers,
                                p12.maxPerStageDescriptorUpdateAfterBindSamplers);
        g.max_sampler_heap = umin(uab_smp ? uab_smp : SAMPLER_HEAP_SLOTS, SAMPLER_HEAP_SLOTS);
    }
    vs_log("d3d12_xs: RDNA2 executor: VkDevice %p (%s), subgroup %u (control %d, full %d), ftz32 %d, "
           "update-after-bind %d, BDA %d, bindless images %u, max bindings %u, static samplers %u, sampler heap %u, "
           "CBV/SRV/UAV increment %u, pipeline cache control %d",
           (void *)g.vk, p.properties.deviceName, g.subgroup_size, g.subgroup_ctl, g.full_subgroups, g.ftz32, uab,
           bda, g.max_images, g.max_bindings, g.max_static_samplers, g.max_sampler_heap, g.inc, g.pipeline_cache_control);
    if (!uab || !bda || !g.max_images) { vs_log("d3d12_xs: RDNA2 executor: required device features not enabled"); return; }
    if (p.properties.limits.maxPushConstantsSize < PC_BYTES) {
        vs_log("d3d12_xs: RDNA2 executor: device supports %u push constant bytes; ABI %u needs %u",
               p.properties.limits.maxPushConstantsSize, VR2_ABI, PC_BYTES);
        return;
    }
    if (!load_vr2()) { vs_log("d3d12_xs: RDNA2 executor: vispot_rdna2.dll unusable"); return; }
    cache_dir_init();

    /* abi.rs ABI 2: static samplers are a per-pipeline set 1 (see make_pso). */
    VkDescriptorSetLayoutBinding b[3] = {
        {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, g.max_images, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, g.max_images, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, g.max_images, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
    };
    const VkDescriptorBindingFlags img = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
                                         VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
                                         VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
    VkDescriptorBindingFlags bf[3] = {img, img, img};
    VkDescriptorSetLayoutBindingFlagsCreateInfo bfi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, .bindingCount = 3, .pBindingFlags = bf};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .pNext = &bfi,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
                                           .bindingCount = 3,
                                           .pBindings = b};
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, PC_BYTES /* abi.rs PC_SIZE */};
    VkResult r = g.vkCreateDescriptorSetLayout(g.vk, &dci, NULL, &g.dsl);
    if (r == VK_SUCCESS) {
        VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                          .pSetLayouts = &g.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
        r = g.vkCreatePipelineLayout(g.vk, &pli, NULL, &g.layout);
    }
    if (r == VK_SUCCESS) {
        /* abi.rs ABI 4: set 2 = sampler[SAMPLER_HEAP_SLOTS] of the bound sampler
         * heap. Not fatal: without it only sampler-heap pipelines are rejected. */
        VkResult r = VK_SUCCESS;
        VkDescriptorSetLayoutBinding sb = {0, VK_DESCRIPTOR_TYPE_SAMPLER, SAMPLER_HEAP_SLOTS, VK_SHADER_STAGE_COMPUTE_BIT,
                                           NULL};
        VkDescriptorBindingFlags sf = img;
        VkDescriptorSetLayoutBindingFlagsCreateInfo sfi = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, .bindingCount = 1,
            .pBindingFlags = &sf};
        VkDescriptorSetLayoutCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                               .pNext = &sfi,
                                               .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
                                               .bindingCount = 1, .pBindings = &sb};
        VkDescriptorSetLayoutCreateInfo eci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        r = g.vkCreateDescriptorSetLayout(g.vk, &sci, NULL, &g.sdsl);
        if (r == VK_SUCCESS) r = g.vkCreateDescriptorSetLayout(g.vk, &eci, NULL, &g.empty_dsl);
        VkDescriptorSetLayout sets[3] = {g.dsl, g.empty_dsl, g.sdsl};
        VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 3,
                                          .pSetLayouts = sets, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
        if (r == VK_SUCCESS) r = g.vkCreatePipelineLayout(g.vk, &pli, NULL, &g.layout_sh);
        VkSamplerCreateInfo dsi = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                   .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                   .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                   .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                   .maxLod = VK_LOD_CLAMP_NONE};
        if (r == VK_SUCCESS) r = g.vkCreateSampler(g.vk, &dsi, NULL, &g.default_sampler);
        if (r != VK_SUCCESS) {
            vs_log("d3d12_xs: RDNA2 executor: sampler heap layout unavailable (%d); sampler-heap shaders stay placeholders", r);
            g.layout_sh = VK_NULL_HANDLE;
            g.sdsl = VK_NULL_HANDLE;
        }
    }
    if (r != VK_SUCCESS) { vs_log("d3d12_xs: RDNA2 executor: layout creation failed (%d)", r); return; }
    g.ok = 1;
    g.null_heap = vkx_heap_create(0, 1, 0);
    crumbs_init();
    addr_check_init();
    pstore_cs_enabled();
    vs_log("d3d12_xs: RDNA2 executor ready (translator ABI %u, emitter rev %u, driver %04x:%04x v%#x, SPIR-V cache %s)",
           VR2_ABI, g.emitter_rev, g.drv_id.vendor_id, g.drv_id.device_id, g.drv_id.driver_version,
           g.cache_dir[0] ? g.cache_dir : "(none)");
}

/* ---- view encoding ------------------------------------------------------- */
static UINT fmt_bytes(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT: return 16;
    case DXGI_FORMAT_R32G32B32_TYPELESS: case DXGI_FORMAT_R32G32B32_FLOAT: case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT: return 12;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_SINT:
    case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT: return 8;
    case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SNORM: case DXGI_FORMAT_R8G8B8A8_SINT: case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UINT: case DXGI_FORMAT_R11G11B10_FLOAT: case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT:
        return 4;
    case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_UINT:
    case DXGI_FORMAT_R16_SNORM: case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_UINT:
        return 2;
    case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_R8_SNORM:
    case DXGI_FORMAT_R8_SINT: return 1;
    default: return 0;
    }
}

static VkFormat vk_format(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case DXGI_FORMAT_R32G32B32A32_UINT: return VK_FORMAT_R32G32B32A32_UINT;
    case DXGI_FORMAT_R32G32B32A32_SINT: return VK_FORMAT_R32G32B32A32_SINT;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case DXGI_FORMAT_R16G16B16A16_UNORM: return VK_FORMAT_R16G16B16A16_UNORM;
    case DXGI_FORMAT_R16G16B16A16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
    case DXGI_FORMAT_R16G16B16A16_UINT: return VK_FORMAT_R16G16B16A16_UINT;
    case DXGI_FORMAT_R32G32_FLOAT: return VK_FORMAT_R32G32_SFLOAT;
    case DXGI_FORMAT_R32G32_UINT: return VK_FORMAT_R32G32_UINT;
    case DXGI_FORMAT_R10G10B10A2_UNORM: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case DXGI_FORMAT_R11G11B10_FLOAT: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case DXGI_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return VK_FORMAT_R8G8B8A8_SRGB;
    case DXGI_FORMAT_R8G8B8A8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
    case DXGI_FORMAT_R8G8B8A8_UINT: return VK_FORMAT_R8G8B8A8_UINT;
    case DXGI_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return VK_FORMAT_B8G8R8A8_SRGB;
    case DXGI_FORMAT_R16G16_FLOAT: return VK_FORMAT_R16G16_SFLOAT;
    case DXGI_FORMAT_R16G16_UNORM: return VK_FORMAT_R16G16_UNORM;
    case DXGI_FORMAT_R16G16_UINT: return VK_FORMAT_R16G16_UINT;
    case DXGI_FORMAT_R32_FLOAT: return VK_FORMAT_R32_SFLOAT;
    case DXGI_FORMAT_R32_UINT: return VK_FORMAT_R32_UINT;
    case DXGI_FORMAT_R32_SINT: return VK_FORMAT_R32_SINT;
    case DXGI_FORMAT_R8G8_UNORM: return VK_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_R16_FLOAT: return VK_FORMAT_R16_SFLOAT;
    case DXGI_FORMAT_R16_UNORM: return VK_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R16_UINT: return VK_FORMAT_R16_UINT;
    case DXGI_FORMAT_R8_UNORM: return VK_FORMAT_R8_UNORM;
    case DXGI_FORMAT_R8_UINT: return VK_FORMAT_R8_UINT;
    default: return VK_FORMAT_UNDEFINED;
    }
}

static int is_depth(VkFormat f) {
    return f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_D24_UNORM_S8_UINT ||
           f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_X8_D24_UNORM_PACK32;
}

static void unsupported_view(const char *what, int dim) {
    static volatile LONG n;
    LONG k = InterlockedIncrement(&n);
    if (vs_should_log(k)) vs_log("d3d12_xs: RDNA2 executor: %s view dimension %d not mirrored (#%ld)", what, dim, k);
}

static void encode_buffer(vview *v, uint64_t va, uint64_t size) {
    if (va >> 48 || size > 0xffffffffu) {
        static volatile LONG n;
        if (vs_should_log(InterlockedIncrement(&n)))
            vs_log("d3d12_xs: RDNA2 executor: buffer view va %#llx size %llu outside V# range", (unsigned long long)va,
                   (unsigned long long)size);
        return;
    }
    v->w[0] = (uint32_t)va;
    v->w[1] = (uint32_t)(va >> 32) & 0xffff;
    v->w[2] = (uint32_t)size;
    v->w[3] = 0x31016facu; /* abi.rs RAW_VSHARP_WORD3 */
}

/* VISPOT_CS_PROBE diagnostics: CPU address of a buffer view's bytes (the
 * resource's persistent Map pointer: upload/readback heaps and title
 * placed buffers), NULL for GPU-only memory. Never set without the probe. */
static const uint8_t *probe_view_cpu(ID3D12Resource *res, uint64_t off) {
    static int on = -1;
    if (on < 0) on = GetEnvironmentVariableA("VISPOT_CS_PROBE", NULL, 0) != 0;
    if (!on || !res) return NULL;
    void *p = NULL;
    const D3D12_RANGE none = {0, 0};
    if (FAILED(ID3D12Resource_Map(res, 0, &none, &p)) || !p) return NULL;
    ID3D12Resource_Unmap(res, 0, &none);
    return (const uint8_t *)p + off;
}

/* gfx10 unified buffer format (V# word 3 FORMAT) of a typed buffer view's
 * DXGI format; 0 if none. *sel = DST_SEL (identity, or BGRA swizzled). */
static uint32_t buf_fmt(DXGI_FORMAT f, uint32_t *sel) {
    *sel = 4 | 5 << 3 | 6 << 6 | 7 << 9;
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return 77;
    case DXGI_FORMAT_R32G32B32A32_UINT: return 75;
    case DXGI_FORMAT_R32G32B32A32_SINT: return 76;
    case DXGI_FORMAT_R32G32B32_FLOAT: return 74;
    case DXGI_FORMAT_R32G32B32_UINT: return 72;
    case DXGI_FORMAT_R32G32B32_SINT: return 73;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return 71;
    case DXGI_FORMAT_R16G16B16A16_UNORM: return 65;
    case DXGI_FORMAT_R16G16B16A16_UINT: return 69;
    case DXGI_FORMAT_R16G16B16A16_SNORM: return 66;
    case DXGI_FORMAT_R16G16B16A16_SINT: return 70;
    case DXGI_FORMAT_R32G32_FLOAT: return 64;
    case DXGI_FORMAT_R32G32_UINT: return 62;
    case DXGI_FORMAT_R32G32_SINT: return 63;
    case DXGI_FORMAT_R10G10B10A2_UNORM: return 50;
    case DXGI_FORMAT_R10G10B10A2_UINT: return 54;
    case DXGI_FORMAT_R11G11B10_FLOAT: return 36;
    case DXGI_FORMAT_R8G8B8A8_UNORM: return 56;
    case DXGI_FORMAT_R8G8B8A8_UINT: return 60;
    case DXGI_FORMAT_R8G8B8A8_SNORM: return 57;
    case DXGI_FORMAT_R8G8B8A8_SINT: return 61;
    case DXGI_FORMAT_B8G8R8A8_UNORM: *sel = 6 | 5 << 3 | 4 << 6 | 7 << 9; return 56;
    case DXGI_FORMAT_R16G16_FLOAT: return 29;
    case DXGI_FORMAT_R16G16_UNORM: return 23;
    case DXGI_FORMAT_R16G16_UINT: return 27;
    case DXGI_FORMAT_R16G16_SNORM: return 24;
    case DXGI_FORMAT_R16G16_SINT: return 28;
    case DXGI_FORMAT_R32_FLOAT: return 22;
    case DXGI_FORMAT_R32_UINT: return 20;
    case DXGI_FORMAT_R32_SINT: return 21;
    case DXGI_FORMAT_R8G8_UNORM: return 14;
    case DXGI_FORMAT_R8G8_UINT: return 18;
    case DXGI_FORMAT_R16_FLOAT: return 13;
    case DXGI_FORMAT_R16_UNORM: return 7;
    case DXGI_FORMAT_R16_UINT: return 11;
    case DXGI_FORMAT_R16_SNORM: return 8;
    case DXGI_FORMAT_R16_SINT: return 12;
    case DXGI_FORMAT_R8_UNORM: return 1;
    case DXGI_FORMAT_R8_UINT: return 5;
    case DXGI_FORMAT_R8_SNORM: return 2;
    case DXGI_FORMAT_R8_SINT: return 6;
    default: return 0;
    }
}

/* abi.rs ABI 7: a typed buffer view (Buffer<T>, RWBuffer<T>) is the console
 * V#: stride = element size, num_records = elements, the view's format,
 * OOB_SELECT 0 (structured: index < num_records). The translator converts
 * buffer_*_format_* per that format; with the raw V# (stride 0, 32-bit
 * format) every lane read element 0's dword. Typeless or unknown formats
 * keep the raw V#. */
static void encode_typed(vview *v, DXGI_FORMAT f, UINT stride, UINT n) {
    uint32_t sel, bf = buf_fmt(f, &sel);
    if (!bf || !stride || stride >= (1u << 14) || !v->w[3]) return;
    v->w[1] = (v->w[1] & 0xffff) | stride << 16;
    v->w[2] = n;
    v->w[3] = sel | bf << 12 | 1u << 24;
}

static void classify_gfx_image(vview *v, DXGI_FORMAT vf) {
    v->image = 1;
    switch (vf) {
    case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_R8G8_UINT:
    case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R10G10B10A2_UINT:
        v->image_class = 1; break;
    case DXGI_FORMAT_R32_SINT: case DXGI_FORMAT_R32G32_SINT: case DXGI_FORMAT_R32G32B32_SINT:
    case DXGI_FORMAT_R32G32B32A32_SINT: case DXGI_FORMAT_R16_SINT: case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R16G16B16A16_SINT: case DXGI_FORMAT_R8_SINT: case DXGI_FORMAT_R8G8_SINT:
    case DXGI_FORMAT_R8G8B8A8_SINT:
        v->image_class = 2; break;
    default: break;
    }
}

/* Image view for binding `b` (0 sampled, 1 storage float, 2 storage r32ui). */
static void encode_image_view(vview *v, ID3D12Resource *res, DXGI_FORMAT vf, UINT mip, UINT levels, UINT swz,
                              int storage, VkImageViewType vtype, UINT first_layer, UINT layers);
static void encode_image(vview *v, ID3D12Resource *res, DXGI_FORMAT vf, UINT mip, UINT levels, UINT swz, int storage) {
    encode_image_view(v, res, vf, mip, levels, swz, storage, VK_IMAGE_VIEW_TYPE_2D, 0, 1);
}
/* View of any dimension. Non-2D views are written into the same slot
 * bindings as 2D ones (descriptor aliasing; abi.rs ABI 3): the shader picks
 * the array type from the instruction's dimension. */
static void encode_image_view(vview *v, ID3D12Resource *res, DXGI_FORMAT vf, UINT mip, UINT levels, UINT swz,
                              int storage, VkImageViewType vtype, UINT first_layer, UINT layers) {
    /* Texture views by VA (+0x230) can resolve to the implicit buffer over title
     * memory; its interop handle is a VkBuffer, never usable as a VkImage. */
    {
        D3D12_RESOURCE_DESC rd;
        void **vt = *(void ***)res;
        void *fn = abi_original(vt, 10);
        ((D3D12_RESOURCE_DESC * (WINAPI *)(void *, D3D12_RESOURCE_DESC *))(fn ? fn : vt[10]))(res, &rd);
        if (rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER || rd.Dimension == D3D12_RESOURCE_DIMENSION_UNKNOWN) {
            static volatile LONG n;
            if (vs_should_log(InterlockedIncrement(&n)))
                vs_log("d3d12_xs: RDNA2 executor: image view over a buffer resource skipped (texture in title memory)");
            return;
        }
        if (mip >= rd.MipLevels && rd.MipLevels) return;
    }
    UINT64 handle = 0, off = 0;
    VkFormat rf = VK_FORMAT_UNDEFINED;
    if (FAILED(IOP(PFN_IopResInfo1, IOP_GET_RESOURCE_INFO1)(g.interop, res, &handle, &off, &rf)) || !handle) return;
    VkFormat f = is_depth(rf) ? rf : vk_format(vf);
    if (f == VK_FORMAT_UNDEFINED) f = rf;
    /* Compute storage R32_UINT/SINT views populate binding 2 (uimage, for
     * image_atomic_* on any dimension: 1D, 2D, 3D, 2D_ARRAY). Non-2D views
     * also keep binding 1 so non-atomic storage reads/writes keep working. */
    int want_u32 = storage && (f == VK_FORMAT_R32_UINT || f == VK_FORMAT_R32_SINT);
    int b = !storage ? 0 : want_u32 ? 2 : 1;
    VkFormat orig_f = f;
    if (b == 2) f = VK_FORMAT_R32_UINT;
    static const VkComponentSwizzle sw[6] = {VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B,
                                             VK_COMPONENT_SWIZZLE_A, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE};
    VkImageViewUsageCreateInfo usage = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
                                        .usage = storage ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT};
    VkImageViewCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .pNext = &usage,
        .image = (VkImage)(uintptr_t)handle,
        .viewType = vtype,
        .format = f,
        .subresourceRange = {is_depth(f) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, mip,
                             levels == (UINT)-1 ? VK_REMAINING_MIP_LEVELS : (levels ? levels : 1), first_layer,
                             layers == (UINT)-1 ? VK_REMAINING_ARRAY_LAYERS : (layers ? layers : 1)},
    };
    if (!storage) {
        VkComponentSwizzle *c[4] = {&ci.components.r, &ci.components.g, &ci.components.b, &ci.components.a};
        for (int k = 0; k < 4; k++) {
            UINT s = (swz >> (3 * k)) & 7;
            *c[k] = s < 6 ? sw[s] : VK_COMPONENT_SWIZZLE_IDENTITY;
        }
    }
    VkImageView view = VK_NULL_HANDLE;
    VkResult r = g.vkCreateImageView(g.vk, &ci, NULL, &view);
    if (r != VK_SUCCESS) {
        static volatile LONG n;
        if (vs_should_log(InterlockedIncrement(&n)))
            vs_log("d3d12_xs: RDNA2 executor: vkCreateImageView(fmt %d, dxgi %d, storage %d) -> %d", f, vf, storage, r);
        return;
    }
    VkImageLayout layout = VK_IMAGE_LAYOUT_GENERAL;
    if (!storage)
        IOP(PFN_IopLayout, IOP_GET_IMAGE_LAYOUT)(g.interop, res,
                                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &layout);
    v->view[b] = view;
    v->layout[b] = layout;
    if (want_u32 && vtype != VK_IMAGE_VIEW_TYPE_2D) {
        if (orig_f == VK_FORMAT_R32_UINT) {
            v->view[1] = view;
            v->layout[1] = layout;
        } else {
            ci.format = orig_f;
            VkImageView view1 = VK_NULL_HANDLE;
            if (g.vkCreateImageView(g.vk, &ci, NULL, &view1) == VK_SUCCESS) {
                v->view[1] = view1;
                v->layout[1] = layout;
            }
        }
    }
}

/* Default (NULL-desc) view over the whole resource, any dimension. */
static int default_image(vview *v, ID3D12Resource *res, int storage) {
    D3D12_RESOURCE_DESC d;
    void **vt = *(void ***)res;
    void *fn = abi_original(vt, 10);
    ((D3D12_RESOURCE_DESC * (WINAPI *)(void *, D3D12_RESOURCE_DESC *))(fn ? fn : vt[10]))(res, &d);
    VkImageViewType t;
    if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D && d.DepthOrArraySize == 1) t = VK_IMAGE_VIEW_TYPE_1D;
    else if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D) t = d.DepthOrArraySize == 1 ? VK_IMAGE_VIEW_TYPE_2D : VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    else if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) t = VK_IMAGE_VIEW_TYPE_3D;
    else return 0;
    classify_gfx_image(v, d.Format);
    encode_image_view(v, res, d.Format, 0, storage ? 1 : (UINT)-1, storage ? 0 : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                      storage, t, 0, t == VK_IMAGE_VIEW_TYPE_2D_ARRAY ? (UINT)-1 : 1);
    return 1;
}

/* VkSampler for a D3D12 sampler view (compute sampler heap, abi.rs ABI 4),
 * shared by identical descs (drivers cap live samplers; a D3D12 sampler heap
 * holds at most 2048). NULL when the cache is full: the slot keeps the
 * default sampler. */
static VkSamplerAddressMode d3d_address(D3D12_TEXTURE_ADDRESS_MODE m) {
    switch (m) {
    case D3D12_TEXTURE_ADDRESS_MODE_MIRROR: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case D3D12_TEXTURE_ADDRESS_MODE_CLAMP: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case D3D12_TEXTURE_ADDRESS_MODE_BORDER: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    case D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    default: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    }
}
static VkSampler d3d12_sampler(const D3D12_SAMPLER_DESC *d) {
    static struct { D3D12_SAMPLER_DESC d; VkSampler s; } cache[4096];
    static uint32_t n;
    static SRWLOCK lk = SRWLOCK_INIT;
    if (!d) return VK_NULL_HANDLE;
    VkSampler found = VK_NULL_HANDLE;
    AcquireSRWLockExclusive(&lk);
    for (uint32_t i = 0; i < n && !found; i++)
        if (!memcmp(&cache[i].d, d, sizeof *d)) found = cache[i].s;
    if (!found && n < sizeof cache / sizeof *cache) {
        UINT f = (UINT)d->Filter, reduction = f >> 7 & 3, aniso = !!(f & 0x40);
        const float *bc = d->BorderColor;
        VkBorderColor border = bc[3] == 0.0f ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK
                               : bc[0] >= 0.5f ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE
                                               : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
        VkSamplerReductionModeCreateInfo red = {.sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO,
                                                .reductionMode = reduction == 2 ? VK_SAMPLER_REDUCTION_MODE_MIN
                                                                                : VK_SAMPLER_REDUCTION_MODE_MAX};
        float bias = d->MipLODBias < -15.99f ? -15.99f : d->MipLODBias > 15.99f ? 15.99f : d->MipLODBias;
        VkSamplerCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
            .pNext = reduction >= 2 ? &red : NULL,
            .magFilter = (aniso || (f >> 2 & 1)) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
            .minFilter = (aniso || (f >> 4 & 1)) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
            .mipmapMode = (aniso || (f & 1)) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
            .addressModeU = d3d_address(d->AddressU),
            .addressModeV = d3d_address(d->AddressV),
            .addressModeW = d3d_address(d->AddressW),
            .mipLodBias = bias,
            .anisotropyEnable = aniso && d->MaxAnisotropy > 1,
            .maxAnisotropy = (float)(d->MaxAnisotropy < 1 ? 1 : d->MaxAnisotropy > 16 ? 16 : d->MaxAnisotropy),
            .compareEnable = reduction == 1 && d->ComparisonFunc >= D3D12_COMPARISON_FUNC_NEVER,
            .compareOp = reduction == 1 && d->ComparisonFunc >= D3D12_COMPARISON_FUNC_NEVER
                             ? (VkCompareOp)(d->ComparisonFunc - D3D12_COMPARISON_FUNC_NEVER)
                             : VK_COMPARE_OP_NEVER,
            .minLod = d->MinLOD < 0 ? 0 : d->MinLOD,
            .maxLod = d->MaxLOD < d->MinLOD ? (d->MinLOD < 0 ? 0 : d->MinLOD) : d->MaxLOD,
            .borderColor = border,
        };
        if (g.vkCreateSampler(g.vk, &ci, NULL, &found) == VK_SUCCESS) {
            cache[n].d = *d;
            cache[n++].s = found;
        } else {
            found = VK_NULL_HANDLE;
        }
    }
    ReleaseSRWLockExclusive(&lk);
    return found;
}

void vkx_view_set_title_va(uint32_t id, uint64_t va) {
    vview *v = g.ok ? view_get(id, 0) : NULL;
    if (v) v->title_va = va;
}

uint32_t vkx_buffer_format_bytes(DXGI_FORMAT f) { return fmt_bytes(f); }

static uint64_t res_buffer_width(ID3D12Resource *res) {
    if (!res) return 0;
    D3D12_RESOURCE_DESC rd = {0};
    void **vt = *(void ***)res;
    void *fn = abi_original(vt, 10);
    ((D3D12_RESOURCE_DESC *(WINAPI *)(void *, D3D12_RESOURCE_DESC *))(fn ? fn : vt[10]))(res, &rd);
    return rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? rd.Width : UINT64_MAX;
}

/* Logs buffer views whose requested range extends past their resource (the
 * clamp below shrinks them; the console honours the full range). */
static void view_clamp_log(uint32_t id, const char *kind, ID3D12Resource *res, uint64_t off, uint64_t req,
                           uint64_t width) {
    static volatile LONG n;
    LONG k = InterlockedIncrement(&n);
    if (k <= 64 || vs_should_log(k))
        vs_log("d3d12_xs: buffer %s view %u clamped #%ld: resource %p width %#llx, view offset %#llx bytes %#llx "
               "(past the end by %#llx)", kind, id, (long)k, (void *)res, (unsigned long long)width,
               (unsigned long long)off, (unsigned long long)req,
               (unsigned long long)(off + req - (off < width ? width : off)));
}

/* VISPOT_VIEW_CLAMP=0 (diagnostics): keep the title's full buffer view range. */
static int view_clamp_on(void) {
    static int on = -1;
    if (on < 0) {
        char v[4];
        on = !(GetEnvironmentVariableA("VISPOT_VIEW_CLAMP", v, sizeof v) == 1 && v[0] == '0');
        if (!on) vs_log("d3d12_xs: buffer view clamp OFF (VISPOT_VIEW_CLAMP=0, diagnostics)");
    }
    return on;
}

void vkx_view_created(uint32_t id, int kind, const void *a, const void *b, const void *c, uint64_t extra) {
    if (!g.ok) return;
    vview *v = view_get(id, 1);
    if (!v) return;
    memset(v, 0, sizeof *v);
    if (kind == 3) { /* sampler: a = D3D12_SAMPLER_DESC */
        v->sampler = d3d12_sampler(a);
        return;
    }
    ID3D12Resource *res = (ID3D12Resource *)a;
    if (kind == 0) { /* CBV: BufferLocation already translated to a backend VA */
        const D3D12_CONSTANT_BUFFER_VIEW_DESC *d = a;
        if (d && d->BufferLocation) encode_buffer(v, d->BufferLocation, d->SizeInBytes);
    } else if (kind == 1) {
        const D3D12_SHADER_RESOURCE_VIEW_DESC *d = b;
        if (!res) return; /* null descriptor: zero V# (num_records 0) */
        if (!d) {
            if (!default_image(v, res, 0)) unsupported_view("SRV(default)", -1);
        } else if (d->ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
            UINT stride = d->Buffer.StructureByteStride ? d->Buffer.StructureByteStride
                          : (d->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW) ? 4 : fmt_bytes(d->Format);
            uint64_t off = d->Buffer.FirstElement * stride + extra;
            uint64_t width = res_buffer_width(res);
            uint64_t avail = off < width ? width - off : 0;
            uint64_t req = (uint64_t)d->Buffer.NumElements * stride;
            uint64_t size = req < avail ? req : avail;
            if (size < req) {
                view_clamp_log(id, "SRV", res, off, req, width);
                if (!view_clamp_on()) size = req;
            }
            encode_buffer(v, ID3D12Resource_GetGPUVirtualAddress(res) + off, size);
            v->structured_stride = d->Buffer.StructureByteStride;
            v->cpu = probe_view_cpu(res, off);
            if (!d->Buffer.StructureByteStride && !(d->Buffer.Flags & D3D12_BUFFER_SRV_FLAG_RAW))
                encode_typed(v, d->Format, stride, stride ? (uint32_t)(size / stride) : 0);
        } else {
            classify_gfx_image(v, d->Format);
            UINT swz = d->Shader4ComponentMapping;
            switch (d->ViewDimension) {
            case D3D12_SRV_DIMENSION_TEXTURE2D:
                encode_image(v, res, d->Format, d->Texture2D.MostDetailedMip, d->Texture2D.MipLevels, swz, 0);
                break;
            case D3D12_SRV_DIMENSION_TEXTURE1D:
                encode_image_view(v, res, d->Format, d->Texture1D.MostDetailedMip, d->Texture1D.MipLevels, swz, 0,
                                  VK_IMAGE_VIEW_TYPE_1D, 0, 1);
                break;
            case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
                encode_image_view(v, res, d->Format, d->Texture2DArray.MostDetailedMip, d->Texture2DArray.MipLevels, swz,
                                  0, VK_IMAGE_VIEW_TYPE_2D_ARRAY, d->Texture2DArray.FirstArraySlice,
                                  d->Texture2DArray.ArraySize);
                break;
            case D3D12_SRV_DIMENSION_TEXTURE3D:
                encode_image_view(v, res, d->Format, d->Texture3D.MostDetailedMip, d->Texture3D.MipLevels, swz, 0,
                                  VK_IMAGE_VIEW_TYPE_3D, 0, 1);
                break;
            case D3D12_SRV_DIMENSION_TEXTURECUBE:
                encode_image_view(v, res, d->Format, d->TextureCube.MostDetailedMip, d->TextureCube.MipLevels, swz, 0,
                                  VK_IMAGE_VIEW_TYPE_CUBE, 0, 6);
                break;
            default:
                unsupported_view("SRV", d->ViewDimension);
            }
        }
    } else if (kind == 2) {
        const D3D12_UNORDERED_ACCESS_VIEW_DESC *d = c;
        if (!res) return;
        if (!d) {
            if (!default_image(v, res, 1)) unsupported_view("UAV(default)", -1);
        } else if (d->ViewDimension == D3D12_UAV_DIMENSION_BUFFER) {
            UINT stride = d->Buffer.StructureByteStride ? d->Buffer.StructureByteStride
                          : (d->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW) ? 4 : fmt_bytes(d->Format);
            uint64_t off = d->Buffer.FirstElement * stride + extra;
            uint64_t width = res_buffer_width(res);
            uint64_t avail = off < width ? width - off : 0;
            uint64_t req = (uint64_t)d->Buffer.NumElements * stride;
            uint64_t size = req < avail ? req : avail;
            if (size < req) {
                view_clamp_log(id, "UAV", res, off, req, width);
                if (!view_clamp_on()) size = req;
            }
            encode_buffer(v, ID3D12Resource_GetGPUVirtualAddress(res) + off, size);
            v->structured_stride = d->Buffer.StructureByteStride;
            v->cpu = probe_view_cpu(res, off);
            if (!d->Buffer.StructureByteStride && !(d->Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW))
                encode_typed(v, d->Format, stride, stride ? (uint32_t)(size / stride) : 0);
        } else {
            classify_gfx_image(v, d->Format);
            switch (d->ViewDimension) {
            case D3D12_UAV_DIMENSION_TEXTURE2D:
                encode_image(v, res, d->Format, d->Texture2D.MipSlice, 1, 0, 1);
                break;
            case D3D12_UAV_DIMENSION_TEXTURE1D:
                encode_image_view(v, res, d->Format, d->Texture1D.MipSlice, 1, 0, 1, VK_IMAGE_VIEW_TYPE_1D, 0, 1);
                break;
            case D3D12_UAV_DIMENSION_TEXTURE2DARRAY:
                encode_image_view(v, res, d->Format, d->Texture2DArray.MipSlice, 1, 0, 1, VK_IMAGE_VIEW_TYPE_2D_ARRAY,
                                  d->Texture2DArray.FirstArraySlice, d->Texture2DArray.ArraySize);
                break;
            case D3D12_UAV_DIMENSION_TEXTURE3D: /* the whole depth range (W slices) */
                encode_image_view(v, res, d->Format, d->Texture3D.MipSlice, 1, 0, 1, VK_IMAGE_VIEW_TYPE_3D, 0, 1);
                break;
            default:
                unsupported_view("UAV", d->ViewDimension);
            }
        }
    }
}

/* ---- heap mirrors ---------------------------------------------------------- */
vkx_heap *vkx_heap_create(uint64_t gpu_start, uint32_t n, int sampler) {
    if (!g.ok || !n) return NULL;
    vkx_heap *h = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *h);
    if (!h) return NULL;
    h->gpu_start = gpu_start;
    h->sampler = sampler;
    h->n = n;
    InitializeSRWLock(&h->lk);
    InitializeSRWLock(&h->raw_lk);
    h->slot_id = VirtualAlloc(NULL, (SIZE_T)n * sizeof(uint32_t), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!h->slot_id) { HeapFree(GetProcessHeap(), 0, h); return NULL; }
    LONG k = InterlockedIncrement(&nheaps) - 1;
    if (k >= (LONG)(sizeof heaps / sizeof heaps[0])) { InterlockedDecrement(&nheaps); return h; }
    heaps[k] = h;
    return h;
}

/* Graphics uses a separate shadow because compute ABI v1 expects raw V#s
 * even for structured views. Shader-visible D3D12 heaps still own the images
 * and samplers; this buffer contains only native buffer descriptors/indices. */
/* Graphics-ABI slot for view `v` whose image (if any) is at shader-visible `index`. */
static void gfx_slot_of_view(const vview *v, uint32_t index, uint32_t *dst) {
    memset(dst, 0, SLOT);
    if (!v) return;
    if (v->image) {
        dst[0] = index;
        dst[1] = v->image_class;
        return;
    }
    memcpy(dst, v->w, SLOT);
    const uint32_t stride = v->structured_stride;
    if (stride && stride < (1u << 14)) {
        dst[1] |= stride << 16;
        dst[2] /= stride;
        dst[3] &= ~(3u << 28); /* structured OOB: index + byte offset */
    }
}
static void write_gfx_slot(vkx_heap *h, uint32_t index, uint32_t id) {
    if (h->sampler) { /* abi.rs ABI 5: graphics sampler window, 16 B/slot, dword 0 = slot index */
        uint32_t *dst = h->gfx_map + (uint64_t)index * (SAMPLER_SLOT / sizeof *dst);
        memset(dst, 0, SAMPLER_SLOT);
        if (id) dst[0] = index;
        return;
    }
    uint32_t *dst = h->gfx_map + (uint64_t)index * (SLOT / sizeof *dst);
    gfx_slot_of_view(id ? view_get(id, 0) : NULL, index, dst);
}

/* Writes slot `index` of a live heap. Caller holds h->lk. */
/* Every element of a heap's compute image arrays holds a valid or a null
 * descriptor (VK_EXT_robustness2 nullDescriptor, which vkd3d-proton
 * requires): a translated shader that reads a garbage T# (a buffer slot or
 * plain data used as a descriptor) then samples zero instead of touching an
 * unwritten or destroyed view, which is undefined and hung NVIDIA GPUs
 * (Xid 109 at the first story cutscene). */
static void null_fill_images(VkDescriptorSet set) {
    enum { CHUNK = 4096 };
    static VkDescriptorImageInfo nulls[CHUNK]; /* {VK_NULL_HANDLE, VK_NULL_HANDLE, UNDEFINED}: zero-initialised */
    for (uint32_t b = 0; b < 3; b++)
        for (uint32_t at = 0; at < g.max_images; at += CHUNK) {
            VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = b,
                                      .dstArrayElement = at, .descriptorCount = umin(CHUNK, g.max_images - at),
                                      .descriptorType = b ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                      .pImageInfo = nulls};
            g.vkUpdateDescriptorSets(g.vk, 1, &w, 0, NULL);
        }
}

static void write_slot(vkx_heap *h, uint32_t index, uint32_t id) {
    static const vview zero;
    const vview *v = id ? view_get(id, 0) : NULL;
    if (!v) v = &zero;
    if (h->sampler) { /* abi.rs ABI 4: set 2 element = the slot's sampler (mirror words are static) */
        if (index >= SAMPLER_HEAP_SLOTS) return;
        VkDescriptorImageInfo ii = {v->sampler ? v->sampler : g.default_sampler, VK_NULL_HANDLE,
                                    VK_IMAGE_LAYOUT_UNDEFINED};
        VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = h->set, .dstBinding = 0,
                                  .dstArrayElement = index, .descriptorCount = 1,
                                  .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &ii};
        g.vkUpdateDescriptorSets(g.vk, 1, &w, 0, NULL);
        return;
    }
    memcpy(h->map + (uint64_t)index * SLOT, v->w, SLOT);
    if (v->image) { /* abi.rs ABI 3: image slots carry {slot index, class} */
        uint32_t *w = (uint32_t *)(h->map + (uint64_t)index * SLOT);
        w[0] = index;
        w[1] = v->image_class;
    }
    if (index >= g.max_images) return;
    VkDescriptorImageInfo ii[3];
    VkWriteDescriptorSet w[3];
    uint32_t nw = 0;
    for (uint32_t b = 0; b < 3; b++) {
        /* A slot without a view of this kind gets a null descriptor, so an
         * image the slot held before (perhaps destroyed since) is never
         * left behind. */
        ii[nw] = (VkDescriptorImageInfo){VK_NULL_HANDLE, v->view[b], v->view[b] ? v->layout[b] : VK_IMAGE_LAYOUT_UNDEFINED};
        w[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = h->set,
                                       .dstBinding = b, .dstArrayElement = index, .descriptorCount = 1,
                                       .descriptorType = b ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                       .pImageInfo = &ii[nw]};
        nw++;
    }
    if (nw) g.vkUpdateDescriptorSets(g.vk, nw, w, 0, NULL);
}

void vkx_heap_slot(vkx_heap *h, uint32_t index, uint32_t id) {
    if (!h || index >= h->n) return;
    AcquireSRWLockExclusive(&h->lk);
    h->slot_id[index] = id;
    if (h->live) write_slot(h, index, id);
    if (h->gfx_map) write_gfx_slot(h, index, id);
    ReleaseSRWLockExclusive(&h->lk);
}

/* Checks once that backend GPU VAs are Vulkan buffer device addresses. */
static int check_va_is_bda(ID3D12Resource *res, uint64_t va) {
    UINT64 handle = 0, off = 0;
    VkFormat f;
    if (FAILED(IOP(PFN_IopResInfo1, IOP_GET_RESOURCE_INFO1)(g.interop, res, &handle, &off, &f)) || !handle) return 0;
    VkBufferDeviceAddressInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = (VkBuffer)(uintptr_t)handle};
    uint64_t bda = g.vkGetBufferDeviceAddress(g.vk, &bi) + off;
    vs_log("d3d12_xs: RDNA2 executor: GetGPUVirtualAddress %#llx vs buffer device address %#llx -> %s",
           (unsigned long long)va, (unsigned long long)bda, va == bda ? "identical" : "MISMATCH");
    return va == bda;
}

/* Raw descriptor tables: the title may point a root descriptor table at
 * hardware descriptors it wrote into its own memory (per-frame rings) rather
 * than at a descriptor heap. Each use is copied into a ring after the heap
 * slots of the graphics mirror and translated to the graphics ABI: V# bases
 * become backend device addresses, T#s become {shader-visible index, class}. */
/* Copies are sized per pipeline (pso_stream.h raw_table_slots): 8..512
 * slots, so the ring (per heap mirror, graphics and compute each) is 32 MiB:
 * ~9,000 copies at the corpus mean of ~3.6 KiB of tables per program.
 * Reservations are contiguous (at % (RING - MAX)) and every wrap is logged
 * with the time since the previous one: a wrap within a frame or two means
 * the GPU may still read the overwritten copies. */
#define RAW_RING_SLOTS (1u << 20)
_Static_assert(RAW_TABLE_MAX_SLOTS < RAW_RING_SLOTS, "raw table ring holds the largest copy");
_Static_assert(RAW_TABLE_MIN_SLOTS * SLOT >= 64 * sizeof(uint32_t), "root constant block size");
/* Readable bytes at `p`, up to `n` (committed, not guard / no-access). */
static size_t raw_readable_bytes(const void *p, size_t n) {
    MEMORY_BASIC_INFORMATION mbi;
    const uint8_t *a = p, *end = a + n;
    while (a < end) {
        if (!VirtualQuery(a, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
            return (size_t)(a - (const uint8_t *)p);
        a = (const uint8_t *)mbi.BaseAddress + mbi.RegionSize;
    }
    return n;
}
static int raw_readable(const void *p, size_t n) { return raw_readable_bytes(p, n) == n; }
/* Raw tables are bound at cpu + delta, delta = (shader-visible heap GPU start
 * - CPU start), which the title computes from our heap handles (RE:
 * FUN_140032130 adds it to the CPU pointer of its descriptor ring; 0 on
 * Xbox). The GPU-alias address is not the written memory here: map it back.
 * Candidates are the deltas of our own shader-visible heaps, validated by the
 * CPU range being committed; else the address is used as is. */
static uint64_t raw_cpu_of(uint64_t va, size_t n) {
    uint64_t d[8];
    int k = desc_shader_visible_deltas(d, 8);
    for (int i = 0; i < k; i++)
        if (d[i] && va > d[i] && raw_readable((const void *)(uintptr_t)(va - d[i]), n)) return va - d[i];
    return raw_readable((const void *)(uintptr_t)va, n) ? va : 0;
}
/* raw_cpu_of for a table copy: `want` bytes if some candidate has them all,
 * else the candidate with the longest readable prefix of at least `min`
 * bytes. *got = readable bytes (a multiple of SLOT, <= want). */
static uint64_t raw_cpu_prefix(uint64_t va, size_t want, size_t min, size_t *got) {
    uint64_t at = raw_cpu_of(va, want);
    *got = want;
    if (at) return at;
    uint64_t d[9];
    int k = desc_shader_visible_deltas(d, 8);
    d[k++] = 0;
    for (int i = 0; i < k; i++) {
        if (d[i] && va <= d[i]) continue;
        size_t n = raw_readable_bytes((const void *)(uintptr_t)(va - d[i]), want) / SLOT * SLOT;
        if (n >= min && n > (at ? *got : 0)) {
            at = va - d[i];
            *got = n;
        }
    }
    return at;
}
/* Reserves `slots` contiguous slots of a raw-table ring; returns the slot
 * index within the ring. */
static uint32_t ring_reserve(volatile LONG *next, volatile LONG64 *wrap_ms, uint32_t slots, const char *what) {
    const uint32_t span = RAW_RING_SLOTS - RAW_TABLE_MAX_SLOTS;
    uint32_t at = (uint32_t)InterlockedAdd(next, (LONG)slots) - slots;
    if ((at + slots) / span != at / span) {
        static volatile LONG wraps;
        LONG64 now = (LONG64)GetTickCount64(), last = InterlockedExchange64(wrap_ms, now);
        if (last && vs_should_log(InterlockedIncrement(&wraps)))
            vs_log("d3d12_xs: %s raw-table ring wrapped (%u slots) %lld ms after the previous wrap [%ld]", what, span,
                   (long long)(now - last), (long)wraps);
    }
    return at % span;
}
static uint64_t translate_any_alias(uint64_t va) {
    uint64_t t = mem_translate_va(va), b;
    if (t != va) return t;
    va = raw_cpu_of(va, 1);
    if (!va) return 0;
    if (!mem_resource_at(va, &b)) return 0; /* imports the title memory around it */
    t = mem_translate_va(va);
    return t != va ? t : 0;
}
static void raw_vsharp(uint32_t *w) {
    uint64_t base = w[0] | (uint64_t)(w[1] & 0xffff) << 32;
    if (!base) return;
    uint64_t t = translate_any_alias(base);
    if (GetEnvironmentVariableA("VISPOT_RAW_TABLE_TRACE", NULL, 0)) {
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 6) {
            const float *f = raw_readable((const void *)(uintptr_t)base, 64) ? (const float *)(uintptr_t)base : NULL;
            vs_log("d3d12_xs: raw V# %08x %08x %08x %08x base %#llx -> %#llx; data %g %g %g %g | %g %g %g %g", w[0], w[1],
                   w[2], w[3], (unsigned long long)base, (unsigned long long)t, f ? f[0] : -1, f ? f[1] : -1,
                   f ? f[2] : -1, f ? f[3] : -1, f ? f[4] : -1, f ? f[5] : -1, f ? f[6] : -1, f ? f[7] : -1);
        }
    }
    if (!t || (t >> 48)) {
        /* A title VA that could not be imported is not a Vulkan BDA. Make
         * this a zero-length view so lifted buffer accesses are suppressed. */
        memset(w, 0, 4 * sizeof *w);
        return;
    }
    w[0] = (uint32_t)t;
    w[1] = (w[1] & 0xffff0000u) | (uint32_t)(t >> 32 & 0xffff);
    /* Bound the view to the backend memory behind it: reads past the end of
     * the backing range return 0 (buffer range checking) instead of reaching
     * an unmapped device address, which stalls NVIDIA for good (Xid 109;
     * compute 4e7588021fe867a8 at the first story cutscene). Exact for any
     * view that stays inside its buffer. */
    uint64_t avail = mem_backing_bytes(base);
    if (!avail) {
        uint64_t cpu = raw_cpu_of(base, 1);
        if (cpu) avail = mem_backing_bytes(cpu);
    }
    uint32_t stride = (w[1] >> 16) & 0x3fff;
    uint64_t cap = stride ? avail / stride : avail;
    if (avail && cap < w[2]) w[2] = (uint32_t)cap; /* 0: range unknown (backend VA), left as is */
}
static volatile uint64_t raw_trace_va;

/* VISPOT_RAW_TABLE_TRACE=2: write-protect the ring around a raw table and log
 * the first writers (RIP, address); each faulting page is unprotected again. */
static uint64_t wp_lo, wp_hi;
static LONG CALLBACK raw_wp_handler(EXCEPTION_POINTERS *e) {
    EXCEPTION_RECORD *r = e->ExceptionRecord;
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2 || r->ExceptionInformation[0] != 1)
        return EXCEPTION_CONTINUE_SEARCH;
    uint64_t a = r->ExceptionInformation[1];
    if (a < wp_lo || a >= wp_hi) return EXCEPTION_CONTINUE_SEARCH;
    static volatile LONG n;
    if (InterlockedIncrement(&n) <= 16)
        vs_log("d3d12_xs: raw-table ring write at %#llx by rip %p", (unsigned long long)a, (void *)e->ContextRecord->Rip);
    DWORD old;
    VirtualProtect((void *)(uintptr_t)(a & ~0xfffull), 0x1000, PAGE_READWRITE, &old);
    return EXCEPTION_CONTINUE_EXECUTION;
}
static void raw_trace_protect(uint64_t va) {
    static volatile LONG once;
    char v[4];
    if (GetEnvironmentVariableA("VISPOT_RAW_TABLE_TRACE", v, sizeof v) != 1 || v[0] != '2' || InterlockedExchange(&once, 1))
        return;
    wp_lo = (va & ~0xffffull) - 0x100000;
    wp_hi = wp_lo + 0x400000;
    AddVectoredExceptionHandler(1, raw_wp_handler);
    for (uint64_t p = wp_lo; p < wp_hi; p += 0x1000) {
        DWORD old;
        VirtualProtect((void *)(uintptr_t)p, 0x1000, PAGE_READONLY, &old);
    }
    vs_log("d3d12_xs: raw-table ring %#llx..%#llx write-protected", (unsigned long long)wp_lo, (unsigned long long)wp_hi);
}
void vkx_raw_trace_submit(void) {
    static volatile LONG n;
    uint64_t va = raw_trace_va;
    if (!va || InterlockedIncrement(&n) > 3) return;
    if (!(va = raw_cpu_of(va, 128))) return;
    const uint32_t *src = (const uint32_t *)(uintptr_t)va;
    vs_log("d3d12_xs: raw table %#llx at submit:", (unsigned long long)va);
    for (uint32_t k = 0; k < 4; k++)
        vs_log("d3d12_xs:   @%#x %08x %08x %08x %08x %08x %08x %08x %08x", k * SLOT, src[8 * k], src[8 * k + 1],
               src[8 * k + 2], src[8 * k + 3], src[8 * k + 4], src[8 * k + 5], src[8 * k + 6], src[8 * k + 7]);
}
static uint64_t reserve_graphics_data(vkx_heap *h, uint32_t slots) {
    return ((uint64_t)h->n + ring_reserve(&h->gfx_ring_next, &h->gfx_wrap_ms, slots, "graphics")) * SLOT;
}
static void log_short_table(uint64_t va, size_t got, uint32_t slots) {
    static volatile LONG n;
    VS_LOG_ONCE_PER_POW2(n, "d3d12_xs: raw table %#llx: %u of %u slots readable, the rest zero [%ld]",
                         (unsigned long long)va, (unsigned)(got / SLOT), slots, (long)n);
}

/* VISPOT_DRAW_TRACE: d3d12_xs marks traced (present-target) draws; their raw
 * tables log each view record with its resource. */
static _Thread_local int trace_tables;
void vkx_trace_tables(int on) { trace_tables = on; }
/* VISPOT_DRAW_FP: a run-comparable fingerprint of what a draw reads: view
 * formats/sizes, the title's bytes behind raw V#s, root constant values. */
static _Thread_local int fp_on;
static _Thread_local uint64_t fp_tables, fp_consts;
static uint64_t fp_mix(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    return h;
}
static _Thread_local uint64_t fp_vsharp_va;
static _Thread_local uint32_t fp_vsharp_bytes;
void vkx_fp_begin(int on) { fp_on = on; fp_tables = fp_consts = 1469598103934665603ull; fp_vsharp_va = 0; }
uint64_t vkx_fp_first_vsharp(uint32_t *bytes) { *bytes = fp_vsharp_bytes; return fp_vsharp_va; }
void vkx_fp_end(uint64_t *tables, uint64_t *consts) { *tables = fp_tables; *consts = fp_consts; fp_on = 0; }
/* VISPOT_PRESENT_PROBE: first image of the present-target draw's raw table
 * (the composite source), read back next to the present image (present.c). */
static _Thread_local int probe_tables;
void vkx_probe_tables(int on) { probe_tables = on; }
void *volatile vkx_probe_aux;
static void trace_view(uint32_t k, uint32_t id, const vview *v) {
    ID3D12Resource *r = desc_view_resource(id);
    D3D12_RESOURCE_DESC d = {0};
    if (r) {
        void **vt = *(void ***)r;
        void *fn = abi_original(vt, 10);
        ((D3D12_RESOURCE_DESC * (WINAPI *)(void *, D3D12_RESOURCE_DESC *))(fn ? fn : vt[10]))(r, &d);
    }
    vs_log("d3d12_xs:   raw slot %u: view %u %s res %p dim %d fmt %d %llux%ux%u mips %u flags %#x", k, id,
           v ? (v->image ? "image" : "buffer") : "?", (void *)r, d.Dimension, d.Format, (unsigned long long)d.Width,
           d.Height, d.DepthOrArraySize, d.MipLevels, d.Flags);
}
/* Translates the `have` readable slots of the raw table at CPU `va` into
 * `dst` (graphics ABI). Runs at record and again when the list is executed
 * if the table's bytes changed in between (vkx_list_submit): D3D12 reads a
 * descriptor table when the GPU executes (story-loading.md 12.16). */
static BOOL raw_table_fill(vkx_heap *h, uint64_t va, uint32_t have, uint32_t *dst) {
    BOOL uses_placements = FALSE;
    const uint32_t *src = (const uint32_t *)(uintptr_t)va;
    const uint32_t slots = have;
    static volatile LONG images, missing, dumped;
    if (GetEnvironmentVariableA("VISPOT_RAW_TABLE_TRACE", NULL, 0) && InterlockedIncrement(&dumped) <= 3) {
        raw_trace_va = va;
        raw_trace_protect(va);
        MEMORY_BASIC_INFORMATION mbi;
        if (VirtualQuery((void *)(uintptr_t)va, &mbi, sizeof mbi))
            vs_log("d3d12_xs: raw table %#llx: allocation base %p, region %p+%#llx, type %#lx, protect %#lx",
                   (unsigned long long)va, mbi.AllocationBase, mbi.BaseAddress, (unsigned long long)mbi.RegionSize,
                   (unsigned long)mbi.Type, (unsigned long)mbi.Protect);
        vs_log("d3d12_xs: raw table %#llx (%u slots):", (unsigned long long)va, slots);
        for (uint32_t k = 0; k < umin(have, 8); k++)
            vs_log("d3d12_xs:   +%#x %08x %08x %08x %08x %08x %08x %08x %08x", k * SLOT, src[8 * k], src[8 * k + 1],
                   src[8 * k + 2], src[8 * k + 3], src[8 * k + 4], src[8 * k + 5], src[8 * k + 6], src[8 * k + 7]);
    }
    for (uint32_t k = 0; k < have; k++) {
        uint32_t w[8], id;
        memcpy(w, src + 8 * k, sizeof w);
        if (fp_on == 3) {
            fp_tables = fp_mix(fp_tables, w, sizeof w);
        } else if (fp_on) {
            uint32_t fid;
            if (desc_rec_id(w, &fid)) {
                ID3D12Resource *r = desc_view_resource(fid);
                D3D12_RESOURCE_DESC d = {0};
                if (r) {
                    void **vt = *(void ***)r;
                    void *fn = abi_original(vt, 10);
                    ((D3D12_RESOURCE_DESC * (WINAPI *)(void *, D3D12_RESOURCE_DESC *))(fn ? fn : vt[10]))(r, &d);
                }
                uint32_t f4[4] = {k, (uint32_t)d.Format, (uint32_t)d.Width, d.Height};
                fp_tables = fp_mix(fp_tables, f4, sizeof f4);
            } else if (w[3] >> 28 < 8) {
                for (int q = 0; q < 2; q++) {
                    uint64_t base = w[4 * q] | (uint64_t)(w[4 * q + 1] & 0xffff) << 32;
                    uint32_t stride = w[4 * q + 1] >> 16 & 0x3fff, num = w[4 * q + 2];
                    uint64_t bytes = stride ? (uint64_t)num * stride : num;
                    if (bytes > 4096) bytes = 4096;
                    uint64_t cpu = base ? raw_cpu_of(base, (size_t)bytes) : 0;
                    uint32_t hdr[2] = {k, (uint32_t)bytes};
                    if (!fp_vsharp_va && base && bytes) { fp_vsharp_va = base; fp_vsharp_bytes = (uint32_t)bytes; }
                    fp_tables = fp_mix(fp_tables, hdr, sizeof hdr);
                    if (cpu && bytes) fp_tables = fp_mix(fp_tables, (const void *)(uintptr_t)cpu, (size_t)bytes);
                    if (fp_on == 2 && (!cpu || bytes < 64))
                        vs_log("d3d12_xs:   raw slot %u V#%d %#llx (%llu B, %s): %08x %08x %08x %08x", k, q,
                               (unsigned long long)base, (unsigned long long)bytes, cpu ? "small" : "unreadable", w[4 * q],
                               w[4 * q + 1], w[4 * q + 2], w[4 * q + 3]);
                    if (fp_on == 2 && cpu && bytes >= 64) {
                        const uint32_t *c = (const uint32_t *)(uintptr_t)cpu;
                        vs_log("d3d12_xs:   raw slot %u V#%d %#llx -> bda %#llx (%llu B): %08x %08x %08x %08x %08x %08x "
                               "%08x %08x %08x %08x %08x %08x %08x %08x %08x %08x", k, q, (unsigned long long)base,
                               (unsigned long long)translate_any_alias(base), (unsigned long long)bytes, c[0], c[1],
                               c[2], c[3], c[4], c[5], c[6], c[7], c[8], c[9], c[10], c[11], c[12], c[13], c[14], c[15]);
                    }
                }
            }
        }
        if (desc_rec_id(w, &id)) { /* a VIspot view record copied by the title */
            const vview *v = view_get(id, 0);
            if (trace_tables || fp_on == 2) trace_view(k, id, v);
            if (probe_tables && v && v->image) {
                ID3D12Resource *r = desc_view_resource(id);
                if (r) vkx_probe_aux = r;
                probe_tables = 0;
            }
            uint32_t index = v && v->image ? desc_raw_view_index(h->gpu_start, id) : 0;
            gfx_slot_of_view(index == UINT32_MAX ? NULL : v, index, w);
            if (v && v->image && index != UINT32_MAX) InterlockedIncrement(&images);
        } else if (w[3] >> 28 >= 8) { /* T#: TYPE 8..15 (1D..2D-MSAA array) */
            uses_placements = TRUE;
            uint64_t tva = ((uint64_t)(w[1] & 0xff) << 32 | w[0]) << 8;
            ID3D12Resource *res = mem_texture_at(tva);
            uint32_t index = res ? desc_raw_texture_index(h->gpu_start, res) : UINT32_MAX;
            if (fp_on == 2 || trace_tables) { /* the T#, its texture and how much of its title memory is non-zero */
                D3D12_RESOURCE_DESC d = {0};
                if (res) {
                    void **vt = *(void ***)res;
                    void *fn = abi_original(vt, 10);
                    ((D3D12_RESOURCE_DESC * (WINAPI *)(void *, D3D12_RESOURCE_DESC *))(fn ? fn : vt[10]))(res, &d);
                }
                uint64_t cpu = raw_cpu_of(tva, 65536), nz = 0, n = 0, h64 = 1469598103934665603ull;
                MEMORY_BASIC_INFORMATION mbi;
                if (cpu && VirtualQuery((void *)(uintptr_t)cpu, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT) {
                    uint64_t avail = (uint64_t)(uintptr_t)mbi.BaseAddress + mbi.RegionSize - cpu;
                    const uint32_t *t = (const uint32_t *)(uintptr_t)cpu;
                    for (uint64_t i = 0; i < 16384 && i * 4 + 4 <= avail; i++, n++) {
                        nz += t[i] != 0;
                        h64 = (h64 ^ t[i]) * 1099511628211ull;
                    }
                }
                vs_log("d3d12_xs:   raw slot %u T# %08x %08x %08x %08x %08x %08x %08x %08x base %#llx -> res %p dim %d fmt %d "
                       "%llux%ux%u mips %u index %d; title bytes: %llu/%llu words non-zero, hash %016llx", k, w[0], w[1],
                       w[2], w[3], w[4], w[5], w[6], w[7], (unsigned long long)tva, (void *)res, d.Dimension, d.Format,
                       (unsigned long long)d.Width, d.Height, d.DepthOrArraySize, d.MipLevels, (int)index,
                       (unsigned long long)nz, (unsigned long long)n, (unsigned long long)h64);
            }
            memset(w, 0, sizeof w);
            if (index != UINT32_MAX) {
                w[0] = index; /* class 0: float */
                InterlockedIncrement(&images);
            } else if (vs_should_log(InterlockedIncrement(&missing))) {
                vs_log("d3d12_xs: raw-table T# base %#llx: no texture placed there [%ld resolved]",
                       (unsigned long long)tva, (long)images);
            }
        } else {
            raw_vsharp(w);
            raw_vsharp(w + 4);
        }
        if (fp_on == 3) fp_tables = fp_mix(fp_tables, w, sizeof w);
        memcpy(dst + 8 * k, w, sizeof w);
    }
    return uses_placements;
}

static uint64_t materialize_gfx(vkx_heap *h) {
    if (!h) return 0;
    AcquireSRWLockExclusive(&h->lk);
    if (!h->gfx_va) {
        const D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_UPLOAD};
        const D3D12_RESOURCE_DESC buffer = {
            .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
            .Width = h->sampler ? (uint64_t)h->n * SAMPLER_SLOT : ((uint64_t)h->n + RAW_RING_SLOTS) * SLOT,
            .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        };
        ID3D12Resource *resource = NULL;
        HRESULT hr = ID3D12Device_CreateCommittedResource(g.dev, &heap, D3D12_HEAP_FLAG_NONE, &buffer,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&resource);
        uint32_t *map = NULL;
        if (SUCCEEDED(hr)) hr = ID3D12Resource_Map(resource, 0, NULL, (void **)&map);
        if (SUCCEEDED(hr)) {
            uint64_t va = ID3D12Resource_GetGPUVirtualAddress(resource);
            if (check_va_is_bda(resource, va)) {
                h->gfx_mirror = resource;
                h->gfx_map = map;
                h->gfx_va = va;
                InterlockedIncrement64(&heap_va_gen);
                for (uint32_t i = 0; i < h->n; ++i) write_gfx_slot(h, i, h->slot_id[i]);
            }
        }
        if (resource && !h->gfx_va) ID3D12Resource_Release(resource);
    }
    uint64_t va = h->gfx_va;
    ReleaseSRWLockExclusive(&h->lk);
    return va;
}

static int materialize(vkx_heap *h);
/* Compute image of view `id` referenced from a raw table: written into this
 * heap's descriptor set at a reserved index at the top of the image arrays
 * (raw_img; once per view). Returns the index or UINT32_MAX. */
static uint32_t cs_raw_image(vkx_heap *h, uint32_t id, const vview *v) {
    uint32_t out = UINT32_MAX;
    AcquireSRWLockExclusive(&h->raw_lk);
    for (uint32_t i = 0; i < h->raw_used && out == UINT32_MAX; i++)
        if (h->raw_img[i].id == id) out = h->raw_img[i].index;
    if (out == UINT32_MAX && h->raw_used < 4096 && g.max_images > 8192) {
        out = g.max_images - 1 - h->raw_used;
        h->raw_img[h->raw_used].id = id;
        h->raw_img[h->raw_used++].index = out;
        VkDescriptorImageInfo ii[3];
        VkWriteDescriptorSet w[3];
        uint32_t nw = 0;
        for (uint32_t b = 0; b < 3; b++) {
            if (!v->view[b]) continue;
            ii[nw] = (VkDescriptorImageInfo){VK_NULL_HANDLE, v->view[b], v->layout[b]};
            w[nw] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = h->set,
                                           .dstBinding = b, .dstArrayElement = out, .descriptorCount = 1,
                                           .descriptorType = b ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                                               : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                           .pImageInfo = &ii[nw]};
            nw++;
        }
        if (nw) g.vkUpdateDescriptorSets(g.vk, nw, w, 0, NULL);
        static volatile LONG logged;
        if (InterlockedIncrement(&logged) <= 4)
            vs_log("d3d12_xs: RDNA2 executor: raw-table view %u -> compute image index %u", id, out);
    }
    ReleaseSRWLockExclusive(&h->raw_lk);
    return out;
}
/* Compute counterpart of raw_table_fill: translates the `have` readable
 * slots of the raw descriptor table at CPU `va` into `dst` (the ring after
 * the compute mirror slots) in compute-ABI form (buffer views: V# with
 * device address; images: {index, class}; raw V# bases translated). */
static void cs_raw_fill(vkx_heap *h, uint64_t va, uint32_t have, uint32_t *dst) {
    const uint32_t *src = (const uint32_t *)(uintptr_t)va;
    for (uint32_t k = 0; k < have; k++) {
        uint32_t w[8], id;
        memcpy(w, src + 8 * k, sizeof w);
        if (desc_rec_id(w, &id)) {
            const vview *v = view_get(id, 0);
            if (trace_tables) trace_view(k, id, v);
            memset(w, 0, sizeof w);
            if (v && v->image) {
                uint32_t index = cs_raw_image(h, id, v);
                if (index != UINT32_MAX) {
                    w[0] = index;
                    w[1] = v->image_class;
                }
            } else if (v) {
                memcpy(w, v->w, sizeof w);
            }
        } else if (w[3] >> 28 >= 8) { /* raw T#: no compute view for it yet */
            memset(w, 0, sizeof w);
        } else {
            raw_vsharp(w);
            raw_vsharp(w + 4);
        }
        memcpy(dst + 8 * k, w, sizeof w);
    }
}

/* ---- raw tables checked at submit ------------------------------------------
 * A root descriptor table is read when the GPU executes the work, so its
 * contents may change until the list is executed (D3D12; D3D12.X adds
 * nothing for tables in title memory). Recording translates the table into
 * its ring slots (their offset is a push constant, fixed at record) and
 * keeps a hash of the title bytes; vkx_list_submit hashes them again when
 * the list is executed and translates every table whose bytes changed. A
 * full re-translation at every submission cost 1-2.4 ms per submission
 * in-world (run sub1: ~17 tables per submission, VirtualQuery-bound V#
 * translation), the hash ~1 us per table. */
typedef struct raw_pend {
    vkx_heap *h;
    uint64_t cpu;      /* title CPU address of the table (resolved at record) */
    uint64_t dst;      /* byte offset of the copy in h->gfx_map (gfx) or h->map */
    uint64_t hash;     /* the bytes last translated */
    uint64_t texture_gen;
    uint32_t have, gfx;
    BOOL uses_placements;
} raw_pend;
static uint64_t raw_hash(uint64_t va, uint32_t have) {
    const uint64_t *p = (const uint64_t *)(uintptr_t)va;
    uint64_t x = 0x9e3779b97f4a7c15ull ^ have;
    for (size_t i = 0; i < (size_t)have * (SLOT / 8); i++) x = (x ^ p[i]) * 0x100000001b3ull;
    return x;
}
static int pend_push(lstate *s, vkx_heap *h, uint64_t cpu, uint64_t dst, uint32_t have, uint32_t gfx, BOOL uses_placements, uint64_t texture_gen) {
    if (!s) return 0;
    if (s->npend == s->pend_cap) {
        uint32_t cap = s->pend_cap ? s->pend_cap * 2 : 64;
        raw_pend *p = s->pend ? HeapReAlloc(GetProcessHeap(), 0, s->pend, cap * sizeof *p)
                              : HeapAlloc(GetProcessHeap(), 0, cap * sizeof *p);
        if (!p) return 0;
        s->pend = p;
        s->pend_cap = cap;
    }
    s->pend[s->npend++] = (raw_pend){h, cpu, dst, raw_hash(cpu, have), texture_gen, have, gfx, uses_placements};
    return 1;
}
/* Graphics raw table at title VA `va` (`slots` slots, those readable; the
 * rest zero) for list state `s`. Returns the mirror byte offset, or UINT64_MAX. */
static uint64_t raw_table(lstate *s, vkx_heap *h, uint64_t va, uint32_t slots) {
    size_t got = 0;
    va = raw_cpu_prefix(va, (size_t)slots * SLOT, (size_t)umin(slots, RAW_TABLE_MIN_SLOTS) * SLOT, &got);
    if (!h->gfx_map || !va || va % 16) return UINT64_MAX;
    if (got < (size_t)slots * SLOT) log_short_table(va, got, slots);
    const uint32_t have = (uint32_t)(got / SLOT);
    uint64_t offset = reserve_graphics_data(h, slots);
    uint32_t *dst = h->gfx_map + offset / sizeof *dst;
    memset(dst + 8 * have, 0, (size_t)(slots - have) * SLOT);
    const uint64_t texture_gen = mem_texture_generation();
    BOOL uses_placements = raw_table_fill(h, va, have, dst);
    pend_push(s, h, va, offset, have, 1, uses_placements, texture_gen);
    return offset;
}
/* Compute raw table (see raw_table). Returns the mirror byte offset or UINT64_MAX. */
static uint64_t cs_raw_table(lstate *s, vkx_heap *h, uint64_t va, uint32_t slots) {
    size_t got = 0;
    va = raw_cpu_prefix(va, (size_t)slots * SLOT, (size_t)umin(slots, RAW_TABLE_MIN_SLOTS) * SLOT, &got);
    if (!va || va % 16 || !h->map) return UINT64_MAX;
    if (got < (size_t)slots * SLOT) log_short_table(va, got, slots);
    const uint32_t have = (uint32_t)(got / SLOT);
    uint32_t at = ring_reserve(&h->ring_next, &h->ring_wrap_ms, slots, "compute");
    uint64_t offset = ((uint64_t)h->n + at) * SLOT;
    uint32_t *dst = (uint32_t *)(h->map + offset);
    memset(dst + 8 * have, 0, (size_t)(slots - have) * SLOT);
    cs_raw_fill(h, va, have, dst);
    pend_push(s, h, va, offset, have, 0, FALSE, 0);
    return offset;
}
/* Compute sampler heap (abi.rs ABI 4): a 16 B/slot window whose dword 0 is
 * the slot index (static), and a set-2 descriptor set holding each slot's
 * VkSampler (the default sampler where the slot has none). Caller holds h->lk. */
static void materialize_samplers(vkx_heap *h) {
    uint32_t n = umin(h->n, SAMPLER_HEAP_SLOTS);
    D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = (UINT64)n * SAMPLER_SLOT,
                              .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                              .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    HRESULT hr = ID3D12Device_CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                      D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource,
                                                      (void **)&h->mirror);
    if (SUCCEEDED(hr)) hr = ID3D12Resource_Map(h->mirror, 0, NULL, (void **)&h->map);
    if (SUCCEEDED(hr)) {
        h->mirror_va = ID3D12Resource_GetGPUVirtualAddress(h->mirror);
        InterlockedIncrement64(&heap_va_gen);
        if (!g.va_checked) g.va_checked = check_va_is_bda(h->mirror, h->mirror_va) ? 1 : -1;
        if (g.va_checked < 0) hr = E_FAIL;
    }
    VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_SAMPLER, SAMPLER_HEAP_SLOTS};
    VkDescriptorPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                     .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT, .maxSets = 1,
                                     .poolSizeCount = 1, .pPoolSizes = &ps};
    VkResult r = SUCCEEDED(hr) && g.sdsl ? g.vkCreateDescriptorPool(g.vk, &pi, NULL, &h->pool) : VK_ERROR_UNKNOWN;
    if (r == VK_SUCCESS) {
        VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                          .descriptorPool = h->pool, .descriptorSetCount = 1, .pSetLayouts = &g.sdsl};
        r = g.vkAllocateDescriptorSets(g.vk, &ai, &h->set);
    }
    if (r != VK_SUCCESS) {
        vs_log("d3d12_xs: RDNA2 executor: sampler mirror for heap gpu %#llx failed (hr %#lx, vk %d)",
               (unsigned long long)h->gpu_start, (unsigned long)hr, r);
        return;
    }
    memset(h->map, 0, (size_t)n * SAMPLER_SLOT);
    for (uint32_t i = 0; i < n; i++) ((uint32_t *)h->map)[i * (SAMPLER_SLOT / 4)] = i;
    for (uint32_t i = n; i < SAMPLER_HEAP_SLOTS; i++) write_slot(h, i, 0); /* never read: clamped indices */
    uint32_t used = 0;
    for (uint32_t i = 0; i < n; i++) {
        write_slot(h, i, h->slot_id[i]);
        used += h->slot_id[i] != 0;
    }
    h->live = 1;
    h->failed = 0;
    vs_log("d3d12_xs: RDNA2 executor: sampler mirror for heap gpu %#llx (%u slots, %u bound) at %#llx",
           (unsigned long long)h->gpu_start, n, used, (unsigned long long)h->mirror_va);
}
static int materialize(vkx_heap *h) {
    if (h->live) return 1;
    AcquireSRWLockExclusive(&h->lk);
    if (h->sampler) {
        if (!h->live && !h->failed) {
            h->failed = 1;
            materialize_samplers(h);
        }
        ReleaseSRWLockExclusive(&h->lk);
        return h->live;
    }
    if (!h->live && !h->failed) {
        h->failed = 1;
        D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
                                  .Width = ((UINT64)h->n + (h->sampler ? 0 : RAW_RING_SLOTS)) * SLOT,
                                  .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                                  .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
        HRESULT hr = ID3D12Device_CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                          D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource,
                                                          (void **)&h->mirror);
        if (SUCCEEDED(hr)) hr = ID3D12Resource_Map(h->mirror, 0, NULL, (void **)&h->map);
        if (SUCCEEDED(hr)) {
            h->mirror_va = ID3D12Resource_GetGPUVirtualAddress(h->mirror);
            InterlockedIncrement64(&heap_va_gen);
            if (!g.va_checked) {
                g.va_checked = check_va_is_bda(h->mirror, h->mirror_va) ? 1 : -1;
            }
            if (g.va_checked < 0) hr = E_FAIL;
        }
        uint32_t ni = umin(h->n, g.max_images);
        VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, g.max_images},
                                      {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * g.max_images},
                                      {VK_DESCRIPTOR_TYPE_SAMPLER, 1}};
        VkDescriptorPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                         .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,
                                         .maxSets = 1, .poolSizeCount = 3, .pPoolSizes = ps};
        VkResult r = SUCCEEDED(hr) ? g.vkCreateDescriptorPool(g.vk, &pi, NULL, &h->pool) : VK_ERROR_UNKNOWN;
        if (r == VK_SUCCESS) {
            VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                              .descriptorPool = h->pool, .descriptorSetCount = 1, .pSetLayouts = &g.dsl};
            r = g.vkAllocateDescriptorSets(g.vk, &ai, &h->set);
        }
        if (r == VK_SUCCESS) {
            null_fill_images(h->set);
            h->live = 1;
            h->failed = 0;
            uint32_t used = 0;
            for (uint32_t i = 0; i < h->n; i++) {
                write_slot(h, i, h->slot_id[i]);
                used += h->slot_id[i] != 0;
            }
            vs_log("d3d12_xs: RDNA2 executor: mirror for heap gpu %#llx (%u slots, %u bound, %u image slots) at %#llx",
                   (unsigned long long)h->gpu_start, h->n, used, ni, (unsigned long long)h->mirror_va);
        } else {
            vs_log("d3d12_xs: RDNA2 executor: mirror for heap gpu %#llx failed (hr %#lx, vk %d)",
                   (unsigned long long)h->gpu_start, (unsigned long)hr, r);
        }
    }
    ReleaseSRWLockExclusive(&h->lk);
    return h->live;
}

/* ---- pipelines ------------------------------------------------------------ */
enum { CS_STATE_PENDING = 0, CS_STATE_READY = 1, CS_STATE_FAILED = 2 };

typedef struct cs_job cs_job;
struct vpso {
    volatile LONG state; /* CS_STATE_PENDING / READY / FAILED */
    int is_native;       /* 1: slot 67 native parts, 0: +0x1f0 ACCC DXBC */
    VkPipeline pipe;
    VkPipelineLayout layout; /* g.layout, or g.dsl + a static-sampler set 1 (+ sampler heap set 2) */
    VkDescriptorSet sampler_set;
    VkDescriptorPool sampler_pool;
    VkDescriptorSetLayout sampler_layout;
    volatile LONG refs, untracked;
    uint64_t driver_bytes; /* per-pipeline serialized cache size, if available */
    int sampler_heap; /* abi.rs ABI 4: reads S# through the sampler window (set 2) */
    vr2_info info;
    uint32_t nb, serial;
    uint64_t code_id; /* FNV-1a 64 of the native ISA bytes (run-stable) */
    uint16_t table_slots[MAX_ROOT]; /* raw-table copy slots per root parameter (pso_stream.h) */
    vr2_binding *b; /* heap-allocated info.nbindings records (bounded by g.max_bindings) */
    char reject_reason[160];
    volatile LONG fail_logged;
    cs_job *volatile job; /* active deferred job while CS_STATE_PENDING; NULL once finished */
    vpso *shared_owner;
    /* Bounded pipeline LRU (story-loading 12.25), pipeline owners only
     * (shared_owner NULL); followers bind through their owner. */
    SRWLOCK pipe_lock;        /* pipe against eviction and re-creation */
    volatile LONG uses;       /* recorded lists + in-flight submissions (owner + followers) */
    volatile LONG64 last_use; /* GetTickCount64 of the last recorded dispatch */
    uint64_t dkey64;          /* corpus .cjob key to re-create from; 0: not evictable */
    VkPipelineLayout restore_layout; /* compile_module: create against this layout (re-creation) */
    vpso *lru_prev, *lru_next;
    int lru_listed;
};

/* ---- bounded pipeline LRU (story-loading 12.25) -------------------------
 * Every live VkPipeline costs device memory (about 0.6 MiB on NVIDIA; the
 * corpus held 1.55 GiB). While the local heap is under pressure, a sweeper
 * destroys the pipelines of owners no recorded list or in-flight submission
 * uses (uses == 0) and that were idle longest, until the resident estimate is
 * within budget / VISPOT_PSO_LRU_SHARE (default 16). The next dispatch that
 * records one re-creates it from its corpus record and the warm pipeline
 * store (0.5 ms mean, 65 ms worst measured) against the owner's existing
 * layout and sampler set. VISPOT_PSO_LRU=0 disables eviction. */
static SRWLOCK lru_lock = SRWLOCK_INIT;
static vpso *lru_head;
static volatile LONG64 lru_evicted, lru_restored, lru_restore_ms, lru_restore_max_ms, lru_restore_failed,
    lru_evicted_bytes;
static inline vpso *pso_owner(vpso *p) { return p->shared_owner ? p->shared_owner : p; }
static void use_hold(vpso *p) {
    vpso *o = pso_owner(p);
    InterlockedIncrement(&o->uses);
    InterlockedExchange64(&o->last_use, (LONG64)GetTickCount64());
}
static void use_put(vpso *p) { InterlockedDecrement(&pso_owner(p)->uses); }
static void lru_unregister(vpso *o) {
    AcquireSRWLockExclusive(&lru_lock);
    if (o->lru_listed) {
        if (o->lru_prev) o->lru_prev->lru_next = o->lru_next;
        else lru_head = o->lru_next;
        if (o->lru_next) o->lru_next->lru_prev = o->lru_prev;
        o->lru_listed = 0;
    }
    ReleaseSRWLockExclusive(&lru_lock);
}
static void lru_register(vpso *o, uint64_t dkey64);

static SRWLOCK pso_stats_lock = SRWLOCK_INIT;
static vkx_compute_stats pso_stats;

static void pso_put(vpso *p);
static void destroy_pso(vpso *p) {
    if (p->shared_owner) { pso_put(p->shared_owner); HeapFree(GetProcessHeap(), 0, p); return; }
    lru_unregister(p);
    if (p->b) HeapFree(GetProcessHeap(), 0, p->b);
    if (p->pipe) g.vkDestroyPipeline(g.vk, p->pipe, NULL);
    if (p->sampler_pool) g.vkDestroyDescriptorPool(g.vk, p->sampler_pool, NULL);
    if (p->layout && p->layout != g.layout && p->layout != g.layout_sh)
        g.vkDestroyPipelineLayout(g.vk, p->layout, NULL);
    if (p->sampler_layout) g.vkDestroyDescriptorSetLayout(g.vk, p->sampler_layout, NULL);
    HeapFree(GetProcessHeap(), 0, p);
}

static void pso_hold(vpso *p) { InterlockedIncrement(&p->refs); }
static void pso_put(vpso *p) {
    if (InterlockedDecrement(&p->refs)) return;
    AcquireSRWLockExclusive(&pso_stats_lock);
    pso_stats.retained--;
    pso_stats.retained_bytes -= p->driver_bytes;
    pso_stats.retained_unestimated -= !p->driver_bytes;
    ReleaseSRWLockExclusive(&pso_stats_lock);
    destroy_pso(p);
}

static void *rdna2_pso_slots[VS_XSLOTS];
static volatile LONG n_cs_serial;
static volatile LONG64 pcache_loads;
static HRESULT WINAPI pso_qi(void *o, const GUID *iid, void **out) { *out = o; InterlockedIncrement(&vs_meta(o)->refs); return S_OK; }
static ULONG WINAPI pso_addref(void *o) { return (ULONG)InterlockedIncrement(&vs_meta(o)->refs); }
static ULONG WINAPI pso_release(void *o) {
    vs_xmeta *m = vs_meta(o);
    LONG refs = InterlockedDecrement(&m->refs);
    if (refs) return (ULONG)refs;
    vpso *p = (vpso *)(uintptr_t)m->flags;
    AcquireSRWLockExclusive(&pso_stats_lock);
    pso_stats.live--;
    pso_stats.live_bytes -= p->driver_bytes;
    pso_stats.live_unestimated -= !p->driver_bytes;
    pso_stats.retained++;
    pso_stats.retained_bytes += p->driver_bytes;
    pso_stats.retained_unestimated += !p->driver_bytes;
    ReleaseSRWLockExclusive(&pso_stats_lock);
    vs_xobj_free(m);
    pso_put(p);
    return 0;
}

int vkx_is_pso(void *o) {
    /* Backend COM objects have no shim header before their vtable pointer. */
    return o && *(void ***)o == rdna2_pso_slots;
}

static _Thread_local char last_reject[160];
const char *vkx_last_reject(void) { return last_reject; }
uint32_t vkx_pso_serial(void *o) { return vkx_is_pso(o) ? ((const vpso *)(uintptr_t)vs_meta(o)->flags)->serial : 0; }
uint64_t vkx_pso_code_id(void *o) { return vkx_is_pso(o) ? ((const vpso *)(uintptr_t)vs_meta(o)->flags)->code_id : 0; }

/* Rejections are logged with the shader's code id (FNV-1a of the code
 * bytes, 0 = unknown): every one that names its shader (each is created
 * once), and "not ACCC" ones without an id once per power of two. */
static void *reject_id(const char *why, size_t len, const vr2_info *info, int common, uint64_t id) {
    snprintf(last_reject, sizeof last_reject, "%s", why);
    LONG k = InterlockedIncrement(&n_placeholder);
    static volatile LONG seen;
    if (!common || id || vs_should_log(InterlockedIncrement(&seen)) || k <= 8) {
        char cc[48] = "";
        if (info)
            for (int i = 0, o = 0; i < 8 && info->fourcc[i] && o < 40; i++)
                o += snprintf(cc + o, sizeof cc - o, "%.4s,", (const char *)&info->fourcc[i]);
        vs_log("d3d12_xs: RDNA2 compute PSO %016llx not translated (cs %zu B%s%s): %s [placeholders %ld, translated "
               "%ld]", (unsigned long long)id, len, cc[0] ? ", chunks " : "", cc, why, k, (long)n_translated);
    }
    return NULL;
}
static void *reject(const char *why, size_t len, const vr2_info *info, int common) {
    return reject_id(why, len, info, common, 0);
}

/* Static sampler from an immediate S# (RDNA2 SQ_IMG_SAMP words), shared
 * between pipelines (drivers cap the number of live VkSamplers). */
static VkSamplerAddressMode samp_address(uint32_t clamp) {
    switch (clamp) {
    case 0: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 1: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 2: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case 3: return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    }
}
static VkSampler static_sampler(const uint32_t w[4]) {
    static struct { uint32_t w[4]; VkSampler s; } cache[512];
    static uint32_t n;
    static SRWLOCK lk = SRWLOCK_INIT;
    VkSampler found = VK_NULL_HANDLE;
    AcquireSRWLockExclusive(&lk);
    for (uint32_t i = 0; i < n && !found; i++)
        if (!memcmp(cache[i].w, w, 16)) found = cache[i].s;
    if (!found && n < sizeof cache / sizeof *cache) {
        uint32_t mip = w[2] >> 26 & 3, cmp = w[0] >> 12 & 7, border = w[3] >> 30 & 3;
        static const VkBorderColor borders[4] = {VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,
                                                 VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK,
                                                 VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE,
                                                 VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK};
        VkSamplerCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
            .magFilter = (w[2] >> 20 & 1) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
            .minFilter = (w[2] >> 22 & 1) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
            .mipmapMode = mip == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
            .addressModeU = samp_address(w[0] & 7),
            .addressModeV = samp_address(w[0] >> 3 & 7),
            .addressModeW = samp_address(w[0] >> 6 & 7),
            .mipLodBias = (float)((int32_t)(w[2] << 18) >> 18) / 256.0f,
            .compareEnable = cmp != 0,
            .compareOp = (VkCompareOp)cmp,
            .minLod = (float)(w[1] & 0xfff) / 256.0f,
            /* MIP_FILTER none: sample the base level only. */
            .maxLod = mip == 0 ? 0.25f : (float)(w[1] >> 12 & 0xfff) / 256.0f,
            .borderColor = borders[border],
        };
        if (ci.maxLod < ci.minLod) ci.maxLod = ci.minLod;
        if (g.vkCreateSampler(g.vk, &ci, NULL, &found) == VK_SUCCESS) {
            memcpy(cache[n].w, w, 16);
            cache[n++].s = found;
        } else {
            found = VK_NULL_HANDLE;
        }
    }
    ReleaseSRWLockExclusive(&lk);
    return found;
}

/* Set 1 (abi.rs SAMPLER_SET) with the module's static samplers as immutable
 * samplers, and the pipeline layout {g.dsl, that set} (+ the sampler heap
 * set 2 when the module reads one). If precompile_dsl is non-NULL (offline
 * precompile), returns them for cleanup. */
static const char *make_sampler_set(vr2_module *m, uint32_t count, vpso *p, uint32_t **out_words,
                                    VkDescriptorSetLayout *precompile_dsl) {
    if (out_words) *out_words = NULL;
    if (precompile_dsl) *precompile_dsl = VK_NULL_HANDLE;
    if (count > g.max_static_samplers) return "static samplers exceed device limit";
    VkSampler *smp = HeapAlloc(GetProcessHeap(), 0, (size_t)count * sizeof *smp);
    uint32_t *words = HeapAlloc(GetProcessHeap(), 0, (size_t)count * 4 * sizeof *words);
    if (!smp || !words) {
        if (smp) HeapFree(GetProcessHeap(), 0, smp);
        if (words) HeapFree(GetProcessHeap(), 0, words);
        return "out of memory";
    }
    const char *err = NULL;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t *w = words + (size_t)i * 4;
        if (!vr2.sampler(m, i, w) || !(smp[i] = static_sampler(w))) { err = "static sampler creation failed"; break; }
    }
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    if (!err) {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_SAMPLER, count, VK_SHADER_STAGE_COMPUTE_BIT, smp};
        VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                               .bindingCount = 1, .pBindings = &b};
        VkDescriptorSetLayout sets[3] = {g.dsl, VK_NULL_HANDLE, g.sdsl};
        if (g.vkCreateDescriptorSetLayout(g.vk, &dci, NULL, &dsl) != VK_SUCCESS) err = "sampler set layout";
        else {
            sets[1] = dsl;
            VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, PC_BYTES /* abi.rs PC_SIZE */};
            VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                              .setLayoutCount = p->sampler_heap ? 3 : 2,
                                              .pSetLayouts = sets, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
            if (g.vkCreatePipelineLayout(g.vk, &pli, NULL, &p->layout) != VK_SUCCESS) err = "sampler pipeline layout";
            else if (!precompile_dsl) { /* runtime needs a descriptor set; precompile only needs layout */
                VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_SAMPLER, count};
                VkDescriptorPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1,
                                                 .poolSizeCount = 1, .pPoolSizes = &ps};
                if (g.vkCreateDescriptorPool(g.vk, &pi, NULL, &pool) != VK_SUCCESS) err = "sampler descriptor pool";
                else {
                    VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                                      .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &dsl};
                    if (g.vkAllocateDescriptorSets(g.vk, &ai, &p->sampler_set) != VK_SUCCESS) err = "sampler descriptor set";
                }
            }
        }
    }
    HeapFree(GetProcessHeap(), 0, smp);
    if (err) {
        if (pool) g.vkDestroyDescriptorPool(g.vk, pool, NULL);
        if (p->layout && p->layout != g.layout && p->layout != g.layout_sh) {
            g.vkDestroyPipelineLayout(g.vk, p->layout, NULL);
            p->layout = VK_NULL_HANDLE;
        }
        if (dsl) g.vkDestroyDescriptorSetLayout(g.vk, dsl, NULL);
        HeapFree(GetProcessHeap(), 0, words);
        return err;
    }
    if (out_words) *out_words = words;
    else HeapFree(GetProcessHeap(), 0, words);
    if (precompile_dsl) *precompile_dsl = dsl;
    else { p->sampler_layout = dsl; p->sampler_pool = pool; }
    return NULL;
}

static uint64_t code_fnv(const void *code, size_t len) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < len; i++) h = (h ^ ((const uint8_t *)code)[i]) * 0x100000001b3ull;
    return h;
}
/* VISPOT_PSO_DUMP=<id>[,...] (diagnostics) also covers compute PSOs by code id
 * (the id the creation log and GPU crumbs print): writes the native parts to
 * .cache/pso-dump/<id>-cs-<part>.bin for offline translation. Small samples only. */
static void pso_dump_cs(uint64_t id, const char *part, const void *data, size_t len) {
    char list[512], dir[MAX_PATH], path[MAX_PATH + 96];
    DWORD n = GetEnvironmentVariableA("VISPOT_PSO_DUMP", list, sizeof list);
    if (!n || n >= sizeof list || !data || !len) return;
    int hit = 0;
    for (char *q = list; *q && !hit;) {
        char *end;
        unsigned long long v = strtoull(q, &end, 16);
        if (end == q) break;
        hit = v == id;
        q = *end ? end + 1 : end;
    }
    n = GetEnvironmentVariableA("VKD3D_SHADER_CACHE_PATH", dir, sizeof dir);
    if (!hit || !n || n >= sizeof dir - 64 || dir[0] != '/') return;
    snprintf(path, sizeof path, "Z:%s/../pso-dump", dir);
    CreateDirectoryA(path, NULL);
    snprintf(path, sizeof path, "Z:%s/../pso-dump/%016llx-cs-%s.bin", dir, (unsigned long long)id, part);
    HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD w;
    WriteFile(f, data, (DWORD)len, &w, NULL);
    CloseHandle(f);
    vs_log("d3d12_xs: dumped native compute part %s of PSO id %016llx (%zu B)", part, (unsigned long long)id, len);
}

/* Fast check: does a DXBC container carry an ACCC chunk? Non-ACCC containers
 * (e.g. XboxBvhBuilder's SM 6.5 DXIL) are rejected synchronously without
 * spawning a background compute job. */
static int dxbc_has_accc(const void *code, size_t len) {
    const uint8_t *c = code;
    if (!c || len < 32 || memcmp(c, "DXBC", 4)) return 0;
    uint32_t count;
    memcpy(&count, c + 28, 4);
    if (count > 64) count = 64;
    for (uint32_t i = 0; i < count && 32 + 4 * (size_t)i + 4 <= len; i++) {
        uint32_t off;
        memcpy(&off, c + 32 + 4 * i, 4);
        if ((size_t)off + 8 <= len && !memcmp(c + off, "ACCC", 4)) return 1;
    }
    return 0;
}

/* Compiles a translated vr2_module into `p` through the per-pipeline compute
 * store (pipeline_cache.c). Consumes `m`. If `precompile_skip` is non-zero and
 * the pipeline is already stored on disk, skips compilation and sets *skipped=1.
 * Returns 1 on success, 0 on failure (reason in err_buf). */
static int compile_module(vr2_module *m, size_t len, const char *origin, uint64_t code_id, int hold_title,
                          volatile LONG *priority, int precompile_only, vpso *p, char err_buf[160],
                          LONG64 *create_ms_out, BOOL *giant_out, int *skipped_out) {
    if (create_ms_out) *create_ms_out = 0;
    if (giant_out) *giant_out = FALSE;
    if (skipped_out) *skipped_out = 0;
    vr2_info info;
    vr2.info(m, &info);
    const char *why = NULL;
    char buf[160];
    if (info.nbindings > g.max_bindings) why = "binding records exceed device limit";
    else if (info.user_sgprs > 16) why = "more than 16 user SGPRs";
    else if (info.subgroup_size != g.subgroup_size && !g.subgroup_ctl) {
        snprintf(buf, sizeof buf, "needs subgroup size %u (device %u, no size control)", info.subgroup_size, g.subgroup_size);
        why = buf;
    }
    vr2_binding *bindings = NULL;
    if (!why && info.nbindings) {
        bindings = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (size_t)info.nbindings * sizeof *bindings);
        if (!bindings) why = "out of memory";
    }
    memset(p->table_slots, 0, sizeof p->table_slots);
    p->sampler_heap = 0;
    p->layout = VK_NULL_HANDLE;
    p->sampler_set = VK_NULL_HANDLE;
    for (uint32_t i = 0; !why && i < info.nbindings; i++) {
        vr2.binding(m, i, &bindings[i]);
        uint32_t k = bindings[i].kind;
        if (k == VR2_BIND_STATIC_SAMPLER) continue;
        if (k == VR2_BIND_RESOURCE_HEAP) { /* abi.rs ABI 6: unrecorded bindless resource heap SGPR */
            if (bindings[i].user_sgpr >= 16) why = "user SGPR out of range";
            continue;
        }
        if (k == VR2_BIND_SAMPLER_HEAP || k == VR2_BIND_SAMPLER_TABLE) {
            p->sampler_heap = 1;
            if (bindings[i].user_sgpr >= 16) why = "user SGPR out of range";
            else if (k == VR2_BIND_SAMPLER_TABLE && bindings[i].root_param >= MAX_ROOT)
                why = "root parameter index out of range";
            else if (!g.layout_sh) why = "no sampler heap layout";
            else {
                char off[4];
                DWORD n = GetEnvironmentVariableA("VISPOT_CS_SAMPLER_HEAP", off, sizeof off);
                if (n == 1 && off[0] == '0')
                    why = "sampler-heap compute disabled (VISPOT_CS_SAMPLER_HEAP=0)";
            }
            continue;
        }
        if (k != VR2_BIND_SRV_TABLE && k != VR2_BIND_UAV_TABLE && k != VR2_BIND_CBV_TABLE && k != VR2_BIND_ROOT_CBV &&
            k != VR2_BIND_ROOT_VSHARP) {
            snprintf(buf, sizeof buf, "binding kind %u (user SGPR %u) not supported for compute", k, bindings[i].user_sgpr);
            why = buf;
        }
        else if (bindings[i].root_param >= MAX_ROOT) why = "root parameter index out of range";
        else if (bindings[i].user_sgpr + (k == VR2_BIND_ROOT_CBV) + 3 * (k == VR2_BIND_ROOT_VSHARP) >= 16)
            why = "user SGPR out of range";
        else if (k == VR2_BIND_SRV_TABLE || k == VR2_BIND_UAV_TABLE || k == VR2_BIND_CBV_TABLE) {
            uint16_t slots = raw_table_slots(vr2.table_bytes(m, bindings[i].user_sgpr));
            if (slots > p->table_slots[bindings[i].root_param]) p->table_slots[bindings[i].root_param] = slots;
        }
    }
    uint32_t *smp_words = NULL;
    VkDescriptorSetLayout tmp_dsl = VK_NULL_HANDLE;
    if (!why) {
        p->layout = p->sampler_heap ? g.layout_sh : g.layout;
        if (info.nsamplers) {
            why = make_sampler_set(m, info.nsamplers, p, &smp_words,
                                   precompile_only || p->restore_layout ? &tmp_dsl : NULL);
        }
    }
    if (why) {
        snprintf(err_buf, 160, "%s", why);
        if (bindings) HeapFree(GetProcessHeap(), 0, bindings);
        if (smp_words) HeapFree(GetProcessHeap(), 0, smp_words);
        vr2.free(m);
        return 0;
    }
    p->nb = info.nbindings;
    p->info = info;
    p->b = bindings;
    size_t nw = 0;
    const uint32_t *words = vr2.words(m, &nw);
    const VkPipelineShaderStageCreateFlags stage_flags =
        g.full_subgroups && info.local_size[0] % info.subgroup_size == 0
            ? VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT : 0;
    const pstore_cs_state cs_st = {
        .translator_abi = VR2_ABI,
        .emitter_rev = g.emitter_rev,
        .driver = g.drv_id,
        .subgroup_size = info.subgroup_size,
        .subgroup_ctl = (uint32_t)g.subgroup_ctl,
        .stage_flags = (uint32_t)stage_flags,
        .sampler_heap = (uint32_t)p->sampler_heap,
        .nsamplers = info.nsamplers,
    };
    uint64_t key[2] = {0, 0};
    const int use_store = pstore_cs_enabled();
    if (use_store) pstore_cs_key(key, &cs_st, smp_words, words, nw);
    if (smp_words) HeapFree(GetProcessHeap(), 0, smp_words);

    const int warm = use_store && pstore_cs_exists(key);
    /* precompile_only 2: the first precompile pass defers giant modules
     * (*skipped_out = 2) so they do not hold workers behind the giant limit
     * while the cheap majority waits. */
    const int defer = precompile_only == 2 && !warm && nw * 4 > (1u << 20);
    if (precompile_only && (warm || defer)) {
        if (skipped_out) *skipped_out = warm ? 1 : 2;
        if (p->layout && p->layout != g.layout && p->layout != g.layout_sh)
            g.vkDestroyPipelineLayout(g.vk, p->layout, NULL);
        if (tmp_dsl) g.vkDestroyDescriptorSetLayout(g.vk, tmp_dsl, NULL);
        if (bindings) HeapFree(GetProcessHeap(), 0, bindings);
        p->b = NULL;
        vr2.free(m);
        return 1;
    }

    VkShaderModuleCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = nw * 4, .pCode = words};
    VkShaderModule sm = VK_NULL_HANDLE;
    VkResult r = g.vkCreateShaderModule(g.vk, &si, NULL, &sm);
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo rss = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
        .requiredSubgroupSize = info.subgroup_size};
    VkComputePipelineCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .pNext = g.subgroup_ctl ? &rss : NULL,
                  .flags = stage_flags,
                  .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                  .module = sm,
                  .pName = "main"},
        .layout = p->restore_layout ? p->restore_layout : p->layout};
    if (!precompile_only && nw >= 200000 && !warm) {
        vs_log("d3d12_xs: RDNA2 compute pipeline %016llx: compiling %zu SPIR-V words (%s %zu B, cold)",
               (unsigned long long)code_id, nw, origin, len);
    }
    /* The driver can recompile even when a cache blob is present. */
    const size_t spv_bytes = nw * 4;
    const BOOL heavy = spv_bytes >= (256u << 10);
    const BOOL giant = spv_bytes > (1u << 20);
    if (giant_out) *giant_out = giant;
    if (hold_title) title_hold_begin();
    uint64_t pcache_h = 0;
    int hit = 0;
    const int cached = use_store && r == VK_SUCCESS && pstore_cs_begin(key, &pcache_h, &hit, &p->driver_bytes);
    if (hit) InterlockedIncrement64(&pcache_loads);
    const VkPipelineCache cache = (VkPipelineCache)pcache_h;
    BOOL refresh = FALSE;
    ULONGLONG ms = 0, admission_ms = 0;
    if (r == VK_SUCCESS) {
        /* Prove that a heavy cache hit can load without compilation before
         * bypassing the memory and giant limits. The driver may reject a
         * valid cache blob or decide that it still needs to compile. */
        BOOL loaded = FALSE;
        if (heavy && hit && g.pipeline_cache_control) {
            ci.flags = VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
            ULONGLONG t0 = GetTickCount64();
            loaded = g.vkCreateComputePipelines(g.vk, cache, 1, &ci, NULL, &p->pipe) == VK_SUCCESS;
            ms = GetTickCount64() - t0;
            ci.flags = 0;
            refresh = !loaded;
        }
        if (!loaded) {
            /* Background compiles of any size also wait for host memory: the
             * driver compiler holds hundreds of MiB per large module, and ten
             * at once left ~1.3 GB of 15 GB free during boot (run dc3a). */
            const BOOL admit = heavy || (!precompile_only && !InterlockedCompareExchange(priority, 0, 0));
            const ULONGLONG admission_start = GetTickCount64();
            if (admit) compile_admit(giant, spv_bytes, priority);
            const ULONGLONG t0 = GetTickCount64();
            admission_ms = t0 - admission_start;
            r = g.vkCreateComputePipelines(g.vk, cache, 1, &ci, NULL, &p->pipe);
            ms += GetTickCount64() - t0;
            if (cached && r != VK_SUCCESS) {
                pstore_cs_end(key, pcache_h, hit, 0, refresh, ms, &p->driver_bytes);
                /* Retry with a fresh cache so successful recovery also
                 * replaces the rejected artifact for the next launch. */
                uint64_t retry_cache = 0;
                vkx_pipeline_cache_create(NULL, 0, &retry_cache);
                const ULONGLONG retry_start = GetTickCount64();
                r = g.vkCreateComputePipelines(g.vk, (VkPipelineCache)retry_cache, 1, &ci, NULL, &p->pipe);
                const ULONGLONG retry_ms = GetTickCount64() - retry_start;
                ms += retry_ms;
                pstore_cs_end(key, retry_cache, 0, r == VK_SUCCESS, 0, retry_ms, &p->driver_bytes);
            } else if (cached) {
                pstore_cs_end(key, pcache_h, hit, 1, refresh, ms, &p->driver_bytes);
            }
            if (admit) compile_done(giant);
        } else {
            pstore_cs_end(key, pcache_h, hit, 1, 0, ms, &p->driver_bytes);
        }
    }
    if (hold_title) title_hold_end();
    if (create_ms_out) *create_ms_out = (LONG64)ms;
    if (!precompile_only && (ms >= 1000 || admission_ms >= 1000)) {
        static volatile LONG slow;
        LONG k = InterlockedIncrement(&slow);
        if (k <= 64 || vs_should_log(k))
            vs_log("d3d12_xs: RDNA2 compute pipeline #%ld (%016llx) took %.1f s after %.1f s admission (%zu SPIR-V words, %s)",
                   (long)k, (unsigned long long)code_id, ms / 1000.0, admission_ms / 1000.0, nw,
                   refresh ? "store needed compile" : hit ? "store hit" : "cold");
    }
    if (sm) g.vkDestroyShaderModule(g.vk, sm, NULL);
    vr2.free(m);
    if (p->restore_layout) { /* re-creation keeps the owner's layout and sampler set */
        if (p->layout && p->layout != g.layout && p->layout != g.layout_sh)
            g.vkDestroyPipelineLayout(g.vk, p->layout, NULL);
        p->layout = VK_NULL_HANDLE;
        if (tmp_dsl) g.vkDestroyDescriptorSetLayout(g.vk, tmp_dsl, NULL);
        tmp_dsl = VK_NULL_HANDLE;
    }
    if (precompile_only) {
        if (p->pipe) { g.vkDestroyPipeline(g.vk, p->pipe, NULL); p->pipe = VK_NULL_HANDLE; }
        if (p->layout && p->layout != g.layout && p->layout != g.layout_sh) {
            g.vkDestroyPipelineLayout(g.vk, p->layout, NULL);
            p->layout = VK_NULL_HANDLE;
        }
        if (tmp_dsl) g.vkDestroyDescriptorSetLayout(g.vk, tmp_dsl, NULL);
        if (bindings) { HeapFree(GetProcessHeap(), 0, bindings); p->b = NULL; }
    }
    if (precompile_only && r == VK_SUCCESS && !pstore_cs_exists(key)) {
        snprintf(err_buf, 160, "no usable compute pipeline cache was persisted");
        return 0;
    }
    if (r != VK_SUCCESS) {
        snprintf(err_buf, 160, "Vulkan pipeline creation failed (%d)", r);
        if (!precompile_only && bindings) { HeapFree(GetProcessHeap(), 0, bindings); p->b = NULL; }
        return 0;
    }
    if (!precompile_only) {
        LONG nt = InterlockedIncrement(&n_translated);
        if (nt <= 16 || vs_should_log(nt) || nw >= 200000 || ms >= 1000)
            vs_log("d3d12_xs: RDNA2 compute PSO #%u id %016llx translated (%s %zu B, %s, %s, %llu ms, local %ux%ux%u, "
                   "wave%u, %u bindings, %u static samplers, %zu SPIR-V words) [placeholders %ld]",
                   p->serial, (unsigned long long)code_id, origin, len, info.from_cache ? "spv hit" : "translated",
                   hit ? "store hit" : "store miss", (unsigned long long)ms, info.local_size[0], info.local_size[1],
                   info.local_size[2], info.wave_size, info.nbindings, info.nsamplers, nw, (long)n_placeholder);
    }
    return 1;
}

/* ---- deferred compute PSO worker pool + corpus (.cjob) ------------------ */
#define CJOB_MAGIC 0x4a435356u /* "VSCJ" */
typedef struct {
    uint32_t magic, version; /* CJOB_MAGIC, 1 */
    uint32_t is_parts;       /* 0: ACCC DXBC, 1: native 4-part */
    uint32_t hw_len, id_len, code_len, bind_len;
} cjob_record;

typedef struct cs_follower {
    struct cs_follower *next;
    vpso *pso;
    void *obj;
} cs_follower;

struct cs_job {
    struct cs_job *next;  /* FIFO queue link while queued */
    struct cs_job *hnext; /* active hash bucket link */
    int queued;           /* CS_Q_BACKGROUND / CS_Q_URGENT while queued, 0 once claimed */
    volatile LONG priority; /* promoted by a bind or first use */
    int is_parts;
    uint8_t *buf; /* owned copy: [code] or [hw|id|code|bind] */
    size_t hw_len, id_len, code_len, bind_len;
    uint64_t code_id;
    uint64_t dkey[2];
    ULONGLONG queued_at;
    vpso *owner;
    void *owner_obj;
    cs_follower *followers;
};

#define CS_ACTIVE_BUCKETS 1024
/* Two FIFOs under cs_q_lock. Every new job enters the background queue, served
 * by niced workers (title_background_worker). A bind or first use of a still
 * queued job moves it to the urgent queue, served by a few workers at the
 * title's priority; a dispatch that finds its job still queued compiles it
 * inline instead. */
enum { CS_Q_BACKGROUND = 1, CS_Q_URGENT = 2 };
typedef struct { cs_job *head, *tail; } cs_fifo;
static CRITICAL_SECTION cs_q_lock;
static CONDITION_VARIABLE cs_q_cv = CONDITION_VARIABLE_INIT;  /* background queue */
static CONDITION_VARIABLE cs_uq_cv = CONDITION_VARIABLE_INIT; /* urgent queue */
static CONDITION_VARIABLE cs_done_cv = CONDITION_VARIABLE_INIT;
static cs_fifo cs_fifos[3]; /* [CS_Q_BACKGROUND], [CS_Q_URGENT] */
static volatile LONG cs_urgent_moves;

static void cs_fifo_push(cs_job *j, int q) {
    cs_fifo *f = &cs_fifos[q];
    j->next = NULL;
    j->queued = q;
    if (f->tail) f->tail->next = j;
    else f->head = j;
    f->tail = j;
}
static cs_job *cs_fifo_pop(int q) {
    cs_fifo *f = &cs_fifos[q];
    cs_job *j = f->head;
    if (!j) return NULL;
    f->head = j->next;
    if (!f->head) f->tail = NULL;
    j->next = NULL;
    j->queued = 0;
    return j;
}
/* Unlinks queued job j from its FIFO. Returns 1 if it was there. */
static int cs_fifo_unlink(cs_job *j) {
    if (!j->queued) return 0;
    cs_fifo *f = &cs_fifos[j->queued];
    for (cs_job *prev = NULL, *it = f->head; it; prev = it, it = it->next) {
        if (it != j) continue;
        if (prev) prev->next = j->next;
        else f->head = j->next;
        if (f->tail == j) f->tail = prev;
        j->next = NULL;
        j->queued = 0;
        return 1;
    }
    return 0;
}
static cs_job *cs_active[CS_ACTIVE_BUCKETS];
static volatile LONG cs_q_len;
static volatile LONG cs_done_cnt, cs_fail_cnt, cs_giant_cnt, cs_joined_cnt, cs_last_logged;
static volatile LONG cs_disp_waits, cs_disp_steals;
static volatile LONG cs_hist[6]; /* <10ms, <100ms, <1s, <10s, <30s, >=30s */
static volatile LONG64 cs_qwait_ms, cs_qwait_max, cs_tr_ms, cs_tr_max, cs_cr_ms, cs_cr_max, cs_dwait_ms, cs_dwait_max;

static void cs_max64(volatile LONG64 *m, LONG64 v) {
    for (LONG64 o = *m; v > o; o = *m)
        if (InterlockedCompareExchange64(m, v, o) == o) break;
}

static void cs_jobs_log(const char *why) {
    LONG d = cs_done_cnt;
    char st[256];
    pstore_cs_stats(st, sizeof st);
    vs_log("d3d12_xs: compute jobs (%s) at %.0f s: %ld done, %ld failed, %ld queued, %ld giant | qwait mean %.0f max %lld ms"
           " | translate mean %.1f max %lld ms | create mean %.1f max %lld ms, <10ms %ld <100ms %ld <1s %ld <10s %ld"
           " <30s %ld >=30s %ld | joined %ld | urgent %ld | dispatch-waits %ld (stole %ld, total %lld ms, max %lld ms) | %s",
           why, vs_uptime_s(), (long)d, (long)cs_fail_cnt, (long)cs_q_len, (long)cs_giant_cnt,
           d ? (double)cs_qwait_ms / d : 0.0, (long long)cs_qwait_max, d ? (double)cs_tr_ms / d : 0.0,
           (long long)cs_tr_max, d ? (double)cs_cr_ms / d : 0.0, (long long)cs_cr_max, (long)cs_hist[0],
           (long)cs_hist[1], (long)cs_hist[2], (long)cs_hist[3], (long)cs_hist[4], (long)cs_hist[5],
           (long)cs_joined_cnt, (long)cs_urgent_moves, (long)cs_disp_waits, (long)cs_disp_steals, (long long)cs_dwait_ms,
           (long long)cs_dwait_max, st);
}

static void cs_jobs_note(LONG64 wait, LONG64 tr, LONG64 cr, BOOL giant, BOOL ok) {
    if (!ok) InterlockedIncrement(&cs_fail_cnt);
    if (giant) InterlockedIncrement(&cs_giant_cnt);
    InterlockedAdd64(&cs_qwait_ms, wait);
    cs_max64(&cs_qwait_max, wait);
    InterlockedAdd64(&cs_tr_ms, tr);
    cs_max64(&cs_tr_max, tr);
    InterlockedAdd64(&cs_cr_ms, cr);
    cs_max64(&cs_cr_max, cr);
    InterlockedIncrement(&cs_hist[cr < 10 ? 0 : cr < 100 ? 1 : cr < 1000 ? 2 : cr < 10000 ? 3 : cr < 30000 ? 4 : 5]);
    LONG d = InterlockedIncrement(&cs_done_cnt);
    if (d % 128 == 0) cs_jobs_log("every 128");
    else if (cs_q_len == 0 && d - cs_last_logged >= 16) {
        InterlockedExchange(&cs_last_logged, d);
        cs_jobs_log("queue empty");
    }
}

static void cs_job_key(uint64_t key[2], int is_parts, const void *buf, size_t total, size_t hw_len, size_t id_len,
                       size_t code_len, size_t bind_len) {
    const uint64_t hdr[5] = {(uint64_t)is_parts, hw_len, id_len, code_len, bind_len};
    const D3D12_SHADER_BYTECODE s = {buf, total};
    pcache_key(key, &s, 1, hdr, sizeof hdr);
}

static void cs_job_record(const cs_job *j) {
    if (!corpus_dir()[0]) return;
    const size_t payload = j->is_parts ? (j->hw_len + j->id_len + j->code_len + j->bind_len) : j->code_len;
    const size_t total = sizeof(cjob_record) + payload;
    cjob_record *r = HeapAlloc(GetProcessHeap(), 0, total);
    if (!r) return;
    r->magic = CJOB_MAGIC;
    r->version = 1;
    r->is_parts = (uint32_t)j->is_parts;
    r->hw_len = (uint32_t)j->hw_len;
    r->id_len = (uint32_t)j->id_len;
    r->code_len = (uint32_t)j->code_len;
    r->bind_len = (uint32_t)j->bind_len;
    memcpy(r + 1, j->buf, payload);
    const uint64_t dkey64 = j->dkey[0] ^ (j->dkey[1] * 0x9e3779b97f4a7c15ull);
    corpus_put_cs(dkey64, r, total);
    HeapFree(GetProcessHeap(), 0, r);
}

static void cs_publish_result(vpso *dst, vpso *owner, const vpso *src, int ok, const char *err) {
    if (ok) {
        if (dst != owner) {
            pso_hold(owner);
            dst->shared_owner = owner;
        } else {
            dst->sampler_pool = src->sampler_pool;
            dst->sampler_layout = src->sampler_layout;
            AcquireSRWLockExclusive(&pso_stats_lock);
            dst->driver_bytes = src->driver_bytes;
            pso_stats.live_bytes += dst->driver_bytes;
            pso_stats.live_unestimated -= !!dst->driver_bytes;
            ReleaseSRWLockExclusive(&pso_stats_lock);
        }
        dst->pipe = src->pipe;
        dst->layout = src->layout;
        dst->sampler_set = src->sampler_set;
        dst->sampler_heap = src->sampler_heap;
        dst->info = src->info;
        dst->nb = src->nb;
        dst->b = src->b;
        memcpy(dst->table_slots, src->table_slots, sizeof dst->table_slots);
        InterlockedExchange(&dst->state, CS_STATE_READY);
    } else {
        snprintf(dst->reject_reason, sizeof dst->reject_reason, "%s", err ? err : "failed");
        InterlockedExchange(&dst->state, CS_STATE_FAILED);
    }
    dst->job = NULL;
}

static void cs_job_run(cs_job *j, int on_waiter) {
    const ULONGLONG t_start = GetTickCount64();
    const char *origin = j->is_parts ? "native cs" : "cs";
    vr2_module *m = NULL;
    int rc;
    if (j->is_parts) {
        const uint8_t *hw = j->buf;
        const uint8_t *id = hw + j->hw_len;
        const uint8_t *code = id + j->id_len;
        const uint8_t *bind = code + j->code_len;
        rc = vr2.translate_parts(hw, j->hw_len, id, j->id_len, code, j->code_len, bind, j->bind_len, g.ftz32,
                                 g.cache_dir[0] ? g.cache_dir : NULL, &m);
    } else {
        rc = vr2.translate(j->buf, j->code_len, g.ftz32, g.cache_dir[0] ? g.cache_dir : NULL, &m);
    }
    const ULONGLONG t_translated = GetTickCount64();

    vpso res = {0};
    res.serial = j->owner->serial;
    res.code_id = j->code_id;
    char err[160] = "";
    LONG64 create_ms = 0;
    BOOL giant = FALSE;
    int ok = 0;
    if (rc != VR2_OK) {
        snprintf(err, sizeof err, "%s%s: %s", j->is_parts ? "native: " : "",
                 rc == VR2_NOT_ACCC ? "not ACCC" : rc == VR2_PARSE_ERROR ? "parse error" : "unsupported",
                 vr2.last_error());
        reject_id(err, j->code_len, NULL, rc == VR2_NOT_ACCC, j->code_id);
    } else {
        ok = compile_module(m, j->code_len, origin, j->code_id, on_waiter, &j->priority, 0, &res, err, &create_ms, &giant, NULL);
        if (!ok) {
            reject_id(err, j->code_len, &res.info, 0, j->code_id);
            if (res.pipe) g.vkDestroyPipeline(g.vk, res.pipe, NULL);
            if (res.sampler_pool) g.vkDestroyDescriptorPool(g.vk, res.sampler_pool, NULL);
            if (res.layout && res.layout != g.layout && res.layout != g.layout_sh)
                g.vkDestroyPipelineLayout(g.vk, res.layout, NULL);
            if (res.sampler_layout) g.vkDestroyDescriptorSetLayout(g.vk, res.sampler_layout, NULL);
        }
    }

    EnterCriticalSection(&cs_q_lock);
    for (cs_job **pp = &cs_active[j->dkey[0] % CS_ACTIVE_BUCKETS]; *pp; pp = &(*pp)->hnext) {
        if (*pp == j) { *pp = j->hnext; break; }
    }
    cs_follower *f = j->followers;
    j->followers = NULL;
    cs_publish_result(j->owner, j->owner, &res, ok, err);
    for (cs_follower *it = f; it; it = it->next) cs_publish_result(it->pso, j->owner, &res, ok, err);
    WakeAllConditionVariable(&cs_done_cv);
    LeaveCriticalSection(&cs_q_lock);
    if (ok) lru_register(j->owner, j->dkey[0] ^ (j->dkey[1] * 0x9e3779b97f4a7c15ull));

    while (f) {
        cs_follower *n = f->next;
        pso_release(f->obj);
        HeapFree(GetProcessHeap(), 0, f);
        f = n;
    }
    pso_release(j->owner_obj);
    HeapFree(GetProcessHeap(), 0, j->buf);
    cs_jobs_note((LONG64)(t_start - j->queued_at), (LONG64)(t_translated - t_start), create_ms, giant, ok);
    HeapFree(GetProcessHeap(), 0, j);
}

static int vkx_heap_budget(VkPhysicalDeviceMemoryBudgetPropertiesEXT *budget, VkPhysicalDeviceMemoryProperties2 *props) {
    if (!g.vkGetPhysicalDeviceMemoryProperties2) return 0;
    *budget = (VkPhysicalDeviceMemoryBudgetPropertiesEXT){
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    *props = (VkPhysicalDeviceMemoryProperties2){
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, .pNext = budget};
    g.vkGetPhysicalDeviceMemoryProperties2(g.phys, props);
    return 1;
}

/* A warm cache hit still creates a driver object. Stop speculative creation
 * when the local heap has reached the same reserve as the backend allocator.
 * Sample outside the queue lock so promotions and first use keep their path.
 * The pause starts at the allocator's own reserve (budget/16), but with the
 * sysmem fallback the allocator keeps the heap there, so a pause that ends only
 * below that line never ended (int1c, story-loading 12.23-12.24). It now ends
 * below budget/8 (hysteresis), and while it lasts one job per
 * CS_BG_TRICKLE_MS still runs (about 0.6 MiB of pipeline memory each), so
 * queued warming finishes instead of becoming urgent compiles on first use. */
#define CS_BG_TRICKLE_MS 500
static int cs_background_has_room(void) {
    /* VISPOT_CS_BACKGROUND_BUDGET=0: never pause. */
    static int gate = -1;
    if (gate < 0) {
        char v[4];
        gate = !(GetEnvironmentVariableA("VISPOT_CS_BACKGROUND_BUDGET", v, sizeof v) == 1 && v[0] == '0');
    }
    if (!gate) return 1;
    static SRWLOCK lock = SRWLOCK_INIT;
    static ULONGLONG next_sample, paused_at, last_trickle;
    static LONG trickled;
    static int room = 1;
    AcquireSRWLockExclusive(&lock);
    const ULONGLONG now = GetTickCount64();
    if (now >= next_sample) {
        VkPhysicalDeviceMemoryBudgetPropertiesEXT budget;
        VkPhysicalDeviceMemoryProperties2 props;
        int high = 0, low = 1;
        if (vkx_heap_budget(&budget, &props)) {
            for (uint32_t i = 0; i < props.memoryProperties.memoryHeapCount; ++i) {
                VkMemoryHeapFlags flags = props.memoryProperties.memoryHeaps[i].flags;
                VkDeviceSize limit = budget.heapBudget[i];
                if (!(flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) || !limit) continue;
                if (budget.heapUsage[i] >= limit - limit / 16) high = 1;
                if (budget.heapUsage[i] >= limit - limit / 8) low = 0;
            }
        }
        const int permitted = room ? !high : low;
        if (permitted != room) {
            if (permitted)
                vs_log("d3d12_xs: background compute creation resumed by local heap budget after %llu ms (%ld trickled)",
                       (unsigned long long)(now - paused_at), trickled);
            else
                vs_log("d3d12_xs: background compute creation paused by local heap budget");
            paused_at = now;
            trickled = 0;
        }
        room = permitted;
        next_sample = now + 100;
    }
    int permitted = room;
    if (!permitted && now - last_trickle >= CS_BG_TRICKLE_MS) {
        last_trickle = now;
        trickled++;
        permitted = 1;
    }
    ReleaseSRWLockExclusive(&lock);
    return permitted;
}

static DWORD WINAPI cs_worker(void *arg) {
    const int q = (int)(intptr_t)arg;
    if (q == CS_Q_BACKGROUND) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        title_background_worker();
    } else {
        title_hold_worker();
    }
    CONDITION_VARIABLE *cv = q == CS_Q_URGENT ? &cs_uq_cv : &cs_q_cv;
    for (;;) {
        EnterCriticalSection(&cs_q_lock);
        while (!cs_fifos[q].head) SleepConditionVariableCS(cv, &cs_q_lock, INFINITE);
        if (q == CS_Q_BACKGROUND) {
            LeaveCriticalSection(&cs_q_lock);
            int room = cs_background_has_room();
            EnterCriticalSection(&cs_q_lock);
            if (!room) {
                SleepConditionVariableCS(cv, &cs_q_lock, 100);
                LeaveCriticalSection(&cs_q_lock);
                continue;
            }
        }
        cs_job *j = cs_fifo_pop(q);
        LeaveCriticalSection(&cs_q_lock);
        if (!j) continue;
        InterlockedDecrement(&cs_q_len);
        cs_job_run(j, 0);
    }
    return 0;
}

static INIT_ONCE cs_pool_once = INIT_ONCE_STATIC_INIT;
static int cs_workers, cs_urgent_workers;
static BOOL CALLBACK cs_pool_init(INIT_ONCE *o, void *p, void **c) {
    (void)o; (void)p; (void)c;
    InitializeCriticalSection(&cs_q_lock);
    char e[8];
    DWORD n = GetEnvironmentVariableA("VISPOT_CS_ASYNC_THREADS", e, sizeof e);
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    /* Background compiles only warm the store ahead of first use (the corpus
     * and `vispot precompile` warm the rest), so few workers suffice; many
     * competed with the title for host memory and CPU during boot. */
    int threads = n && n < sizeof e ? atoi(e) : (int)si.dwNumberOfProcessors / 8;
    if (threads < 1) threads = 1;
    n = GetEnvironmentVariableA("VISPOT_CS_URGENT_THREADS", e, sizeof e);
    int urgent = n && n < sizeof e ? atoi(e) : (int)si.dwNumberOfProcessors / 8;
    if (urgent < 1) urgent = 1;
    for (int i = 0; i < threads + urgent; i++) {
        const int q = i < threads ? CS_Q_BACKGROUND : CS_Q_URGENT;
        HANDLE t = CreateThread(NULL, 0, cs_worker, (void *)(intptr_t)q, 0, NULL);
        if (t) {
            if (q == CS_Q_BACKGROUND) cs_workers++;
            else cs_urgent_workers++;
            CloseHandle(t);
        }
    }
    if (!cs_urgent_workers) cs_workers = 0; /* nothing would serve promoted jobs: compile synchronously */
    vs_log("d3d12_xs: %d background + %d urgent RDNA2 compute PSO compile workers", cs_workers, cs_urgent_workers);
    return TRUE;
}

static int cs_async_enabled(void) {
    char e[8];
    DWORD n = GetEnvironmentVariableA("VISPOT_CS_ASYNC", e, sizeof e);
    if (n == 1 && e[0] == '0') return 0;
    InitOnceExecuteOnce(&cs_pool_once, cs_pool_init, NULL, NULL);
    return cs_workers != 0;
}

static void cs_prioritize(vpso *p) {
    if (!p || InterlockedCompareExchange(&p->state, 0, 0) != CS_STATE_PENDING) return;
    InitOnceExecuteOnce(&cs_pool_once, cs_pool_init, NULL, NULL);
    BOOL moved = FALSE;
    EnterCriticalSection(&cs_q_lock);
    cs_job *target = p->job;
    if (target) InterlockedExchange(&target->priority, 1);
    if (target && target->queued == CS_Q_BACKGROUND && cs_fifo_unlink(target)) {
        cs_fifo_push(target, CS_Q_URGENT);
        moved = TRUE;
    }
    LeaveCriticalSection(&cs_q_lock);
    if (moved) {
        WakeConditionVariable(&cs_uq_cv);
        LONG n = InterlockedIncrement(&cs_urgent_moves);
        if (vs_should_log(n))
            vs_log("d3d12_xs: bound pending compute PSO #%u moved to the urgent queue #%ld", p->serial, (long)n);
    }
}

/* Waits until deferred compute PSO `p` finishes compiling. If its job is still
 * queued (no worker started it yet), steals and compiles it inline so a live
 * dispatch never waits behind unrelated queued shaders. Returns 1 if READY,
 * 0 if FAILED. */
static int cs_wait_ready(vpso *p) {
    LONG st = InterlockedCompareExchange(&p->state, 0, 0);
    if (st != CS_STATE_PENDING) return st == CS_STATE_READY;
    InitOnceExecuteOnce(&cs_pool_once, cs_pool_init, NULL, NULL);
    const ULONGLONG t0 = GetTickCount64();
    title_hold_begin();
    cs_job *stolen = NULL;
    EnterCriticalSection(&cs_q_lock);
    st = InterlockedCompareExchange(&p->state, 0, 0);
    if (st == CS_STATE_PENDING) {
        cs_job *target = p->job;
        if (target) InterlockedExchange(&target->priority, 1);
        if (target && cs_fifo_unlink(target)) stolen = target;
        if (!stolen) {
            while ((st = InterlockedCompareExchange(&p->state, 0, 0)) == CS_STATE_PENDING)
                SleepConditionVariableCS(&cs_done_cv, &cs_q_lock, INFINITE);
        }
    }
    LeaveCriticalSection(&cs_q_lock);
    if (stolen) {
        InterlockedDecrement(&cs_q_len);
        InterlockedIncrement(&cs_disp_steals);
        cs_job_run(stolen, 1);
        st = InterlockedCompareExchange(&p->state, 0, 0);
    }
    title_hold_end();
    const LONG64 ms = (LONG64)(GetTickCount64() - t0);
    LONG w = InterlockedIncrement(&cs_disp_waits);
    InterlockedAdd64(&cs_dwait_ms, ms);
    cs_max64(&cs_dwait_max, ms);
    if (ms >= 100 || vs_should_log(w))
        vs_log("d3d12_xs: dispatch waited %lld ms for compute PSO #%u (%016llx, %s) at %.0f s [waits %ld]",
               (long long)ms, p->serial, (unsigned long long)p->code_id, stolen ? "compiled inline" : "worker",
               vs_uptime_s(), (long)w);
    return st == CS_STATE_READY;
}

static void *wrap_vpso(vpso *p) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    BOOL pending = FALSE;
    if (InitOnceBeginInitialize(&once, 0, &pending, NULL) && pending) {
        vs_xobj_init_vtable(rdna2_pso_slots, 0);
        rdna2_pso_slots[0] = (void *)pso_qi;
        rdna2_pso_slots[1] = (void *)pso_addref;
        rdna2_pso_slots[2] = (void *)pso_release;
        InitOnceComplete(&once, 0, NULL);
    }
    void *o = vs_xobj_new_shared("d3d12_xs.dll", "ID3D12PipelineStateX(rdna2)", NULL, rdna2_pso_slots, 0x100);
    if (!o) return NULL;
    vs_xmeta *xm = vs_meta(o);
    xm->flags = (uint64_t)(uintptr_t)p;
    p->refs = 1;
    AcquireSRWLockExclusive(&pso_stats_lock);
    pso_stats.live++;
    pso_stats.live_bytes += p->driver_bytes;
    pso_stats.live_unestimated += !p->driver_bytes;
    ReleaseSRWLockExclusive(&pso_stats_lock);
    xm->def_ret = S_OK;
    xm->refs = 1;
    return o;
}

/* Takes ownership of `buf` on success or failure (frees `buf` if rejected/joined). */
static void *submit_compute_pso(int is_parts, uint8_t *buf, size_t hw_len, size_t id_len, size_t code_len,
                                size_t bind_len, uint64_t code_id) {
    const size_t total = is_parts ? (hw_len + id_len + code_len + bind_len) : code_len;
    const char *origin = is_parts ? "native cs" : "cs";
    if (!cs_async_enabled()) {
        /* Synchronous fallback (VISPOT_CS_ASYNC=0). */
        vr2_module *m = NULL;
        int rc = is_parts ? vr2.translate_parts(buf, hw_len, buf + hw_len, id_len, buf + hw_len + id_len, code_len,
                                                buf + hw_len + id_len + code_len, bind_len, g.ftz32,
                                                g.cache_dir[0] ? g.cache_dir : NULL, &m)
                          : vr2.translate(buf, code_len, g.ftz32, g.cache_dir[0] ? g.cache_dir : NULL, &m);
        uint64_t dkey[2] = {0, 0};
        if (rc == VR2_OK) {
            cs_job_key(dkey, is_parts, buf, total, hw_len, id_len, code_len, bind_len);
            cs_job tmp = {.is_parts = is_parts, .buf = buf, .hw_len = hw_len, .id_len = id_len,
                          .code_len = code_len, .bind_len = bind_len, .dkey = {dkey[0], dkey[1]}};
            cs_job_record(&tmp);
        }
        HeapFree(GetProcessHeap(), 0, buf);
        if (rc != VR2_OK) {
            char why[256];
            snprintf(why, sizeof why, "%s%s: %s", is_parts ? "native: " : "",
                     rc == VR2_NOT_ACCC ? "not ACCC" : rc == VR2_PARSE_ERROR ? "parse error" : "unsupported",
                     vr2.last_error());
            return reject_id(why, code_len, NULL, rc == VR2_NOT_ACCC, code_id);
        }
        vpso *p = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *p);
        if (!p) { vr2.free(m); return reject("out of memory", code_len, NULL, 0); }
        p->is_native = is_parts;
        p->serial = (uint32_t)InterlockedIncrement(&n_cs_serial);
        p->code_id = code_id;
        char err[160] = "";
        volatile LONG priority = 1;
        if (!compile_module(m, code_len, origin, code_id, 1, &priority, 0, p, err, NULL, NULL, NULL)) {
            vr2_info info = p->info;
            destroy_pso(p);
            return reject_id(err, code_len, &info, 0, code_id);
        }
        p->state = CS_STATE_READY;
        void *o = wrap_vpso(p);
        if (!o) { destroy_pso(p); return NULL; }
        lru_register(p, dkey[0] ^ (dkey[1] * 0x9e3779b97f4a7c15ull));
        return o;
    }

    vpso *p = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *p);
    void *o = p ? wrap_vpso(p) : NULL;
    if (!p || !o) {
        if (p) HeapFree(GetProcessHeap(), 0, p);
        HeapFree(GetProcessHeap(), 0, buf);
        return reject("out of memory", code_len, NULL, 0);
    }
    p->state = CS_STATE_PENDING;
    p->is_native = is_parts;
    p->serial = (uint32_t)InterlockedIncrement(&n_cs_serial);
    p->code_id = code_id;

    uint64_t dkey[2];
    cs_job_key(dkey, is_parts, buf, total, hw_len, id_len, code_len, bind_len);

    cs_job *j = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *j);
    if (!j) {
        HeapFree(GetProcessHeap(), 0, buf);
        p->state = CS_STATE_FAILED;
        snprintf(p->reject_reason, sizeof p->reject_reason, "deferred compute job allocation failed");
        return o;
    }
    j->is_parts = is_parts;
    j->buf = buf;
    j->hw_len = hw_len;
    j->id_len = id_len;
    j->code_len = code_len;
    j->bind_len = bind_len;
    j->code_id = code_id;
    j->dkey[0] = dkey[0];
    j->dkey[1] = dkey[1];
    cs_job_record(j);
    j->queued_at = GetTickCount64();
    j->owner = p;
    j->owner_obj = o;
    p->job = j;
    pso_addref(o); /* the job's reference */
    cs_follower *follower = HeapAlloc(GetProcessHeap(), 0, sizeof *follower);

    EnterCriticalSection(&cs_q_lock);
    if (follower) {
        for (cs_job *active = cs_active[dkey[0] % CS_ACTIVE_BUCKETS]; active; active = active->hnext) {
            if (active->dkey[0] != dkey[0] || active->dkey[1] != dkey[1]) continue;
            p->job = active;
            *follower = (cs_follower){active->followers, p, o};
            active->followers = follower;
            LeaveCriticalSection(&cs_q_lock);
            HeapFree(GetProcessHeap(), 0, buf);
            HeapFree(GetProcessHeap(), 0, j);
            InterlockedIncrement(&cs_joined_cnt);
            return o;
        }
    }
    j->hnext = cs_active[dkey[0] % CS_ACTIVE_BUCKETS];
    cs_active[dkey[0] % CS_ACTIVE_BUCKETS] = j;
    cs_fifo_push(j, CS_Q_BACKGROUND);
    LONG qn = InterlockedIncrement(&cs_q_len);
    LeaveCriticalSection(&cs_q_lock);
    WakeConditionVariable(&cs_q_cv);
    if (follower) HeapFree(GetProcessHeap(), 0, follower);

    static volatile LONG queued;
    LONG k = InterlockedIncrement(&queued);
    if (vs_should_log(k))
        vs_log("d3d12_xs: RDNA2 compute PSO #%u (%016llx, %s %zu B) deferred to compile workers (#%ld, %ld queued)",
               p->serial, (unsigned long long)code_id, origin, code_len, (long)k, (long)qn);
    return o;
}

void *vkx_create_compute_pso(const void *code, size_t len) {
    if (!g.ok) return NULL; /* executor unavailable: logged once at init */
    if (!code || len < 32) return reject("no shader bytecode", len, NULL, 0);
    if (!dxbc_has_accc(code, len)) {
        /* Reject non-ACCC (e.g. XboxBvhBuilder DXIL) synchronously as before. */
        vr2_module *m = NULL;
        int rc = vr2.translate(code, len, g.ftz32, g.cache_dir[0] ? g.cache_dir : NULL, &m);
        if (rc == VR2_OK) { vr2.free(m); }
        char why[256];
        snprintf(why, sizeof why, "%s: %s",
                 rc == VR2_NOT_ACCC ? "not ACCC" : rc == VR2_PARSE_ERROR ? "parse error" : "unsupported",
                 vr2.last_error());
        return reject_id(why, len, NULL, rc == VR2_NOT_ACCC, code_fnv(code, len));
    }
    uint8_t *copy = HeapAlloc(GetProcessHeap(), 0, len);
    if (!copy) return reject("out of memory", len, NULL, 0);
    memcpy(copy, code, len);
    uint64_t id = code_fnv(copy, len);
    pso_dump_cs(id, "cs", copy, len);
    return submit_compute_pso(0, copy, 0, 0, len, 0, id);
}

void *vkx_create_compute_pso_parts(const void *hw, size_t hw_len, const void *id, size_t id_len, const void *code,
                                   size_t code_len, const void *bind, size_t bind_len) {
    if (!g.ok) return NULL;
    size_t total = hw_len + id_len + code_len + bind_len;
    uint8_t *copy = HeapAlloc(GetProcessHeap(), 0, total ? total : 1);
    if (!copy) return reject("out of memory", total, NULL, 0);
    if (hw_len) memcpy(copy, hw, hw_len);
    if (id_len) memcpy(copy + hw_len, id, id_len);
    if (code_len) memcpy(copy + hw_len + id_len, code, code_len);
    if (bind_len) memcpy(copy + hw_len + id_len + code_len, bind, bind_len);
    uint64_t cid = code_fnv(copy + hw_len + id_len, code_len);
    pso_dump_cs(cid, "hw", copy, hw_len);
    pso_dump_cs(cid, "id", copy + hw_len, id_len);
    pso_dump_cs(cid, "code", copy + hw_len + id_len, code_len);
    pso_dump_cs(cid, "bind", copy + hw_len + id_len + code_len, bind_len);
    return submit_compute_pso(1, copy, hw_len, id_len, code_len, bind_len, cid);
}

/* Readable committed memory of n bytes at p (title CPU/GPU-shared memory). */
static int readable(const void *p, size_t n) {
    MEMORY_BASIC_INFORMATION mbi;
    const uint8_t *a = p, *end = a + n;
    while (a < end) {
        if (!VirtualQuery(a, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
            return 0;
        a = (const uint8_t *)mbi.BaseAddress + mbi.RegionSize;
    }
    return 1;
}

void *vkx_create_compute_pso_native(const void *desc) {
    if (!g.ok || !desc || !readable(desc, 9 * sizeof(uint64_t))) return NULL;
    uint64_t parts[8];
    if (!vr2.native_compute_desc(desc, 9, parts)) return reject(vr2.last_error(), 0, NULL, 0);
    size_t total = 0;
    for (int i = 0; i < 4; i++) {
        if (!readable((const void *)(uintptr_t)parts[2 * i], (size_t)parts[2 * i + 1]))
            return reject("native compute part not readable", (size_t)parts[5], NULL, 0);
        total += (size_t)parts[2 * i + 1];
    }
    /* Private copy: the title may reuse or rewrite its memory afterwards. */
    uint8_t *copy = HeapAlloc(GetProcessHeap(), 0, total ? total : 1);
    if (!copy) return reject("out of memory", total, NULL, 0);
    for (size_t i = 0, o = 0; i < 4; o += (size_t)parts[2 * i + 1], i++)
        memcpy(copy + o, (const void *)(uintptr_t)parts[2 * i], (size_t)parts[2 * i + 1]);
    uint64_t cid = code_fnv(copy + (size_t)parts[1] + (size_t)parts[3], (size_t)parts[5]);
    pso_dump_cs(cid, "hw", copy, (size_t)parts[1]);
    pso_dump_cs(cid, "id", copy + (size_t)parts[1], (size_t)parts[3]);
    pso_dump_cs(cid, "code", copy + (size_t)parts[1] + (size_t)parts[3], (size_t)parts[5]);
    pso_dump_cs(cid, "bind", copy + (size_t)parts[1] + (size_t)parts[3] + (size_t)parts[5], (size_t)parts[7]);
    return submit_compute_pso(1, copy, (size_t)parts[1], (size_t)parts[3], (size_t)parts[5], (size_t)parts[7], cid);
}

/* ---- offline compute precompile (`vispot precompile`, vkx_precompile) --- */
typedef struct {
    char (*paths)[MAX_PATH + 64];
    LONG n_cjob;
    volatile LONG next, done, present, compiled, failed, untranslated;
    volatile LONG64 compile_ms;
    ULONGLONG t0;
    /* Pass 1 (mode 2) compiles everything but giant modules and lists those
     * in `giants`; pass 2 (mode 1) compiles the giants under the giant limit. */
    int mode;
    LONG *giants, *order;
    uint64_t *cids; /* per record, filled in pass 1 */
    volatile LONG n_giants;
} cs_precompile_ctx;

static void cs_precompile_progress(cs_precompile_ctx *c, const char *what) {
    char st[256];
    pstore_cs_stats(st, sizeof st);
    vs_log("vispot precompile (compute): %s %ld/%ld in %.0f s: %ld already stored, "
           "%ld compiled (%.0f ms mean), %ld failed, %ld untranslated | %s",
           what, (long)c->done, (long)c->n_cjob,
           (GetTickCount64() - c->t0) / 1000.0, (long)c->present, (long)c->compiled,
           c->compiled ? (double)c->compile_ms / c->compiled : 0.0, (long)c->failed, (long)c->untranslated, st);
}

/* Reads a .cjob record and translates it. 1 = *m ready, 0 = unreadable
 * record, -1 = untranslated (logged). */
static int cjob_load(const char *path, vr2_module **m, uint64_t *cid, size_t *clen, int *is_parts) {
    *m = NULL;
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER size;
    BYTE *buf = NULL;
    DWORD got = 0;
    if (GetFileSizeEx(f, &size) && size.QuadPart >= (LONGLONG)sizeof(cjob_record) && size.QuadPart < (1 << 26))
        buf = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)size.QuadPart);
    BOOL ok = buf && ReadFile(f, buf, (DWORD)size.QuadPart, &got, NULL) && got == (DWORD)size.QuadPart;
    CloseHandle(f);
    const cjob_record *r = ok ? (const cjob_record *)buf : NULL;
    const uint64_t pay = r ? (r->is_parts ? (uint64_t)r->hw_len + r->id_len + r->code_len + r->bind_len : r->code_len) : 0;
    if (!ok || r->magic != CJOB_MAGIC || r->version != 1 || r->is_parts > 1 || sizeof *r + pay != (uint64_t)got) {
        if (buf) HeapFree(GetProcessHeap(), 0, buf);
        return 0;
    }
    const BYTE *p = buf + sizeof *r;
    int rc = r->is_parts
        ? vr2.translate_parts(p, r->hw_len, p + r->hw_len, r->id_len, p + r->hw_len + r->id_len, r->code_len,
                              p + r->hw_len + r->id_len + r->code_len, r->bind_len, g.ftz32,
                              g.cache_dir[0] ? g.cache_dir : NULL, m)
        : vr2.translate(p, r->code_len, g.ftz32, g.cache_dir[0] ? g.cache_dir : NULL, m);
    *cid = r->is_parts ? code_fnv(p + r->hw_len + r->id_len, r->code_len) : code_fnv(p, r->code_len);
    *clen = r->code_len;
    *is_parts = (int)r->is_parts;
    HeapFree(GetProcessHeap(), 0, buf);
    if (rc != VR2_OK) {
        vs_log("vispot precompile (compute): cjob %016llx untranslated: %s", (unsigned long long)*cid, vr2.last_error());
        return -1;
    }
    return 1;
}

/* ---- bounded pipeline LRU: registration, eviction, re-creation ----------- */
static int lru_enabled(void) {
    static int on = -1;
    if (on < 0) {
        char v[4];
        on = !(GetEnvironmentVariableA("VISPOT_PSO_LRU", v, sizeof v) == 1 && v[0] == '0');
    }
    return on;
}

static void lru_cjob_path(uint64_t dkey64, char *path, size_t n) {
    snprintf(path, n, "%s/%02x/%016llx.cjob", corpus_dir(), (unsigned)(dkey64 >> 56), (unsigned long long)dkey64);
}

static DWORD WINAPI lru_sweeper(void *arg);
static INIT_ONCE lru_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK lru_start(INIT_ONCE *o, void *a, void **c) {
    (void)o; (void)a; (void)c;
    HANDLE t = CreateThread(NULL, 0, lru_sweeper, NULL, 0, NULL);
    if (t) CloseHandle(t);
    return TRUE;
}

/* Lists an owner whose pipeline can be re-created: a corpus record exists
 * (written when the job was queued) and the pipeline store holds its blob. */
static void lru_register(vpso *o, uint64_t dkey64) {
    if (!o || o->shared_owner || !o->pipe || !dkey64 || !corpus_dir()[0] || !pstore_cs_enabled()) return;
    o->dkey64 = dkey64;
    InterlockedExchange64(&o->last_use, (LONG64)GetTickCount64());
    AcquireSRWLockExclusive(&lru_lock);
    if (!o->lru_listed) {
        o->lru_prev = NULL;
        o->lru_next = lru_head;
        if (lru_head) lru_head->lru_prev = o;
        lru_head = o;
        o->lru_listed = 1;
    }
    ReleaseSRWLockExclusive(&lru_lock);
    if (lru_enabled()) InitOnceExecuteOnce(&lru_once, lru_start, NULL, NULL);
}

/* Re-creates o->pipe (caller holds o->pipe_lock) from the corpus record and
 * the warm store, against o's existing layout. */
static void lru_restore(vpso *o) {
    const ULONGLONG t0 = GetTickCount64();
    char path[MAX_PATH + 64];
    lru_cjob_path(o->dkey64, path, sizeof path);
    vr2_module *m = NULL;
    uint64_t cid = 0;
    size_t clen = 0;
    int parts = 0;
    char err[160] = "corpus record unreadable";
    int ok = 0;
    vpso tmp = {0};
    if (cjob_load(path, &m, &cid, &clen, &parts) == 1) {
        if (cid != o->code_id) {
            snprintf(err, sizeof err, "corpus record holds %016llx", (unsigned long long)cid);
            vr2.free(m);
        } else {
            tmp.serial = o->serial;
            tmp.code_id = o->code_id;
            tmp.restore_layout = o->layout;
            volatile LONG prio = 1;
            ok = compile_module(m, clen, "lru restore", o->code_id, 0, &prio, 0, &tmp, err, NULL, NULL, NULL);
        }
    }
    if (tmp.b) HeapFree(GetProcessHeap(), 0, tmp.b);
    if (tmp.sampler_pool) g.vkDestroyDescriptorPool(g.vk, tmp.sampler_pool, NULL);
    if (tmp.sampler_layout) g.vkDestroyDescriptorSetLayout(g.vk, tmp.sampler_layout, NULL);
    const LONG64 ms = (LONG64)(GetTickCount64() - t0);
    if (ok && tmp.pipe) {
        o->pipe = tmp.pipe;
        const LONG64 n = InterlockedIncrement64(&lru_restored);
        InterlockedAdd64(&lru_restore_ms, ms);
        cs_max64(&lru_restore_max_ms, ms);
        if (n <= 16 || vs_should_log((LONG)n) || ms >= 100)
            vs_log("d3d12_xs: pipeline LRU: re-created %016llx in %lld ms (#%lld)", (unsigned long long)o->code_id,
                   (long long)ms, (long long)n);
    } else {
        if (tmp.pipe) g.vkDestroyPipeline(g.vk, tmp.pipe, NULL);
        InterlockedIncrement64(&lru_restore_failed);
        vs_log("d3d12_xs: pipeline LRU: re-creating %016llx FAILED: %s", (unsigned long long)o->code_id, err);
    }
}

/* The pipeline to bind for p; the caller already holds a use (record_pso). */
static VkPipeline pso_pipe(vpso *p) {
    vpso *o = pso_owner(p);
    AcquireSRWLockExclusive(&o->pipe_lock);
    if (!o->pipe && o->dkey64) lru_restore(o);
    const VkPipeline pipe = o->pipe;
    ReleaseSRWLockExclusive(&o->pipe_lock);
    return pipe;
}

static uint64_t lru_bytes(const vpso *o) { return o->driver_bytes ? o->driver_bytes : (512u << 10); }

typedef struct { vpso *o; LONG64 last; uint64_t bytes; } lru_cand;
static int lru_cmp(const void *a, const void *b) {
    const LONG64 x = ((const lru_cand *)a)->last, y = ((const lru_cand *)b)->last;
    return x < y ? -1 : x > y;
}
static int pso_try_hold(vpso *p) {
    for (LONG r = p->refs; r > 0; r = p->refs)
        if (InterlockedCompareExchange(&p->refs, r + 1, r) == r) return 1;
    return 0;
}

/* One sweep. force: ignore pressure and idleness, evict every unused
 * pipeline (tests). relieve > 0: ignore heap pressure, evict unused
 * pipelines idle for 1 s or more, oldest first, until about relieve bytes
 * are freed (a pipeline creation failed for lack of driver resources).
 * Returns the number evicted; *freed_out (optional) gets the bytes. */
static int lru_sweep_ex(int force, uint64_t relieve, uint64_t *freed_out);
static int lru_sweep(int force) { return lru_sweep_ex(force, 0, NULL); }
static int lru_sweep_ex(int force, uint64_t relieve, uint64_t *freed_out) {
    static LONG64 share = 0, idle_ms = 0;
    if (!share) {
        char v[16];
        DWORD n = GetEnvironmentVariableA("VISPOT_PSO_LRU_SHARE", v, sizeof v);
        share = n && n < sizeof v && atoi(v) > 0 ? atoi(v) : 16;
        n = GetEnvironmentVariableA("VISPOT_PSO_LRU_IDLE_MS", v, sizeof v);
        idle_ms = n && n < sizeof v ? atoi(v) : 5000;
    }
    uint64_t cap = 0;
    if (freed_out) *freed_out = 0;
    if (!force && !relieve) {
        VkPhysicalDeviceMemoryBudgetPropertiesEXT budget;
        VkPhysicalDeviceMemoryProperties2 props;
        if (vkx_heap_budget(&budget, &props)) {
            int pressure = 0;
            uint64_t local = 0;
            for (uint32_t i = 0; i < props.memoryProperties.memoryHeapCount; ++i) {
                const VkDeviceSize limit = budget.heapBudget[i];
                if (!(props.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) || !limit)
                    continue;
                if (budget.heapUsage[i] >= limit - limit / 8) pressure = 1;
                if (limit > local) local = limit;
            }
            if (pressure) cap = local / (uint64_t)share;
        }
        /* Driver pipeline allocations also consume host memory. Under
         * system pressure, lower the cache cap even if VRAM has room. */
        MEMORYSTATUSEX host = {.dwLength = sizeof host};
        if (GlobalMemoryStatusEx(&host) && host.ullAvailPhys < host.ullTotalPhys / 8) {
            uint64_t host_cap = host.ullTotalPhys / (uint64_t)share;
            if (!cap || host_cap < cap) cap = host_cap;
        }
        if (!cap) return 0;
    }
    const LONG64 now = (LONG64)GetTickCount64();
    AcquireSRWLockShared(&lru_lock);
    size_t n = 0, cap_n = 0;
    for (vpso *o = lru_head; o; o = o->lru_next) cap_n++;
    ReleaseSRWLockShared(&lru_lock);
    lru_cand *c = cap_n ? HeapAlloc(GetProcessHeap(), 0, cap_n * sizeof *c) : NULL;
    if (!c) return 0;
    uint64_t resident = 0;
    AcquireSRWLockShared(&lru_lock);
    for (vpso *o = lru_head; o; o = o->lru_next) {
        if (!o->pipe) continue;
        resident += lru_bytes(o);
        if (n == cap_n || o->uses || (!force && now - o->last_use < (relieve ? 1000 : idle_ms))) continue;
        if (!pso_try_hold(o)) continue;
        c[n++] = (lru_cand){o, o->last_use, lru_bytes(o)};
    }
    ReleaseSRWLockShared(&lru_lock);
    qsort(c, n, sizeof *c, lru_cmp);
    int evicted = 0;
    uint64_t freed = 0;
    for (size_t i = 0; i < n; i++) {
        vpso *o = c[i].o;
        if (relieve ? freed < relieve : resident - freed > cap) {
            char path[MAX_PATH + 64];
            lru_cjob_path(o->dkey64, path, sizeof path);
            AcquireSRWLockExclusive(&o->pipe_lock);
            if (!o->uses && o->pipe && GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) {
                g.vkDestroyPipeline(g.vk, o->pipe, NULL);
                o->pipe = VK_NULL_HANDLE;
                freed += c[i].bytes;
                evicted++;
            }
            ReleaseSRWLockExclusive(&o->pipe_lock);
        }
        pso_put(o);
    }
    HeapFree(GetProcessHeap(), 0, c);
    if (freed_out) *freed_out = freed;
    if (evicted) {
        InterlockedAdd64(&lru_evicted, evicted);
        InterlockedAdd64(&lru_evicted_bytes, (LONG64)freed);
        static volatile LONG64 last_log;
        if (force || relieve || now - last_log >= 10000) {
            InterlockedExchange64(&last_log, now);
            const LONG64 r = lru_restored;
            vs_log("d3d12_xs: pipeline LRU: evicted %d (%.1f MiB), resident %.1f MiB, cap %.1f MiB; totals evicted %lld "
                   "(%.0f MiB), re-created %lld (mean %.1f ms, max %lld ms), failed %lld",
                   evicted, freed / 1048576.0, (resident - freed) / 1048576.0, cap / 1048576.0, (long long)lru_evicted,
                   lru_evicted_bytes / 1048576.0, (long long)r, r ? (double)lru_restore_ms / r : 0.0,
                   (long long)lru_restore_max_ms, (long long)lru_restore_failed);
        }
    }
    return evicted;
}

static DWORD WINAPI lru_sweeper(void *arg) {
    (void)arg;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        Sleep(1000);
        lru_sweep(0);
    }
    return 0;
}

/* A pipeline creation failed with an out-of-memory result while device
 * memory was within budget: NVIDIA keeps every live pipeline's code in a
 * bounded per-device region and refuses new code once it is full (kernel:
 * "NVRM: ... vaddr < (baseVirtAddr + virtSize) @ dma.c:159"; story-loading
 * 12.29). Evicts idle compute pipelines (re-created from the store on their
 * next dispatch) until about `bytes` are freed. One caller at a time; a
 * caller that waited for another one's sweep returns that sweep's result.
 * Returns the bytes freed (0: nothing left to evict). */
uint64_t vkx_pipeline_relieve(uint64_t bytes) {
    static SRWLOCK relieve_lock = SRWLOCK_INIT;
    static volatile LONG64 last_done, last_freed;
    if (!lru_enabled()) return 0;
    const LONG64 asked = (LONG64)GetTickCount64();
    AcquireSRWLockExclusive(&relieve_lock);
    uint64_t freed = 0;
    if (last_done >= asked) freed = (uint64_t)last_freed; /* someone just freed room */
    else {
        vkx_reap_pipelines();
        const int n = lru_sweep_ex(0, bytes, &freed);
        last_freed = (LONG64)freed;
        last_done = (LONG64)GetTickCount64();
        vs_log("d3d12_xs: pipeline creation out of driver resources: evicted %d idle compute pipelines (%.1f MiB, "
               "asked %.0f MiB)", n, freed / 1048576.0, bytes / 1048576.0);
    }
    ReleaseSRWLockExclusive(&relieve_lock);
    return freed;
}

/* Test hook: one forced sweep (every unused pipeline). Returns the number evicted. */
__declspec(dllexport) int WINAPI VispotPipelineLruSweep(void) {
    vkx_reap_pipelines();
    return lru_sweep(1);
}

static BOOL cs_precompile_one_cjob(cs_precompile_ctx *c, LONG idx) {
    vr2_module *m = NULL;
    uint64_t cid = 0;
    size_t clen = 0;
    int is_parts = 0;
    const int lr = cjob_load(c->paths[idx], &m, &cid, &clen, &is_parts);
    if (lr == 0) { InterlockedIncrement(&c->failed); return TRUE; }
    if (lr < 0) { InterlockedIncrement(&c->untranslated); return TRUE; }
    vpso tmp = {0};
    char err[160] = "";
    LONG64 cms = 0;
    int skipped = 0;
    int cok = compile_module(m, clen, is_parts ? "cjob-native" : "cjob-accc", cid, 0, NULL, c->mode, &tmp, err, &cms,
                             NULL, &skipped);
    if (skipped == 2) {
        if (c->cids) c->cids[idx] = cid;
        if (c->giants) c->giants[InterlockedIncrement(&c->n_giants) - 1] = idx;
        return FALSE; /* The second pass still owes this job. */
    }
    if (skipped) InterlockedIncrement(&c->present);
    else if (cok) { InterlockedIncrement(&c->compiled); InterlockedAdd64(&c->compile_ms, cms); }
    else {
        InterlockedIncrement(&c->failed);
        vs_log("vispot precompile (compute): cjob %016llx failed: %s", (unsigned long long)cid, err);
    }
    return TRUE;
}

static DWORD WINAPI cs_precompile_worker(void *arg) {
    cs_precompile_ctx *c = arg;
    title_hold_worker();
    const LONG total = c->order ? c->n_giants : c->n_cjob;
    for (LONG i; (i = InterlockedIncrement(&c->next) - 1) < total;) {
        if (cs_precompile_one_cjob(c, c->order ? c->order[i] : i) &&
            InterlockedIncrement(&c->done) % 128 == 0) cs_precompile_progress(c, "progress");
    }
    return 0;
}

/* Orders the deferred giants by VISPOT_PRECOMPILE_FIRST, a text file of
 * code ids (hex, one per line) in the order a title run first needed them
 * (scripts/precompile.sh builds it from the run logs), so a partly warmed
 * store holds the giants the boot reaches first. Unlisted giants follow. */
typedef struct { LONG rank, idx; } cs_giant_rank;
static int cs_giant_cmp(const void *a, const void *b) {
    const cs_giant_rank *x = a, *y = b;
    return x->rank != y->rank ? (x->rank < y->rank ? -1 : 1) : (x->idx < y->idx ? -1 : x->idx > y->idx);
}
static void cs_order_giants(cs_precompile_ctx *c) {
    char path[MAX_PATH];
    DWORD n = GetEnvironmentVariableA("VISPOT_PRECOMPILE_FIRST", path, sizeof path);
    if (!n || n >= sizeof path || !c->cids || c->n_giants < 2) return;
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER size;
    char *text = NULL;
    DWORD got = 0;
    if (GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < (1 << 24))
        text = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)size.QuadPart + 1);
    if (text && !ReadFile(f, text, (DWORD)size.QuadPart, &got, NULL)) got = 0;
    CloseHandle(f);
    cs_giant_rank *r = text ? HeapAlloc(GetProcessHeap(), 0, (SIZE_T)c->n_giants * sizeof *r) : NULL;
    if (!r) { if (text) HeapFree(GetProcessHeap(), 0, text); return; }
    text[got] = 0;
    for (LONG i = 0; i < c->n_giants; i++) r[i] = (cs_giant_rank){LONG_MAX, c->giants[i]};
    LONG line = 0, matched = 0;
    for (char *t = text, *e; *t; t = e) {
        const unsigned long long id = strtoull(t, &e, 16);
        if (e == t) { e = t + 1; continue; }
        for (LONG i = 0; i < c->n_giants; i++)
            if (r[i].rank == LONG_MAX && c->cids[r[i].idx] == id) { r[i].rank = line; matched++; }
        line++;
    }
    qsort(r, (size_t)c->n_giants, sizeof *r, cs_giant_cmp);
    for (LONG i = 0; i < c->n_giants; i++) c->giants[i] = r[i].idx;
    vs_log("vispot precompile (compute): %ld of %ld giants first, in title first-use order (%s, %ld ids)",
           (long)matched, (long)c->n_giants, path, (long)line);
    HeapFree(GetProcessHeap(), 0, r);
    HeapFree(GetProcessHeap(), 0, text);
}

int vkx_precompile(int threads) {
    if (!g.ok || !pstore_cs_enabled()) {
        vs_log("vispot precompile (compute): RDNA2 executor or compute pipeline store unavailable");
        return -1;
    }
    cs_precompile_ctx c = {.t0 = GetTickCount64()};
    const char *dir = corpus_dir();
    if (!dir[0]) return -1;
    const DWORD enum_error = corpus_collect(".cjob", &c.paths, &c.n_cjob);
    if (enum_error != ERROR_SUCCESS) {
        vs_log("vispot precompile (compute): cannot enumerate corpus (Win32 error %lu)", (unsigned long)enum_error);
        if (c.paths) HeapFree(GetProcessHeap(), 0, c.paths);
        return -1;
    }
    if (threads < 1) {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        threads = (int)si.dwNumberOfProcessors;
    }
    if (threads > c.n_cjob) threads = c.n_cjob;
    vs_log("vispot precompile (compute): %ld cjob records, %d workers", (long)c.n_cjob, threads);
    c.giants = c.n_cjob ? HeapAlloc(GetProcessHeap(), 0, (SIZE_T)c.n_cjob * sizeof *c.giants) : NULL;
    c.cids = c.n_cjob ? HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (SIZE_T)c.n_cjob * sizeof *c.cids) : NULL;
    HANDLE *workers = threads ? HeapAlloc(GetProcessHeap(), 0, (SIZE_T)threads * sizeof *workers) : NULL;
    for (int pass = 0; pass < 2; pass++) {
        if (pass) {
            if (!c.giants || !c.n_giants) break;
            cs_precompile_progress(&c, "small modules done");
            vs_log("vispot precompile (compute): compiling %ld deferred giant modules", (long)c.n_giants);
            cs_order_giants(&c);
            c.order = c.giants;
            c.next = 0;
        }
        c.mode = pass || !c.giants ? 1 : 2;
        const int want = pass && c.n_giants < threads ? (int)c.n_giants : threads;
        int nt = 0;
        if (workers) {
            for (int i = 0; i < want; i++) {
                HANDLE worker = CreateThread(NULL, 0, cs_precompile_worker, &c, 0, NULL);
                if (worker) workers[nt++] = worker;
            }
        }
        if (!nt && want) cs_precompile_worker(&c);
        for (int i = 0; i < nt; i++) {
            WaitForSingleObject(workers[i], INFINITE);
            CloseHandle(workers[i]);
        }
    }
    if (workers) HeapFree(GetProcessHeap(), 0, workers);
    if (c.giants) HeapFree(GetProcessHeap(), 0, c.giants);
    if (c.cids) HeapFree(GetProcessHeap(), 0, c.cids);
    cs_precompile_progress(&c, "done");
    if (c.paths) HeapFree(GetProcessHeap(), 0, c.paths);
    return (int)c.failed;
}

/* Headless pipeline memory probe (vispot_precompile.exe probe N keep): creates
 * up to N compute pipelines that are warm in the store, holding them (keep 1)
 * or destroying each right after creation (keep 0), and logs local heap usage
 * with a Unix timestamp at milestones, pausing so an external nvidia-smi
 * sampler sees each level (story-loading 12.24). Also measures the cost of
 * creating a pipeline from its warm VkPipelineCache blob. */
static double unix_now(void) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u = {.LowPart = ft.dwLowDateTime, .HighPart = ft.dwHighDateTime};
    return (double)(u.QuadPart - 116444736000000000ull) / 1e7;
}
static void probe_mark(const char *what, LONG n, LONG giants, uint64_t est_bytes, LONG64 ms_sum, LONG64 ms_max,
                       LONG64 gms_sum, LONG64 gms_max) {
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget;
    VkPhysicalDeviceMemoryProperties2 props;
    double used = 0, bud = 0;
    if (vkx_heap_budget(&budget, &props))
        for (uint32_t i = 0; i < props.memoryProperties.memoryHeapCount; i++)
            if (props.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
                used += budget.heapUsage[i] / 1048576.0;
                bud += budget.heapBudget[i] / 1048576.0;
            }
    vs_log("pipeline probe: %s t=%.3f pipelines %ld (giants %ld) local heap usage %.1f MiB budget %.1f MiB, "
           "blob estimate %.1f MiB, create from warm cache mean %.1f ms max %lld ms, giants mean %.1f ms max %lld ms",
           what, unix_now(), (long)n, (long)giants, used, bud, est_bytes / 1048576.0,
           n - giants ? (double)(ms_sum - gms_sum) / (n - giants) : 0.0, (long long)ms_max,
           giants ? (double)gms_sum / giants : 0.0, (long long)gms_max);
}
int vkx_pipeline_probe(int limit, int keep) {
    if (!g.ok || !pstore_cs_enabled()) return -1;
    char (*paths)[MAX_PATH + 64] = NULL;
    LONG n = 0;
    if (corpus_collect(".cjob", &paths, &n) != ERROR_SUCCESS) return -1;
    vpso **held = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (SIZE_T)(n ? n : 1) * sizeof *held);
    LONG nh = 0, giants = 0, cold = 0;
    LONG64 ms_sum = 0, ms_max = 0, gms_sum = 0, gms_max = 0;
    uint64_t est = 0;
    volatile LONG prio = 0;
    LONG next_mark = 25;
    char vb[4];
    const int verbose = GetEnvironmentVariableA("VISPOT_PROBE_VERBOSE", vb, sizeof vb) == 1 && vb[0] == '1';
    static char ids[4096];
    DWORD idn = GetEnvironmentVariableA("VISPOT_PROBE_IDS", ids, sizeof ids);
    if (!idn || idn >= sizeof ids) ids[0] = 0;
    probe_mark("start", 0, 0, 0, 0, 0, 0, 0);
    Sleep(3000);
    for (LONG i = 0; i < n && nh < limit && held; i++) {
        vr2_module *m = NULL;
        uint64_t cid = 0;
        size_t clen = 0;
        int parts = 0;
        if (cjob_load(paths[i], &m, &cid, &clen, &parts) != 1) continue;
        if (ids[0]) {
            char hex[20];
            snprintf(hex, sizeof hex, "%016llx", (unsigned long long)cid);
            if (!strstr(ids, hex)) { vr2.free(m); continue; }
        }
        vpso probe = {0};
        char err[160] = "";
        int skipped = 0;
        /* Warm check only: precompile mode 1 skips a stored pipeline without compiling. */
        compile_module(m, clen, "probe", cid, 0, NULL, 2, &probe, err, NULL, NULL, &skipped);
        if (skipped != 1) { cold++; continue; }
        if (cjob_load(paths[i], &m, &cid, &clen, &parts) != 1) continue;
        vpso *p = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *p);
        LONG64 cms = 0;
        BOOL giant = FALSE;
        if (!p || !compile_module(m, clen, "probe", cid, 0, &prio, 0, p, err, &cms, &giant, NULL)) {
            if (p) HeapFree(GetProcessHeap(), 0, p);
            continue;
        }
        ms_sum += cms;
        if (cms > ms_max) ms_max = cms;
        if (giant) { giants++; gms_sum += cms; if (cms > gms_max) gms_max = cms; }
        est += p->driver_bytes;
        if (verbose)
            vs_log("pipeline probe: created %ld %016llx t=%.3f %lld ms%s", (long)nh, (unsigned long long)cid,
                   unix_now(), (long long)cms, giant ? " giant" : "");
        if (!keep && p->pipe) { g.vkDestroyPipeline(g.vk, p->pipe, NULL); p->pipe = VK_NULL_HANDLE; }
        held[nh++] = p;
        if (ids[0]) Sleep(2500); /* attribute nvidia-smi steps to single pipelines */
        if (nh == next_mark) {
            probe_mark(keep ? "held" : "created+destroyed", nh, giants, est, ms_sum, ms_max, gms_sum, gms_max);
            next_mark *= 2;
            Sleep(3000);
        }
    }
    probe_mark(keep ? "held (final)" : "created+destroyed (final)", nh, giants, est, ms_sum, ms_max, gms_sum, gms_max);
    vs_log("pipeline probe: %ld cold records skipped", (long)cold);
    Sleep(5000);
    for (LONG i = 0; i < nh; i++)
        if (held[i]->pipe) { g.vkDestroyPipeline(g.vk, held[i]->pipe, NULL); held[i]->pipe = VK_NULL_HANDLE; }
    probe_mark("all destroyed", nh, giants, est, ms_sum, ms_max, gms_sum, gms_max);
    Sleep(4000);
    if (held) HeapFree(GetProcessHeap(), 0, held);
    if (paths) HeapFree(GetProcessHeap(), 0, paths);
    return 0;
}

/* ---- command lists --------------------------------------------------------- */
void vkx_list_set_pso(void *list, void *pso) {
    lstate *s = list_state(list, pso != NULL);
    if (!s) return;
    vpso *next = pso ? (vpso *)(uintptr_t)vs_meta(pso)->flags : NULL;
    if (next == s->pso) return;
    if (next) pso_hold(next);
    if (s->pso) pso_put(s->pso);
    s->pso = next;
    if (next) cs_prioritize(next);
}

/* One coherent upload cell per recording. The GPU reads it at execution
 * time, so a closed command list can see ranges created after recording.
 * D3D12 requires previous executions of that recording to have completed
 * before resubmission. Reset gets a fresh cell even when work is in flight. */
static ID3D12Resource *va_buffer(uint64_t bytes, BOOL readback, void **map) {
    D3D12_HEAP_PROPERTIES hp = {.Type = readback ? D3D12_HEAP_TYPE_READBACK : D3D12_HEAP_TYPE_UPLOAD,
                                .CreationNodeMask = 1, .VisibleNodeMask = 1};
    D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = bytes, .Height = 1,
                             .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc.Count = 1,
                             .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    ID3D12Resource *res = NULL;
    if (FAILED(ID3D12Device_CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
              readback ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_GENERIC_READ,
              NULL, &IID_ID3D12Resource, (void **)&res))) return NULL;
    const D3D12_RANGE no_read = {0, 0};
    if (FAILED(ID3D12Resource_Map(res, 0, readback ? NULL : &no_read, map))) {
        ID3D12Resource_Release(res);
        return NULL;
    }
    return res;
}

static uint64_t va_control(lstate *s) {
    if (!s->va_cell) {
        s->va_cell = va_buffer(2 * sizeof(uint64_t), FALSE, (void **)&s->va_cell_map);
        if (s->va_cell) memset(s->va_cell_map, 0, 2 * sizeof(uint64_t));
    }
    return s->va_cell ? VispotD3D12DeviceAddress(s->va_cell) : 0;
}

uint64_t vkx_builder_va_cell(void *list) {
    lstate *s = list_state(list, 1);
    uint64_t va = s ? va_control(s) : 0;
    if (va) s->builder_va_recorded = TRUE;
    return va;
}

static void va_submission_free(va_submission *va) {
    if (va->debug) ID3D12Resource_Release(va->debug);
    if (va->table) ID3D12Resource_Release(va->table);
    if (va->cell) ID3D12Resource_Release(va->cell);
    mem_release_title_va(&va->snapshot);
    HeapFree(GetProcessHeap(), 0, va);
}

static BOOL va_prepare(lstate *s) {
    if (!s->va_cell || s->va_pending) return TRUE;
    memset(s->va_cell_map, 0, 2 * sizeof(uint64_t));
    va_submission *va = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *va);
    if (va && mem_snapshot_title_va(&va->snapshot)) {
        const uint64_t bytes = va->snapshot.count * sizeof(mem_va_range);
        uint32_t *map;
        va->table = va_buffer(8 + bytes, FALSE, (void **)&map);
        if (va->table) {
            map[0] = va->snapshot.count;
            map[1] = 0;
            if (bytes) memcpy(map + 2, va->snapshot.ranges, (size_t)bytes);
            if (va->snapshot.ranges) HeapFree(GetProcessHeap(), 0, va->snapshot.ranges);
            va->snapshot.ranges = NULL;
            const uint64_t addr = VispotD3D12DeviceAddress(va->table);
            if (addr) {
                va->cell = s->va_cell;
                ID3D12Resource_AddRef(va->cell);
                s->va_pending = va;
                s->va_cell_map[0] = addr;
                char flag[4];
                if (GetEnvironmentVariableA("VISPOT_BVH_VA_CHECK", flag, sizeof flag) == 1 && flag[0] == '1') {
                    va->debug = va_buffer(sizeof *va->debug_map, TRUE, (void **)&va->debug_map);
                    if (va->debug) {
                        memset(va->debug_map, 0, sizeof *va->debug_map);
                        s->va_cell_map[1] = VispotD3D12DeviceAddress(va->debug);
                    } else vs_log("d3d12_xs: BVH VA diagnostics allocation failed");
                }
                return TRUE;
            }
        }
    }
    if (va) va_submission_free(va);
    static volatile LONG failures;
    VS_LOG_ONCE_PER_POW2(failures, "d3d12_xs: failed to publish title VA snapshot");
    return !s->builder_va_recorded;
}

void vkx_list_cancel_submit(void *list) {
    lstate *s = list_state(list, 0);
    if (!s || !s->va_pending) return;
    va_submission_free(s->va_pending);
    s->va_pending = NULL;
    memset(s->va_cell_map, 0, 2 * sizeof(uint64_t));
}

void vkx_list_clear_pipelines(void *list, BOOL release) {
    lstate *s = list_state(list, 0);
    if (!s) return;
    if (s->pso) pso_put(s->pso);
    s->pso = NULL;
    for (size_t i = 0; i < s->nrecorded_psos; i++) {
        use_put(s->recorded_psos[i]);
        pso_put(s->recorded_psos[i]);
    }
    s->nrecorded_psos = 0;
    s->builder_va_recorded = FALSE;
    if (s->va_cell) {
        ID3D12Resource_Release(s->va_cell);
        s->va_cell = NULL;
        s->va_cell_map = NULL;
    }
    if (release && s->recorded_psos) {
        HeapFree(GetProcessHeap(), 0, s->recorded_psos);
        s->recorded_psos = NULL;
        s->recorded_pso_cap = 0;
    }
}

static BOOL record_pso(lstate *s, vpso *p) {
    for (size_t i = s->nrecorded_psos; i > 0; i--)
        if (s->recorded_psos[i - 1] == p) return TRUE;
    if (s->nrecorded_psos == s->recorded_pso_cap) {
        size_t cap = s->recorded_pso_cap ? s->recorded_pso_cap * 2 : 8;
        vpso **next = s->recorded_psos ? HeapReAlloc(GetProcessHeap(), 0, s->recorded_psos, cap * sizeof *next) :
                                        HeapAlloc(GetProcessHeap(), 0, cap * sizeof *next);
        if (!next) return FALSE;
        s->recorded_psos = next;
        s->recorded_pso_cap = cap;
    }
    pso_hold(p);
    use_hold(p);
    s->recorded_psos[s->nrecorded_psos++] = p;
    return TRUE;
}

/* The recording owns every referenced pipeline until Reset/Release. Each
 * execution takes independent references, since Reset can reuse the list
 * while its previous command buffer still runs on any queue. */
typedef struct {
    ID3D12Fence *fence;
    uint64_t value;
} pso_queue;

typedef struct pso_submission {
    struct pso_submission *next;
    ID3D12Fence *fence;
    uint64_t value;
    size_t count;
    va_submission *va_tables;
    vpso *psos[];
} pso_submission;

static SRWLOCK pso_submit_lock = SRWLOCK_INIT;
static pso_submission *pso_submissions;

static void retain_untracked_pso(vpso *p) {
    /* On an allocation or signal failure we cannot prove completion. */
    if (InterlockedExchange(&p->untracked, 1)) return;
    pso_hold(p);
    use_hold(p); /* never evicted again */
    AcquireSRWLockExclusive(&pso_stats_lock);
    pso_stats.untracked++;
    ReleaseSRWLockExclusive(&pso_stats_lock);
    static volatile LONG failures;
    VS_LOG_ONCE_PER_POW2(failures, "d3d12_xs: retained compute pipeline after submission tracking failed");
}

void vkx_track_submission(void *queue, UINT count, void *const *lists) {
    size_t n = 0;
    BOOL has_va = FALSE;
    for (UINT i = 0; i < count; i++) {
        lstate *s = list_state(lists[i], 0);
        if (s) {
            n += s->nrecorded_psos;
            has_va |= s->va_pending != NULL;
        }
    }
    if (!n && !has_va) return;
    pso_submission *batch = HeapAlloc(GetProcessHeap(), 0, sizeof *batch + n * sizeof *batch->psos);
    size_t used = 0;
    if (batch) batch->va_tables = NULL;
    for (UINT i = 0; i < count; i++) {
        lstate *s = list_state(lists[i], 0);
        if (!s) continue;
        if (s->va_pending) {
            /* As with untracked PSOs, retain buffers on tracking failure:
             * the GPU may already be reading their device addresses. */
            if (batch) {
                s->va_pending->next = batch->va_tables;
                batch->va_tables = s->va_pending;
            }
            s->va_pending = NULL;
        }
        for (size_t j = 0; j < s->nrecorded_psos; j++) {
            vpso *p = s->recorded_psos[j];
            if (batch) {
                pso_hold(p);
                use_hold(p);
                batch->psos[used++] = p;
            } else retain_untracked_pso(p);
        }
    }
    if (!batch) return;
    batch->count = used;

    AcquireSRWLockExclusive(&pso_submit_lock);
    vs_xmeta *meta = vs_meta(queue);
    pso_queue *q = meta->aux;
    if (!q) {
        q = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *q);
        if (q && FAILED(ID3D12Device_CreateFence(g.dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence,
                                                 (void **)&q->fence))) {
            HeapFree(GetProcessHeap(), 0, q);
            q = NULL;
        }
        meta->aux = q;
    }
    if (q && SUCCEEDED(ID3D12CommandQueue_Signal((ID3D12CommandQueue *)meta->real, q->fence, q->value + 1))) {
        ID3D12Fence_AddRef(q->fence);
        batch->fence = q->fence;
        batch->value = ++q->value;
        batch->next = pso_submissions;
        pso_submissions = batch;
        batch = NULL;
    }
    ReleaseSRWLockExclusive(&pso_submit_lock);

    if (batch) {
        for (size_t i = 0; i < batch->count; i++) {
            retain_untracked_pso(batch->psos[i]);
            use_put(batch->psos[i]);
            pso_put(batch->psos[i]);
        }
        HeapFree(GetProcessHeap(), 0, batch);
    }
}

void vkx_release_queue(void *queue) {
    AcquireSRWLockExclusive(&pso_submit_lock);
    pso_queue *q = vs_meta(queue)->aux;
    vs_meta(queue)->aux = NULL;
    ReleaseSRWLockExclusive(&pso_submit_lock);
    if (!q) return;
    ID3D12Fence_Release(q->fence);
    HeapFree(GetProcessHeap(), 0, q);
}

void vkx_reap_pipelines(void) {
    pso_submission *done = NULL;
    AcquireSRWLockExclusive(&pso_submit_lock);
    pso_submission **next = &pso_submissions;
    while (*next) {
        pso_submission *batch = *next;
        if (ID3D12Fence_GetCompletedValue(batch->fence) < batch->value) {
            next = &batch->next;
            continue;
        }
        *next = batch->next;
        batch->next = done;
        done = batch;
    }
    ReleaseSRWLockExclusive(&pso_submit_lock);
    while (done) {
        pso_submission *batch = done;
        done = batch->next;
        for (size_t i = 0; i < batch->count; i++) {
            use_put(batch->psos[i]);
            pso_put(batch->psos[i]);
        }
        while (batch->va_tables) {
            va_submission *va = batch->va_tables;
            batch->va_tables = va->next;
            if (va->debug_map && va->debug_map->count)
                vs_log("d3d12_xs: BVH title VA misses %u; first VA %#llx, width %u bytes",
                       va->debug_map->count, (unsigned long long)va->debug_map->va, va->debug_map->bytes);
            va_submission_free(va);
        }
        ID3D12Fence_Release(batch->fence);
        HeapFree(GetProcessHeap(), 0, batch);
    }
}

__declspec(dllexport) void WINAPI VispotD3D12ComputePipelineStats(vkx_compute_stats *stats) {
    if (!stats) return;
    vkx_reap_pipelines();
    AcquireSRWLockShared(&pso_stats_lock);
    *stats = pso_stats;
    ReleaseSRWLockShared(&pso_stats_lock);
    stats->cache_loads = (uint64_t)InterlockedCompareExchange64(&pcache_loads, 0, 0);
    stats->lru_evicted = (uint64_t)InterlockedCompareExchange64(&lru_evicted, 0, 0);
    stats->lru_restored = (uint64_t)InterlockedCompareExchange64(&lru_restored, 0, 0);
    stats->lru_failed = (uint64_t)InterlockedCompareExchange64(&lru_restore_failed, 0, 0);
}

void vkx_log_compute_pipelines(void) {
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget;
    VkPhysicalDeviceMemoryProperties2 props;
    if (vkx_heap_budget(&budget, &props)) {
        for (uint32_t i = 0; i < props.memoryProperties.memoryHeapCount; i++)
            if (budget.heapBudget[i])
                vs_log("d3d12_xs: Vulkan heap %u (%s) usage %.1f MiB budget %.1f MiB", i,
                       (props.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? "local" : "system",
                       budget.heapUsage[i] / 1048576.0, budget.heapBudget[i] / 1048576.0);
    }
    vkx_compute_stats stats;
    VispotD3D12ComputePipelineStats(&stats);
    vs_log("d3d12_xs: native compute pipelines: %llu live, %llu retained; "
           "estimated driver bytes (cache blob proxy) %llu live, %llu retained (%llu/%llu without estimate, %llu untracked)",
           (unsigned long long)stats.live, (unsigned long long)stats.retained,
           (unsigned long long)stats.live_bytes, (unsigned long long)stats.retained_bytes,
           (unsigned long long)stats.live_unestimated, (unsigned long long)stats.retained_unestimated,
           (unsigned long long)stats.untracked);
}

int vkx_list_wait_pso(void *list) {
    lstate *s = list_state(list, 0);
    if (!s || !s->pso) return 0;
    return cs_wait_ready(s->pso);
}

uint64_t vkx_list_pso_id(void *list, uint32_t *serial) {
    lstate *s = list_state(list, 0);
    void *pso = s ? s->pso : NULL;
    if (serial) *serial = vkx_pso_serial(pso);
    return vkx_pso_code_id(pso);
}

int vkx_list_pso_is_native(void *list) {
    lstate *s = list_state(list, 0);
    if (!s || !s->pso) return 0;
    return s->pso->is_native;
}

static void WINAPI rs_table(void *obj, UINT p, D3D12_GPU_DESCRIPTOR_HANDLE h) {
    lstate *s = list_state(obj, 1);
    if (s && p < MAX_ROOT) s->table[p] = h.ptr;
    ID3D12GraphicsCommandList_SetComputeRootDescriptorTable((ID3D12GraphicsCommandList *)vs_real(obj), p,
                                                            desc_resolve_gpu(h));
}
/* Root CBV: the title VA is translated to a backend VA (memory.c) for both
 * the backend and the executor. */
static void WINAPI rs_cbv(void *obj, UINT p, D3D12_GPU_VIRTUAL_ADDRESS va) {
    uint64_t title = va;
    va = mem_translate_va(va);
    lstate *s = list_state(obj, 1);
    if (s && p < MAX_ROOT) s->cbv[p] = va, s->cbv_title[p] = title, s->cs_constants[p] = 0;
    ID3D12GraphicsCommandList_SetComputeRootConstantBufferView((ID3D12GraphicsCommandList *)vs_real(obj), p, va);
}
static void WINAPI rs_srv(void *obj, UINT p, D3D12_GPU_VIRTUAL_ADDRESS va) {
    uint64_t title = va;
    va = mem_translate_va(va);
    lstate *s = list_state(obj, 1);
    if (s && p < MAX_ROOT) s->cbv[p] = va, s->cbv_title[p] = title, s->cs_constants[p] = 0;
    ID3D12GraphicsCommandList_SetComputeRootShaderResourceView((ID3D12GraphicsCommandList *)vs_real(obj), p, va);
}
static void WINAPI rs_uav(void *obj, UINT p, D3D12_GPU_VIRTUAL_ADDRESS va) {
    uint64_t title = va;
    va = mem_translate_va(va);
    lstate *s = list_state(obj, 1);
    if (s && p < MAX_ROOT) s->cbv[p] = va, s->cbv_title[p] = title, s->cs_constants[p] = 0;
    ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView((ID3D12GraphicsCommandList *)vs_real(obj), p, va);
}
/* Compute root 32-bit constants: the title's 4-dword root bindings
 * (binding kind 0x2 / 0x100, b500..b509) are these constants in user SGPRs
 * (every title CS reads them as values; examples/root_binding_use.rs). */
static void WINAPI rs_consts(void *obj, UINT p, UINT count, const void *src, UINT off) {
    lstate *s = list_state(obj, 1);
    if (s && p < MAX_ROOT && src && off < 64 && count && count <= 64 - off) {
        if (!s->cs_constants[p]) memset(s->cs_words[p], 0, sizeof s->cs_words[p]);
        memcpy(s->cs_words[p] + off, src, count * sizeof(uint32_t));
        s->cs_constants[p] = 1;
    }
    ID3D12GraphicsCommandList_SetComputeRoot32BitConstants((ID3D12GraphicsCommandList *)vs_real(obj), p, count, src, off);
}
static void WINAPI rs_const(void *obj, UINT p, UINT value, UINT off) { rs_consts(obj, p, 1, &value, off); }
enum { GFX_ARG_TABLE = 1, GFX_ARG_CBV, GFX_ARG_SRV, GFX_ARG_UAV, GFX_ARG_CONSTANTS };

void vkx_graphics_reset(void *list) {
    lstate *s = list_state(list, 0);
    if (!s) return;
    s->npend = 0; /* a new recording: its own raw tables */
    for (uint32_t i = 0; i < s->nprobes; i++) HeapFree(GetProcessHeap(), 0, s->probes[i]);
    s->nprobes = 0;
    s->gfx_root = NULL;
    s->gfx_active = 0;
    s->gfx = (gfx_hybrid){0};
    memset(s->gfx_heaps, 0, sizeof s->gfx_heaps);
    memset(s->gfx_args, 0, sizeof s->gfx_args);
}

void vkx_graphics_clear_heaps(void *list) {
    lstate *s = list_state(list, 0);
    if (s) memset(s->gfx_heaps, 0, sizeof s->gfx_heaps);
}

void vkx_graphics_heap(void *list, vkx_heap *heap) {
    if (!heap) return;
    lstate *s = list_state(list, 1);
    if (s) s->gfx_heaps[!!heap->sampler] = heap;
}

void vkx_graphics_set_pso(void *list, ID3D12PipelineState *pso) {
    lstate *s = list_state(list, pso != NULL);
    if (!s) return;
    s->gfx = (gfx_hybrid){0};
    if (pso) pso_get_hybrid(pso, &s->gfx);
}

int vkx_graphics_has_hybrid(void *list) {
    lstate *s = list_state(list, 0);
    return s && s->gfx.root;
}

static void WINAPI gfx_set_root(void *list, ID3D12RootSignature *root) {
    lstate *s = list_state(list, 1);
    if (s && s->gfx_root != root) {
        s->gfx_root = root;
        memset(s->gfx_args, 0, sizeof s->gfx_args);
    }
    ID3D12GraphicsCommandList_SetGraphicsRootSignature((ID3D12GraphicsCommandList *)vs_real(list), root);
}

static void WINAPI gfx_set_table(void *list, UINT param, D3D12_GPU_DESCRIPTOR_HANDLE gpu) {
    lstate *s = list_state(list, 1);
    if (GetEnvironmentVariableA("VISPOT_RAW_TABLE_TRACE", NULL, 0) && gpu.ptr && gpu.ptr < 0x200000000ull) {
        static volatile LONG k;
        if (InterlockedIncrement(&k) <= 6)
            vs_log("d3d12_xs: SetGraphicsRootDescriptorTable(%u, %#llx) outside heaps, caller %p", param,
                   (unsigned long long)gpu.ptr, __builtin_return_address(0));
    }
    if (s && param < MAX_ROOT) {
        s->gfx_args[param].type = GFX_ARG_TABLE;
        s->gfx_args[param].value = gpu.ptr;
    }
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable((ID3D12GraphicsCommandList *)vs_real(list), param,
        desc_resolve_gpu(gpu));
}

static void WINAPI gfx_set_constants(void *list, UINT param, UINT count, const void *src, UINT off) {
    lstate *s = list_state(list, 1);
    if (s && param < MAX_ROOT && off < 64 && count && count <= 64 - off) {
        if (s->gfx_args[param].type != GFX_ARG_CONSTANTS) s->gfx_args[param].written = 0;
        s->gfx_args[param].type = GFX_ARG_CONSTANTS;
        memcpy(s->gfx_args[param].words + off, src, count * sizeof(uint32_t));
        uint64_t mask = UINT64_MAX >> (64 - count);
        s->gfx_args[param].written |= mask << off;
    }
    ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants((ID3D12GraphicsCommandList *)vs_real(list), param, count, src, off);
}

static void WINAPI gfx_set_constant(void *list, UINT param, UINT value, UINT off) {
    gfx_set_constants(list, param, 1, &value, off);
}

static void gfx_forward_va(ID3D12GraphicsCommandList *real, UINT param, uint64_t va, unsigned type) {
    switch (type) {
    case GFX_ARG_CBV: ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(real, param, va); break;
    case GFX_ARG_SRV: ID3D12GraphicsCommandList_SetGraphicsRootShaderResourceView(real, param, va); break;
    case GFX_ARG_UAV: ID3D12GraphicsCommandList_SetGraphicsRootUnorderedAccessView(real, param, va); break;
    }
}

static void gfx_set_va(void *list, UINT param, uint64_t va, unsigned type) {
    lstate *s = list_state(list, 1);
    uint64_t title = va;
    va = mem_translate_va(va);
    if (s && param < MAX_ROOT) {
        s->gfx_args[param].type = type;
        s->gfx_args[param].value = va;
        /* The range the translation just used (or imported): the size a
         * root V# gets in word 2 (abi.rs ABI 8, story-loading.md 12.14). */
        s->gfx_args[param].bytes = mem_backing_bytes(title);
    }
    gfx_forward_va(vs_real(list), param, va, type);
}

static void WINAPI gfx_set_cbv(void *list, UINT param, uint64_t va) { gfx_set_va(list, param, va, GFX_ARG_CBV); }
static void WINAPI gfx_set_srv(void *list, UINT param, uint64_t va) { gfx_set_va(list, param, va, GFX_ARG_SRV); }
static void WINAPI gfx_set_uav(void *list, UINT param, uint64_t va) { gfx_set_va(list, param, va, GFX_ARG_UAV); }

static int gfx_skip(const char *reason, UINT param) {
    static volatile LONG skipped;
    LONG k = InterlockedIncrement(&skipped);
    if (vs_should_log(k) || GetEnvironmentVariableA("VISPOT_DRAW_TRACE", NULL, 0))
        vs_log("d3d12_xs: hybrid draw skipped #%ld (%s, root param %u)", k, reason, param);
    return 0;
}

/* Diagnostics (VISPOT_MESH_TRACE=<slot-86 id>): the root arguments behind
 * every root CBV/V# user SGPR binding of the bound hybrid PSO (story-loading
 * 12.13). Values are backend GPU VAs (already translated by gfx_set_va). */
void vkx_log_root_args(void *list, unsigned long long id, UINT x, UINT y, UINT z) {
    lstate *s = list_state(list, 0);
    if (!s || !s->gfx.root) return;
    for (UINT stage = 0; stage < 2; ++stage)
        for (UINT reg = 0; reg < GFX_USER_WORDS; ++reg) {
            gfx_sgpr b = s->gfx.stage[stage][reg];
            if (!b.kind_plus_one) continue;
            unsigned kind = b.kind_plus_one - 1;
            if (kind != GFX_ROOT_CBV && kind != GFX_ROOT_VSHARP) continue;
            unsigned p = b.root_param;
            const uint32_t *w = s->gfx_args[p].words;
            vs_log("d3d12_xs: mesh root args %016llx (%u,%u,%u): stage %u s%u kind %u param %u type %u value %#llx "
                   "bytes %#llx words %08x %08x %08x %08x written %#llx",
                   id, x, y, z, stage, reg, kind, p, s->gfx_args[p].type,
                   (unsigned long long)s->gfx_args[p].value, (unsigned long long)s->gfx_args[p].bytes, w[0], w[1],
                   w[2], w[3], (unsigned long long)s->gfx_args[p].written);
        }
}

int vkx_graphics_begin(void *list, ID3D12GraphicsCommandList *real) {
    lstate *s = list_state(list, 0);
    if (!s || !s->gfx.root) return 1;
    uint32_t pc[GFX_PUSH_WORDS] = {0};
    int need_heap[2] = {0};
    uint64_t raw_off[MAX_ROOT] = {0}; /* mirror offset + 1 of a translated raw table */
    uint64_t constants_va[MAX_ROOT] = {0};
    for (UINT stage = 0; stage < 2; ++stage) {
        uint32_t *user = pc + 4 + stage * GFX_USER_WORDS;
        for (UINT reg = 0; reg < GFX_USER_WORDS; ++reg) {
            gfx_sgpr binding = s->gfx.stage[stage][reg];
            if (!binding.kind_plus_one) continue;
            unsigned kind = binding.kind_plus_one - 1;
            unsigned param = binding.root_param;
            const unsigned type = s->gfx_args[param].type;
            const uint64_t arg = s->gfx_args[param].value;
            if (kind == GFX_ROOT_VSHARP && type == GFX_ARG_CONSTANTS) {
                /* Root 32-bit constants in user SGPRs, as the console loads
                 * them: every title VS/PS/MS 4-dword root binding (kind 0x2
                 * b500..b505, 0x100) reads its SGPRs as values, none as a V#
                 * (examples/root_binding_use.rs). An upload V# here gave the
                 * shader the upload's address as its constants (story-loading
                 * section 12.9), the graphics form of the compute defect fixed
                 * in vkx_dispatch (section 12.5). */
                if (reg + 4 > GFX_USER_WORDS) return gfx_skip("root constants past the user SGPRs", param);
                for (UINT k = 0; k < 4; k++)
                    user[reg + k] = binding.word + k < 64 ? s->gfx_args[param].words[binding.word + k] : 0;
                if (fp_on) fp_consts = fp_mix(fp_consts, user + reg, 4 * sizeof *user);
                continue;
            }
            if (kind == GFX_ROOT_CBV || kind == GFX_ROOT_VSHARP) {
                UINT words = kind == GFX_ROOT_VSHARP ? 4 : 2;
                uint64_t written = s->gfx_args[param].written;
                if (type == GFX_ARG_CONSTANTS && written && reg + words <= GFX_USER_WORDS) {
                    /* A shader can access a root-constant block through a
                     * buffer binding. Snapshot its payload when recording. */
                    UINT bytes = (64 - __builtin_clzll(written)) * sizeof(uint32_t);
                    if (!constants_va[param]) {
                        vkx_heap *h = s->gfx_heaps[0] ? s->gfx_heaps[0] : g.null_heap;
                        if (!materialize_gfx(h)) return gfx_skip("root constant upload unavailable", param);
                        uint64_t off = reserve_graphics_data(h, RAW_TABLE_MIN_SLOTS);
                        uint32_t *dst = h->gfx_map + off / sizeof *dst;
                        memset(dst, 0, bytes);
                        for (uint64_t mask = written; mask; mask &= mask - 1) {
                            UINT bit = __builtin_ctzll(mask);
                            dst[bit] = s->gfx_args[param].words[bit];
                        if (fp_on) fp_consts = fp_mix(fp_consts, s->gfx_args[param].words, bytes);
                        }
                        constants_va[param] = h->gfx_va + off;
                    }
                    uint64_t va = constants_va[param];
                    if (va >> 48) return gfx_skip("root constant address out of range", param);
                    user[reg] = (uint32_t)va;
                    user[reg + 1] = (uint32_t)(va >> 32);
                    if (words == 4) {
                        user[reg + 2] = bytes;
                        user[reg + 3] = 0x31016facu;
                    }
                    static volatile LONG uploads;
                    VS_LOG_ONCE_PER_POW2(uploads, "d3d12_xs: hybrid root constant block (param %u, %u bytes)",
                                        param, bytes);
                    continue;
                }
                if (type < GFX_ARG_CBV || type > GFX_ARG_UAV || !arg || (arg >> 48) || reg + words > GFX_USER_WORDS) {
                    static volatile LONG missing;
                    VS_LOG_ONCE_PER_POW2(missing,
                        "d3d12_xs: hybrid root argument param %u stage %u SGPR %u kind %u type %u value %#llx mask %#llx",
                        param, stage, reg, kind, type, (unsigned long long)arg,
                        (unsigned long long)s->gfx_args[param].written);
                    return gfx_skip("root address unavailable", param);
                }
                user[reg] = (uint32_t)arg;
                user[reg + 1] = (uint32_t)(arg >> 32);
                if (words == 4) {
                    /* abi.rs ABI 8: num_records = the bytes behind the VA.
                     * The shader also bounds V#s it builds from these
                     * address words by it (mesh aa2a2ee0d26579bf reads a
                     * root SRV with num_records -1 at data-computed offsets:
                     * past the buffer's end that was unmapped memory, Xid
                     * 109, story-loading.md 12.13). */
                    uint64_t avail = s->gfx_args[param].bytes;
                    user[reg + 2] = avail ? (uint32_t)(avail < UINT32_MAX ? avail : UINT32_MAX)
                                          : type == GFX_ARG_CBV ? 65536 : UINT32_MAX;
                    user[reg + 3] = 0x31016facu; /* raw V# */
                }
            } else if (kind == GFX_SAMPLER_HEAP) {
                /* abi.rs ABI 5: the bindless sampler heap = graphics sampler window base. */
                user[reg] = 0x80000000u;
                need_heap[1] = 1;
            } else {
                UINT sampler = kind == GFX_SAMPLER_TABLE;
                vkx_heap *heap = s->gfx_heaps[sampler];
                if (type == GFX_ARG_TABLE && heap && !sampler &&
                    (arg < heap->gpu_start || arg >= heap->gpu_start + (uint64_t)heap->n * SLOT)) {
                    /* Raw table in title memory (one translation per param per draw). */
                    if (!materialize_gfx(heap)) return gfx_skip("descriptor mirror unavailable", param);
                    if (raw_off[param % MAX_ROOT] == 0) {
                        uint32_t slots = s->gfx.table_slots[param % MAX_ROOT];
                        raw_off[param % MAX_ROOT] = raw_table(s, heap, arg, slots ? slots : RAW_TABLE_DEFAULT_SLOTS) + 1;
                    }
                    if (raw_off[param % MAX_ROOT] == 0) return gfx_skip("raw descriptor table unreadable", param);
                    user[reg] = (uint32_t)(raw_off[param % MAX_ROOT] - 1);
                    need_heap[0] = 1;
                    continue;
                }
                if (type != GFX_ARG_TABLE || !heap || arg < heap->gpu_start) {
                    static volatile LONG k;
                    if (vs_should_log(InterlockedIncrement(&k)))
                        vs_log("d3d12_xs: hybrid table param %u: arg type %u value %#llx, heap %p (gpu %#llx), root %p",
                               param, type, (unsigned long long)arg, (void *)heap,
                               heap ? (unsigned long long)heap->gpu_start : 0ull, (void *)s->gfx_root);
                    return gfx_skip("descriptor table unavailable", param);
                }
                uint64_t byte = arg - heap->gpu_start;
                if (byte % SLOT || byte / SLOT >= heap->n || byte >= (1ull << 31))
                    return gfx_skip("descriptor table outside shadow heap", param);
                /* abi.rs ABI 5: a sampler table is a sampler-window offset (16 B/slot). */
                user[reg] = sampler ? 0x80000000u | (uint32_t)(byte / SLOT * SAMPLER_SLOT) : (uint32_t)byte;
                need_heap[sampler] = 1;
                if (fp_on == 3) {
                    const uint64_t table[] = {stage, param, sampler, heap->gpu_start, byte};
                    fp_tables = fp_mix(fp_tables, table, sizeof table);
                }
                if (fp_on == 2 && !sampler) { /* heap table: its first views */
                    vs_log("d3d12_xs:   heap table param %u stage %u at slot %llu", param, stage,
                           (unsigned long long)(byte / SLOT));
                    for (uint32_t k = 0; k < 8 && byte / SLOT + k < heap->n; k++) {
                        uint32_t id = heap->slot_id[byte / SLOT + k];
                        if (id) trace_view(k, id, view_get(id, 0));
                    }
                }
            }
        }
    }
    for (UINT i = 0; i < 2; ++i) {
        if (!need_heap[i]) continue;
        uint64_t va = materialize_gfx(s->gfx_heaps[i]);
        if (!va) return gfx_skip("descriptor mirror unavailable", i);
        pc[2 * i] = (uint32_t)va;
        pc[2 * i + 1] = (uint32_t)(va >> 32);
        pc[4 + 2 * GFX_USER_WORDS + i] = i ? s->gfx_heaps[i]->n * SAMPLER_SLOT : (s->gfx_heaps[i]->n + RAW_RING_SLOTS) * SLOT;
    }
    addr_check_refresh();
    uint64_t ac_va = addr_check_va();
    if (ac_va) {
        pc[4 + 2 * GFX_USER_WORDS + 2] = (uint32_t)ac_va;
        pc[4 + 2 * GFX_USER_WORDS + 3] = (uint32_t)(ac_va >> 32);
    }
    ID3D12GraphicsCommandList_SetGraphicsRootSignature(real, s->gfx.root);
    ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(real, 0, GFX_PUSH_WORDS, pc, 0);
    for (UINT i = 0; i < 2; ++i) {
        if (s->gfx_heaps[i])
            ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(real, i + 1,
                (D3D12_GPU_DESCRIPTOR_HANDLE){s->gfx_heaps[i]->gpu_start});
    }
    s->gfx_active = 1;
    return 1;
}

void vkx_graphics_end(void *list, ID3D12GraphicsCommandList *real) {
    lstate *s = list_state(list, 0);
    if (!s || !s->gfx_active) return;
    s->gfx_active = 0;
    ID3D12GraphicsCommandList_SetGraphicsRootSignature(real, s->gfx_root);
    if (!s->gfx_root) return;
    for (UINT i = 0; i < MAX_ROOT; ++i) {
        unsigned type = s->gfx_args[i].type;
        uint64_t arg = s->gfx_args[i].value;
        if (type == GFX_ARG_TABLE)
            ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(real, i,
                desc_resolve_gpu((D3D12_GPU_DESCRIPTOR_HANDLE){arg}));
        else if (type == GFX_ARG_CONSTANTS) {
            for (uint64_t mask = s->gfx_args[i].written; mask; mask &= mask - 1) {
                UINT word = __builtin_ctzll(mask);
                ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstant(real, i, s->gfx_args[i].words[word], word);
            }
        } else if (type)
            gfx_forward_va(real, i, arg, type);
    }
}

/* `shift`: Xbox list slot = desktop slot + shift for this range. */
void vkx_hook_list_slots(void **slots, unsigned shift) {
    slots[30 + shift] = (void *)gfx_set_root;
    slots[32 + shift] = (void *)gfx_set_table;
    slots[34 + shift] = (void *)gfx_set_constant;
    slots[36 + shift] = (void *)gfx_set_constants;
    slots[38 + shift] = (void *)gfx_set_cbv;
    slots[40 + shift] = (void *)gfx_set_srv;
    slots[42 + shift] = (void *)gfx_set_uav;
    slots[31 + shift] = (void *)rs_table; /* SetComputeRootDescriptorTable */
    slots[33 + shift] = (void *)rs_const;  /* SetComputeRoot32BitConstant */
    slots[35 + shift] = (void *)rs_consts; /* SetComputeRoot32BitConstants */
    slots[37 + shift] = (void *)rs_cbv;   /* SetComputeRootConstantBufferView */
    slots[39 + shift] = (void *)rs_srv;   /* SetComputeRootShaderResourceView */
    slots[41 + shift] = (void *)rs_uav;   /* SetComputeRootUnorderedAccessView */
}

static _Thread_local const char *last_skip_why;
const char *vkx_last_skip(void) { return last_skip_why; }
static int skip(const char *why, const vpso *p, UINT param) {
    last_skip_why = why;
    LONG k = InterlockedIncrement(&n_skipped);
    if (vs_should_log(k))
        vs_log("d3d12_xs: RDNA2 dispatch skipped (PSO #%u, root param %u): %s [skipped %ld, executed %ld]",
               p ? p->serial : 0, param, why, k, (long)n_dispatched);
    return 0;
}

static DWORD WINAPI cb_peek_later(void *arg) {
    const volatile uint32_t *c = (const volatile uint32_t *)arg;
    static const DWORD at[] = {50, 200, 750, 2000};
    for (int i = 0; i < 4; i++) {
        Sleep(at[i]);
        vs_log("d3d12_xs: CB peek %p after +%lu ms: +0x40 %08x %08x %08x %08x %08x %08x %08x %08x", (void *)c,
               (unsigned long)at[i], c[16], c[17], c[18], c[19], c[20], c[21], c[22], c[23]);
    }
    return 0;
}

/* VISPOT_CS_PROBE=<id>[,<id>...] (diagnostics): at record time, for every
 * buffer descriptor a listed compute program reads, log what the GPU will
 * read: the V# in the mirror/ring, the title VA it came from, whether a
 * fresh translation of that VA still gives the same backend address
 * (STALE if not), and the first 8 dwords of the data. Full detail for the
 * first 3 dispatches of each program, then only bindings whose V# or data
 * changed. */
static int probe_listed(uint64_t id, int *idx) {
    static char list[512];
    static uint64_t ids[16];
    static int n = -1;
    if (n < 0) {
        DWORD k = GetEnvironmentVariableA("VISPOT_CS_PROBE", list, sizeof list);
        int m = 0;
        for (char *q = list; k && k < sizeof list && *q && m < 16;) {
            char *end;
            unsigned long long v = strtoull(q, &end, 16);
            if (end == q) break;
            ids[m++] = v;
            q = *end ? end + 1 : end;
        }
        n = m;
    }
    for (int i = 0; i < n; i++)
        if (ids[i] == id) return *idx = i, 1;
    return 0;
}
/* Re-reads one probed descriptor slot later (what the GPU sees when the
 * dispatch runs: the title may fill a table after recording it). */
typedef struct probe_later { const uint8_t *slot; uint32_t *ids; uint32_t index, raw_id; uint64_t id; LONG k; uint32_t root, off; } probe_later;
/* Logs what probed slot `q` holds now (`when`: "after +50 ms", "at submit"). */
static void cs_probe_log(const probe_later *q, const char *when) {
    uint32_t w[8];
    memcpy(w, q->slot, sizeof w);
    /* Heap slots: the view now in the slot and its bytes (Map pointer). */
    uint32_t vid = q->ids ? q->ids[q->index] : q->raw_id;
    const vview *v = vid ? view_get(vid, 0) : NULL;
    const uint32_t *c = v && !v->image ? (const uint32_t *)(v->cpu ? v->cpu : NULL) : NULL;
    if (!c && v && v->title_va) c = mem_cpu_view(v->title_va, 32);
    vs_log("d3d12_xs: cs probe %016llx #%ld root %u +%#x %s: view %u V# %08x %08x %08x %08x data%s %08x "
           "%08x %08x %08x %08x %08x %08x %08x", (unsigned long long)q->id, (long)q->k, q->root, q->off, when, vid,
           w[0], w[1], w[2], w[3], c ? "" : " (not CPU-visible)", c ? c[0] : 0, c ? c[1] : 0, c ? c[2] : 0, c ? c[3] : 0,
           c ? c[4] : 0, c ? c[5] : 0, c ? c[6] : 0, c ? c[7] : 0);
}
static DWORD WINAPI cs_probe_later(void *arg) {
    probe_later *q = arg;
    static const DWORD at[] = {50, 450, 2500};
    for (int i = 0; i < 3; i++) {
        Sleep(at[i]);
        char when[32];
        snprintf(when, sizeof when, "after +%lu ms", (unsigned long)at[i]);
        cs_probe_log(q, when);
    }
    HeapFree(GetProcessHeap(), 0, q);
    return 0;
}
static void cs_probe(const vpso *p, lstate *s, vkx_heap *heap, const uint64_t *raw_off, unsigned x, unsigned y,
                     unsigned z) {
    int pi;
    if (!probe_listed(p->code_id, &pi)) return;
    static volatile LONG count[16];
    static uint64_t last[16][256];
    static volatile LONG lines;
    LONG k = InterlockedIncrement(&count[pi]);
    for (uint32_t i = 0; i < p->nb && i < 256; i++) {
        const vr2_binding *b = &p->b[i];
        if (b->root_param >= MAX_ROOT || b->kind == VR2_BIND_STATIC_SAMPLER || b->kind == VR2_BIND_SAMPLER_TABLE ||
            b->kind == VR2_BIND_SAMPLER_HEAP || b->kind == VR2_BIND_RESOURCE_HEAP)
            continue;
        uint32_t w[8] = {0}, id = 0, slot = UINT32_MAX;
        uint64_t title = 0;
        const uint8_t *mirror = NULL; /* the slot the GPU reads */
        const uint8_t *vcpu = NULL;   /* the view's bytes (Map pointer), if known */
        const char *where = "heap";
        if (b->kind == VR2_BIND_ROOT_CBV || b->kind == VR2_BIND_ROOT_VSHARP) {
            where = "root";
            w[0] = (uint32_t)s->cbv[b->root_param];
            w[1] = (uint32_t)(s->cbv[b->root_param] >> 32);
            title = s->cbv_title[b->root_param];
        } else {
            uint64_t t = s->table[b->root_param];
            vkx_heap *h = t ? heap_for(t) : NULL;
            if (h && h->map) {
                slot = (uint32_t)((t - h->gpu_start) / g.inc) + b->table_byte_offset / SLOT;
                if (slot >= h->n) continue;
                mirror = h->map + (uint64_t)slot * SLOT;
                memcpy(w, mirror, sizeof w);
                id = h->slot_id[slot];
            } else if (raw_off[b->root_param] && heap && heap->map) {
                where = "raw";
                uint64_t at = raw_off[b->root_param] - 1 + b->table_byte_offset;
                if (at + SLOT > ((uint64_t)heap->n + RAW_RING_SLOTS) * SLOT) continue;
                mirror = heap->map + at;
                memcpy(w, mirror, sizeof w);
                uint64_t tc = raw_cpu_of(t + b->table_byte_offset, SLOT);
                uint32_t rec[8];
                if (tc) {
                    memcpy(rec, (const void *)(uintptr_t)tc, sizeof rec);
                    if (!desc_rec_id(rec, &id)) id = 0;
                }
            } else {
                continue;
            }
            const vview *v = id ? view_get(id, 0) : NULL;
            if (v && v->image) continue; /* images: not data the program loops on */
            if (v) title = v->title_va, vcpu = v->cpu;
        }
        uint64_t base = w[0] | (uint64_t)(w[1] & 0xffff) << 32;
        if (where[0] == 'r' && where[1] == 'o') base = w[0] | (uint64_t)w[1] << 32;
        uint64_t now = title ? mem_translate_va(title) : 0;
        /* Never read a device address as a CPU address: backend addresses
         * overlap title memory numerically (story-loading.md section 10). */
        const uint32_t *c = vcpu ? (const uint32_t *)vcpu : title ? mem_cpu_view(title, 32) : NULL;
        uint32_t d[8] = {0};
        if (c) memcpy(d, c, sizeof d);
        uint64_t hsh = 1469598103934665603ull;
        for (int j = 0; j < 8; j++) hsh = (hsh ^ w[j] ^ (uint64_t)d[j] << 32) * 1099511628211ull;
        if (k > 3 && last[pi][i] == hsh) continue;
        last[pi][i] = hsh;
        if (InterlockedIncrement(&lines) > 200000) return;
        vs_log("d3d12_xs: cs probe %016llx #%ld (%ux%ux%u) root %u +%#x %s slot %d id %u: V# %08x %08x %08x %08x "
               "title %#llx now %#llx%s data%s %08x %08x %08x %08x %08x %08x %08x %08x",
               (unsigned long long)p->code_id, (long)k, x, y, z, b->root_param, b->table_byte_offset, where,
               (int)slot, id, w[0], w[1], w[2], w[3], (unsigned long long)title, (unsigned long long)now,
               title && now != base ? " STALE" : "", c ? "" : " (not CPU-visible)", d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
        probe_later *q = mirror && k <= 4 ? HeapAlloc(GetProcessHeap(), 0, sizeof *q) : NULL;
        if (q) {
            vkx_heap *hh = slot != UINT32_MAX ? heap_for(s->table[b->root_param]) : NULL;
            *q = (probe_later){mirror, hh ? hh->slot_id : NULL, slot, id, p->code_id, k, b->root_param, b->table_byte_offset};
            /* The same slot again when the list is executed: what the GPU reads. */
            probe_later *c = s->nprobes < 32 ? HeapAlloc(GetProcessHeap(), 0, sizeof *c) : NULL;
            if (c) *c = *q, s->probes[s->nprobes++] = c;
            HANDLE th = CreateThread(NULL, 0, cs_probe_later, q, 0, NULL);
            if (th) CloseHandle(th); else HeapFree(GetProcessHeap(), 0, q);
        }
    }
}

static void crumb_diag_pc(uint32_t crumb, uint32_t *pc);
/* Direct Dispatch (ind == NULL) or ExecuteIndirect of a dispatch signature
 * (ind: the backend argument/count buffers; x = command count, y = z = 0). */
static int dispatch_common(void *list, void *real, unsigned x, unsigned y, unsigned z, const vkx_indirect *ind,
                           const uint32_t *threads) {
    lstate *s = list_state(list, 0);
    if (!s || !s->pso) return skip("no translated PSO state", NULL, 0);
    vpso *pm = s->pso;
    if (!cs_wait_ready(pm)) {
        if (!InterlockedExchange(&pm->fail_logged, 1))
            vs_log("d3d12_xs: RDNA2 compute PSO #%u (%016llx) failed deferred compile: %s",
                   pm->serial, (unsigned long long)pm->code_id, pm->reject_reason);
        last_skip_why = "RDNA2 PSO failed deferred compile";
        return -1;
    }
    vpso *p = pm;
    uint32_t pc[PC_WORDS] = {0};
    if (threads) {
        /* GDKX D3D12XBOX_DISPATCH_FLAG_USE_THREAD_DIMENSIONS: x/y/z are total
         * thread counts. The console launches ceil(n / group) groups whose
         * last group per dimension is partial; the translated program clears
         * the lanes at or past n from EXEC (abi.rs ABI 10). */
        const uint32_t *gs = p->info.group_size;
        if (!gs[0] || !gs[1] || !gs[2]) return skip("thread-count dispatch: PSO without a group size", p, 0);
        for (int d = 0; d < 3; d++) pc[PC_THREAD_LIMIT_WORD + d] = threads[d];
        x = (threads[0] + gs[0] - 1) / gs[0];
        y = (threads[1] + gs[1] - 1) / gs[1];
        z = (threads[2] + gs[2] - 1) / gs[2];
        static volatile LONG n_thr;
        LONG k = InterlockedIncrement(&n_thr);
        if (vs_should_log(k))
            vs_log("d3d12_xs: thread-count dispatch #%ld: PSO %016llx (%u, %u, %u) threads -> (%u, %u, %u) groups of "
                   "(%u, %u, %u)", (long)k, (unsigned long long)p->code_id, threads[0], threads[1], threads[2], x, y,
                   z, gs[0], gs[1], gs[2]);
    }
    vkx_heap *heap = NULL;
    /* abi.rs ABI 4: the bound sampler heap behind sampler tables / the bindless sampler heap. */
    vkx_heap *sheap = p->sampler_heap ? s->gfx_heaps[1] : NULL;
    if (p->sampler_heap && (!sheap || !materialize(sheap))) return skip("no sampler heap bound", p, 0);
    { /* VISPOT_CS_SKIP=<id>[,<id>...] (diagnostics only): skip these programs' dispatches */
        static char list[256];
        static int init;
        if (!init) {
            DWORD n = GetEnvironmentVariableA("VISPOT_CS_SKIP", list, sizeof list);
            if (!n || n >= sizeof list) list[0] = 0;
            init = 1;
        }
        if (list[0]) {
            char id[20];
            snprintf(id, sizeof id, "%016llx", (unsigned long long)p->code_id);
            if (strstr(list, id)) return skip("skipped by VISPOT_CS_SKIP (diagnostics)", p, 0);
        }
    }
    /* Heap of the dispatch: that of its heap tables, else (raw tables only)
     * the first shader-visible CBV/SRV/UAV heap. */
    for (uint32_t i = 0; i < p->nb && !heap; i++) {
        const vr2_binding *b = &p->b[i];
        if (b->kind == VR2_BIND_SRV_TABLE || b->kind == VR2_BIND_UAV_TABLE || b->kind == VR2_BIND_CBV_TABLE)
            heap = s->table[b->root_param] ? heap_for(s->table[b->root_param]) : NULL;
    }
    for (LONG i = 0; i < nheaps && !heap; i++)
        if (heaps[i] && !heaps[i]->sampler && heaps[i] != g.null_heap) heap = heaps[i];
    if (heap && !materialize(heap)) return skip("descriptor mirror unavailable", p, 0);
    uint64_t raw_off[MAX_ROOT] = {0}; /* mirror offset + 1 of a translated raw table */
    /* VISPOT_DRAW_TRACE: the first dispatches of each PSO log their raw tables. */
    static volatile LONG traced[4096];
    int tr = GetEnvironmentVariableA("VISPOT_DRAW_TRACE", NULL, 0) && p->serial < 4096 &&
             InterlockedIncrement(&traced[p->serial]) <= 2;
    if (tr) vs_log("d3d12_xs: RDNA2 dispatch PSO #%u (%ux%ux%u) tables:", p->serial, x, y, z);
    trace_tables = tr;
    int8_t table_root[16];
    memset(table_root, -1, sizeof table_root);
    for (uint32_t i = 0; i < p->nb; i++) {
        const vr2_binding *b = &p->b[i];
        if (b->kind == VR2_BIND_STATIC_SAMPLER) continue; /* immutable, set 1 */
        /* Window bases (ABI 4/6). The translator reports these after every
         * hardware record, so a 4-SGPR root V# whose span covers the heap
         * SGPR (10-user-SGPR title CS: root V# s6..s9, resource heap s8,
         * sampler heap s9) cannot leave 0xffffffff / 0x31016fac in it. */
        if (b->kind == VR2_BIND_SAMPLER_HEAP || b->kind == VR2_BIND_RESOURCE_HEAP) { pc[b->user_sgpr] = 0; continue; }
        if (b->kind == VR2_BIND_SAMPLER_TABLE) {
            uint64_t t = s->table[b->root_param];
            if (!t || t < sheap->gpu_start || t >= sheap->gpu_start + (uint64_t)sheap->n * SLOT || (t - sheap->gpu_start) % SLOT)
                return skip("sampler table outside the bound sampler heap", p, b->root_param);
            pc[b->user_sgpr] = (uint32_t)((t - sheap->gpu_start) / SLOT * SAMPLER_SLOT);
            continue;
        }
        if (b->kind == VR2_BIND_ROOT_VSHARP && s->cs_constants[b->root_param]) {
            /* Root 32-bit constants in user SGPRs, as the console loads
             * them. Writing a root VA here gave ea26413226671308 the loop
             * count 0xba29b3e0 (Xid 109; story-loading.md section 12.5). */
            uint32_t at = b->table_byte_offset / 4;
            for (uint32_t k = 0; k < 4; k++) pc[b->user_sgpr + k] = at + k < 64 ? s->cs_words[b->root_param][at + k] : 0;
            continue;
        }
        if (b->kind == VR2_BIND_ROOT_VSHARP) {
            /* Root descriptor whose raw V# the shader reads from 4 user SGPRs
             * (abi.rs raw_vsharp; the size is bounded by mem_backing_bytes). */
            uint64_t va = p->info.uses_title_va_map ? s->cbv_title[b->root_param] : s->cbv[b->root_param];
            if (!va || (va >> 48)) return skip("root descriptor not set", p, b->root_param);
            pc[b->user_sgpr] = (uint32_t)va;
            pc[b->user_sgpr + 1] = (uint32_t)(va >> 32) & 0xffff;
            { /* bounded by the backend memory behind it (see raw_vsharp) */
                uint64_t avail = mem_backing_bytes(s->cbv_title[b->root_param]);
                pc[b->user_sgpr + 2] = avail && avail < 0xffffffffu ? (uint32_t)avail : 0xffffffffu;
            }
            pc[b->user_sgpr + 3] = 0x31016facu; /* abi.rs RAW_VSHARP_WORD3 */
            continue;
        }
        if (b->kind == VR2_BIND_ROOT_CBV) {
            /* 2-dword root GPU VA: root CBV (0x102), root SRV (0x100) or root UAV (0x103). */
            uint64_t va = s->cbv[b->root_param];
            if (!va || (va >> 48) || s->cs_constants[b->root_param]) return skip("root VA not set", p, b->root_param);
            pc[b->user_sgpr] = (uint32_t)va;
            pc[b->user_sgpr + 1] = (uint32_t)(va >> 32);
            /* abi.rs ABI 9: backing byte size of 2-dword root CBV/SRV/UAV in
             * PC_ROOT_SIZES[u / 2] (0 = unknown/unbounded). */
            uint64_t avail = mem_backing_bytes(s->cbv_title[b->root_param]);
            if (b->user_sgpr < 16)
                pc[24 + b->user_sgpr / 2] = avail && avail < 0xffffffffu ? (uint32_t)avail : 0;
        } else {
            if (table_root[b->user_sgpr] == (int8_t)b->root_param) continue;
            uint64_t t = s->table[b->root_param];
            vkx_heap *h = t ? heap_for(t) : NULL;
            if (!t) return skip("descriptor table not set", p, b->root_param);
            if (!h && heap) {
                /* Raw descriptor table in title memory (graphics: raw_table). */
                if (!raw_off[b->root_param]) {
                    uint32_t slots = p->table_slots[b->root_param];
                    raw_off[b->root_param] = cs_raw_table(s, heap, t, slots ? slots : RAW_TABLE_DEFAULT_SLOTS) + 1;
                }
                if (!raw_off[b->root_param]) return skip("raw descriptor table unreadable", p, b->root_param);
                pc[b->user_sgpr] = (uint32_t)(raw_off[b->root_param] - 1);
                table_root[b->user_sgpr] = (int8_t)b->root_param;
                continue;
            }
            if (!h) return skip("descriptor table outside shader-visible CBV/SRV/UAV heaps", p, b->root_param);
            if (heap && h != heap) return skip("descriptor tables in different heaps", p, b->root_param);
            heap = h;
            pc[b->user_sgpr] = (uint32_t)((t - h->gpu_start) / g.inc * SLOT);
            table_root[b->user_sgpr] = (int8_t)b->root_param;
        }
    }
    trace_tables = 0;
    if (!heap) heap = g.null_heap;
    if (!heap || !materialize(heap)) return skip("descriptor mirror unavailable", p, 0);
    pc[16] = (uint32_t)heap->mirror_va; /* abi.rs PC_TABLE_WINDOW */
    pc[17] = (uint32_t)(heap->mirror_va >> 32);
    /* abi.rs PC_TABLE_BYTES (ABI 6): the whole mirror (heap slots + raw-table
     * ring); fetches past it read 0 instead of arbitrary device memory. */
    pc[23] = (uint32_t)(((uint64_t)heap->n + RAW_RING_SLOTS) * SLOT);
    if (sheap) { /* abi.rs PC_SAMPLER_WINDOW / PC_SAMPLER_BYTES */
        pc[20] = (uint32_t)sheap->mirror_va;
        pc[21] = (uint32_t)(sheap->mirror_va >> 32);
        pc[22] = umin(sheap->n, SAMPLER_HEAP_SLOTS) * SAMPLER_SLOT;
    }
    { /* VISPOT_CB_PEEK=<code id> (diagnostics): root descriptor bytes at record time */
        char v[24];
        DWORD n = GetEnvironmentVariableA("VISPOT_CB_PEEK", v, sizeof v);
        static volatile LONG peeks;
        LONG pk = 0;
        if (n && n < sizeof v && strtoull(v, NULL, 16) == p->code_id && (pk = InterlockedIncrement(&peeks)) <= 1000000)
            for (uint32_t i = 0; i < p->nb; i++) {
                const vr2_binding *b = &p->b[i];
                if (b->root_param >= MAX_ROOT || b->kind == VR2_BIND_STATIC_SAMPLER || b->kind == VR2_BIND_SAMPLER_TABLE)
                    continue; /* heaps (root_param ~0) and samplers: no root argument to peek */
                if (b->kind != VR2_BIND_ROOT_CBV && b->kind != VR2_BIND_ROOT_VSHARP) {
                    /* Raw descriptor table in title memory: each 16-byte V#
                     * (base, records) and the first dwords it points at. */
                    uint64_t t = s->table[b->root_param];
                    if (!t || heap_for(t)) continue;
                    uint64_t tc = raw_cpu_of(t, 512);
                    const uint32_t *d = tc ? (const uint32_t *)(uintptr_t)tc : NULL;
                    if (pk > 4) { /* compact: V# at table +VISPOT_CB_PEEK_OFF (hex, default 0x180), dwords from +VISPOT_CB_PEEK_DW */
                        char o[24];
                        DWORD on = GetEnvironmentVariableA("VISPOT_CB_PEEK_OFF", o, sizeof o);
                        uint32_t off = on && on < sizeof o ? (uint32_t)strtoul(o, NULL, 16) : 0x180;
                        on = GetEnvironmentVariableA("VISPOT_CB_PEEK_DW", o, sizeof o);
                        uint32_t dw = on && on < sizeof o ? (uint32_t)strtoul(o, NULL, 16) : 0;
                        const uint32_t *vd = d && off + 16 <= 512 ? d + off / 4 : NULL;
                        uint64_t base = vd ? vd[0] | ((uint64_t)(vd[1] & 0xffff) << 32) : 0;
                        const uint32_t *c = base ? mem_cpu_view(base + dw * 4, 16) : NULL;
                        vs_log("d3d12_xs: CB peek #%ld (%ux%ux%u) table %#llx +%#x base %#llx records %#x +%#x: %08x %08x %08x %08x",
                               (long)pk, x, y, z, (unsigned long long)t, off, (unsigned long long)base, vd ? vd[2] : 0, dw * 4,
                               c ? c[0] : 0xdeadbeef, c ? c[1] : 0, c ? c[2] : 0, c ? c[3] : 0);
                        continue;
                    }
                    vs_log("d3d12_xs: CB peek PSO %016llx (%ux%ux%u) root %u raw table %#llx%s", (unsigned long long)p->code_id,
                           x, y, z, b->root_param, (unsigned long long)t, d ? "" : " unreadable");
                    for (int k = 0; d && k < 32; k++) {
                        uint32_t rid;
                        if (!(k & 1) && desc_rec_id(d + k * 4, &rid)) { /* a VIspot view record (32-byte slot) */
                            const vview *v = view_get(rid, 0);
                            vs_log("d3d12_xs:   slot +%#05x view %u%s: %08x %08x %08x %08x | %08x %08x %08x %08x title %#llx",
                                   k * 16, rid, !v ? " (unknown)" : v->image ? " image" : "", v ? v->w[0] : 0,
                                   v ? v->w[1] : 0, v ? v->w[2] : 0, v ? v->w[3] : 0, v ? v->w[4] : 0, v ? v->w[5] : 0,
                                   v ? v->w[6] : 0, v ? v->w[7] : 0, v ? (unsigned long long)v->title_va : 0ull);
                            k++;
                            continue;
                        }
                        uint64_t base = d[k * 4] | ((uint64_t)(d[k * 4 + 1] & 0xffff) << 32);
                        if (!base) continue;
                        const uint32_t *c = mem_cpu_view(base, 32);
                        vs_log("d3d12_xs:   V# +%#05x base %#llx -> %#llx records %#x w3 %08x: %08x %08x %08x %08x %08x %08x", k * 16,
                               (unsigned long long)base, (unsigned long long)mem_translate_va(base), d[k * 4 + 2], d[k * 4 + 3],
                               c ? c[0] : 0xdeadbeef, c ? c[1] : 0, c ? c[2] : 0, c ? c[3] : 0, c ? c[4] : 0, c ? c[5] : 0);
                    }
                    continue;
                }
                uint64_t t = s->cbv_title[b->root_param];
                const uint32_t *c = mem_cpu_view(t, 128); /* backend mapping of a ring */
                vs_log("d3d12_xs: CB peek PSO %016llx (%ux%ux%u) root %u title %#llx -> %#llx: %s", (unsigned long long)p->code_id,
                       x, y, z, b->root_param, (unsigned long long)t, (unsigned long long)s->cbv[b->root_param],
                       c ? "" : "unreadable");
                if (c) {
                    HANDLE th = CreateThread(NULL, 0, cb_peek_later, (void *)c, 0, NULL);
                    if (th) CloseHandle(th);
                }
                for (int r = 0; c && r < 32; r += 8)
                    vs_log("d3d12_xs:   +%#04x %08x %08x %08x %08x %08x %08x %08x %08x", r * 4, c[r], c[r + 1], c[r + 2],
                           c[r + 3], c[r + 4], c[r + 5], c[r + 6], c[r + 7]);
            }
    }
    if (!record_pso(s, p)) return skip("cannot retain recorded PSO", p, 0);
    /* The recording's use keeps the pipeline from eviction from here on. */
    const VkPipeline pipe = pso_pipe(p);
    if (!pipe) return skip("compute pipeline re-creation failed", p, 0);
    cs_probe(p, s, heap, raw_off, x, y, z);
    addr_check_refresh();
    /* Indirect: the Vulkan buffers behind the argument (and count) resources. */
    UINT64 arg_buf = 0, arg_off = 0, cnt_buf = 0, cnt_off = 0;
    if (ind) {
        VkFormat f;
        if (FAILED(IOP(PFN_IopResInfo1, IOP_GET_RESOURCE_INFO1)(g.interop, ind->args, &arg_buf, &arg_off, &f)) ||
            !arg_buf)
            return skip("indirect argument buffer has no Vulkan buffer", p, 0);
        if (ind->count &&
            (FAILED(IOP(PFN_IopResInfo1, IOP_GET_RESOURCE_INFO1)(g.interop, ind->count, &cnt_buf, &cnt_off, &f)) ||
             !cnt_buf))
            return skip("indirect count buffer has no Vulkan buffer", p, 0);
        if (ind->count && !g.vkCmdBeginConditionalRenderingEXT)
            return skip("indirect count buffer needs VK_EXT_conditional_rendering", p, 0);
    }
    uint32_t crumb = vkx_crumb_begin(list, real, ind ? 4 : 0, p->code_id, p->serial, x, y, z);
    if (ind && crumb)
        vkx_crumb_indirect(real, crumb, D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH, ind->stride, ind->args, ind->offset, 0,
                           0, ind->count, ind->count_offset, 0, 0);
    crumb_diag_pc(crumb, pc);
    if (p->info.uses_title_va_map) {
        const uint64_t va = va_control(s);
        if (!va) {
            vkx_crumb_end(real, crumb);
            return skip("cannot allocate title VA control cell", p, 0);
        }
        pc[PC_VA_MAP_WORD] = (uint32_t)va;
        pc[PC_VA_MAP_WORD + 1] = (uint32_t)(va >> 32);
    }
    VkCommandBuffer cb = VK_NULL_HANDLE;
    if (FAILED(IOP(PFN_IopBegin, IOP_BEGIN_CB)(g.interop, (ID3D12CommandList *)real, &cb)) || !cb) {
        vkx_crumb_end(real, crumb);
        return skip("BeginVkCommandBufferInterop failed", p, 0);
    }
    /* D3D12 orders dispatches only through the title's barriers, which vkd3d
     * has already translated; a full memory dependency around the foreign
     * dispatch keeps it ordered against vkd3d work it cannot see. */
    VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                          .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                          .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    VkPipelineStageFlags dst_stage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    if (ind) { /* the arguments (and count) are read by the command processor */
        dst_stage |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
        mb.dstAccessMask |= VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
        if (ind->count) {
            dst_stage |= VK_PIPELINE_STAGE_CONDITIONAL_RENDERING_BIT_EXT;
            mb.dstAccessMask |= VK_ACCESS_CONDITIONAL_RENDERING_READ_BIT_EXT;
        }
    }
    g.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, dst_stage, 0, 1, &mb, 0, NULL, 0, NULL);
    g.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    g.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->layout, 0, 1, &heap->set, 0, NULL);
    if (p->sampler_set)
        g.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->layout, 1, 1, &p->sampler_set, 0, NULL);
    if (sheap) g.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p->layout, 2, 1, &sheap->set, 0, NULL);
    g.vkCmdPushConstants(cb, p->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    if (!ind) {
        g.vkCmdDispatch(cb, x, y, z);
    } else {
        /* D3D12 ExecuteIndirect: command i reads its D3D12_DISPATCH_ARGUMENTS
         * at offset + i * stride of the argument resource; with a count
         * buffer, min(count, MaxCommandCount) commands run (the caller
         * restricts that case to one command: run iff count != 0). */
        VkConditionalRenderingBeginInfoEXT cr_info = {
            .sType = VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_EXT,
            .buffer = (VkBuffer)(uintptr_t)cnt_buf, .offset = cnt_off + ind->count_offset};
        if (ind->count) g.vkCmdBeginConditionalRenderingEXT(cb, &cr_info);
        for (unsigned i = 0; i < ind->max_commands; i++)
            g.vkCmdDispatchIndirect(cb, (VkBuffer)(uintptr_t)arg_buf, arg_off + ind->offset + (uint64_t)i * ind->stride);
        if (ind->count) g.vkCmdEndConditionalRenderingEXT(cb);
    }
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    g.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                           NULL, 0, NULL);
    IOP(PFN_IopEnd, IOP_END_CB)(g.interop, (ID3D12CommandList *)real);
    vkx_crumb_end(real, crumb);
    LONG k = InterlockedIncrement(&n_dispatched);
    if (vs_should_log(k))
        vs_log("d3d12_xs: RDNA2 dispatch #%ld executed (PSO #%u, %ux%ux%u groups) [skipped %ld]", k, p->serial, x, y, z,
               (long)n_skipped);
    if (ind) {
        static volatile LONG n_ind;
        LONG m = InterlockedIncrement(&n_ind);
        if (vs_should_log(m))
            vs_log("d3d12_xs: RDNA2 ExecuteIndirect #%ld executed (PSO %016llx, %u command(s), stride %u, count "
                   "buffer %s)", m, (unsigned long long)p->code_id, ind->max_commands, ind->stride,
                   ind->count ? "yes" : "no");
    }
    return 1;
}

int vkx_dispatch(void *list, void *real, unsigned x, unsigned y, unsigned z) {
    return dispatch_common(list, real, x, y, z, NULL, NULL);
}

int vkx_dispatch_threads(void *list, void *real, unsigned x, unsigned y, unsigned z) {
    const uint32_t threads[3] = {x, y, z};
    return dispatch_common(list, real, 0, 0, 0, NULL, threads);
}

int vkx_dispatch_indirect(void *list, void *real, const vkx_indirect *ind) {
    if (!ind || !ind->args || !ind->max_commands) return skip("empty ExecuteIndirect", NULL, 0);
    if (ind->stride < 12 || (ind->offset & 3) || (ind->count && (ind->count_offset & 3)))
        return skip("malformed ExecuteIndirect dispatch signature or offsets", NULL, 0);
    if (ind->count && ind->max_commands > 1)
        return skip("ExecuteIndirect count buffer with MaxCommandCount > 1", NULL, 0);
    return dispatch_common(list, real, ind->max_commands, 0, 0, ind, NULL);
}

/* ExecuteCommandLists of wrapped list `list` (d3d12_xs.c queue_execute,
 * after desc_sync): translates again every raw descriptor table of its
 * recording whose title bytes changed since they were translated, and logs
 * probed slots (VISPOT_CS_PROBE) as the GPU will read them. A list executed
 * again is checked again (the title must not execute it while a previous
 * execution still runs). */
static struct {
    SRWLOCK lk;
    uint64_t submits, tables, gfx_tables, slots, changed, gfx_changed, unreadable, ticks, max_ticks;
    ULONGLONG t0;
} rs = {.lk = SRWLOCK_INIT};
BOOL vkx_list_submit(void *list) {
    lstate *s = list_state(list, 0);
    if (s && s->builder_va_recorded && !d3d12_bvh_builder_ready()) return FALSE;
    if (s && !va_prepare(s)) return FALSE;
    if (!s || (!s->npend && !s->nprobes)) {
        addr_check_refresh();
        return TRUE;
    }
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    uint64_t slots = 0, changed = 0, gfx_tables = 0, gfx_changed = 0, unreadable = 0;
    for (uint32_t i = 0; i < s->npend; i++) {
        raw_pend *e = &s->pend[i];
        uint32_t have = e->have;
        /* Still committed? (A table the title released since would fault here.) */
        size_t ok = have ? raw_readable_bytes((const void *)(uintptr_t)e->cpu, (size_t)have * SLOT) : 0;
        if (ok < (size_t)have * SLOT) {
            unreadable++;
            have = (uint32_t)(ok / SLOT);
        }
        uint64_t hash = raw_hash(e->cpu, have);
        slots += have;
        gfx_tables += e->gfx;
        const uint64_t texture_gen = e->gfx ? mem_texture_generation() : 0;
        /* A T# can keep the same bytes while a new image takes over its VA. */
        if (hash == e->hash && (!e->uses_placements || e->texture_gen == texture_gen)) continue;
        changed++;
        gfx_changed += e->gfx;
        e->hash = hash;
        if (e->gfx) {
            uint32_t *dst = e->h->gfx_map + e->dst / sizeof *dst;
            e->uses_placements = raw_table_fill(e->h, e->cpu, have, dst);
            e->texture_gen = texture_gen;
            memset(dst + 8 * have, 0, (size_t)(e->have - have) * SLOT);
        } else {
            uint32_t *dst = (uint32_t *)(e->h->map + e->dst);
            cs_raw_fill(e->h, e->cpu, have, dst);
            memset(dst + 8 * have, 0, (size_t)(e->have - have) * SLOT);
        }
    }
    for (uint32_t i = 0; i < s->nprobes; i++) {
        cs_probe_log(s->probes[i], "at submit");
        HeapFree(GetProcessHeap(), 0, s->probes[i]);
    }
    s->nprobes = 0;
    addr_check_refresh();
    QueryPerformanceCounter(&t1);
    uint64_t dt = (uint64_t)(t1.QuadPart - t0.QuadPart);
    AcquireSRWLockExclusive(&rs.lk);
    rs.submits++;
    rs.tables += s->npend;
    rs.gfx_tables += gfx_tables;
    rs.slots += slots;
    rs.changed += changed;
    rs.gfx_changed += gfx_changed;
    rs.unreadable += unreadable;
    rs.ticks += dt;
    if (dt > rs.max_ticks) rs.max_ticks = dt;
    ULONGLONG now = GetTickCount64();
    if (!rs.t0) rs.t0 = now;
    if (now - rs.t0 >= 10000) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        double ms = 1000.0 / (double)f.QuadPart;
        vs_log("d3d12_xs: raw tables at submit (last %.0f s): %llu list submissions, %llu tables (%llu graphics, "
               "%llu slots), %llu changed since translated (%llu graphics; translated again), %llu no longer "
               "readable; %.3f ms per submission (worst %.3f ms)",
               (double)(now - rs.t0) / 1000.0, (unsigned long long)rs.submits, (unsigned long long)rs.tables,
               (unsigned long long)rs.gfx_tables, (unsigned long long)rs.slots, (unsigned long long)rs.changed,
               (unsigned long long)rs.gfx_changed, (unsigned long long)rs.unreadable,
               rs.submits ? (double)rs.ticks * ms / (double)rs.submits : 0.0, (double)rs.max_ticks * ms);
        memset(&rs.submits, 0, offsetof(typeof(rs), t0) - offsetof(typeof(rs), submits));
        rs.t0 = now;
    }
    ReleaseSRWLockExclusive(&rs.lk);
    return TRUE;
}

/* ---- GPU breadcrumbs (VISPOT_GPU_CRUMBS=1; diagnostics only, off by default) ----
 * Every translated dispatch and draw is bracketed by two WriteBufferImmediate
 * markers into a readback ring: MARKER_IN (the command processor reached the
 * work) and MARKER_OUT (the work and everything before it completed).
 * vkd3d-proton records them as vkCmdWriteBufferMarkerAMD, inside or outside a
 * render pass, so nothing else in the list changes. A watcher thread logs the
 * work that has started and not completed for VISPOT_GPU_CRUMBS_S (default 3)
 * seconds: what the GPU runs when it hangs (Xid 109), per command list. */
#define CRUMB_N (1u << 18)
typedef struct {
    uint64_t id;
    void *list;
    uint32_t kind, serial, x, y, z, tid;
    LONG64 frame;
    const char *why; /* kind 6 (CPU-only "skipped" record): the skip reason */
} crumb_meta;
/* Five dwords for the largest simple command, then one count dword. */
#define IND_PEEK_WORDS 6u
typedef struct {
    uint64_t offset, delta, width, count_offset, count_delta, count_width;
    uint64_t args_va, count_va;
    UINT type, stride, words;
    int count;
} indirect_peek_meta;

static struct {
    int on;
    ID3D12Resource *res;
    uint64_t va;
    volatile uint32_t *map; /* [4 * slot] = start, [+1] = done, [+2] = prior work done (seq) */
    crumb_meta *meta;
    ID3D12Resource *ind_res;
    volatile uint32_t *ind_map;
    indirect_peek_meta *ind_meta;
    uint64_t ind_ids[8]; /* optional PSO id filter */
    unsigned ind_id_count;

    volatile LONG next;
    /* abi.rs PC_DIAG: one 512-byte loop diagnostic record per compute
     * crumb (ring of DIAG_N), filled by the first invocation that reaches
     * 2^16 dispatch-loop trips. */
    ID3D12Resource *diag_res;
    volatile uint32_t *diag;
    uint64_t diag_va;
    uint32_t diag_seen[1u << 12];
} cr;
#define DIAG_N (1u << 12)
#define DIAG_DW 128u /* abi.rs DIAG_RECORD_BYTES / 4 */
#define DIAG_MAGIC 0x47444956u
#define DIAG_SGPR_DWORD 8u
static const char *const crumb_kind[] = {"compute", "draw57", "draw86", "mesh", "indirect", "draw", "SKIPPED"};
#define CRUMB_KINDS 7u
#define CRUMB_SKIPPED 6u

static int indirect_peek_log(uint32_t s) {
    uint32_t k = s & (CRUMB_N - 1);
    if (!cr.ind_map || cr.map[4 * k + 3] != s) return 0;
    const indirect_peek_meta *m = &cr.ind_meta[k];
    const volatile uint32_t *dw = cr.ind_map + (size_t)k * IND_PEEK_WORDS;
    uint32_t sample[5] = {0};
    for (UINT i = 0; i < m->words; i++) sample[i] = dw[i];
    vs_log("indirect peek: #%u id %016llx frame %lld signature type=%u stride=%u "
           "args va=%#llx off=%#llx shift=%#llx width=%#llx dwords=%u [%u %u %u %u %u]", s,
           (unsigned long long)cr.meta[k].id, (long long)cr.meta[k].frame, m->type, m->stride,
           (unsigned long long)m->args_va, (unsigned long long)m->offset,
           (unsigned long long)m->delta, (unsigned long long)m->width, m->words,
           sample[0], sample[1], sample[2], sample[3], sample[4]);
    if (m->count)
        vs_log("indirect peek: #%u count va=%#llx off=%#llx shift=%#llx width=%#llx value=%u", s,
               (unsigned long long)m->count_va, (unsigned long long)m->count_offset,
               (unsigned long long)m->count_delta, (unsigned long long)m->count_width, dw[5]);
    return 1;
}

/* Indirect records whose counts no well-formed GPU-driven frame produces
 * (D3D12: dispatch dimensions <= 65535; draws far beyond any mesh). The
 * readback is only a diagnostic: the command still runs as recorded. */
static int indirect_peek_absurd(const indirect_peek_meta *m, const volatile uint32_t *dw) {
    switch (m->type) {
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH:
        return dw[0] > 65535 || dw[1] > 65535 || dw[2] > 65535;
    case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW:
    case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
        return (uint64_t)dw[0] * dw[1] > (1ull << 28);
    default: return 0;
    }
}
/* Scans the completed readbacks of the last 64 Ki crumbs once each and logs
 * absurd records (first 64, then every power of two). */
static void indirect_peek_scan(uint32_t head) {
    static uint32_t *checked;
    static volatile LONG absurd;
    if (!cr.ind_map) return;
    if (!checked && !(checked = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, CRUMB_N * sizeof *checked))) return;
    for (uint32_t s = head > 65536 ? head - 65536 : 1; s < head; s++) {
        uint32_t k = s & (CRUMB_N - 1);
        if (checked[k] == s || cr.map[4 * k + 3] != s) continue;
        checked[k] = s;
        const indirect_peek_meta *m = &cr.ind_meta[k];
        if (!indirect_peek_absurd(m, cr.ind_map + (size_t)k * IND_PEEK_WORDS)) continue;
        LONG n = InterlockedIncrement(&absurd);
        if (n <= 64 || vs_should_log(n)) {
            vs_log("indirect peek: ABSURD record #%ld (crumb %u):", (long)n, s);
            indirect_peek_log(s);
        }
    }
}

/* Logs the loop diagnostic record of compute crumb `s`, if it was filled. */
static void diag_log(uint32_t s, const char *why) {
    if (!cr.diag) return;
    const volatile uint32_t *d = cr.diag + (s & (DIAG_N - 1)) * DIAG_DW;
    if (d[1] != s || d[2] != DIAG_MAGIC) return;
    const crumb_meta *m = &cr.meta[s & (CRUMB_N - 1)];
    vs_log("gpu loop diag (%s): #%u compute id %016llx serial %u (%u, %u, %u) frame %lld: %u invocation(s) reached "
           "%u trips, first in ISA block %u", why, s, (unsigned long long)m->id, m->serial, m->x, m->y, m->z,
           (long long)m->frame, d[0], d[4], d[3]);
    for (uint32_t r = 0; r < 104; r += 16)
        vs_log("gpu loop diag:   s%-3u %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x", r,
               d[DIAG_SGPR_DWORD + r], d[DIAG_SGPR_DWORD + r + 1], d[DIAG_SGPR_DWORD + r + 2], d[DIAG_SGPR_DWORD + r + 3],
               d[DIAG_SGPR_DWORD + r + 4], d[DIAG_SGPR_DWORD + r + 5], d[DIAG_SGPR_DWORD + r + 6],
               d[DIAG_SGPR_DWORD + r + 7], r + 8 < 104 ? d[DIAG_SGPR_DWORD + r + 8] : 0,
               r + 9 < 104 ? d[DIAG_SGPR_DWORD + r + 9] : 0, r + 10 < 104 ? d[DIAG_SGPR_DWORD + r + 10] : 0,
               r + 11 < 104 ? d[DIAG_SGPR_DWORD + r + 11] : 0, r + 12 < 104 ? d[DIAG_SGPR_DWORD + r + 12] : 0,
               r + 13 < 104 ? d[DIAG_SGPR_DWORD + r + 13] : 0, r + 14 < 104 ? d[DIAG_SGPR_DWORD + r + 14] : 0,
               r + 15 < 104 ? d[DIAG_SGPR_DWORD + r + 15] : 0);
}
/* Every recently filled record, once (completed dispatches too). */
static void diag_scan(void) {
    static unsigned logged;
    if (!cr.diag || logged >= 200) return;
    for (uint32_t k = 0; k < DIAG_N && logged < 200; k++) {
        const volatile uint32_t *d = cr.diag + k * DIAG_DW;
        uint32_t s = d[1];
        if (s && d[2] == DIAG_MAGIC && cr.diag_seen[k] != s) {
            cr.diag_seen[k] = s;
            logged++;
            diag_log(s, "reached");
        }
    }
}

static DWORD WINAPI crumb_watch(void *arg) {
    (void)arg;
    char v[8];
    DWORD n = GetEnvironmentVariableA("VISPOT_GPU_CRUMBS_S", v, sizeof v);
    int secs = n && n < sizeof v ? atoi(v) : 3;
    if (secs <= 0) secs = 3;
    uint32_t oldest_seen = 0, reported = 0, reports = 0;
    uint32_t sample_next = 1, samples = 0;
    ULONGLONG since = 0;
    for (;;) {
        Sleep(500);
        diag_scan();
        addr_check_poll();
        uint32_t head = (uint32_t)cr.next;
        uint32_t lo = head > CRUMB_N - 1024 ? head - (CRUMB_N - 1024) : 1;
        indirect_peek_scan(head);
        if (cr.ind_map && samples < 16) {
            for (uint32_t s = sample_next > lo ? sample_next : lo; s < head && samples < 16; s++) {
                if (indirect_peek_log(s)) {
                    samples++;
                    sample_next = s + 1;
                }
            }
        }
        uint32_t oldest = 0;
        for (uint32_t s = lo; s < head; s++) {
            uint32_t k = s & (CRUMB_N - 1);
            if (cr.map[4 * k] == s && cr.map[4 * k + 1] != s) { oldest = s; break; }
        }
        ULONGLONG now = GetTickCount64();
        if (!oldest || oldest != oldest_seen) { oldest_seen = oldest; since = now; continue; }
        if (now - since < (ULONGLONG)secs * 1000 || oldest == reported || reports >= 8) continue;
        reported = oldest;
        reports++;
        uint32_t inflight = 0;
        for (uint32_t s = lo; s < head; s++) {
            uint32_t k = s & (CRUMB_N - 1);
            inflight += cr.map[4 * k] == s && cr.map[4 * k + 1] != s;
        }
        vs_log("gpu crumbs: work started and not completed for %.1f s (%u in flight, %u recorded, frame %lld)",
               (now - since) / 1000.0, inflight, head - 1, (long long)d3d12_present_count);
        addr_check_poll();
        /* Per command list: the first in-flight work (its MARKER_OUT orders
         * everything after it) and the completed work just before it. */
        void *lists[16];
        uint32_t nl = 0, logged = 0;
        for (uint32_t s = lo; s < head && logged < 48; s++) {
            uint32_t k = s & (CRUMB_N - 1);
            if (cr.map[4 * k] != s || cr.map[4 * k + 1] == s) continue;
            const crumb_meta *m = &cr.meta[k];
            uint32_t j = 0;
            while (j < nl && lists[j] != m->list) j++;
            int first = j == nl;
            if (first && nl < 16) lists[nl++] = m->list;
            if (first) {
                /* The last 3 executed records of this list, and every
                 * skipped record (work VIspot did not run) in between, up
                 * to 32, newest first: a consumer hang on data no producer
                 * wrote names the skipped producer candidates here. */
                uint32_t back = 0, skips = 0;
                for (uint32_t t = s - 1; t >= lo && t > 0 && back < 3 && s - t < 8192; t--) {
                    uint32_t q = t & (CRUMB_N - 1);
                    if (cr.meta[q].list != m->list) continue;
                    if (cr.meta[q].kind == CRUMB_SKIPPED) {
                        if (skips++ < 32)
                            vs_log("gpu crumbs:   list %p before: #%u SKIPPED %s id %016llx serial %u (%u, %u, %u)",
                                   m->list, t, cr.meta[q].why ? cr.meta[q].why : "?", (unsigned long long)cr.meta[q].id,
                                   cr.meta[q].serial, cr.meta[q].x, cr.meta[q].y, cr.meta[q].z);
                        continue;
                    }
                    back++;
                    vs_log("gpu crumbs:   list %p before: #%u %s id %016llx serial %u (%u, %u, %u) start %d done %d",
                           m->list, t, crumb_kind[cr.meta[q].kind % CRUMB_KINDS], (unsigned long long)cr.meta[q].id,
                           cr.meta[q].serial, cr.meta[q].x, cr.meta[q].y, cr.meta[q].z, cr.map[4 * q] == t,
                           cr.map[4 * q + 1] == t);
                }
                if (skips > 32) vs_log("gpu crumbs:   list %p before: ... %u more skipped", m->list, skips - 32);
            }
            uint64_t id = m->id; /* slot 57: ngfx_stable_id (the VISPOT_PSO_DUMP id) */
            if (m->kind == 0) diag_log(s, "in flight");
            vs_log("gpu crumbs:   list %p %s #%u %s id %016llx serial %u (%u, %u, %u) thread %04x frame %lld%s",
                   m->list, first ? "FIRST IN FLIGHT" : "in flight", s, crumb_kind[m->kind % CRUMB_KINDS],
                   (unsigned long long)id, m->serial, m->x, m->y, m->z, m->tid, (long long)m->frame,
                   cr.map[4 * k + 2] == s ? " RUNNING (all earlier work done)"
                                          : " waiting on earlier work (not this one)");
            if (m->kind == 4 && (first || logged < 8)) indirect_peek_log(s);
            logged++;
        }
    }
    return 0;
}

/* VISPOT_GPU_CRUMBS_SLOW_MS=<ms> (with crumbs): a second watcher polls every
 * 1 ms for the oldest started-but-not-completed work and logs each item that
 * stays in flight that long (an estimate of its GPU time, queueing included):
 * long single dispatches are what keep the GPU from being preempted. */
static DWORD WINAPI crumb_timer(void *arg) {
    double slow_ms = (double)(intptr_t)arg;
    LARGE_INTEGER f, t0, t;
    QueryPerformanceFrequency(&f);
    uint32_t cur = 0;
    unsigned logged = 0;
    /* Sleep(1): Wine already sleeps about 1 ms (no winmm needed). */
    for (;;) {
        Sleep(1);
        uint32_t head = (uint32_t)cr.next;
        uint32_t lo = head > CRUMB_N - 1024 ? head - (CRUMB_N - 1024) : 1;
        if (cur) {
            uint32_t k = cur & (CRUMB_N - 1);
            if (cr.map[4 * k + 1] == cur || cr.map[4 * k] != cur) { /* completed (or recycled) */
                QueryPerformanceCounter(&t);
                double ms = (double)(t.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart;
                if (ms >= slow_ms && (logged < 400 || vs_should_log((LONG)++logged))) {
                    const crumb_meta *m = &cr.meta[k];
                    if (logged < 400) logged++;
                    vs_log("gpu crumbs: slow %s id %016llx serial %u (%u, %u, %u) in flight %.1f ms frame %lld",
                           crumb_kind[m->kind % CRUMB_KINDS], (unsigned long long)m->id, m->serial, m->x, m->y, m->z, ms,
                           (long long)m->frame);
                    if (m->kind == 4) indirect_peek_log(cur);
                }
                cur = 0;
            } else {
                continue;
            }
        }
        for (uint32_t s = lo; s < head; s++) {
            uint32_t k = s & (CRUMB_N - 1);
            if (cr.map[4 * k] == s && cr.map[4 * k + 1] != s) {
                cur = s;
                QueryPerformanceCounter(&t0);
                break;
            }
        }
    }
    return 0;
}

static void crumbs_init(void) {
    char v[4];
    int crumbs = GetEnvironmentVariableA("VISPOT_GPU_CRUMBS", v, sizeof v) == 1 && v[0] == '1';
    int peek = GetEnvironmentVariableA("VISPOT_INDIRECT_PEEK", v, sizeof v) == 1 && v[0] == '1';
    if (!crumbs && !peek) return;
    D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = CRUMB_N * 16ull, .Height = 1,
                              .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0},
                              .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    void *map = NULL;
    cr.meta = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, CRUMB_N * sizeof *cr.meta);
    HRESULT hr = cr.meta ? ID3D12Device_CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                                D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                                                                &IID_ID3D12Resource, (void **)&cr.res)
                         : E_OUTOFMEMORY;
    if (SUCCEEDED(hr)) hr = ID3D12Resource_Map(cr.res, 0, NULL, &map);
    if (FAILED(hr)) { vs_log("d3d12_xs: GPU crumbs unavailable (hr %#lx)", (unsigned long)hr); return; }
    cr.map = map;
    memset(map, 0, CRUMB_N * 16ull);
    cr.va = ID3D12Resource_GetGPUVirtualAddress(cr.res);
    cr.next = 1;
    cr.on = 1;
    rd.Width = (UINT64)DIAG_N * DIAG_DW * 4;
    void *dmap = NULL;
    if (SUCCEEDED(ID3D12Device_CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                       D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource,
                                                       (void **)&cr.diag_res)) &&
        SUCCEEDED(ID3D12Resource_Map(cr.diag_res, 0, NULL, &dmap))) {
        memset(dmap, 0, (size_t)rd.Width);
        cr.diag = dmap;
        cr.diag_va = ID3D12Resource_GetGPUVirtualAddress(cr.diag_res);
    }
    if (peek) {
        char ids[ARRAYSIZE(cr.ind_ids) * 17 + 1];
        DWORD len = GetEnvironmentVariableA("VISPOT_INDIRECT_PEEK_ID", ids, sizeof ids);
        if (len && len < sizeof ids) {
            char *next = ids;
            while (*next && cr.ind_id_count < ARRAYSIZE(cr.ind_ids)) {
                char *end;
                uint64_t id = strtoull(next, &end, 16);
                if (end == next || (*end && *end != ',')) break;
                cr.ind_ids[cr.ind_id_count++] = id;
                next = *end ? end + 1 : end;
            }
        }
        rd.Width = CRUMB_N * IND_PEEK_WORDS * sizeof(uint32_t);
        cr.ind_meta = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, CRUMB_N * sizeof *cr.ind_meta);
        void *ind_map = NULL;
        if (cr.ind_meta &&
            SUCCEEDED(ID3D12Device_CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                      D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&cr.ind_res)) &&
            SUCCEEDED(ID3D12Resource_Map(cr.ind_res, 0, NULL, &ind_map)))
            cr.ind_map = ind_map;
        vs_log("d3d12_xs: indirect GPU readback %s (%u PSO filters)", cr.ind_map ? "on" : "unavailable",
               cr.ind_id_count);
    }
    HANDLE t = CreateThread(NULL, 0, crumb_watch, NULL, 0, NULL);
    if (t) CloseHandle(t);
    char sv[12];
    DWORD sn = GetEnvironmentVariableA("VISPOT_GPU_CRUMBS_SLOW_MS", sv, sizeof sv);
    if (sn && sn < sizeof sv && atoi(sv) > 0) {
        t = CreateThread(NULL, 0, crumb_timer, (void *)(intptr_t)atoi(sv), 0, NULL);
        if (t) CloseHandle(t);
    }
    vs_log("d3d12_xs: GPU crumbs on (%u-entry ring at %#llx, loop diagnostics %s)", CRUMB_N, (unsigned long long)cr.va,
           cr.diag ? "on" : "off");
}

int vkx_crumbs_on(void) { return cr.on; }

/* abi.rs PC_DIAG (push constant words 18..19): the dispatch's loop
 * diagnostic record, cleared and tagged with its crumb. Also carries the
 * optional VISPOT_ADDR_CHECK=1 control-block BDA at dwords 6..7. */
static uint64_t addr_check_diag_stub_va(void);
static void crumb_diag_pc(uint32_t crumb, uint32_t *pc) {
    uint64_t ac_va = addr_check_va();
    if (crumb && cr.diag) {
        volatile uint32_t *d = cr.diag + (crumb & (DIAG_N - 1)) * DIAG_DW;
        d[0] = d[2] = 0;
        d[1] = crumb;
        d[6] = (uint32_t)ac_va;
        d[7] = (uint32_t)(ac_va >> 32);
        uint64_t va = cr.diag_va + (uint64_t)(crumb & (DIAG_N - 1)) * DIAG_DW * 4;
        pc[18] = (uint32_t)va;
        pc[19] = (uint32_t)(va >> 32);
        return;
    }
    uint64_t stub = addr_check_diag_stub_va();
    if (stub) {
        pc[18] = (uint32_t)stub;
        pc[19] = (uint32_t)(stub >> 32);
    }
}

uint32_t vkx_crumb_begin(void *list, void *real, uint32_t kind, uint64_t id, uint32_t serial, uint32_t x, uint32_t y,
                         uint32_t z) {
    if (!cr.on || !real) return 0;
    uint32_t s = (uint32_t)InterlockedIncrement(&cr.next) - 1;
    if (!s) s = (uint32_t)InterlockedIncrement(&cr.next) - 1; /* 0 means none */
    uint32_t k = s & (CRUMB_N - 1);
    cr.map[4 * k] = cr.map[4 * k + 1] = cr.map[4 * k + 2] = cr.map[4 * k + 3] = 0;
    cr.meta[k] = (crumb_meta){id, list, kind, serial, x, y, z, GetCurrentThreadId(), d3d12_present_count, NULL};
    /* MARKER_IN: the command processor reached the work (top of pipe; it
     * runs ahead of earlier work still executing). MARKER_OUT here: every
     * earlier command of the queue completed, so the work itself is the
     * one that runs. A hang whose first in-flight item lacks this word is
     * stuck in earlier, untracked work. */
    D3D12_WRITEBUFFERIMMEDIATE_PARAMETER p[2] = {{cr.va + 16ull * k, s}, {cr.va + 16ull * k + 8, s}};
    D3D12_WRITEBUFFERIMMEDIATE_MODE m[2] = {D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_IN,
                                            D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT};
    ID3D12GraphicsCommandList2_WriteBufferImmediate((ID3D12GraphicsCommandList2 *)real, 2, p, m);
    return s;
}

/* CPU-only record of work VIspot skipped (no GPU markers): listed by the
 * hang report among the work before the first in-flight item of its list. */
void vkx_crumb_skip(void *list, const char *why, uint64_t id, uint32_t serial, uint32_t x, uint32_t y, uint32_t z) {
    if (!cr.on || !list) return;
    uint32_t s = (uint32_t)InterlockedIncrement(&cr.next) - 1;
    if (!s) s = (uint32_t)InterlockedIncrement(&cr.next) - 1;
    uint32_t k = s & (CRUMB_N - 1);
    cr.map[4 * k] = cr.map[4 * k + 1] = cr.map[4 * k + 2] = cr.map[4 * k + 3] = 0;
    cr.meta[k] = (crumb_meta){id, list, CRUMB_SKIPPED, serial, x, y, z, GetCurrentThreadId(), d3d12_present_count, why};
}

int vkx_indirect_peek_on(void) { return cr.ind_map != NULL; }

static int indirect_peek_range(ID3D12Resource *res, uint64_t off, uint64_t delta, uint64_t *width, UINT bytes) {
    if (!res || off > UINT64_MAX - delta) return 0;
    if (!*width) {
        D3D12_RESOURCE_DESC d;
        void **vt = *(void ***)res;
        void *fn = abi_original(vt, 10);
        ((D3D12_RESOURCE_DESC * (WINAPI *)(void *, D3D12_RESOURCE_DESC *))(fn ? fn : vt[10]))(res, &d);
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || d.Width < delta) return 0;
        *width = d.Width - delta;
    }
    return off <= *width && bytes <= *width - off;
}

void vkx_crumb_indirect(void *real, uint32_t crumb, UINT type, UINT stride,
                       ID3D12Resource *args, uint64_t off, uint64_t delta, uint64_t width,
                       ID3D12Resource *count, uint64_t count_off, uint64_t count_delta, uint64_t count_width) {
    uint32_t k = crumb & (CRUMB_N - 1);
    /* The readback exists only with VISPOT_INDIRECT_PEEK=1; crumbs alone
     * reach here from RDNA2 ExecuteIndirect dispatches (run int1). */
    if (!cr.ind_res || !cr.ind_map || !cr.ind_meta) return;
    if (cr.ind_id_count) {
        unsigned i = 0;
        while (i < cr.ind_id_count && cr.meta[k].id != cr.ind_ids[i]) i++;
        if (i == cr.ind_id_count) return;
    }
    UINT bytes;
    switch (type) {
    case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW: bytes = sizeof(D3D12_DRAW_ARGUMENTS); break;
    case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED: bytes = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS); break;
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH: bytes = sizeof(D3D12_DISPATCH_ARGUMENTS); break;
    case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH: bytes = sizeof(D3D12_DISPATCH_MESH_ARGUMENTS); break;
    default: return;
    }
    if (!indirect_peek_range(args, off, delta, &width, bytes) ||
        (count && !indirect_peek_range(count, count_off, count_delta, &count_width, 4))) {
        vs_log("indirect peek: #%u out-of-range source (args %#llx/%#llx count %#llx/%#llx)", crumb,
               (unsigned long long)off, (unsigned long long)width,
               (unsigned long long)count_off, (unsigned long long)count_width);
        return;
    }
    cr.ind_meta[k] = (indirect_peek_meta){
        .offset = off, .delta = delta, .width = width,
        .count_offset = count_off, .count_delta = count_delta, .count_width = count_width,
        .args_va = VispotD3D12DeviceAddress(args) + off + delta,
        .count_va = count ? VispotD3D12DeviceAddress(count) + count_off + count_delta : 0,
        .type = type, .stride = stride, .words = bytes / 4, .count = count != NULL,
    };
    ID3D12GraphicsCommandList *list = real;
    uint64_t dst = (uint64_t)k * IND_PEEK_WORDS * sizeof(uint32_t);
    /* Read the actual backend buffers on the same queue, after producers and
     * immediately before ExecuteIndirect. Preserve their indirect state. */
    D3D12_RESOURCE_BARRIER barriers[2] = {
        {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
         .Transition = {args, 0, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_SOURCE}},
        {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
         .Transition = {count, 0, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_SOURCE}},
    };
    UINT nbar = count && count != args ? 2 : 1;
    ID3D12GraphicsCommandList_ResourceBarrier(list, nbar, barriers);
    ID3D12GraphicsCommandList_CopyBufferRegion(list, cr.ind_res, dst, args, off + delta, bytes);
    if (count) ID3D12GraphicsCommandList_CopyBufferRegion(list, cr.ind_res, dst + 20, count, count_off + count_delta, 4);
    for (UINT i = 0; i < nbar; i++) {
        barriers[i].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        barriers[i].Transition.StateAfter = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    }
    ID3D12GraphicsCommandList_ResourceBarrier(list, nbar, barriers);
    D3D12_WRITEBUFFERIMMEDIATE_PARAMETER p = {cr.va + 16ull * k + 12, crumb};
    D3D12_WRITEBUFFERIMMEDIATE_MODE mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
    ID3D12GraphicsCommandList2_WriteBufferImmediate((ID3D12GraphicsCommandList2 *)real, 1, &p, &mode);
}

void vkx_crumb_end(void *real, uint32_t s) {
    if (!s || !cr.on || !real) return;
    uint32_t k = s & (CRUMB_N - 1);
    D3D12_WRITEBUFFERIMMEDIATE_PARAMETER p = {cr.va + 16ull * k + 4, s};
    D3D12_WRITEBUFFERIMMEDIATE_MODE m = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
    ID3D12GraphicsCommandList2_WriteBufferImmediate((ID3D12GraphicsCommandList2 *)real, 1, &p, &m);
}

/* ---- Out-of-range device-address detector (VISPOT_ADDR_CHECK=1; off by default) ----
 * Mirrors all live mapped GPU buffer ranges into a 4-slot immutable ring in a
 * readback buffer (abi.rs ADDR_CHECK_*). Instrumented shaders binary-search
 * the active table before every PhysicalStorageBuffer load/store/atomic and
 * record any unmapped address without masking the memory operation. */
#define AC_MAX_HITS 64u
#define AC_HITS_OFF 16u
#define AC_HIT_BYTES 24u
#define AC_RANGES_OFF (AC_HITS_OFF + AC_MAX_HITS * AC_HIT_BYTES) /* 1552 */
#define AC_TABLE_HDR 16u
#define AC_MAX_RANGES 8192u
#define AC_SLOT_BYTES (AC_TABLE_HDR + AC_MAX_RANGES * 16u) /* 131088 */
#define AC_SLOTS 4u
#define AC_BUF_BYTES (AC_RANGES_OFF + AC_SLOTS * AC_SLOT_BYTES)

static struct {
    int on;
    ID3D12Resource *res;
    uint64_t va;
    volatile uint32_t *map;
    ID3D12Resource *diag_stub_res;
    uint64_t diag_stub_va;
    SRWLOCK lock;
    uint64_t last_gen, last_heap_gen;
    uint32_t ring_slot;
    uint8_t hit_logged[AC_MAX_HITS];
    uint32_t overflow_logged;
    mem_gpu_range scratch[AC_MAX_RANGES];
} ac;

static uint64_t addr_check_va(void) { return ac.on ? ac.va : 0; }
static uint64_t addr_check_diag_stub_va(void) { return ac.on ? ac.diag_stub_va : 0; }

static int cmp_gpu_range(const void *a, const void *b) {
    const mem_gpu_range *x = a, *y = b;
    if (x->lo != y->lo) return x->lo < y->lo ? -1 : 1;
    if (x->hi != y->hi) return x->hi < y->hi ? -1 : 1;
    return 0;
}

static void ac_push_range(mem_gpu_range *out, size_t *n, size_t cap, uint64_t lo, uint64_t sz) {
    if (!lo || !sz || *n >= cap) return;
    uint64_t hi = lo + sz;
    if (hi < lo) return;
    if (hi <= UINT64_MAX - 3) hi = (hi + 3ull) & ~3ull;
    out[(*n)++] = (mem_gpu_range){lo, hi};
}

static void addr_check_refresh(void) {
    if (!ac.on) return;
    uint64_t g0 = mem_ranges_generation();
    uint64_t hg0 = (uint64_t)InterlockedAdd64(&heap_va_gen, 0);
    if (g0 == ac.last_gen && hg0 == ac.last_heap_gen && ac.map[2] != 0) return;
    AcquireSRWLockExclusive(&ac.lock);
    g0 = mem_ranges_generation();
    hg0 = (uint64_t)InterlockedAdd64(&heap_va_gen, 0);
    if (g0 == ac.last_gen && hg0 == ac.last_heap_gen && ac.map[2] != 0) {
        ReleaseSRWLockExclusive(&ac.lock);
        return;
    }
    const size_t resource_capacity = AC_MAX_RANGES - 256;
    size_t n = mem_snapshot_gpu_ranges(ac.scratch, resource_capacity, &g0);
    if (n == resource_capacity) {
        static volatile LONG full;
        VS_LOG_ONCE_PER_POW2(full, "VISPOT_ADDR_CHECK: resource range snapshot reached capacity; misses may be false positives");
    }
    for (size_t i = 0; i < n; i++) {
        uint64_t hi = ac.scratch[i].hi;
        if (hi <= UINT64_MAX - 3) ac.scratch[i].hi = (hi + 3ull) & ~3ull;
    }
    LONG nh = nheaps;
    for (LONG i = 0; i < nh; i++) {
        vkx_heap *h = heaps[i];
        if (!h) continue;
        if (h->mirror_va) {
            uint64_t sz = h->sampler ? (uint64_t)umin(h->n, SAMPLER_HEAP_SLOTS) * SAMPLER_SLOT
                                     : ((uint64_t)h->n + RAW_RING_SLOTS) * SLOT;
            ac_push_range(ac.scratch, &n, AC_MAX_RANGES, h->mirror_va, sz);
        }
        if (h->gfx_va) {
            uint64_t sz = h->sampler ? (uint64_t)h->n * SAMPLER_SLOT : ((uint64_t)h->n + RAW_RING_SLOTS) * SLOT;
            ac_push_range(ac.scratch, &n, AC_MAX_RANGES, h->gfx_va, sz);
        }
    }
    if (cr.va) ac_push_range(ac.scratch, &n, AC_MAX_RANGES, cr.va, CRUMB_N * 16ull);
    if (cr.diag_va) ac_push_range(ac.scratch, &n, AC_MAX_RANGES, cr.diag_va, (uint64_t)DIAG_N * DIAG_DW * 4);
    if (ac.va) ac_push_range(ac.scratch, &n, AC_MAX_RANGES, ac.va, AC_BUF_BYTES);
    if (ac.diag_stub_va) ac_push_range(ac.scratch, &n, AC_MAX_RANGES, ac.diag_stub_va, (uint64_t)DIAG_DW * 4);

    if (n > 1) qsort(ac.scratch, n, sizeof(mem_gpu_range), cmp_gpu_range);
    size_t m = 0;
    for (size_t i = 0; i < n; i++) {
        if (m && ac.scratch[i].lo <= ac.scratch[m - 1].hi) {
            if (ac.scratch[i].hi > ac.scratch[m - 1].hi) ac.scratch[m - 1].hi = ac.scratch[i].hi;
        } else {
            ac.scratch[m++] = ac.scratch[i];
        }
    }
    uint32_t slot = (ac.ring_slot + 1) & (AC_SLOTS - 1);
    uint32_t slot_off = AC_RANGES_OFF + slot * AC_SLOT_BYTES;
    volatile uint32_t *hdr = ac.map + slot_off / 4;
    hdr[0] = (uint32_t)m;
    hdr[1] = hdr[2] = hdr[3] = 0;
    if (m) memcpy((uint8_t *)(uintptr_t)ac.map + slot_off + AC_TABLE_HDR, ac.scratch, m * sizeof(mem_gpu_range));
    MemoryBarrier();
    ac.map[2] = slot_off;
    ac.ring_slot = slot;
    ac.last_gen = g0;
    ac.last_heap_gen = hg0;
    ReleaseSRWLockExclusive(&ac.lock);
}

static void addr_check_poll(void) {
    if (!ac.on) return;
    uint32_t flag = ac.map[0];
    uint32_t total = ac.map[1];
    if (!flag && !total) return;
    MemoryBarrier();
    uint32_t lim = total < AC_MAX_HITS ? total : AC_MAX_HITS;
    for (uint32_t i = 0; i < lim; i++) {
        if (ac.hit_logged[i]) continue;
        const volatile uint32_t *h = ac.map + (AC_HITS_OFF + i * AC_HIT_BYTES) / 4;
        uint32_t kp1 = h[3];
        if (!kp1) continue; /* GPU still writing this record */
        MemoryBarrier();
        uint64_t sid = (uint64_t)h[0] | ((uint64_t)h[1] << 32);
        uint32_t off = h[2];
        uint64_t addr = (uint64_t)h[4] | ((uint64_t)h[5] << 32);
        const char *kname = kp1 == 1 ? "load" : kp1 == 2 ? "store" : kp1 == 3 ? "atomic" : "op";
        ac.hit_logged[i] = 1;
        vs_log("VISPOT_ADDR_CHECK HIT #%u/%u: shader %016llx +0x%x %s addr %#llx (frame %lld)", i + 1, total,
               (unsigned long long)sid, off, kname, (unsigned long long)addr, (long long)d3d12_present_count);
    }
    if (total > AC_MAX_HITS && total >= ac.overflow_logged * 2u + AC_MAX_HITS) {
        ac.overflow_logged = total;
        vs_log("VISPOT_ADDR_CHECK: %u total out-of-range hits (ring holds first %u, frame %lld)", total, AC_MAX_HITS,
               (long long)d3d12_present_count);
    }
}

static DWORD WINAPI addr_check_watch(void *arg) {
    (void)arg;
    for (;;) {
        Sleep(500);
        addr_check_poll();
    }
    return 0;
}

static void addr_check_init(void) {
    char v[4];
    if (GetEnvironmentVariableA("VISPOT_ADDR_CHECK", v, sizeof v) != 1 || v[0] != '1') return;
    D3D12_HEAP_PROPERTIES hp = {.Type = D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rd = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = AC_BUF_BYTES, .Height = 1,
                              .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0},
                              .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    void *map = NULL;
    HRESULT hr = ID3D12Device_CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                      D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource,
                                                      (void **)&ac.res);
    if (SUCCEEDED(hr)) hr = ID3D12Resource_Map(ac.res, 0, NULL, &map);
    if (FAILED(hr)) {
        vs_log("d3d12_xs: VISPOT_ADDR_CHECK unavailable (hr %#lx)", (unsigned long)hr);
        return;
    }
    memset(map, 0, AC_BUF_BYTES);
    ac.map = map;
    ac.va = ID3D12Resource_GetGPUVirtualAddress(ac.res);
    InitializeSRWLock(&ac.lock);
    /* Always allocate the 512-byte fallback PC_DIAG stub so compute dispatches
     * still receive ac.va even if VISPOT_GPU_CRUMBS is off. */
    rd.Width = (UINT64)DIAG_DW * 4;
    void *smap = NULL;
    if (SUCCEEDED(ID3D12Device_CreateCommittedResource(g.dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                       D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource,
                                                       (void **)&ac.diag_stub_res)) &&
        SUCCEEDED(ID3D12Resource_Map(ac.diag_stub_res, 0, NULL, &smap))) {
        memset(smap, 0, (size_t)rd.Width);
        uint32_t *sd = (uint32_t *)smap;
        sd[6] = (uint32_t)ac.va;
        sd[7] = (uint32_t)(ac.va >> 32);
        ac.diag_stub_va = ID3D12Resource_GetGPUVirtualAddress(ac.diag_stub_res);
    }
    ac.on = 1;
    if (!cr.on) {
        HANDLE t = CreateThread(NULL, 0, addr_check_watch, NULL, 0, NULL);
        if (t) CloseHandle(t);
    }
    vs_log("d3d12_xs: VISPOT_ADDR_CHECK on (control block %#llx, %u range slots x %u)",
           (unsigned long long)ac.va, AC_SLOTS, AC_MAX_RANGES);
}
