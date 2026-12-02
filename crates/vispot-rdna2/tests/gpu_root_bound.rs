//! Root-descriptor bound of an inline V# (`abi.rs` ABI 8,
//! story-loading.md §12.13-12.14): the program builds a buffer V# from the
//! address words of a 4-SGPR root descriptor binding (`s4..s7`, kind
//! `0x100`) the way title mesh shader aa2a2ee0d26579bf does (`s_mov s8, s4 ;
//! s_mov s9, s5 ; s_bitset1 s9, 16 ; s_mov s10, -1 ; s_mov s11,
//! 0x11014fac`: num_records -1, OOB_SELECT 1, so the shader's own V# never
//! bounds an `offen` access) and reads one dword at a run-time offset with
//! `buffer_load_dword`, `tbuffer_load_format_x` and `s_buffer_load_dword`.
//! Reads inside the root size (word 2 of the host's root V#) return the
//! buffer's words; reads past it return 0 on the CPU interpreter and the GPU
//! instead of touching memory past the buffer (unmapped in the title: Xid
//! 109). Skipped without a Vulkan 1.3 device with 32-wide subgroups.

use ash::vk;
use vispot_rdna2::abi;
use vispot_rdna2::accc::HwBinding;
use vispot_rdna2::fssm::ComputeProgram;
use vispot_rdna2::interp::{Dispatch, Images, Memory, run as run_interp};
use vispot_rdna2::resources::RootBound;
use vispot_rdna2::spirv::{EmitOptions, emit};
use vispot_rdna2::translator::title_compute_frontend;

/// llvm-mc -mcpu=gfx1030 -mattr=+wavefrontsize32:
/// ```text
/// s_mov_b32 s8, s4 ; s_mov_b32 s9, s5 ; s_bitset1_b32 s9, 16
/// s_mov_b32 s10, -1 ; s_mov_b32 s11, 0x11014fac
/// v_mov_b32 v5, s0
/// buffer_load_dword v1, v5, s[8:11], 0 offen
/// tbuffer_load_format_x v2, v5, s[8:11], 0 format:[BUF_FMT_32_UINT] offen
/// s_buffer_load_dword s12, s[8:11], s0
/// s_waitcnt vmcnt(0) lgkmcnt(0)
/// v_mov_b32 v3, s12 ; v_mov_b32 v4, 0
/// global_store_dwordx3 v4, v[1:3], s[2:3]
/// s_endpgm
/// ```
const PROG: [u32; 19] = [
    0xbe88_0304,
    0xbe89_0305,
    0xbe89_1d90,
    0xbe8a_03c1,
    0xbe8b_03ff,
    0x1101_4fac,
    0x7e0a_0200,
    0xe030_1000,
    0x8002_0105,
    0xe8a0_1000,
    0x8002_0205,
    0xf420_0304,
    0x0000_0000,
    0xbf8c_0070,
    0x7e06_020c,
    0x7e08_0280,
    0xdc7c_8000,
    0x0002_0104,
    0xbf81_0000,
];

/// Bytes of data in the root buffer.
const BUFFER_BYTES: u32 = 128;
/// Root size the host reports (word 2 of the root V#).
const ROOT_BYTES: u32 = 64;

/// The root V# binding: kind 0x100, 4 dwords at `s4` (root parameter 0).
const ROOT: HwBinding = HwBinding {
    kind: 0x100,
    table_dword_offset: 0,
    register: 0,
    dimension: 1,
    dwords: 4,
    user_sgpr: 4,
    root_param: 0,
};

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

