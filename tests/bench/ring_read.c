/* SPDX-License-Identifier: MIT OR Apache-2.0
 * Constant-ring placement microbenchmark (native Linux Vulkan, same driver
 * the Wine/vkd3d-proton path uses). Measures, with GPU timestamps, what a
 * shader pays to read per-draw constants and to stream bulk data from:
 *   device   - DEVICE_LOCAL memory (VRAM),
 *   import   - host memory imported with VK_EXT_external_memory_host (how
 *              d3d12_xs imports title memory today, memory.c),
 *   rebar    - DEVICE_LOCAL | HOST_VISIBLE memory (resizable BAR),
 * and what the CPU pays to write constants into (and read back from) each
 * mapping. Build and run: tests/bench/run.sh. Results: analysis/rhi-map.md.
 * Nothing is hardware-specific: the GPU is the first DISCRETE_GPU (else the
 * first device), VISPOT_GPU=<index> overrides; sizes are parameters. */
#define _GNU_SOURCE
#include <vulkan/vulkan.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <unistd.h>

#define CK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { \
    fprintf(stderr, "FAIL %s -> %d (line %d)\n", #x, r_, __LINE__); exit(1); } } while (0)

static VkDevice dev;
static VkPhysicalDevice phys;
static VkPhysicalDeviceMemoryProperties mp;
static PFN_vkGetMemoryHostPointerPropertiesEXT host_props;

typedef struct { VkBuffer buf; VkDeviceMemory mem; VkDeviceAddress va; void *map; const char *name; } place_t;

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid) {
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want &&
            !(mp.memoryTypes[i].propertyFlags & avoid))
            return i;
    return UINT32_MAX;
}

static double now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static int make(place_t *p, const char *name, VkDeviceSize size, VkMemoryPropertyFlags want,
                VkMemoryPropertyFlags avoid, void *host) {
    VkExternalMemoryBufferCreateInfo ext = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, NULL,
                                            VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, host ? &ext : NULL, 0, size,
                             VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                                 VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                             VK_SHARING_MODE_EXCLUSIVE, 0, NULL};
    CK(vkCreateBuffer(dev, &bi, NULL, &p->buf));
    VkMemoryRequirements rq;
    vkGetBufferMemoryRequirements(dev, p->buf, &rq);
    VkMemoryAllocateFlagsInfo fl = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, NULL,
                                    VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    VkImportMemoryHostPointerInfoEXT imp = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, &fl,
                                            VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host};
    uint32_t bits = rq.memoryTypeBits;
    if (host) {
        VkMemoryHostPointerPropertiesEXT hp = {VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
        CK(host_props(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host, &hp));
        bits &= hp.memoryTypeBits;
    }
    uint32_t t = mem_type(bits, want, avoid);
    if (t == UINT32_MAX) { printf("%s: no memory type\n", name); return 0; }
    if (host && rq.size > size) {
        fprintf(stderr, "Import buffer requires more bytes than the host allocation\n");
        return 0;
    }
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, host ? (void *)&imp : (void *)&fl, rq.size, t};
    CK(vkAllocateMemory(dev, &ai, NULL, &p->mem));
    CK(vkBindBufferMemory(dev, p->buf, p->mem, 0));
    VkBufferDeviceAddressInfo da = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, NULL, p->buf};
    p->va = vkGetBufferDeviceAddress(dev, &da);
    p->map = host;
    if (!host && (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))
        CK(vkMapMemory(dev, p->mem, 0, size, 0, &p->map));
    p->name = name;
    printf("%-7s memory type %u flags %#x\n", name, t, mp.memoryTypes[t].propertyFlags);
    return 1;
}

static uint64_t dispatch_ticks(VkQueue q, VkCommandBuffer cb, VkQueryPool qp, VkFence fence) {
    CK(vkEndCommandBuffer(cb));
    VkSubmitInfo sub = {VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cb, 0, NULL};
    CK(vkQueueSubmit(q, 1, &sub, fence));
    CK(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX));
    CK(vkResetFences(dev, 1, &fence));
    uint64_t ts[2];
    CK(vkGetQueryPoolResults(dev, qp, 0, 2, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT));
    return ts[1] - ts[0];
}

