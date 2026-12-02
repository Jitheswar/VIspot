//! Headless Vulkan test of the compute table-window bound (`abi.rs` ABI 6):
//! a title-layout compute program reads two dwords from its descriptor table
//! (`s4`) at a run-time SGPR offset (`s0`) and stores them. Offsets inside the
//! window return the window's words; words past `PC_TABLE_BYTES` read 0
//! instead of loading from `table_window + offset` (an unmapped address
//! there never completes on NVIDIA: Xid 109, rdna2-translator.md §14).
//! Skipped without a Vulkan 1.3 device with 32-wide subgroups.

use ash::vk;
use vispot_rdna2::abi;
use vispot_rdna2::fssm::ComputeProgram;
use vispot_rdna2::interp::{self, Dispatch, Images, Memory, run as run_interp};
use vispot_rdna2::spirv::{EmitOptions, emit};
use vispot_rdna2::translator::title_compute_frontend;

/// llvm-mc -mcpu=gfx1030 -mattr=+wavefrontsize32:
/// ```text
/// s_mov_b32 s22, s4 ; s_mov_b32 s23, 0
/// s_load_dwordx2 s[12:13], s[22:23], s0 ; s_waitcnt lgkmcnt(0)
/// v_mov_b32 v1, s12 ; v_mov_b32 v2, s13 ; v_mov_b32 v3, 0
/// global_store_dwordx2 v3, v[1:2], s[2:3]
/// s_endpgm
/// ```
const PROG: [u32; 11] = [
    0xbe96_0304,
    0xbe97_0380,
    0xf404_030b,
    0x0000_0000,
    0xbf8c_c07f,
    0x7e02_020c,
    0x7e04_020d,
    0x7e06_0280,
    0xdc74_8000,
    0x0002_0103,
    0xbf81_0000,
];

/// The same fetch with the address formed the way title waterfall loops form
/// it (compute eb53b2276964d7db, story-loading.md §12.8): the table pointer
/// advanced by a run-time offset in the low half, the carry in the high half.
/// ```text
/// v_mov_b32 v1, s0 ; v_readfirstlane_b32 s20, v1
/// s_add_u32 s22, s4, s20 ; s_add_u32 s23, 0, src_scc
/// s_load_dwordx2 s[12:13], s[22:23], null ; s_waitcnt lgkmcnt(0)
/// v_mov_b32 v1, s12 ; v_mov_b32 v2, s13 ; v_mov_b32 v3, 0
/// global_store_dwordx2 v3, v[1:2], s[2:3]
/// s_endpgm
/// ```
/// Before the fix this was a raw 64-bit address load from `{s4 + s20, carry}`:
/// with the host's table-window base 0 in `s4`, an address the GPU has no
/// mapping for (the load never completes: Xid 109).
const PROG_CARRY: [u32; 13] = [
    0x7e02_0200,
    0x7e28_0501,
    0x8016_1404,
    0x8017_fd80,
    0xf404_030b,
    0xfa00_0000,
    0xbf8c_c07f,
    0x7e02_020c,
    0x7e04_020d,
    0x7e06_0280,
    0xdc74_8000,
    0x0002_0103,
    0xbf81_0000,
];

/// VGPR-path table fetch (compute 79dd6fcaf1200e1f, story-loading.md §12.10):
/// `{s_table + v_offset, 0}` loaded with `global_load_dwordx2 ... off`.
/// ```text
/// v_mov_b32 v1, s0 ; v_mov_b32 v35, 0 ; v_add_nc_u32 v34, s4, v1
/// global_load_dwordx2 v[1:2], v[34:35], off ; s_waitcnt vmcnt(0)
/// v_mov_b32 v3, 0 ; global_store_dwordx2 v3, v[1:2], s[2:3] ; s_endpgm
/// ```
const PROG_FLAT: [u32; 10] = [
    0x7e02_0200,
    0x7e46_0280,
    0x4a44_0204,
    0xdc34_8000,
    0x017d_0022,
    0xbf8c_3f70,
    0x7e06_0280,
    0xdc74_8000,
    0x0002_0103,
    0xbf81_0000,
];

