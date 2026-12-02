//! Differential GPU vs CPU (`interp.rs`) hang & address-safety test on real
//! title compute shaders from `.cache/pso-dump/` and `shaders.rpf` (read-only,
//! in memory, never extracted).
//!
//! For each translatable shader, constructs a deterministic synthetic host
//! environment (shadow descriptor heap with `PC_TABLE_BYTES`, sampler window,
//! 2-dword root descriptors with `PC_ROOT_SIZES`, 4-dword root V#s, bindless
//! images, and `VISPOT_ADDR_CHECK` range table covering every allocated test
//! buffer), validates the emitted SPIR-V with `spirv-val --target-env vulkan1.3`,
//! runs on the CPU interpreter (`interp.rs`) with an instruction budget, and
//! dispatches on Vulkan 1.3 with a hard fence timeout (2 s/shader) and
//! `EmitOptions::addr_check = true`.
//!
//! Flags:
//! - `spirv-val` failures
//! - GPU hangs (fence timeout / `VK_ERROR_DEVICE_LOST`)
//! - `VISPOT_ADDR_CHECK` out-of-range device accesses
//! - CPU `InterpError::BadAddress` outside the shadow-heap window
//! - CPU vs GPU output buffer mismatches when both complete cleanly
//!
//! Run under the shared GPU lock:
//! `flock .cache/run/run.lock cargo test --release -p vispot-rdna2 --test gpu_differential_hang -- --include-ignored --nocapture`
//!
//! Env overrides:
//! - `VISPOT_DIFF_RPF_MAX=<n>`: number of stratified `shaders.rpf` CS to test (default 10)
//! - `VISPOT_DIFF_MAX_CODE_BYTES=<n>`: max `shaders.rpf` CS ISA bytes (default 8192; 0 = unlimited)
//! - `VISPOT_DIFF_FILTER=<substr>`: only test shaders whose label contains `<substr>`
//! - `PSO_DUMP_DIR=<path>`: override `.cache/pso-dump`

use ash::vk;
use std::collections::{BTreeMap, HashMap};
use std::path::PathBuf;
use vispot_rdna2::abi::{self, SamplerDesc};
use vispot_rdna2::accc::Accc;
use vispot_rdna2::dxbc::Container;
use vispot_rdna2::fssm::Fssm;
use vispot_rdna2::interp::{self, Dispatch, Image, Images, Memory};
use vispot_rdna2::resources::Access;
use vispot_rdna2::spirv::{EmitOptions, Emitted, emit};
use vispot_rdna2::title;
use vispot_rdna2::translator::{Frontend, frontend_from_accc, title_compute_frontend};

const HEAP_SLOTS: u32 = 256;
const BUF_BYTES: usize = 4096;
const IMG_W: u32 = 16;
const IMG_H: u32 = 16;
const CPU_BUDGET: u64 = 200_000;
const GPU_TIMEOUT_NS: u64 = 2_000_000_000; // 2 s hard timeout per shader