int main(int argc, char **argv) {
    const char *spv_path = argc > 1 ? argv[1] : "ring_read.spv";
    VkDeviceSize size = (VkDeviceSize)(argc > 2 ? atoi(argv[2]) : 32) << 20;
    const int heap_ops = argc > 4 && !strcmp(argv[4], "--heap-ops");
    uint32_t draws = argc > 3 ? (uint32_t)atoi(argv[3]) : 2000, groups = 8, reps_alu = 16;
    FILE *f = fopen(spv_path, "rb");
    if (!f) { fprintf(stderr, "FAIL open %s\n", spv_path); return 1; }
    static uint32_t code[1 << 16];
    size_t code_bytes = fread(code, 1, sizeof code, f);
    fclose(f);

    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "vispot-ring-bench", 1, NULL, 0,
                             VK_API_VERSION_1_3};
    VkInstanceCreateInfo ii = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app};
    VkInstance inst;
    CK(vkCreateInstance(&ii, NULL, &inst));
    uint32_t n = 16;
    VkPhysicalDevice pds[16];
    CK(vkEnumeratePhysicalDevices(inst, &n, pds));
    int pick = -1;
    const char *env = getenv("VISPOT_GPU");
    for (uint32_t i = 0; i < n && pick < 0 && !env; i++) {
        VkPhysicalDeviceProperties pp;
        vkGetPhysicalDeviceProperties(pds[i], &pp);
        if (pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) pick = (int)i;
    }
    if (env) pick = atoi(env);
    if (pick < 0 || pick >= (int)n) pick = 0;
    if (!n) { fprintf(stderr, "No Vulkan physical device\n"); return 1; }
    phys = pds[pick];
    VkPhysicalDeviceProperties pp;
    vkGetPhysicalDeviceProperties(phys, &pp);
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    printf("GPU %s, timestamp period %.2f ns, %llu MiB buffers", pp.deviceName,
           pp.limits.timestampPeriod, (unsigned long long)(size >> 20));
    if (!heap_ops) printf(", %u draws x %u groups", draws, groups);
    putchar('\n');

    float prio = 1;
    uint32_t qf = 0, nq = 16;
    VkQueueFamilyProperties qfp[16];
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, qfp);
    for (uint32_t i = 0; i < nq; i++) if ((qfp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && qfp[i].timestampValidBits) { qf = i; break; }
    if (!nq || !qfp[qf].timestampValidBits || !(qfp[qf].queueFlags & VK_QUEUE_COMPUTE_BIT)) {
        fprintf(stderr, "No compute queue with timestamp support\n");
        return 1;
    }
    VkDeviceQueueCreateInfo qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qf, 1, &prio};
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    f12.bufferDeviceAddress = VK_TRUE;
    const char *exts[] = {"VK_EXT_external_memory_host"};
    VkDeviceCreateInfo di = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f12, 0, 1, &qi, 0, NULL, 1, exts};
    CK(vkCreateDevice(phys, &di, NULL, &dev));
    host_props = (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(dev, "vkGetMemoryHostPointerPropertiesEXT");
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT hostp = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 pp2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &hostp};
    vkGetPhysicalDeviceProperties2(phys, &pp2);
    VkQueue q;
    vkGetDeviceQueue(dev, qf, 0, &q);

    place_t pl[3] = {0};
    int np = 0;
    if (make(&pl[np], "device", size, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, NULL)) np++;
    void *host;
    if (heap_ops) {
        if (size < (32u << 20)) {
            fprintf(stderr, "Heap access benchmark requires at least 32 MiB\n");
            return 1;
        }
        /* xmem physical pages are shared memfd mappings. */
        int fd = memfd_create("vispot-heap-bench", MFD_CLOEXEC);
        if (fd < 0 || ftruncate(fd, (off_t)size) < 0) { perror("memfd"); return 1; }
        host = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (host == MAP_FAILED) { perror("mmap"); return 1; }
        if ((uintptr_t)host % hostp.minImportedHostPointerAlignment) {
            fprintf(stderr, "memfd mapping does not meet import alignment\n");
            return 1;
        }
        memset(host, 0, size);
        if (make(&pl[np], "import", size, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, host)) np++;
        if (make(&pl[np], "cached", size, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, NULL)) np++;
        if (np != 3) return 1;
    } else {
        host = aligned_alloc(hostp.minImportedHostPointerAlignment, size);
        if (!host) { perror("aligned_alloc"); return 1; }
        memset(host, 0x5a, size);
        if (make(&pl[np], "import", size, 0, 0, host)) np++;
        if (make(&pl[np], "rebar", size, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0, NULL))
            np++;
    }
    place_t dst;
    make(&dst, "dst", 1 << 16, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, NULL);

    VkShaderModuleCreateInfo si = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, code_bytes, code};
    VkShaderModule sm;
    CK(vkCreateShaderModule(dev, &si, NULL, &sm));
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
    VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 0, NULL, 1, &pcr};
    VkPipelineLayout layout;
    CK(vkCreatePipelineLayout(dev, &li, NULL, &layout));
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0,
                                      {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0,
                                       VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", NULL},
                                      layout, VK_NULL_HANDLE, 0};
    VkPipeline pipe;
    CK(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, &pipe));
    VkCommandPoolCreateInfo cpi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
                                   VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qf};
    VkCommandPool pool;
    CK(vkCreateCommandPool(dev, &cpi, NULL, &pool));
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
                                       VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb;
    CK(vkAllocateCommandBuffers(dev, &cai, &cb));
    VkQueryPoolCreateInfo qpi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 2};
    VkQueryPool qp;
    CK(vkCreateQueryPool(dev, &qpi, NULL, &qp));
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    CK(vkCreateFence(dev, &fi, NULL, &fence));

    struct { uint64_t src, dst; uint32_t mode, draw, block_vec4, reps; } pc;
    if (heap_ops) {
        enum { RUNS = 9, GROUPS = 128, LANES = GROUPS * 64, REPS = 16 };
        static const struct { uint32_t words, op; const char *name; } cases[] = {
            {1, 0, "load"}, {256, 0, "load"}, {65536, 0, "load"}, {1u << 23, 0, "load"},
            {1, 1, "atomic"}, {256, 1, "atomic"}, {65536, 1, "atomic"},
            {LANES, 2, "store"}, {LANES * REPS, 2, "store"},
        };
        uint32_t valid_bits = qfp[qf].timestampValidBits;
        uint64_t timestamp_mask = UINT64_MAX >> (64 - valid_bits);
        printf("\nGPU ns/op (median; %u lanes x %u operations per dispatch)\n", LANES, REPS);
        printf("%-8s %10s %10s %10s %10s %10s\n", "op", "words", "device", "import", "cached", "import/cached");
        for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
            double samples[3][RUNS];
            VkDeviceSize bytes = cases[c].words * sizeof(uint32_t);
            for (int r = -1; r < RUNS; r++) {
                for (int i = 0; i < 3; i++) {
                    int k = (i + r + 3) % 3; /* Rotate order; first pass warms each case. */
                    CK(vkResetCommandBuffer(cb, 0));
                    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                                   VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
                    CK(vkBeginCommandBuffer(cb, &bi));
                    vkCmdResetQueryPool(cb, qp, 0, 2);
                    vkCmdFillBuffer(cb, pl[k].buf, 0, bytes, 0);
                    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_TRANSFER_WRITE_BIT,
                                          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT};
                    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                         0, 1, &mb, 0, NULL, 0, NULL);
                    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
                    pc.src = pl[k].va;
                    pc.dst = dst.va;
                    pc.mode = cases[c].op;
                    pc.draw = cases[c].words - 1;
                    pc.block_vec4 = 0;
                    pc.reps = REPS;
                    vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
                    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, qp, 0);
                    vkCmdDispatch(cb, GROUPS, 1, 1);
                    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, qp, 1);
                    uint64_t ticks = dispatch_ticks(q, cb, qp, fence) & timestamp_mask;
                    if (r >= 0) samples[k][r] = (double)ticks * pp.limits.timestampPeriod / (LANES * REPS);
                }
            }
            for (int k = 0; k < 3; k++)
                for (int a = 0; a < RUNS; a++)
                    for (int b = a + 1; b < RUNS; b++)
                        if (samples[k][b] < samples[k][a]) {
                            double tmp = samples[k][a];
                            samples[k][a] = samples[k][b];
                            samples[k][b] = tmp;
                        }
            double device = samples[0][RUNS / 2], imported = samples[1][RUNS / 2], cached = samples[2][RUNS / 2];
            printf("%-8s %10u %10.4f %10.4f %10.4f %9.2fx\n",
                   cases[c].name, cases[c].words, device, imported, cached, imported / cached);
        }
        return 0;
    }
    const uint32_t block_vec4 = 16; /* 256-byte constant blocks */
    const uint32_t blocks = (uint32_t)(size / (block_vec4 * 16));
    enum { RUNS = 9 };
    printf("\n%-7s %14s %14s %16s\n", "place", "draws ms/frame", "bulk GB/s", "CPU write GB/s");
    for (int k = 0; k < np; k++) {
        double t_draw[RUNS], t_bulk[RUNS];
        for (int mode = 0; mode < 2; mode++)
            for (int r = 0; r < RUNS; r++) {
                CK(vkResetCommandBuffer(cb, 0));
                VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                               VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
                CK(vkBeginCommandBuffer(cb, &bi));
                vkCmdResetQueryPool(cb, qp, 0, 2);
                VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_HOST_WRITE_BIT,
                                      VK_ACCESS_SHADER_READ_BIT};
                vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb,
                                     0, NULL, 0, NULL);
                vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
                vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);
                pc.src = pl[k].va;
                pc.dst = dst.va;
                pc.block_vec4 = block_vec4;
                pc.reps = reps_alu;
                pc.mode = (uint32_t)mode;
                if (mode == 0) {
                    /* A new ring position each run, as each frame writes fresh constants. */
                    uint32_t first = (uint32_t)(((uint64_t)r * draws * groups) % (blocks - draws * groups));
                    for (uint32_t d = 0; d < draws; d++) {
                        pc.draw = first + d * groups;
                        vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
                        vkCmdDispatch(cb, 1, groups, 1);
                    }
                } else {
                    pc.draw = 0;
                    vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
                    vkCmdDispatch(cb, (uint32_t)(size / 16 / 64), 1, 1);
                }
                vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 1);
                double ms = (double)dispatch_ticks(q, cb, qp, fence) * pp.limits.timestampPeriod / 1e6;
                (mode ? t_bulk : t_draw)[r] = ms;
            }
        /* medians */
        for (int a = 0; a < RUNS; a++)
            for (int b = a + 1; b < RUNS; b++) {
                if (t_draw[b] < t_draw[a]) { double t = t_draw[a]; t_draw[a] = t_draw[b]; t_draw[b] = t; }
                if (t_bulk[b] < t_bulk[a]) { double t = t_bulk[a]; t_bulk[a] = t_bulk[b]; t_bulk[b] = t; }
            }
        double wr = 0;
        if (pl[k].map) { /* CPU: write 4 MiB of constants in 256-byte blocks (memcpy), best of 5 */
            static uint8_t srcb[256];
            wr = 1e30;
            for (int r = 0; r < 5; r++) {
                double t0 = now_ms();
                for (uint64_t o = 0; o < (4u << 20); o += 256) memcpy((uint8_t *)pl[k].map + o, srcb, 256);
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
                double t = now_ms() - t0;
                if (t < wr) wr = t;
            }
            wr = 4.0 / 1024.0 / (wr / 1e3);
        }
        printf("%-7s %14.3f %14.2f %16.2f\n", pl[k].name, t_draw[RUNS / 2], (double)size / 1e9 / (t_bulk[RUNS / 2] / 1e3),
               wr);
        if (pl[k].map && !strcmp(pl[k].name, "rebar")) { /* CPU reads of a 20 KiB block (title's ring copy) */
            double best = 1e30;
            uint64_t sum = 0;
            for (int r = 0; r < 5; r++) {
                const volatile uint64_t *src = (const volatile uint64_t *)((uint8_t *)pl[k].map + ((uint64_t)r << 20));
                double t0 = now_ms();
                for (unsigned i = 0; i < (20u << 10) / 8; i++) sum += src[i];
                double t = now_ms() - t0;
                if (t < best) best = t;
            }
            printf("rebar   CPU read of 20 KiB: %.3f ms (checksum %llx)\n", best, (unsigned long long)sum);
        }
    }
    printf("PASS ring read bench\n");
    return 0;
}