/// Exact 79dd6fcaf1200e1f block-107 form: `global_load_dword ... off offset:8`.
/// ```text
/// v_mov_b32 v1, s0 ; v_mov_b32 v35, 0 ; v_add_nc_u32 v34, s4, v1
/// global_load_dword v1, v[34:35], off offset:8 ; s_waitcnt vmcnt(0)
/// v_mov_b32 v2, 0 ; v_mov_b32 v3, 0
/// global_store_dwordx2 v3, v[1:2], s[2:3] ; s_endpgm
/// ```
const PROG_FLAT_OFF8: [u32; 11] = [
    0x7e02_0200,
    0x7e46_0280,
    0x4a44_0204,
    0xdc30_8008,
    0x017d_0022,
    0xbf8c_3f70,
    0x7e04_0280,
    0x7e06_0280,
    0xdc74_8000,
    0x0002_0103,
    0xbf81_0000,
];

/// Table window: 64 bytes (two descriptor slots), dword k = 0x100 + k.
const WINDOW_BYTES: u32 = 2 * abi::SLOT_BYTES;

struct Gpu {
    _entry: ash::Entry,
    _instance: ash::Instance,
    dev: ash::Device,
    queue: vk::Queue,
    qfam: u32,
    mem: vk::PhysicalDeviceMemoryProperties,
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
            let mut devs: Vec<(i32, vk::PhysicalDevice)> = instance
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
                    Some((rank, p))
                })
                .collect();
            devs.sort_by_key(|d| d.0);
            let (_, pdev) = devs.into_iter().next()?;
            let mut sp = vk::PhysicalDeviceSubgroupSizeControlProperties::default();
            let mut p2 = vk::PhysicalDeviceProperties2::default().push_next(&mut sp);
            instance.get_physical_device_properties2(pdev, &mut p2);
            if sp.min_subgroup_size > 32 || sp.max_subgroup_size < 32 {
                return None;
            }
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
                .shader_storage_image_write_without_format(true);
            let dci = vk::DeviceCreateInfo::default()
                .queue_create_infos(&qci)
                .enabled_features(&core)
                .push_next(&mut f12)
                .push_next(&mut f13);
            let dev = instance.create_device(pdev, &dci, None).ok()?;
            let queue = dev.get_device_queue(qfam, 0);
            let mem = instance.get_physical_device_memory_properties(pdev);
            Some(Gpu {
                _entry: entry,
                _instance: instance,
                dev,
                queue,
                qfam,
                mem,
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

    /// Host-visible buffer: (buffer, memory, device address, mapping).
    unsafe fn buffer(
        &self,
        size: usize,
        usage: vk::BufferUsageFlags,
    ) -> (vk::Buffer, vk::DeviceMemory, u64, *mut u8) {
        unsafe {
            let d = &self.dev;
            let b = d
                .create_buffer(
                    &vk::BufferCreateInfo::default().size(size as u64).usage(
                        usage
                            | vk::BufferUsageFlags::SHADER_DEVICE_ADDRESS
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

/// Runs the module once per `s0` offset; returns the two stored dwords of each.
unsafe fn run(g: &Gpu, words: &[u32], offsets: &[u32]) -> Vec<[u32; 2]> {
    unsafe {
        let d = &g.dev;
        let cpool = d
            .create_command_pool(
                &vk::CommandPoolCreateInfo::default().queue_family_index(g.qfam),
                None,
            )
            .unwrap();
        let cb = d
            .allocate_command_buffers(
                &vk::CommandBufferAllocateInfo::default()
                    .command_pool(cpool)
                    .command_buffer_count(1),
            )
            .unwrap()[0];
        d.begin_command_buffer(cb, &vk::CommandBufferBeginInfo::default())
            .unwrap();
        // The module declares the compute binding model (bindless images at
        // set 0, static samplers at set 1); nothing is accessed.
        let n = 1;
        let l0: Vec<vk::DescriptorSetLayoutBinding> = [
            (abi::BINDING_SAMPLED, vk::DescriptorType::SAMPLED_IMAGE),
            (abi::BINDING_STORAGE, vk::DescriptorType::STORAGE_IMAGE),
            (abi::BINDING_STORAGE_U32, vk::DescriptorType::STORAGE_IMAGE),
        ]
        .iter()
        .map(|&(b, t)| {
            vk::DescriptorSetLayoutBinding::default()
                .binding(b)
                .descriptor_type(t)
                .descriptor_count(n)
                .stage_flags(vk::ShaderStageFlags::COMPUTE)
        })
        .collect();
        let pb = [vk::DescriptorBindingFlags::PARTIALLY_BOUND; 3];
        let mut f0 = vk::DescriptorSetLayoutBindingFlagsCreateInfo::default().binding_flags(&pb);
        let dsl0 = d
            .create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default()
                    .bindings(&l0)
                    .push_next(&mut f0),
                None,
            )
            .unwrap();
        let l1 = [vk::DescriptorSetLayoutBinding::default()
            .binding(abi::COMPUTE_SAMPLER_BINDING)
            .descriptor_type(vk::DescriptorType::SAMPLER)
            .descriptor_count(1)
            .stage_flags(vk::ShaderStageFlags::COMPUTE)];
        let pb1 = [vk::DescriptorBindingFlags::PARTIALLY_BOUND];
        let mut f1 = vk::DescriptorSetLayoutBindingFlagsCreateInfo::default().binding_flags(&pb1);
        let dsl1 = d
            .create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default()
                    .bindings(&l1)
                    .push_next(&mut f1),
                None,
            )
            .unwrap();
        let sizes = [
            vk::DescriptorPoolSize {
                ty: vk::DescriptorType::SAMPLED_IMAGE,
                descriptor_count: n,
            },
            vk::DescriptorPoolSize {
                ty: vk::DescriptorType::STORAGE_IMAGE,
                descriptor_count: 2 * n,
            },
            vk::DescriptorPoolSize {
                ty: vk::DescriptorType::SAMPLER,
                descriptor_count: 1,
            },
        ];
        let pool = d
            .create_descriptor_pool(
                &vk::DescriptorPoolCreateInfo::default()
                    .max_sets(2)
                    .pool_sizes(&sizes),
                None,
            )
            .unwrap();
        let sets = d
            .allocate_descriptor_sets(
                &vk::DescriptorSetAllocateInfo::default()
                    .descriptor_pool(pool)
                    .set_layouts(&[dsl0, dsl1]),
            )
            .unwrap();
        // The window buffer is exactly WINDOW_BYTES: any read past it would be
        // outside the allocation.
        let (tb, tbm, ta, tp) = g.buffer(WINDOW_BYTES as usize, vk::BufferUsageFlags::empty());
        for k in 0..WINDOW_BYTES / 4 {
            std::ptr::copy_nonoverlapping(
                (0x100 + k).to_le_bytes().as_ptr(),
                tp.add(4 * k as usize),
                4,
            );
        }
        let outs: Vec<_> = offsets
            .iter()
            .map(|_| g.buffer(8, vk::BufferUsageFlags::empty()))
            .collect();
        for o in &outs {
            std::ptr::write_bytes(o.3, 0xee, 8);
        }
        let sm = d
            .create_shader_module(&vk::ShaderModuleCreateInfo::default().code(words), None)
            .unwrap();
        let pcr = [vk::PushConstantRange::default()
            .stage_flags(vk::ShaderStageFlags::COMPUTE)
            .size(abi::PC_SIZE)];
        let layout = d
            .create_pipeline_layout(
                &vk::PipelineLayoutCreateInfo::default()
                    .set_layouts(&[dsl0, dsl1])
                    .push_constant_ranges(&pcr),
                None,
            )
            .unwrap();
        let mut rss = vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo::default()
            .required_subgroup_size(32);
        let stage = vk::PipelineShaderStageCreateInfo::default()
            .stage(vk::ShaderStageFlags::COMPUTE)
            .module(sm)
            .name(c"main")
            .push_next(&mut rss);
        let pipe = d
            .create_compute_pipelines(
                vk::PipelineCache::null(),
                &[vk::ComputePipelineCreateInfo::default()
                    .stage(stage)
                    .layout(layout)],
                None,
            )
            .map_err(|e| e.1)
            .unwrap()[0];
        d.cmd_bind_pipeline(cb, vk::PipelineBindPoint::COMPUTE, pipe);
        d.cmd_bind_descriptor_sets(cb, vk::PipelineBindPoint::COMPUTE, layout, 0, &sets, &[]);
        for (off, out) in offsets.iter().zip(&outs) {
            let mut pc = vec![0u8; abi::PC_SIZE as usize];
            let mut put =
                |at: u32, b: &[u8]| pc[at as usize..at as usize + b.len()].copy_from_slice(b);
            put(0, &off.to_le_bytes()); // s0: run-time byte offset
            put(8, &out.2.to_le_bytes()); // s[2:3]: output address
            put(16, &0u32.to_le_bytes()); // s4: descriptor table at window byte 0
            put(abi::PC_TABLE_WINDOW, &ta.to_le_bytes());
            put(abi::PC_TABLE_BYTES, &WINDOW_BYTES.to_le_bytes());
            d.cmd_push_constants(cb, layout, vk::ShaderStageFlags::COMPUTE, 0, &pc);
            d.cmd_dispatch(cb, 1, 1, 1);
        }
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
        d.queue_submit(
            g.queue,
            &[vk::SubmitInfo::default().command_buffers(&[cb])],
            fence,
        )
        .unwrap();
        d.wait_for_fences(&[fence], true, 20_000_000_000)
            .expect("GPU timeout/fault");
        let res = outs
            .iter()
            .map(|o| {
                let w = std::slice::from_raw_parts(o.3 as *const u32, 2);
                [w[0], w[1]]
            })
            .collect();
        d.destroy_fence(fence, None);
        d.destroy_pipeline(pipe, None);
        d.destroy_pipeline_layout(layout, None);
        d.destroy_shader_module(sm, None);
        d.destroy_descriptor_pool(pool, None);
        for l in [dsl0, dsl1] {
            d.destroy_descriptor_set_layout(l, None);
        }
        for (b, m) in std::iter::once((tb, tbm)).chain(outs.iter().map(|o| (o.0, o.1))) {
            d.destroy_buffer(b, None);
            d.free_memory(m, None);
        }
        d.destroy_command_pool(cpool, None);
        res
    }
}

#[test]
fn table_window_fetches_past_the_window_read_zero_on_the_gpu() {
    window_fetch_case(&PROG);
}

#[test]
fn pointer_plus_index_with_carry_is_a_bounded_window_fetch() {
    window_fetch_case(&PROG_CARRY);
}

#[test]
fn flat_load_from_table_plus_vgpr_is_a_bounded_window_fetch() {
    window_fetch_case(&PROG_FLAT);

    // Also verify the exact 79dd6f shape (`global_load_dword ... offset:8`)
    // on both the CPU interpreter and the GPU.
    let code: Vec<u8> = PROG_FLAT_OFF8
        .iter()
        .flat_map(|w| w.to_le_bytes())
        .collect();
    let cs = ComputeProgram {
        record: 0,
        code: &code,
        wave32: true,
        user_sgprs: 5,
        rsrc2: 0x98a,
        threads: [32, 1, 1],
        bindings: vec![],
    };
    let fe = title_compute_frontend(&cs).unwrap();
    assert!(
        fe.resources
            .fetches
            .iter()
            .any(|f| f.user_sgpr == 4 && f.byte_offset.is_none()),
        "global_load_dword from {{s4 + v1, 0}} must be a run-time table fetch: {:?}",
        fe.resources.fetches
    );
    // CPU interpreter check (in-window offset).
    let win_base = 0x1000_0000u64;
    let out_base = 0x2000_0000u64;
    let win_bytes: Vec<u8> = (0..WINDOW_BYTES / 4)
        .flat_map(|k| (0x100 + k).to_le_bytes())
        .collect();
    let mut mem = Memory {
        regions: vec![(win_base, win_bytes), (out_base, vec![0xee; 8])],
    };
    let mut imgs = Images::default();
    let mut user_sgprs = [0u32; 16];
    user_sgprs[0] = 8; // lo = 8, + offset:8 = 16 -> dword 4 = 0x104
    user_sgprs[2] = out_base as u32;
    user_sgprs[3] = (out_base >> 32) as u32;
    user_sgprs[4] = 0; // table at window byte 0
    run_interp(
        &fe,
        &mut mem,
        &mut imgs,
        &Dispatch {
            user_sgprs,
            root_sizes: [0; abi::ROOT_SIZE_SLOTS],
            table_window: win_base,
            table_bytes: WINDOW_BYTES,
            sampler_window: 0,
            sampler_bytes: 0,
            sampler_heap: vec![],
            groups: [1, 1, 1],
            budget: 1000,
            ftz32: true,
        },
    )
    .unwrap();
    assert_eq!(mem.read32(out_base).unwrap(), 0x104);
    assert_eq!(mem.read32(out_base + 4).unwrap(), 0);

    let m = emit(&fe, EmitOptions::default()).unwrap();
    let Some(g) = Gpu::new() else {
        eprintln!("SKIP: no Vulkan 1.3 device with 32-wide subgroups");
        return;
    };
    // offset:8 added to each s0: 0->8 (0x102), 52->60 (0x10f), 60->68 (OOB),
    // garbage, wrapping.
    let offsets = [0, 52, 60, 0x3f80_0000, 0xffff_fffc];
    let r = unsafe { run(&g, &m.words, &offsets) };
    eprintln!("flat table window (offset:8): {r:x?}");
    assert_eq!(r[0], [0x102, 0]);
    assert_eq!(r[1], [0x10f, 0]);
    assert_eq!(r[2], [0, 0]);
    assert_eq!(r[3], [0, 0]);
    assert_eq!(r[4], [0, 0]);
}

fn window_fetch_case(prog: &[u32]) {
    let code: Vec<u8> = prog.iter().flat_map(|w| w.to_le_bytes()).collect();
    let cs = ComputeProgram {
        record: 0,
        code: &code,
        wave32: true,
        user_sgprs: 5,
        rsrc2: 0x98a,
        threads: [32, 1, 1],
        bindings: vec![],
    };
    let fe = title_compute_frontend(&cs).unwrap();
    assert!(
        fe.resources
            .fetches
            .iter()
            .any(|f| f.user_sgpr == 4 && f.byte_offset.is_none()),
        "the load must be a run-time-offset descriptor fetch: {:?}",
        fe.resources.fetches
    );
    let m = emit(&fe, EmitOptions::default()).unwrap();
    let Some(g) = Gpu::new() else {
        eprintln!("SKIP: no Vulkan 1.3 device with 32-wide subgroups");
        return;
    };
    // In the window; straddling its end (second dword past it); far past
    // it (a garbage offset: before ABI 6 an unmapped address); wrapping.
    let offsets = [8, 60, 0x3f80_0000, 0xffff_fffc];
    let r = unsafe { run(&g, &m.words, &offsets) };
    eprintln!("table window: {r:x?}");
    assert_eq!(r[0], [0x102, 0x103]);
    assert_eq!(r[1], [0x10f, 0]);
    assert_eq!(r[2], [0, 0]);
    assert_eq!(r[3], [0, 0]);
}

/// The CPU interpreter applies the same `PC_TABLE_BYTES` bound as the GPU:
/// in-window words load, a fetch that ends past the window reads 0.
#[test]
fn table_window_fetches_past_the_window_read_zero_on_the_cpu() {
    let code: Vec<u8> = PROG.iter().flat_map(|w| w.to_le_bytes()).collect();
    let cs = ComputeProgram {
        record: 0,
        code: &code,
        wave32: true,
        user_sgprs: 5,
        rsrc2: 0x98a,
        threads: [32, 1, 1],
        bindings: vec![],
    };
    let fe = title_compute_frontend(&cs).unwrap();
    let out = 0x10_0000_0000u64;
    let mut window = vec![0u8; WINDOW_BYTES as usize];
    for k in 0..WINDOW_BYTES / 4 {
        window[4 * k as usize..][..4].copy_from_slice(&(0x100 + k).to_le_bytes());
    }
    let run = |off: u32| -> [u32; 2] {
        let mut mem = interp::Memory::default();
        mem.regions.push((out, vec![0u8; 8]));
        mem.regions.push((0x7f_0000_0000, window.clone()));
        let mut user = [0u32; 16];
        user[0] = off;
        user[2] = out as u32;
        user[3] = (out >> 32) as u32;
        let d = interp::Dispatch {
            user_sgprs: user,
            root_sizes: [0; vispot_rdna2::abi::ROOT_SIZE_SLOTS],
            table_window: 0x7f_0000_0000,
            table_bytes: WINDOW_BYTES,
            sampler_window: 0,
            sampler_bytes: 0,
            sampler_heap: vec![],
            groups: [1, 1, 1],
            budget: 100_000,
            ftz32: false,
        };
        interp::run(&fe, &mut mem, &mut interp::Images::default(), &d).unwrap();
        let b = &mem.regions[0].1;
        std::array::from_fn(|k| u32::from_le_bytes(b[4 * k..4 * k + 4].try_into().unwrap()))
    };
    // In the window; straddling its end; far past it; wrapping in 32 bits.
    assert_eq!(run(8), [0x102, 0x103]);
    assert_eq!(run(60), [0x10f, 0]);
    assert_eq!(run(0x3f80_0000), [0, 0]);
    assert_eq!(run(0xffff_fffc), [0, 0]);
}
