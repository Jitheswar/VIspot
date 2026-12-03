# Driver heap probe

D3D12 reference loader PR #2844 (D3D12 reference /pull/2844) reports a world-frame replay going from 1,427 ms to 165 ms GPU time and live world FPS going from 0.62 to 3.03 on an RTX 5070 Ti under Windows. The replay changed the coherent window from an imported user address to a driver-allocated write-back system-memory heap. D3D12 reference loader kept the imported path under Wine.

Run `tests/bench/heap-ops.sh` to compare device-local VRAM, imported shared system pages, and driver-allocated cached system memory on the same Vulkan device. The import uses `VK_EXT_external_memory_host` with `HOST_ALLOCATION_BIT_EXT` and the write-back memory flags used by vkd3d-proton for `OpenExistingHeapFromAddress1`. The probe uses a shared memfd view to represent the shared pagefile-section views in xmem. It bypasses Wine and D3D12 resource creation.

Each value is the median GPU timestamp interval of nine dispatches divided by 131,072 shader operations. Each dispatch uses 8,192 invocations with 16 operations each. Loads use a dependent index and write a checksum index to a device-local sink. Atomics sweep the number of target words to exercise contention. Stores use disjoint columns for each invocation. Target buffers are cleared before dispatch. Timing gives aggregate throughput in ns/op, including dispatch and shader overhead.

## RTX 3050 Laptop GPU, Linux NVIDIA 615.78.08

| Operation | Target words | VRAM ns/op | Imported ns/op | Driver cached ns/op | Imported / cached |
| --- | ---: | ---: | ---: | ---: | ---: |
| Dependent load | 1 | 0.0222 | 0.0269 | 0.0259 | 1.04× |
| Dependent load | 256 | 0.0227 | 0.0249 | 0.0244 | 1.02× |
| Dependent load | 65,536 | 0.0312 | 0.0234 | 0.0261 | 0.90× |
| Dependent load | 8,388,608 | 0.0679 | 0.3984 | 0.3906 | 1.02× |
| Atomic add | 1 | 0.0342 | 0.8225 | 0.9841 | 0.84× |
| Atomic add | 256 | 0.0801 | 0.4646 | 0.5137 | 0.90× |
| Atomic add | 65,536 | 0.0234 | 0.3125 | 0.3203 | 0.98× |
| Store | 8,192 | 0.0156 | 0.0859 | 0.0938 | 0.92× |
| Store | 131,072 | 0.0234 | 0.2998 | 0.3047 | 0.98× |

Both host allocations used Vulkan memory type 4 (`HOST_VISIBLE | HOST_COHERENT | HOST_CACHED`). VRAM used type 1 (`DEVICE_LOCAL`). The two host backings tracked each other across all nine cases. Both took about 5.8× the VRAM time for the wide-footprint load, and both took over 24× the VRAM time for the single-word atomic case.

The probe gate stops here. These measurements provide no performance basis for replacing the host import with a cached driver allocation on this device. Title heap hotness, placed-map identity and aliasing, and before/after title FPS and resource usage remain unmeasured.