struct Rng(u64);
impl Rng {
    fn next(&mut self) -> u32 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        (self.0 >> 16) as u32
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
struct AcHit {
    shader_id: u64,
    inst_offset: u32,
    kind: u32,
    addr: u64,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum ImgKind {
    D1,
    D2,
    D2Array,
    D3,
    Cube,
}

#[derive(Clone)]
struct SynthBuf {
    label: String,
    data: Vec<u8>,
    /// Shadow-heap slots whose V# points to this buffer.
    slots: Vec<u32>,
    /// 2-dword root descriptor SGPR (`user[u..u+2]`, `root_sizes[u/2]`).
    root2_sgpr: Option<u8>,
    /// 4-dword root V# SGPR (`user[u..u+4]`).
    root4_sgpr: Option<u8>,
}

struct Setup {
    /// Index 0 is always the shared fallback buffer backing otherwise-unused heap slots.
    bufs: Vec<SynthBuf>,
    img_slots: BTreeMap<u32, (ImgKind, bool)>,
    user: [u32; 16],
    heap: Vec<u8>,
}

fn fill_small_dwords(rng: &mut Rng, bytes: usize) -> Vec<u8> {
    (0..bytes / 4)
        .flat_map(|_| {
            // Keep values small (0..4) so data-driven loop bounds terminate cleanly
            // while still exercising non-zero indices, offsets, and branches.
            let v = rng.next() % 4;
            v.to_le_bytes()
        })
        .collect()
}

fn build_setup(fe: &Frontend, seed: u64) -> Setup {
    let mut rng = Rng(seed | 1);
    let mut user = [0u32; 16];
    let mut bufs: Vec<SynthBuf> = vec![SynthBuf {
        label: "shared_fallback".into(),
        data: fill_small_dwords(&mut rng, BUF_BYTES),
        slots: vec![],
        root2_sgpr: None,
        root4_sgpr: None,
    }];
    let mut img_slots: BTreeMap<u32, (ImgKind, bool)> = BTreeMap::new();

    // Assign each distinct table user SGPR a non-overlapping 32-slot slice inside
    // our 256-slot shadow heap so table bindings don't collide.
    let mut table_base: HashMap<u8, u32> = HashMap::new();
    let mut next_table_slot = 0u32;
    let mut alloc_table = |sgpr: u8| -> u32 {
        *table_base.entry(sgpr).or_insert_with(|| {
            let base = next_table_slot;
            next_table_slot = (next_table_slot + 32).min(HEAP_SLOTS - 32);
            base
        })
    };

    // Track image slots and their dimensionality/atomic usage from resource analysis.
    let atomic_img_bindings: std::collections::HashSet<(u8, u32)> = fe
        .resources
        .uses
        .iter()
        .filter(|u| u.access == Access::Atomic && u.op.starts_with("image"))
        .filter_map(|u| u.binding.map(|b| (b.user_sgpr, b.table_dword_offset)))
        .collect();

    // Identify 4-SGPR root bindings actually used as a V# vs scalar root constants
    // (story-loading.md §12.5: kind 0x2 / 0x100 may carry root 32-bit constants).
    let root_vsharp_sgprs: std::collections::HashSet<u8> = fe
        .resources
        .uses
        .iter()
        .filter_map(|u| match u.origin {
            vispot_rdna2::resources::Origin::RootVa { user_sgpr, .. } => Some(user_sgpr),
            _ => None,
        })
        .chain(fe.resources.root_bounds.values().map(|rb| rb.user_sgpr))
        .collect();

    for b in fe.accc.bindings.hw() {
        if b.is_root_va2() {
            bufs.push(SynthBuf {
                label: format!("root2_s{}_p{}", b.user_sgpr, b.root_param),
                data: fill_small_dwords(&mut rng, BUF_BYTES),
                slots: vec![],
                root2_sgpr: Some(b.user_sgpr),
                root4_sgpr: None,
            });
            continue;
        }
        if b.is_root_vsharp() {
            if root_vsharp_sgprs.contains(&b.user_sgpr) {
                bufs.push(SynthBuf {
                    label: format!("root4_s{}_p{}", b.user_sgpr, b.root_param),
                    data: fill_small_dwords(&mut rng, BUF_BYTES),
                    slots: vec![],
                    root2_sgpr: None,
                    root4_sgpr: Some(b.user_sgpr),
                });
            } else {
                // Scalar root 32-bit constants: identical small values on CPU & GPU.
                for k in 0..4usize {
                    let s = b.user_sgpr as usize + k;
                    if s < 16 {
                        user[s] = (rng.next() % 4) + 1;
                    }
                }
            }
            continue;
        }
        match b.kind {
            0x300 | 0x302 | 0x303 => {
                let base_slot = alloc_table(b.user_sgpr);
                if (b.user_sgpr as usize) < 16 {
                    user[b.user_sgpr as usize] = base_slot * abi::SLOT_BYTES;
                }
                let slot = base_slot + b.table_dword_offset / 8;
                if slot < HEAP_SLOTS {
                    // Dimension: 1=buffer, 2=1D, 3=1DArray, 4=2D, 5=2DArray, 6=2DMS, 7=2DMSArray, 8=3D, 9=Cube, 10=CubeArray
                    let img_kind = match b.dimension {
                        2 | 3 => Some(ImgKind::D1),
                        4 | 6 => Some(ImgKind::D2),
                        5 | 7 => Some(ImgKind::D2Array),
                        8 => Some(ImgKind::D3),
                        9 | 10 => Some(ImgKind::Cube),
                        _ => None,
                    };
                    if let Some(ik) = img_kind {
                        let uint =
                            atomic_img_bindings.contains(&(b.user_sgpr, b.table_dword_offset));
                        img_slots.insert(slot, (ik, uint));
                    } else {
                        bufs.push(SynthBuf {
                            label: format!("tbl_s{}_slot{slot}", b.user_sgpr),
                            data: fill_small_dwords(&mut rng, BUF_BYTES),
                            slots: vec![slot],
                            root2_sgpr: None,
                            root4_sgpr: None,
                        });
                    }
                }
            }
            0x301 if (b.user_sgpr as usize) < 16 => {
                user[b.user_sgpr as usize] = 0;
            }
            _ => {}
        }
    }

    // ABI 4/6: resource heap and sampler heap SGPRs always start at 0 (window base)
    // and override any overlapping 4-SGPR root V# words (matching vkexec.c).
    for s in heap_and_sampler_sgprs(fe) {
        if (s as usize) < 16 {
            user[s as usize] = 0;
        }
    }

    Setup {
        bufs,
        img_slots,
        user,
        heap: vec![0u8; (HEAP_SLOTS * abi::SLOT_BYTES) as usize],
    }
}

fn heap_and_sampler_sgprs(fe: &Frontend) -> Vec<u8> {
    let recorded: Vec<u8> = fe
        .accc
        .bindings
        .hw()
        .filter(|b| !b.is_root_vsharp())
        .map(|b| b.user_sgpr)
        .collect();
    let mut out: Vec<u8> = fe
        .resources
        .resource_heaps(&recorded, fe.accc.hw.rsrc2.user_sgpr)
        .into_iter()
        .collect();
    if let Ok(st) = fe.resources.sampler_tables() {
        out.extend(st);
    }
    out
}

fn finalize_setup(fe: &Frontend, s: &mut Setup, addrs: &[u64], heap_addr: u64) -> Dispatch {
    let mut user = s.user;
    let mut root_sizes = [0u32; abi::ROOT_SIZE_SLOTS];

    // Pre-fill every shadow-heap slot with a bounded raw V# pointing at bufs[0]
    // so dynamic bindless fetches inside the table window hit a valid bounded buffer.
    let fb = abi::raw_vsharp(addrs[0], s.bufs[0].data.len() as u32);
    for slot in 0..HEAP_SLOTS {
        let at = (slot * abi::SLOT_BYTES) as usize;
        for (j, w) in fb.iter().enumerate() {
            s.heap[at + 4 * j..at + 4 * j + 4].copy_from_slice(&w.to_le_bytes());
        }
        // Zero words 4..7 (not an image descriptor unless overwritten below).
        s.heap[at + 16..at + 32].fill(0);
    }

    // Overwrite image slots with `{slot, class}`.
    for &slot in s.img_slots.keys() {
        let at = (slot * abi::SLOT_BYTES) as usize;
        s.heap[at..at + 32].fill(0);
        s.heap[at..at + 4].copy_from_slice(&slot.to_le_bytes());
    }

    // Write dedicated buffer V#s and root descriptors.
    for (k, b) in s.bufs.iter().enumerate() {
        let va = addrs[k];
        let len = b.data.len() as u32;
        let v = abi::raw_vsharp(va, len);
        for &slot in &b.slots {
            let at = (slot * abi::SLOT_BYTES) as usize;
            for (j, w) in v.iter().enumerate() {
                s.heap[at + 4 * j..at + 4 * j + 4].copy_from_slice(&w.to_le_bytes());
            }
        }
        if let Some(u) = b.root2_sgpr
            && (u as usize) + 1 < 16
        {
            user[u as usize] = va as u32;
            user[u as usize + 1] = (va >> 32) as u32;
            root_sizes[u as usize / 2] = len;
        }
        if let Some(u) = b.root4_sgpr
            && (u as usize) + 3 < 16
        {
            user[u as usize..u as usize + 4].copy_from_slice(&v);
        }
    }

    // Re-apply ABI 4/6 resource/sampler heap SGPRs = 0 AFTER root V#s (matching vkexec.c).
    for s_idx in heap_and_sampler_sgprs(fe) {
        if (s_idx as usize) < 16 {
            user[s_idx as usize] = 0;
        }
    }

    Dispatch {
        user_sgprs: user,
        root_sizes,
        table_window: heap_addr,
        table_bytes: 0,
        sampler_window: 0,
        sampler_bytes: 0,
        sampler_heap: Vec::new(),
        groups: [1, 1, 1],
        budget: CPU_BUDGET,
        ftz32: true,
    }
}

fn run_cpu(fe: &Frontend, base: &Setup, ftz32: bool) -> Result<Vec<Vec<u8>>, interp::InterpError> {
    let mut mem = Memory::default();
    let mut addrs = Vec::with_capacity(base.bufs.len());
    for (k, b) in base.bufs.iter().enumerate() {
        let va = 0x10_0000_0000u64 + (k as u64) * 0x01_0000_0000;
        addrs.push(va);
        mem.regions.push((va, b.data.clone()));
    }
    let heap_addr = 0x7f_0000_0000u64;
    let mut s = Setup {
        bufs: base.bufs.clone(),
        img_slots: base.img_slots.clone(),
        user: base.user,
        heap: base.heap.clone(),
    };
    let mut d = finalize_setup(fe, &mut s, &addrs, heap_addr);
    d.ftz32 = ftz32;
    mem.regions.push((heap_addr, s.heap.clone()));

    let mut imgs = Images::default();
    let n = (IMG_W * IMG_H) as usize;
    let default_img = Image {
        width: IMG_W,
        height: IMG_H,
        float: vec![[0.25, 0.5, 0.75, 1.0]; n],
        uint: vec![7u32; n],
    };
    for slot in 0..HEAP_SLOTS {
        imgs.by_slot.insert(slot, default_img.clone());
    }

    interp::run(fe, &mut mem, &mut imgs, &d)?;
    Ok(mem
        .regions
        .into_iter()
        .take(base.bufs.len())
        .map(|(_, data)| data)
        .collect())
}

// ------------------------------------------------------------------ Vulkan

struct Gpu {
    _entry: ash::Entry,
    instance: ash::Instance,
    dev: ash::Device,
    queue: vk::Queue,
    name: String,
    ftz32: bool,
    mem: vk::PhysicalDeviceMemoryProperties,
    // Persistent shared resources reused across all shader runs.
    cpool: vk::CommandPool,
    pcache: vk::PipelineCache,
    default_sampler: vk::Sampler,
    dsl0: vk::DescriptorSetLayout,
    dsl2: vk::DescriptorSetLayout,
    pool2: vk::DescriptorPool,
    set2: vk::DescriptorSet,
    samp_win_buf: vk::Buffer,
    samp_win_mem: vk::DeviceMemory,
    samp_win_va: u64,
    samp_win_bytes: u32,
    // Shared images per view type (2D float, 2D uint, 1D, 2DArray, 3D, Cube).
    img_objs: Vec<(vk::Image, vk::DeviceMemory, vk::ImageView)>,
    view_2d_f: vk::ImageView,
    view_2d_u: vk::ImageView,
    view_1d_f: vk::ImageView,
    view_2da_f: vk::ImageView,
    view_3d_f: vk::ImageView,
    view_cube_f: vk::ImageView,
}

impl Gpu {
    fn new() -> Option<Gpu> {
        unsafe {
            let entry = ash::Entry::load().ok()?;
            let app = vk::ApplicationInfo::default().api_version(vk::API_VERSION_1_3);
            let instance = entry
                .create_instance(
                    &vk::InstanceCreateInfo::default().application_info(&app),
                    None,
                )
                .ok()?;
            let want = std::env::var("VISPOT_GPU").ok();
            let mut devs: Vec<(i32, vk::PhysicalDevice, String)> = instance
                .enumerate_physical_devices()
                .ok()?
                .into_iter()
                .filter_map(|p| {
                    let pr = instance.get_physical_device_properties(p);
                    if pr.api_version < vk::API_VERSION_1_3 {
                        return None;
                    }
                    let name = pr
                        .device_name_as_c_str()
                        .map(|c| c.to_string_lossy().into_owned())
                        .unwrap_or_default();
                    let rank = match pr.device_type {
                        vk::PhysicalDeviceType::DISCRETE_GPU => 0,
                        vk::PhysicalDeviceType::INTEGRATED_GPU => 1,
                        _ => 2,
                    } - if want.as_ref().is_some_and(|w| name.contains(w.as_str())) {
                        10
                    } else {
                        0
                    };
                    Some((rank, p, name))
                })
                .collect();
            devs.sort_by_key(|d| d.0);
            let (_, pdev, name) = devs.into_iter().next()?;

            let mut sp = vk::PhysicalDeviceSubgroupSizeControlProperties::default();
            let mut fcp = vk::PhysicalDeviceFloatControlsProperties::default();
            let mut p2 = vk::PhysicalDeviceProperties2::default()
                .push_next(&mut sp)
                .push_next(&mut fcp);
            instance.get_physical_device_properties2(pdev, &mut p2);
            if sp.min_subgroup_size > 32 || sp.max_subgroup_size < 32 {
                return None;
            }
            let ftz32 = fcp.shader_denorm_flush_to_zero_float32 == vk::TRUE;

            let qfam = instance
                .get_physical_device_queue_family_properties(pdev)
                .iter()
                .position(|q| q.queue_flags.contains(vk::QueueFlags::COMPUTE))?
                as u32;
            let prio = [1.0f32];
            let qci = [vk::DeviceQueueCreateInfo::default()
                .queue_family_index(qfam)
                .queue_priorities(&prio)];
            let mut f12 = vk::PhysicalDeviceVulkan12Features::default()
                .buffer_device_address(true)
                .descriptor_indexing(true)
                .runtime_descriptor_array(true)
                .descriptor_binding_partially_bound(true)
                .shader_sampled_image_array_non_uniform_indexing(true)
                .shader_storage_image_array_non_uniform_indexing(true);
            let mut f13 = vk::PhysicalDeviceVulkan13Features::default()
                .subgroup_size_control(true)
                .compute_full_subgroups(true);
            let core = vk::PhysicalDeviceFeatures::default()
                .shader_int64(true)
                .shader_storage_image_read_without_format(true)
                .shader_storage_image_write_without_format(true)
                .image_cube_array(true)
                .shader_image_gather_extended(true);
            let dci = vk::DeviceCreateInfo::default()
                .queue_create_infos(&qci)
                .enabled_features(&core)
                .push_next(&mut f12)
                .push_next(&mut f13);
            let dev = instance.create_device(pdev, &dci, None).ok()?;
            let queue = dev.get_device_queue(qfam, 0);
            let mem = instance.get_physical_device_memory_properties(pdev);

            let cpool = dev
                .create_command_pool(
                    &vk::CommandPoolCreateInfo::default()
                        .queue_family_index(qfam)
                        .flags(vk::CommandPoolCreateFlags::RESET_COMMAND_BUFFER),
                    None,
                )
                .unwrap();
            let pcache = dev
                .create_pipeline_cache(&vk::PipelineCacheCreateInfo::default(), None)
                .unwrap();

            let default_sampler = dev
                .create_sampler(
                    &vk::SamplerCreateInfo::default()
                        .mag_filter(vk::Filter::NEAREST)
                        .min_filter(vk::Filter::NEAREST)
                        .address_mode_u(vk::SamplerAddressMode::CLAMP_TO_EDGE)
                        .address_mode_v(vk::SamplerAddressMode::CLAMP_TO_EDGE)
                        .address_mode_w(vk::SamplerAddressMode::CLAMP_TO_EDGE),
                    None,
                )
                .unwrap();

            // Set 0 layout: bindless image arrays.
            let lb0: Vec<_> = [
                (abi::BINDING_SAMPLED, vk::DescriptorType::SAMPLED_IMAGE),
                (abi::BINDING_STORAGE, vk::DescriptorType::STORAGE_IMAGE),
                (abi::BINDING_STORAGE_U32, vk::DescriptorType::STORAGE_IMAGE),
            ]
            .iter()
            .map(|&(b, t)| {
                vk::DescriptorSetLayoutBinding::default()
                    .binding(b)
                    .descriptor_type(t)
                    .descriptor_count(HEAP_SLOTS)
                    .stage_flags(vk::ShaderStageFlags::COMPUTE)
            })
            .collect();
            let pb0 = [vk::DescriptorBindingFlags::PARTIALLY_BOUND; 3];
            let mut fi0 =
                vk::DescriptorSetLayoutBindingFlagsCreateInfo::default().binding_flags(&pb0);
            let dsl0 = dev
                .create_descriptor_set_layout(
                    &vk::DescriptorSetLayoutCreateInfo::default()
                        .bindings(&lb0)
                        .push_next(&mut fi0),
                    None,
                )
                .unwrap();

            // Set 2 layout: compute sampler heap (`sampler[SAMPLER_HEAP_SLOTS]`).
            let lb2 = [vk::DescriptorSetLayoutBinding::default()
                .binding(abi::COMPUTE_SAMPLER_HEAP_BINDING)
                .descriptor_type(vk::DescriptorType::SAMPLER)
                .descriptor_count(abi::SAMPLER_HEAP_SLOTS)
                .stage_flags(vk::ShaderStageFlags::COMPUTE)];
            let dsl2 = dev
                .create_descriptor_set_layout(
                    &vk::DescriptorSetLayoutCreateInfo::default().bindings(&lb2),
                    None,
                )
                .unwrap();
            let pool2 = dev
                .create_descriptor_pool(
                    &vk::DescriptorPoolCreateInfo::default()
                        .max_sets(1)
                        .pool_sizes(&[vk::DescriptorPoolSize {
                            ty: vk::DescriptorType::SAMPLER,
                            descriptor_count: abi::SAMPLER_HEAP_SLOTS,
                        }]),
                    None,
                )
                .unwrap();
            let set2 = dev
                .allocate_descriptor_sets(
                    &vk::DescriptorSetAllocateInfo::default()
                        .descriptor_pool(pool2)
                        .set_layouts(&[dsl2]),
                )
                .unwrap()[0];
            let infos2 = vec![
                vk::DescriptorImageInfo::default().sampler(default_sampler);
                abi::SAMPLER_HEAP_SLOTS as usize
            ];
            dev.update_descriptor_sets(
                &[vk::WriteDescriptorSet::default()
                    .dst_set(set2)
                    .dst_binding(abi::COMPUTE_SAMPLER_HEAP_BINDING)
                    .dst_array_element(0)
                    .descriptor_type(vk::DescriptorType::SAMPLER)
                    .image_info(&infos2)],
                &[],
            );

            let mem_type = |bits: u32, flags: vk::MemoryPropertyFlags| -> u32 {
                (0..mem.memory_type_count)
                    .find(|&k| {
                        bits >> k & 1 != 0
                            && mem.memory_types[k as usize].property_flags.contains(flags)
                    })
                    .expect("memory type")
            };

            // Sampler window buffer: 2048 * 16 bytes, dword 0 = slot index.
            let samp_win_bytes = abi::SAMPLER_HEAP_SLOTS * abi::SAMPLER_SLOT_BYTES;
            let (samp_win_buf, samp_win_mem, samp_win_va, sp) = {
                let b = dev
                    .create_buffer(
                        &vk::BufferCreateInfo::default()
                            .size(samp_win_bytes as u64)
                            .usage(
                                vk::BufferUsageFlags::SHADER_DEVICE_ADDRESS
                                    | vk::BufferUsageFlags::STORAGE_BUFFER,
                            ),
                        None,
                    )
                    .unwrap();
                let req = dev.get_buffer_memory_requirements(b);
                let mut fl = vk::MemoryAllocateFlagsInfo::default()
                    .flags(vk::MemoryAllocateFlags::DEVICE_ADDRESS);
                let m = dev
                    .allocate_memory(
                        &vk::MemoryAllocateInfo::default()
                            .allocation_size(req.size)
                            .memory_type_index(mem_type(
                                req.memory_type_bits,
                                vk::MemoryPropertyFlags::HOST_VISIBLE
                                    | vk::MemoryPropertyFlags::HOST_COHERENT,
                            ))
                            .push_next(&mut fl),
                        None,
                    )
                    .unwrap();
                dev.bind_buffer_memory(b, m, 0).unwrap();
                let p = dev
                    .map_memory(m, 0, vk::WHOLE_SIZE, vk::MemoryMapFlags::empty())
                    .unwrap() as *mut u8;
                std::ptr::write_bytes(p, 0, samp_win_bytes as usize);
                let a = dev
                    .get_buffer_device_address(&vk::BufferDeviceAddressInfo::default().buffer(b));
                (b, m, a, p)
            };
            for i in 0..abi::SAMPLER_HEAP_SLOTS {
                *(sp.add((i * abi::SAMPLER_SLOT_BYTES) as usize) as *mut u32) = i;
            }

            // Create shared valid images in GENERAL layout for all supported dimensionalities.
            let cb = dev
                .allocate_command_buffers(
                    &vk::CommandBufferAllocateInfo::default()
                        .command_pool(cpool)
                        .command_buffer_count(1),
                )
                .unwrap()[0];
            dev.begin_command_buffer(cb, &vk::CommandBufferBeginInfo::default())
                .unwrap();

            let mut img_objs = Vec::new();
            let mut make_img = |itype: vk::ImageType,
                                vtype: vk::ImageViewType,
                                fmt: vk::Format,
                                extent: vk::Extent3D,
                                layers: u32,
                                flags: vk::ImageCreateFlags|
             -> vk::ImageView {
                let im = dev
                    .create_image(
                        &vk::ImageCreateInfo::default()
                            .flags(flags)
                            .image_type(itype)
                            .format(fmt)
                            .extent(extent)
                            .mip_levels(1)
                            .array_layers(layers)
                            .samples(vk::SampleCountFlags::TYPE_1)
                            .usage(
                                vk::ImageUsageFlags::SAMPLED
                                    | vk::ImageUsageFlags::STORAGE
                                    | vk::ImageUsageFlags::TRANSFER_DST,
                            ),
                        None,
                    )
                    .unwrap();
                let req = dev.get_image_memory_requirements(im);
                let m = dev
                    .allocate_memory(
                        &vk::MemoryAllocateInfo::default()
                            .allocation_size(req.size)
                            .memory_type_index(mem_type(
                                req.memory_type_bits,
                                vk::MemoryPropertyFlags::DEVICE_LOCAL,
                            )),
                        None,
                    )
                    .unwrap();
                dev.bind_image_memory(im, m, 0).unwrap();
                let range = vk::ImageSubresourceRange::default()
                    .aspect_mask(vk::ImageAspectFlags::COLOR)
                    .level_count(1)
                    .layer_count(layers);
                let barrier = vk::ImageMemoryBarrier::default()
                    .image(im)
                    .subresource_range(range)
                    .old_layout(vk::ImageLayout::UNDEFINED)
                    .new_layout(vk::ImageLayout::GENERAL)
                    .dst_access_mask(vk::AccessFlags::TRANSFER_WRITE);
                dev.cmd_pipeline_barrier(
                    cb,
                    vk::PipelineStageFlags::TOP_OF_PIPE,
                    vk::PipelineStageFlags::TRANSFER,
                    vk::DependencyFlags::empty(),
                    &[],
                    &[],
                    &[barrier],
                );
                let clear = if fmt == vk::Format::R32_UINT {
                    vk::ClearColorValue {
                        uint32: [7, 7, 7, 7],
                    }
                } else {
                    vk::ClearColorValue {
                        float32: [0.25, 0.5, 0.75, 1.0],
                    }
                };
                dev.cmd_clear_color_image(cb, im, vk::ImageLayout::GENERAL, &clear, &[range]);
                let barrier2 = vk::ImageMemoryBarrier::default()
                    .image(im)
                    .subresource_range(range)
                    .old_layout(vk::ImageLayout::GENERAL)
                    .new_layout(vk::ImageLayout::GENERAL)
                    .src_access_mask(vk::AccessFlags::TRANSFER_WRITE)
                    .dst_access_mask(vk::AccessFlags::SHADER_READ | vk::AccessFlags::SHADER_WRITE);
                dev.cmd_pipeline_barrier(
                    cb,
                    vk::PipelineStageFlags::TRANSFER,
                    vk::PipelineStageFlags::COMPUTE_SHADER,
                    vk::DependencyFlags::empty(),
                    &[],
                    &[],
                    &[barrier2],
                );
                let view = dev
                    .create_image_view(
                        &vk::ImageViewCreateInfo::default()
                            .image(im)
                            .view_type(vtype)
                            .format(fmt)
                            .subresource_range(range),
                        None,
                    )
                    .unwrap();
                img_objs.push((im, m, view));
                view
            };

            let e2 = vk::Extent3D {
                width: IMG_W,
                height: IMG_H,
                depth: 1,
            };
            let view_2d_f = make_img(
                vk::ImageType::TYPE_2D,
                vk::ImageViewType::TYPE_2D,
                vk::Format::R32G32B32A32_SFLOAT,
                e2,
                1,
                vk::ImageCreateFlags::empty(),
            );
            let view_2d_u = make_img(
                vk::ImageType::TYPE_2D,
                vk::ImageViewType::TYPE_2D,
                vk::Format::R32_UINT,
                e2,
                1,
                vk::ImageCreateFlags::empty(),
            );
            let view_1d_f = make_img(
                vk::ImageType::TYPE_1D,
                vk::ImageViewType::TYPE_1D,
                vk::Format::R32G32B32A32_SFLOAT,
                vk::Extent3D {
                    width: IMG_W,
                    height: 1,
                    depth: 1,
                },
                1,
                vk::ImageCreateFlags::empty(),
            );
            let view_2da_f = make_img(
                vk::ImageType::TYPE_2D,
                vk::ImageViewType::TYPE_2D_ARRAY,
                vk::Format::R32G32B32A32_SFLOAT,
                e2,
                4,
                vk::ImageCreateFlags::empty(),
            );
            let view_3d_f = make_img(
                vk::ImageType::TYPE_3D,
                vk::ImageViewType::TYPE_3D,
                vk::Format::R32G32B32A32_SFLOAT,
                vk::Extent3D {
                    width: IMG_W,
                    height: IMG_H,
                    depth: 4,
                },
                1,
                vk::ImageCreateFlags::empty(),
            );
            let view_cube_f = make_img(
                vk::ImageType::TYPE_2D,
                vk::ImageViewType::CUBE,
                vk::Format::R32G32B32A32_SFLOAT,
                e2,
                6,
                vk::ImageCreateFlags::CUBE_COMPATIBLE,
            );

            dev.end_command_buffer(cb).unwrap();
            dev.queue_submit(
                queue,
                &[vk::SubmitInfo::default().command_buffers(&[cb])],
                vk::Fence::null(),
            )
            .unwrap();
            dev.queue_wait_idle(queue).unwrap();
            dev.free_command_buffers(cpool, &[cb]);

            Some(Gpu {
                _entry: entry,
                instance,
                dev,
                queue,
                name,
                ftz32,
                mem,
                cpool,
                pcache,
                default_sampler,
                dsl0,
                dsl2,
                pool2,
                set2,
                samp_win_buf,
                samp_win_mem,
                samp_win_va,
                samp_win_bytes,
                img_objs,
                view_2d_f,
                view_2d_u,
                view_1d_f,
                view_2da_f,
                view_3d_f,
                view_cube_f,
            })
        }
    }