/// Runs the module once per `s0` offset with the root V# `{root VA,
/// size}` in `s4..s7`; returns the three stored dwords of each.
unsafe fn run(g: &Gpu, words: &[u32], size: u32, offsets: &[u32]) -> Vec<[u32; 3]> {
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
        // The root buffer holds BUFFER_BYTES of data (dword k = 0x200 + k);
        // the root V# claims only `size` of them, so a read the bound misses
        // returns a non-zero word.
        let (tb, tbm, ta, tp) = g.buffer(BUFFER_BYTES as usize, vk::BufferUsageFlags::empty());
        for k in 0..BUFFER_BYTES / 4 {
            std::ptr::copy_nonoverlapping(
                (0x200 + k).to_le_bytes().as_ptr(),
                tp.add(4 * k as usize),
                4,
            );
        }
        let outs: Vec<_> = offsets
            .iter()
            .map(|_| g.buffer(12, vk::BufferUsageFlags::empty()))
            .collect();
        for o in &outs {
            std::ptr::write_bytes(o.3, 0xee, 12);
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
            // s4..s5: root VA; deliberately put garbage in s6..s7 (u+2/u+3) to
            // prove ABI 9's dedicated PC_ROOT_BOUNDS slot is unaffected when an
            // adjacent binding or bindless heap occupies s(u+2).
            put(16, &(ta as u32).to_le_bytes());
            put(20, &((ta >> 32) as u32 & 0xffff).to_le_bytes());
            put(24, &0xdead_beefu32.to_le_bytes());
            put(28, &0x1234_5678u32.to_le_bytes());
            put(abi::PC_ROOT_BOUNDS, &size.to_le_bytes());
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
                let w = std::slice::from_raw_parts(o.3 as *const u32, 3);
                [w[0], w[1], w[2]]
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

/// `spirv-val --target-env vulkan1.3` (skipped when not installed).
fn spirv_val(words: &[u32]) {
    let ok = std::process::Command::new("spirv-val")
        .arg("--version")
        .output()
        .is_ok_and(|o| o.status.success());
    if !ok {
        eprintln!("SKIP spirv-val: not installed");
        return;
    }
    let path = std::path::PathBuf::from(env!("CARGO_TARGET_TMPDIR"))
        .join(format!("root-bound-{}.spv", std::process::id()));
    let bytes: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
    std::fs::write(&path, bytes).unwrap();
    let out = std::process::Command::new("spirv-val")
        .args(["--target-env", "vulkan1.3"])
        .arg(&path)
        .output()
        .unwrap();
    let _ = std::fs::remove_file(&path);
    assert!(
        out.status.success(),
        "{}",
        String::from_utf8_lossy(&out.stderr)
    );
}

fn program(code: &[u8], bindings: Vec<HwBinding>) -> ComputeProgram<'_> {
    ComputeProgram {
        record: 0,
        code,
        wave32: true,
        user_sgprs: 8,
        // 8 user SGPRs, TGID_X_EN (as the table-window tests).
        rsrc2: 0x980 | 8 << 1,
        threads: [32, 1, 1],
        bindings,
    }
}

/// Lane 0's three loads at byte offset `off` on the CPU interpreter.
fn interp(fe: &vispot_rdna2::translator::Frontend, size: u32, off: u32) -> [u32; 3] {
    let root = 0x1000_0000u64;
    let out = 0x2000_0000u64;
    let data: Vec<u8> = (0..BUFFER_BYTES / 4)
        .flat_map(|k| (0x200 + k).to_le_bytes())
        .collect();
    let mut mem = Memory {
        regions: vec![(root, data), (out, vec![0xee; 12])],
    };
    let mut user_sgprs = [0u32; 16];
    user_sgprs[0] = off;
    user_sgprs[2] = out as u32;
    user_sgprs[3] = (out >> 32) as u32;
    user_sgprs[4] = root as u32;
    user_sgprs[5] = (root >> 32) as u32 & 0xffff;
    // Deliberately put garbage in s6..s7 (ABI 9: root bound travels in root_bounds[0]).
    user_sgprs[6] = 0xdead_beef;
    user_sgprs[7] = 0x1234_5678;
    run_interp(
        fe,
        &mut mem,
        &mut Images::default(),
        &Dispatch {
            user_sgprs,
            table_window: 0,
            groups: [1, 1, 1],
            budget: 1000,
            ftz32: true,
            root_bounds: [size, 0, 0, 0],
        },
    )
    .unwrap();
    [0, 4, 8].map(|o| mem.read32(out + o).unwrap())
}

#[test]
fn inline_vsharp_from_a_root_va_is_bounded_by_the_root_size() {
    let code: Vec<u8> = PROG.iter().flat_map(|w| w.to_le_bytes()).collect();
    let cs = program(&code, vec![ROOT]);
    let fe = title_compute_frontend(&cs).unwrap();
    // The three loads (instructions 6, 7, 8) go through the inline V#.
    let bounds: Vec<_> = fe.resources.root_bounds.iter().collect();
    let rb = RootBound {
        user_sgpr: 4,
        byte_offset: 0,
    };
    assert_eq!(bounds, vec![(&6, &rb), (&7, &rb), (&8, &rb)]);

    // Offsets: start, last dword inside, first dword past the root size
    // (still inside the buffer: the bound, not the allocation, must stop
    // it), a garbage offset (unmapped in the title), a wrapping offset.
    let offsets = [0, ROOT_BYTES - 4, ROOT_BYTES, 0x3f80_0000, 0xffff_fffc];
    let want = |o: u32| {
        let v = if o as u64 + 4 <= ROOT_BYTES as u64 {
            0x200 + o / 4
        } else {
            0
        };
        [v; 3]
    };
    for &o in &offsets {
        assert_eq!(
            interp(&fe, ROOT_BYTES, o),
            want(o),
            "interpreter, offset {o:#x}"
        );
    }
    // Unknown size (0 or u32::MAX): unbounded, as before ABI 8/9.
    assert_eq!(interp(&fe, 0, ROOT_BYTES), [0x210; 3]);
    assert_eq!(interp(&fe, u32::MAX, ROOT_BYTES), [0x210; 3]);
    // Without a root binding at s4 the V# is not bounded.
    let plain = program(&code, vec![]);
    let fe_plain = title_compute_frontend(&plain).unwrap();
    assert!(fe_plain.resources.root_bounds.is_empty());
    assert_eq!(interp(&fe_plain, ROOT_BYTES, ROOT_BYTES), [0x210; 3]);

    let m = emit(&fe, EmitOptions::default()).unwrap();
    spirv_val(&m.words);
    let Some(g) = Gpu::new() else {
        eprintln!("SKIP: no Vulkan 1.3 device with 32-wide subgroups");
        return;
    };
    let r = unsafe { run(&g, &m.words, ROOT_BYTES, &offsets) };
    eprintln!("root bound: {r:x?}");
    for (k, &o) in offsets.iter().enumerate() {
        assert_eq!(r[k], want(o), "GPU, offset {o:#x}");
    }
    // Unknown size (0 or u32::MAX): the in-buffer word past 64 bytes is read.
    let r0 = unsafe { run(&g, &m.words, 0, &[ROOT_BYTES]) };
    assert_eq!(r0[0], [0x210; 3]);
    let r = unsafe { run(&g, &m.words, u32::MAX, &[ROOT_BYTES]) };
    assert_eq!(r[0], [0x210; 3]);
}