    fn mem_type(&self, bits: u32, flags: vk::MemoryPropertyFlags) -> u32 {
        (0..self.mem.memory_type_count)
            .find(|&k| {
                bits >> k & 1 != 0
                    && self.mem.memory_types[k as usize]
                        .property_flags
                        .contains(flags)
            })
            .expect("memory type")
    }

    unsafe fn buffer(&self, size: usize) -> (vk::Buffer, vk::DeviceMemory, u64, *mut u8) {
        unsafe {
            let d = &self.dev;
            let b = d
                .create_buffer(
                    &vk::BufferCreateInfo::default().size(size as u64).usage(
                        vk::BufferUsageFlags::SHADER_DEVICE_ADDRESS
                            | vk::BufferUsageFlags::STORAGE_BUFFER,
                    ),
                    None,
                )
                .unwrap();
            let req = d.get_buffer_memory_requirements(b);
            let mut fl = vk::MemoryAllocateFlagsInfo::default()
                .flags(vk::MemoryAllocateFlags::DEVICE_ADDRESS);
            let m = d
                .allocate_memory(
                    &vk::MemoryAllocateInfo::default()
                        .allocation_size(req.size)
                        .memory_type_index(self.mem_type(
                            req.memory_type_bits,
                            vk::MemoryPropertyFlags::HOST_VISIBLE
                                | vk::MemoryPropertyFlags::HOST_COHERENT,
                        ))
                        .push_next(&mut fl),
                    None,
                )
                .unwrap();
            d.bind_buffer_memory(b, m, 0).unwrap();
            let p = d
                .map_memory(m, 0, vk::WHOLE_SIZE, vk::MemoryMapFlags::empty())
                .unwrap() as *mut u8;
            std::ptr::write_bytes(p, 0, size);
            let a = d.get_buffer_device_address(&vk::BufferDeviceAddressInfo::default().buffer(b));
            (b, m, a, p)
        }
    }
}

impl Drop for Gpu {
    fn drop(&mut self) {
        unsafe {
            let _ = self.dev.device_wait_idle();
            for &(im, m, v) in &self.img_objs {
                self.dev.destroy_image_view(v, None);
                self.dev.destroy_image(im, None);
                self.dev.free_memory(m, None);
            }
            self.dev.destroy_buffer(self.samp_win_buf, None);
            self.dev.free_memory(self.samp_win_mem, None);
            self.dev.destroy_descriptor_pool(self.pool2, None);
            self.dev.destroy_descriptor_set_layout(self.dsl2, None);
            self.dev.destroy_descriptor_set_layout(self.dsl0, None);
            self.dev.destroy_sampler(self.default_sampler, None);
            self.dev.destroy_pipeline_cache(self.pcache, None);
            self.dev.destroy_command_pool(self.cpool, None);
            self.dev.destroy_device(None);
            self.instance.destroy_instance(None);
        }
    }
}

unsafe fn write_ac_ranges(ac_ptr: *mut u8, ranges: &[(u64, u64)]) {
    unsafe {
        let mut sorted = ranges.to_vec();
        sorted.sort_by_key(|r| (r.0, r.1));
        let mut merged: Vec<(u64, u64)> = Vec::new();
        for (lo, hi) in sorted {
            if let Some(last) = merged.last_mut()
                && lo <= last.1
            {
                last.1 = last.1.max(hi);
                continue;
            }
            merged.push((lo, hi));
        }
        std::ptr::write_bytes(ac_ptr, 0, abi::ADDR_CHECK_RANGES_OFF as usize);
        let tbl_off = abi::ADDR_CHECK_RANGES_OFF;
        let hdr = ac_ptr.add(tbl_off as usize) as *mut u32;
        *hdr = merged.len() as u32;
        *hdr.add(1) = 0;
        *hdr.add(2) = 0;
        *hdr.add(3) = 0;
        let ents = ac_ptr.add((tbl_off + abi::ADDR_CHECK_TABLE_HDR_BYTES) as usize) as *mut u64;
        for (i, &(lo, hi)) in merged.iter().enumerate() {
            *ents.add(2 * i) = lo;
            *ents.add(2 * i + 1) = hi;
        }
        *(ac_ptr.add(8) as *mut u32) = tbl_off;
    }
}

unsafe fn read_ac_hits(ac_ptr: *const u8) -> (u32, u32, Vec<AcHit>) {
    unsafe {
        let hdr = ac_ptr as *const u32;
        let flag = *hdr;
        let total = *hdr.add(1);
        let lim = total.min(abi::ADDR_CHECK_MAX_HITS);
        let mut hits = Vec::new();
        for i in 0..lim {
            let h = ac_ptr.add((abi::ADDR_CHECK_HITS_OFF + i * abi::ADDR_CHECK_HIT_BYTES) as usize)
                as *const u32;
            let sid = (*h as u64) | ((*h.add(1) as u64) << 32);
            let inst_offset = *h.add(2);
            let kp1 = *h.add(3);
            let addr = (*h.add(4) as u64) | ((*h.add(5) as u64) << 32);
            hits.push(AcHit {
                shader_id: sid,
                inst_offset,
                kind: kp1.saturating_sub(1),
                addr,
            });
        }
        (flag, total, hits)
    }
}

enum GpuOutcome {
    Done {
        bufs: Vec<Vec<u8>>,
        ac_flag: u32,
        ac_total: u32,
        ac_hits: Vec<AcHit>,
    },
    PipelineErr(String),
    Hang(String),
}

unsafe fn run_gpu(g: &Gpu, fe: &Frontend, m: &Emitted, base: &Setup) -> GpuOutcome {
    unsafe {
        let d = &g.dev;
        let mut allocs: Vec<(vk::Buffer, vk::DeviceMemory, u64, *mut u8, usize)> = Vec::new();
        let mut addrs = Vec::with_capacity(base.bufs.len());
        let mut ranges: Vec<(u64, u64)> = Vec::new();
        for b in &base.bufs {
            let (buf, mem, va, ptr) = g.buffer(b.data.len());
            std::ptr::copy_nonoverlapping(b.data.as_ptr(), ptr, b.data.len());
            addrs.push(va);
            ranges.push((va, va + b.data.len() as u64));
            allocs.push((buf, mem, va, ptr, b.data.len()));
        }
        let (hb, hm, hva, hp) = g.buffer(base.heap.len());
        ranges.push((hva, hva + base.heap.len() as u64));
        ranges.push((g.samp_win_va, g.samp_win_va + g.samp_win_bytes as u64));

        let (dg_b, dg_m, dg_va, dg_p) = g.buffer(abi::DIAG_RECORD_BYTES as usize);
        let ac_size =
            (abi::ADDR_CHECK_RANGES_OFF + abi::ADDR_CHECK_TABLE_HDR_BYTES + 1024 * 16) as usize;
        let (ac_b, ac_m, ac_va, ac_p) = g.buffer(ac_size);
        ranges.push((dg_va, dg_va + abi::DIAG_RECORD_BYTES as u64));
        ranges.push((ac_va, ac_va + ac_size as u64));
        write_ac_ranges(ac_p, &ranges);
        *(dg_p.add((4 * abi::DIAG_ADDR_CHECK_DWORD) as usize) as *mut u32) = ac_va as u32;
        *(dg_p.add((4 * (abi::DIAG_ADDR_CHECK_DWORD + 1)) as usize) as *mut u32) =
            (ac_va >> 32) as u32;

        let mut s = Setup {
            bufs: base.bufs.clone(),
            img_slots: base.img_slots.clone(),
            user: base.user,
            heap: base.heap.clone(),
        };
        let disp = finalize_setup(fe, &mut s, &addrs, hva);
        std::ptr::copy_nonoverlapping(s.heap.as_ptr(), hp, s.heap.len());

        // Set 1: static samplers (at least 1).
        let nsamp = m.samplers.len().max(1) as u32;
        let samplers: Vec<vk::Sampler> = m
            .samplers
            .iter()
            .map(|sd: &SamplerDesc| {
                let f = |lin: bool| {
                    if lin {
                        vk::Filter::LINEAR
                    } else {
                        vk::Filter::NEAREST
                    }
                };
                let am = |a: u8| match a {
                    0 => vk::SamplerAddressMode::REPEAT,
                    1 => vk::SamplerAddressMode::MIRRORED_REPEAT,
                    _ => vk::SamplerAddressMode::CLAMP_TO_EDGE,
                };
                d.create_sampler(
                    &vk::SamplerCreateInfo::default()
                        .mag_filter(f(sd.mag_linear))
                        .min_filter(f(sd.min_linear))
                        .mipmap_mode(if sd.mip == 2 {
                            vk::SamplerMipmapMode::LINEAR
                        } else {
                            vk::SamplerMipmapMode::NEAREST
                        })
                        .address_mode_u(am(sd.address[0]))
                        .address_mode_v(am(sd.address[1]))
                        .address_mode_w(am(sd.address[2]))
                        .max_lod(0.0),
                    None,
                )
                .unwrap()
            })
            .collect();
        let lb1 = [vk::DescriptorSetLayoutBinding::default()
            .binding(abi::COMPUTE_SAMPLER_BINDING)
            .descriptor_type(vk::DescriptorType::SAMPLER)
            .descriptor_count(nsamp)
            .stage_flags(vk::ShaderStageFlags::COMPUTE)];
        let pb1 = [vk::DescriptorBindingFlags::PARTIALLY_BOUND];
        let mut fi1 = vk::DescriptorSetLayoutBindingFlagsCreateInfo::default().binding_flags(&pb1);
        let dsl1 = d
            .create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default()
                    .bindings(&lb1)
                    .push_next(&mut fi1),
                None,
            )
            .unwrap();
        let pool = d
            .create_descriptor_pool(
                &vk::DescriptorPoolCreateInfo::default()
                    .max_sets(2)
                    .pool_sizes(&[
                        vk::DescriptorPoolSize {
                            ty: vk::DescriptorType::SAMPLED_IMAGE,
                            descriptor_count: HEAP_SLOTS,
                        },
                        vk::DescriptorPoolSize {
                            ty: vk::DescriptorType::STORAGE_IMAGE,
                            descriptor_count: 2 * HEAP_SLOTS,
                        },
                        vk::DescriptorPoolSize {
                            ty: vk::DescriptorType::SAMPLER,
                            descriptor_count: nsamp,
                        },
                    ]),
                None,
            )
            .unwrap();
        let sets = d
            .allocate_descriptor_sets(
                &vk::DescriptorSetAllocateInfo::default()
                    .descriptor_pool(pool)
                    .set_layouts(&[g.dsl0, dsl1]),
            )
            .unwrap();
        let (set0, set1) = (sets[0], sets[1]);

        // Populate every slot of set 0 with valid image views matching declared dimensions.
        let mut infos_samp = Vec::with_capacity(HEAP_SLOTS as usize);
        let mut infos_stor = Vec::with_capacity(HEAP_SLOTS as usize);
        let mut infos_u32 = Vec::with_capacity(HEAP_SLOTS as usize);
        for slot in 0..HEAP_SLOTS {
            let v_f = match base.img_slots.get(&slot).map(|x| x.0) {
                Some(ImgKind::D1) => g.view_1d_f,
                Some(ImgKind::D2Array) => g.view_2da_f,
                Some(ImgKind::D3) => g.view_3d_f,
                Some(ImgKind::Cube) => g.view_cube_f,
                _ => g.view_2d_f,
            };
            infos_samp.push(
                vk::DescriptorImageInfo::default()
                    .image_view(v_f)
                    .image_layout(vk::ImageLayout::GENERAL),
            );
            infos_stor.push(
                vk::DescriptorImageInfo::default()
                    .image_view(v_f)
                    .image_layout(vk::ImageLayout::GENERAL),
            );
            infos_u32.push(
                vk::DescriptorImageInfo::default()
                    .image_view(g.view_2d_u)
                    .image_layout(vk::ImageLayout::GENERAL),
            );
        }
        d.update_descriptor_sets(
            &[
                vk::WriteDescriptorSet::default()
                    .dst_set(set0)
                    .dst_binding(abi::BINDING_SAMPLED)
                    .dst_array_element(0)
                    .descriptor_type(vk::DescriptorType::SAMPLED_IMAGE)
                    .image_info(&infos_samp),
                vk::WriteDescriptorSet::default()
                    .dst_set(set0)
                    .dst_binding(abi::BINDING_STORAGE)
                    .dst_array_element(0)
                    .descriptor_type(vk::DescriptorType::STORAGE_IMAGE)
                    .image_info(&infos_stor),
                vk::WriteDescriptorSet::default()
                    .dst_set(set0)
                    .dst_binding(abi::BINDING_STORAGE_U32)
                    .dst_array_element(0)
                    .descriptor_type(vk::DescriptorType::STORAGE_IMAGE)
                    .image_info(&infos_u32),
            ],
            &[],
        );
        let smp_infos: Vec<_> = (0..nsamp as usize)
            .map(|k| {
                vk::DescriptorImageInfo::default()
                    .sampler(samplers.get(k).copied().unwrap_or(g.default_sampler))
            })
            .collect();
        d.update_descriptor_sets(
            &[vk::WriteDescriptorSet::default()
                .dst_set(set1)
                .dst_binding(abi::COMPUTE_SAMPLER_BINDING)
                .dst_array_element(0)
                .descriptor_type(vk::DescriptorType::SAMPLER)
                .image_info(&smp_infos)],
            &[],
        );

        let pcr = [vk::PushConstantRange::default()
            .stage_flags(vk::ShaderStageFlags::COMPUTE)
            .size(abi::PC_SIZE)];
        let layout = d
            .create_pipeline_layout(
                &vk::PipelineLayoutCreateInfo::default()
                    .set_layouts(&[g.dsl0, dsl1, g.dsl2])
                    .push_constant_ranges(&pcr),
                None,
            )
            .unwrap();
        let sm = match d
            .create_shader_module(&vk::ShaderModuleCreateInfo::default().code(&m.words), None)
        {
            Ok(s) => s,
            Err(e) => {
                // cleanup
                d.destroy_pipeline_layout(layout, None);
                d.destroy_descriptor_pool(pool, None);
                d.destroy_descriptor_set_layout(dsl1, None);
                for smp in samplers {
                    d.destroy_sampler(smp, None);
                }
                for (b, mem, _, _, _) in allocs {
                    d.destroy_buffer(b, None);
                    d.free_memory(mem, None);
                }
                for (b, mem) in [(hb, hm), (dg_b, dg_m), (ac_b, ac_m)] {
                    d.destroy_buffer(b, None);
                    d.free_memory(mem, None);
                }
                return GpuOutcome::PipelineErr(format!("create_shader_module: {e:?}"));
            }
        };
        let mut rss = vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo::default()
            .required_subgroup_size(m.subgroup_size);
        let stage = vk::PipelineShaderStageCreateInfo::default()
            .stage(vk::ShaderStageFlags::COMPUTE)
            .module(sm)
            .name(c"main")
            .flags(vk::PipelineShaderStageCreateFlags::REQUIRE_FULL_SUBGROUPS)
            .push_next(&mut rss);
        let pipe = match d.create_compute_pipelines(
            g.pcache,
            &[vk::ComputePipelineCreateInfo::default()
                .stage(stage)
                .layout(layout)],
            None,
        ) {
            Ok(p) => p[0],
            Err((_, e)) => {
                d.destroy_shader_module(sm, None);
                d.destroy_pipeline_layout(layout, None);
                d.destroy_descriptor_pool(pool, None);
                d.destroy_descriptor_set_layout(dsl1, None);
                for smp in samplers {
                    d.destroy_sampler(smp, None);
                }
                for (b, mem, _, _, _) in allocs {
                    d.destroy_buffer(b, None);
                    d.free_memory(mem, None);
                }
                for (b, mem) in [(hb, hm), (dg_b, dg_m), (ac_b, ac_m)] {
                    d.destroy_buffer(b, None);
                    d.free_memory(mem, None);
                }
                return GpuOutcome::PipelineErr(format!("create_compute_pipelines: {e:?}"));
            }
        };

        let cb = d
            .allocate_command_buffers(
                &vk::CommandBufferAllocateInfo::default()
                    .command_pool(g.cpool)
                    .command_buffer_count(1),
            )
            .unwrap()[0];
        d.begin_command_buffer(cb, &vk::CommandBufferBeginInfo::default())
            .unwrap();

        let mut pc = [0u8; abi::PC_SIZE as usize];
        for (k, v) in disp.user_sgprs.iter().enumerate() {
            pc[4 * k..4 * k + 4].copy_from_slice(&v.to_le_bytes());
        }
        pc[abi::PC_TABLE_WINDOW as usize..][..8].copy_from_slice(&hva.to_le_bytes());
        pc[abi::PC_DIAG as usize..][..8].copy_from_slice(&dg_va.to_le_bytes());
        pc[abi::PC_SAMPLER_WINDOW as usize..][..8].copy_from_slice(&g.samp_win_va.to_le_bytes());
        pc[abi::PC_SAMPLER_BYTES as usize..][..4].copy_from_slice(&g.samp_win_bytes.to_le_bytes());
        let tbl_bytes = HEAP_SLOTS * abi::SLOT_BYTES;
        pc[abi::PC_TABLE_BYTES as usize..][..4].copy_from_slice(&tbl_bytes.to_le_bytes());
        for (k, v) in disp.root_sizes.iter().enumerate() {
            pc[abi::PC_ROOT_SIZES as usize + 4 * k..][..4].copy_from_slice(&v.to_le_bytes());
        }

        d.cmd_bind_pipeline(cb, vk::PipelineBindPoint::COMPUTE, pipe);
        d.cmd_bind_descriptor_sets(
            cb,
            vk::PipelineBindPoint::COMPUTE,
            layout,
            0,
            &[set0, set1, g.set2],
            &[],
        );
        d.cmd_push_constants(cb, layout, vk::ShaderStageFlags::COMPUTE, 0, &pc);
        d.cmd_dispatch(cb, 1, 1, 1);
        let mb = vk::MemoryBarrier::default()
            .src_access_mask(vk::AccessFlags::SHADER_WRITE)
            .dst_access_mask(vk::AccessFlags::HOST_READ);
        d.cmd_pipeline_barrier(
            cb,
            vk::PipelineStageFlags::COMPUTE_SHADER,
            vk::PipelineStageFlags::HOST,
            vk::DependencyFlags::empty(),
            &[mb],
            &[],
            &[],
        );
        d.end_command_buffer(cb).unwrap();

        let fence = d
            .create_fence(&vk::FenceCreateInfo::default(), None)
            .unwrap();
        let sub = d.queue_submit(
            g.queue,
            &[vk::SubmitInfo::default().command_buffers(&[cb])],
            fence,
        );
        let outcome = match sub {
            Err(e) => GpuOutcome::Hang(format!("queue_submit: {e:?}")),
            Ok(()) => match d.wait_for_fences(&[fence], true, GPU_TIMEOUT_NS) {
                Ok(()) => {
                    let (ac_flag, ac_total, ac_hits) = read_ac_hits(ac_p);
                    let bufs = allocs
                        .iter()
                        .map(|&(_, _, _, ptr, len)| std::slice::from_raw_parts(ptr, len).to_vec())
                        .collect();
                    GpuOutcome::Done {
                        bufs,
                        ac_flag,
                        ac_total,
                        ac_hits,
                    }
                }
                Err(e) => {
                    let (ac_flag, ac_total, ac_hits) = read_ac_hits(ac_p);
                    GpuOutcome::Hang(format!(
                        "wait_for_fences({e:?}) ac_flag={ac_flag} ac_total={ac_total} hits={ac_hits:?}"
                    ))
                }
            },
        };

        // Only destroy Vulkan objects if the GPU didn't hang/timeout.
        if !matches!(outcome, GpuOutcome::Hang(_)) {
            d.destroy_fence(fence, None);
            d.free_command_buffers(g.cpool, &[cb]);
            d.destroy_pipeline(pipe, None);
            d.destroy_shader_module(sm, None);
            d.destroy_pipeline_layout(layout, None);
            d.destroy_descriptor_pool(pool, None);
            d.destroy_descriptor_set_layout(dsl1, None);
            for smp in samplers {
                d.destroy_sampler(smp, None);
            }
            for (b, mem, _, _, _) in allocs {
                d.destroy_buffer(b, None);
                d.free_memory(mem, None);
            }
            for (b, mem) in [(hb, hm), (dg_b, dg_m), (ac_b, ac_m)] {
                d.destroy_buffer(b, None);
                d.free_memory(mem, None);
            }
        }
        outcome
    }
}

fn spirv_val(words: &[u32]) -> Result<(), String> {
    let ok = std::process::Command::new("spirv-val")
        .arg("--version")
        .output()
        .is_ok_and(|o| o.status.success());
    if !ok {
        return Ok(());
    }
    let tmp = std::path::PathBuf::from(env!("CARGO_TARGET_TMPDIR"))
        .join(format!("vispot-diff-{}.spv", std::process::id()));
    let bytes: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
    std::fs::write(&tmp, &bytes).unwrap();
    let out = std::process::Command::new("spirv-val")
        .args(["--target-env", "vulkan1.3"])
        .arg(&tmp)
        .output()
        .unwrap();
    let _ = std::fs::remove_file(&tmp);
    if out.status.success() {
        Ok(())
    } else {
        Err(String::from_utf8_lossy(&out.stderr).into_owned())
    }
}

enum OwnedShader {
    Dump {
        label: String,
        hw: Vec<u8>,
        id: Vec<u8>,
        code: Vec<u8>,
        bind: Vec<u8>,
    },
    Rpf {
        label: String,
        dxbc: Vec<u8>,
    },
}

impl OwnedShader {
    fn label(&self) -> &str {
        match self {
            Self::Dump { label, .. } | Self::Rpf { label, .. } => label,
        }
    }
}

fn collect_shaders() -> Vec<OwnedShader> {
    let filter = std::env::var("VISPOT_DIFF_FILTER").ok();
    let mut out = Vec::new();

    // 1. All .cache/pso-dump compute shaders (resolve relative to workspace root too).
    let dir = std::env::var("PSO_DUMP_DIR")
        .map(PathBuf::from)
        .unwrap_or_else(|_| {
            let p = PathBuf::from(".cache/pso-dump");
            if p.is_dir() {
                p
            } else {
                PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../../.cache/pso-dump")
            }
        });
    if let Ok(entries) = std::fs::read_dir(&dir) {
        let mut paths: Vec<PathBuf> = entries.filter_map(|e| e.ok().map(|e| e.path())).collect();
        paths.sort();
        for p in paths {
            let Some(name) = p.file_name().and_then(|n| n.to_str()) else {
                continue;
            };
            let Some(prefix) = name.strip_suffix("-hw.bin") else {
                continue;
            };
            let label = format!("dump:{prefix}");
            if let Some(f) = &filter
                && !label.contains(f.as_str())
            {
                continue;
            }
            let base = dir.join(prefix);
            let rd = |s: &str| std::fs::read(format!("{}-{s}.bin", base.display())).ok();
            let (Some(hw), Some(id), Some(code), Some(bind)) =
                (rd("hw"), rd("id"), rd("code"), rd("bind"))
            else {
                continue;
            };
            out.push(OwnedShader::Dump {
                label,
                hw,
                id,
                code,
                bind,
            });
        }
    }

    // 2. Stratified sample of shaders.rpf compute shaders (read-only in memory).
    let rpf_max: usize = std::env::var("VISPOT_DIFF_RPF_MAX")
        .ok()
        .and_then(|s| s.parse().ok())
        .unwrap_or(10);
    let max_code_bytes: usize = std::env::var("VISPOT_DIFF_MAX_CODE_BYTES")
        .ok()
        .and_then(|s| s.parse().ok())
        .unwrap_or(8192);
    if rpf_max > 0
        && let Some(file) = title::read_archive()
    {
        let mut cs_recs: Vec<(usize, Vec<u8>)> = Vec::new();
        for rec in title::scan(&file) {
            let Some(dxbc) = rec.inflate() else {
                continue;
            };
            let Ok(c) = Container::parse(&dxbc) else {
                continue;
            };
            if title::shader_kind(&c) != Some(5) {
                continue;
            }
            if max_code_bytes > 0 {
                let Ok(raw) = title::fssm_bytes(&c) else {
                    continue;
                };
                let Ok(fssm) = Fssm::parse(&raw) else {
                    continue;
                };
                let Some(cs) = fssm.compute else {
                    continue;
                };
                if cs.code.len() > max_code_bytes {
                    continue;
                }
            }
            let label = format!("rpf@{:#x}", rec.offset);
            if let Some(f) = &filter
                && !label.contains(f.as_str())
            {
                continue;
            }
            cs_recs.push((rec.offset, dxbc));
        }
        let step = (cs_recs.len() / rpf_max).max(1);
        for (off, dxbc) in cs_recs.into_iter().step_by(step).take(rpf_max) {
            out.push(OwnedShader::Rpf {
                label: format!("rpf@{off:#x}"),
                dxbc,
            });
        }
    }

    out
}

#[test]
#[ignore = "GPU differential hang test across title shaders; run under run.lock with --include-ignored"]
fn title_compute_differential_hang_and_addr_check() {
    let Some(g) = Gpu::new() else {
        eprintln!("SKIP: no Vulkan 1.3 device with 32-wide subgroups");
        return;
    };
    let shaders = collect_shaders();
    if shaders.is_empty() {
        eprintln!("SKIP: no title compute shaders found in .cache/pso-dump or shaders.rpf");
        return;
    }
    eprintln!(
        "differential hang test on {} (ftz32={}): {} candidate title compute shaders",
        g.name,
        g.ftz32,
        shaders.len()
    );

    let mut tested = 0usize;
    let mut skipped_unsup = 0usize;
    let mut cpu_ok = 0usize;
    let mut cpu_unsup = 0usize;
    let mut cpu_budget = 0usize;
    let mut cpu_heap_oob = 0usize;
    let mut cpu_bad_addr: Vec<String> = Vec::new();
    let mut spv_errs: Vec<String> = Vec::new();
    let mut pipe_errs: Vec<String> = Vec::new();
    let mut gpu_hangs: Vec<String> = Vec::new();
    let mut ac_failures: Vec<String> = Vec::new();
    let mut diff_match = 0usize;
    let mut diff_mismatches: Vec<String> = Vec::new();

    for (idx, sh) in shaders.iter().enumerate() {
        let label = sh.label();
        let seed = 0x9e37_79b9_7f4a_7c15u64.wrapping_mul((idx as u64) + 1);

        let total_candidates = shaders.len();
        let mut run_one = |fe: &Frontend| {
            let t0 = std::time::Instant::now();
            let emitted = match emit(
                fe,
                EmitOptions {
                    ftz32: g.ftz32,
                    addr_check: true,
                    ..Default::default()
                },
            ) {
                Ok(e) => e,
                Err(_) => {
                    skipped_unsup += 1;
                    return;
                }
            };
            tested += 1;
            if let Err(e) = spirv_val(&emitted.words) {
                spv_errs.push(format!("{label}: {e}"));
                return;
            }
            let setup = build_setup(fe, seed);
            let cpu_res = run_cpu(fe, &setup, g.ftz32);
            let cpu_tag = match &cpu_res {
                Ok(_) => {
                    cpu_ok += 1;
                    "ok"
                }
                Err(interp::InterpError::Unsupported { .. }) => {
                    cpu_unsup += 1;
                    "unsup"
                }
                Err(interp::InterpError::Budget) => {
                    cpu_budget += 1;
                    "budget"
                }
                Err(interp::InterpError::BadAddress(a)) => {
                    // interp.rs does not clamp dynamic fetches past PC_TABLE_BYTES yet.
                    if *a >= 0x7f_0000_0000 && *a < 0x80_0000_0000 {
                        cpu_heap_oob += 1;
                        "heap_oob"
                    } else {
                        cpu_bad_addr.push(format!("{label}: CPU BadAddress({a:#x})"));
                        "BAD_ADDR"
                    }
                }
                Err(e) => {
                    cpu_bad_addr.push(format!("{label}: CPU {e:?}"));
                    "ERR"
                }
            };

            let gpu_res = unsafe { run_gpu(&g, fe, &emitted, &setup) };
            let gpu_tag = match gpu_res {
                GpuOutcome::PipelineErr(e) => {
                    pipe_errs.push(format!("{label}: {e}"));
                    "PIPE_ERR"
                }
                GpuOutcome::Hang(why) => {
                    gpu_hangs.push(format!("{label}: {why}"));
                    "HANG"
                }
                GpuOutcome::Done {
                    bufs: gpu_bufs,
                    ac_flag,
                    ac_total,
                    ac_hits,
                } => {
                    if ac_flag != 0 || ac_total != 0 {
                        ac_failures.push(format!(
                            "{label}: ac_flag={ac_flag} ac_total={ac_total} hits={ac_hits:?}"
                        ));
                        "AC_HIT"
                    } else if let Ok(cpu_bufs) = cpu_res {
                        // Compare every buffer byte-for-byte.
                        let mut bad = None;
                        for (bi, (cb, gb)) in cpu_bufs.iter().zip(gpu_bufs.iter()).enumerate() {
                            if cb != gb {
                                let at = cb
                                    .iter()
                                    .zip(gb.iter())
                                    .position(|(a, b)| a != b)
                                    .unwrap_or(0);
                                let dw = at & !3;
                                let cw = u32::from_le_bytes(cb[dw..dw + 4].try_into().unwrap());
                                let gw = u32::from_le_bytes(gb[dw..dw + 4].try_into().unwrap());
                                bad = Some(format!(
                                    "{label}: buf[{bi}] ({}) +{dw:#x}: cpu={cw:#010x} gpu={gw:#010x}",
                                    setup.bufs[bi].label
                                ));
                                break;
                            }
                        }
                        if let Some(m) = bad {
                            diff_mismatches.push(m);
                            "MISMATCH"
                        } else {
                            diff_match += 1;
                            "MATCH"
                        }
                    } else {
                        "ok(gpu-only)"
                    }
                }
            };
            eprintln!(
                "  [{:>2}/{total_candidates}] {label:<32} cpu={cpu_tag:<8} gpu={gpu_tag:<12} ({} ms)",
                idx + 1,
                t0.elapsed().as_millis()
            );
        };

        match sh {
            OwnedShader::Dump {
                hw, id, code, bind, ..
            } => {
                let Ok(accc) = Accc::from_parts(hw, id, code, bind) else {
                    skipped_unsup += 1;
                    continue;
                };
                let Ok(fe) = frontend_from_accc(accc) else {
                    skipped_unsup += 1;
                    continue;
                };
                run_one(&fe);
            }
            OwnedShader::Rpf { dxbc, .. } => {
                let Ok(c) = Container::parse(dxbc) else {
                    skipped_unsup += 1;
                    continue;
                };
                let Ok(raw) = title::fssm_bytes(&c) else {
                    skipped_unsup += 1;
                    continue;
                };
                let Ok(fssm) = Fssm::parse(&raw) else {
                    skipped_unsup += 1;
                    continue;
                };
                let Some(cs) = fssm.compute else {
                    skipped_unsup += 1;
                    continue;
                };
                let Ok(fe) = title_compute_frontend(&cs) else {
                    skipped_unsup += 1;
                    continue;
                };
                run_one(&fe);
            }
        }

        if !gpu_hangs.is_empty() {
            eprintln!("ABORTING sweep after GPU hang: {}", gpu_hangs[0]);
            break;
        }
    }

    eprintln!(
        "=== differential hang test summary ===\n\
         tested={tested} skipped_unsup={skipped_unsup}\n\
         spirv_val_err={} pipe_err={} gpu_hangs={} addr_check_hits={}\n\
         cpu_ok={cpu_ok} cpu_unsup={cpu_unsup} cpu_budget={cpu_budget} cpu_heap_oob={cpu_heap_oob} cpu_bad_addr={}\n\
         diff_match={diff_match} diff_mismatches={}",
        spv_errs.len(),
        pipe_errs.len(),
        gpu_hangs.len(),
        ac_failures.len(),
        cpu_bad_addr.len(),
        diff_mismatches.len(),
    );
    for e in &spv_errs {
        eprintln!("  SPIRV-VAL: {e}");
    }
    for e in &pipe_errs {
        eprintln!("  PIPELINE: {e}");
    }
    for e in &gpu_hangs {
        eprintln!("  GPU HANG: {e}");
    }
    for e in &ac_failures {
        eprintln!("  ADDR_CHECK HIT: {e}");
    }
    for e in &cpu_bad_addr {
        eprintln!("  CPU BAD_ADDR: {e}");
    }
    for e in &diff_mismatches {
        eprintln!("  MISMATCH: {e}");
    }

    assert!(
        tested > 0,
        "expected at least one translatable title shader"
    );
    assert!(spv_errs.is_empty(), "spirv-val errors: {spv_errs:?}");
    assert!(pipe_errs.is_empty(), "pipeline errors: {pipe_errs:?}");
    assert!(gpu_hangs.is_empty(), "GPU hangs detected: {gpu_hangs:?}");
    assert!(
        ac_failures.is_empty(),
        "VISPOT_ADDR_CHECK out-of-range accesses detected: {ac_failures:?}"
    );
    assert!(
        cpu_bad_addr.is_empty(),
        "CPU BadAddress faults outside shadow heap: {cpu_bad_addr:?}"
    );
}
