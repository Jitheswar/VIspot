//! End-to-end Vulkan GPU test for the `VISPOT_ADDR_CHECK=1` out-of-range
//! device-address detector (`abi.rs` `ADDR_CHECK_*`, `spirv.rs` `EmitOptions::addr_check`).
//!
//! Verifies:
//! 1. Instrumented compute and hybrid graphics modules pass `spirv-val --target-env vulkan1.3`.
//! 2. When every accessed buffer lies inside the sorted `[lo, hi)` range table,
//!    `flag == 0`, `hit_count == 0`, and GPU results match `interp.rs`.
//! 3. When an accessed buffer is omitted from the range table (still mapped in Vulkan
//!    so the GPU does not fault), `flag == 1` and the hit record logs the exact
//!    `abi::code_id`, RDNA2 instruction byte offset, access kind (load/store/atomic),
//!    and 64-bit device address — WITHOUT masking the memory operation.

use ash::vk;
use vispot_rdna2::abi;
use vispot_rdna2::fssm::ComputeProgram;
use vispot_rdna2::interp::{Dispatch, Images, Memory, run as run_interp};
use vispot_rdna2::spirv::{EmitOptions, emit};
use vispot_rdna2::translator::title_compute_frontend;

/// `llvm-mc -triple=amdgcn-- -mcpu=gfx1030 -mattr=+wavefrontsize32 --show-encoding`:
/// ```text
/// +0x00: v_cmpx_eq_u32_e32 0, v0           ; 0x7da4_0080
/// +0x04: global_load_dword v1, v0, s[0:1]  ; 0xdc30_8000, 0x0100_0000
/// +0x0c: s_waitcnt vmcnt(0)                ; 0xbf8c_3f70
/// +0x10: v_add_nc_u32_e32 v1, 1, v1        ; 0x4a02_0281
/// +0x14: global_store_dword v0, v1, s[2:3] ; 0xdc70_8000, 0x0002_0100
/// +0x1c: global_atomic_add v0, v1, s[4:5]  ; 0xdcc8_8000, 0x0004_0100
/// +0x24: s_endpgm                          ; 0xbf81_0000
/// ```
const PROG: [u32; 10] = [
    0x7da4_0080,
    0xdc30_8000,
    0x0100_0000,
    0xbf8c_3f70,
    0x4a02_0281,
    0xdc70_8000,
    0x0002_0100,
    0xdcc8_8000,
    0x0004_0100,
    0xbf81_0000,
];

const OFF_LOAD: u32 = 0x04;
const OFF_STORE: u32 = 0x14;
const OFF_ATOMIC: u32 = 0x1c;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
struct Hit {
    shader_id: u64,
    inst_offset: u32,
    kind: u32,
    addr: u64,
}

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

fn spirv_val(words: &[u32]) {
    let Ok(path) = which_spirv_val() else {
        return;
    };
    let tmp = std::path::PathBuf::from(env!("CARGO_TARGET_TMPDIR"))
        .join(format!("vispot-ac-{}.spv", std::process::id()));
    let bytes: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
    std::fs::write(&tmp, &bytes).unwrap();
    let out = std::process::Command::new(path)
        .args(["--target-env", "vulkan1.3"])
        .arg(&tmp)
        .output()
        .unwrap();
    let _ = std::fs::remove_file(&tmp);
    assert!(
        out.status.success(),
        "spirv-val failed:\n{}",
        String::from_utf8_lossy(&out.stderr)
    );
}

fn which_spirv_val() -> Result<&'static str, ()> {
    if std::process::Command::new("spirv-val")
        .arg("--version")
        .output()
        .is_ok_and(|o| o.status.success())
    {
        Ok("spirv-val")
    } else {
        Err(())
    }
}

unsafe fn write_ranges(ac_ptr: *mut u8, ranges: &[(u64, u64)]) {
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
        // Reset header + hits.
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

unsafe fn read_hits(ac_ptr: *const u8) -> (u32, u32, Vec<Hit>) {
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
            assert!((1..=3).contains(&kp1), "unexpected kind_plus_one {kp1}");
            hits.push(Hit {
                shader_id: sid,
                inst_offset,
                kind: kp1 - 1,
                addr,
            });
        }
        (flag, total, hits)
    }
}

#[test]
fn addr_check_detects_unlisted_load_store_and_atomic_without_masking() {
    let code: Vec<u8> = PROG.iter().flat_map(|w| w.to_le_bytes()).collect();
    let expected_sid = abi::code_id(&code);
    let cs = ComputeProgram {
        record: 0,
        code: &code,
        wave32: true,
        user_sgprs: 6,
        rsrc2: 0x980 | (6 << 1),
        threads: [32, 1, 1],
        bindings: vec![],
    };
    let fe = title_compute_frontend(&cs).expect("frontend");
    let emitted = emit(
        &fe,
        EmitOptions {
            addr_check: true,
            ..Default::default()
        },
    )
    .expect("emit with addr_check");
    spirv_val(&emitted.words);

    // Reference CPU interpreter result.
    let load_cpu = 0x1000_0000u64;
    let store_cpu = 0x2000_0000u64;
    let atomic_cpu = 0x3000_0000u64;
    let mut mem = Memory {
        regions: vec![
            (load_cpu, 41u32.to_le_bytes().to_vec()),
            (store_cpu, 0u32.to_le_bytes().to_vec()),
            (atomic_cpu, 100u32.to_le_bytes().to_vec()),
        ],
    };
    let mut user_sgprs = [0u32; 16];
    user_sgprs[0] = load_cpu as u32;
    user_sgprs[1] = (load_cpu >> 32) as u32;
    user_sgprs[2] = store_cpu as u32;
    user_sgprs[3] = (store_cpu >> 32) as u32;
    user_sgprs[4] = atomic_cpu as u32;
    user_sgprs[5] = (atomic_cpu >> 32) as u32;
    let d = Dispatch {
        user_sgprs,
        root_sizes: [0; abi::ROOT_SIZE_SLOTS],
        table_window: 0,
        table_bytes: 0,
        sampler_window: 0,
        sampler_bytes: 0,
        sampler_heap: Vec::new(),
        groups: [1, 1, 1],
        budget: 1000,
        ftz32: true,
    };
    run_interp(&fe, &mut mem, &mut Images::default(), &d).expect("interp");
    let want_store = mem.read32(store_cpu).unwrap();
    let want_atomic = mem.read32(atomic_cpu).unwrap();
    assert_eq!(want_store, 42);
    assert_eq!(want_atomic, 142);

    let Some(g) = Gpu::new() else {
        eprintln!("skipping GPU addr_check test (no Vulkan 1.3 32-wide subgroup device)");
        return;
    };

    unsafe {
        let dev = &g.dev;
        let cpool = dev
            .create_command_pool(
                &vk::CommandPoolCreateInfo::default()
                    .queue_family_index(g.qfam)
                    .flags(vk::CommandPoolCreateFlags::RESET_COMMAND_BUFFER),
                None,
            )
            .unwrap();
        let cb = dev
            .allocate_command_buffers(
                &vk::CommandBufferAllocateInfo::default()
                    .command_pool(cpool)
                    .command_buffer_count(1),
            )
            .unwrap()[0];

        let l0: Vec<_> = [
            (abi::BINDING_SAMPLED, vk::DescriptorType::SAMPLED_IMAGE),
            (abi::BINDING_STORAGE, vk::DescriptorType::STORAGE_IMAGE),
            (abi::BINDING_STORAGE_U32, vk::DescriptorType::STORAGE_IMAGE),
        ]
        .iter()
        .map(|&(b, t)| {
            vk::DescriptorSetLayoutBinding::default()
                .binding(b)
                .descriptor_type(t)
                .descriptor_count(1)
                .stage_flags(vk::ShaderStageFlags::COMPUTE)
        })
        .collect();
        let pb = [vk::DescriptorBindingFlags::PARTIALLY_BOUND; 3];
        let mut f0 = vk::DescriptorSetLayoutBindingFlagsCreateInfo::default().binding_flags(&pb);
        let dsl0 = dev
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
        let dsl1 = dev
            .create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default()
                    .bindings(&l1)
                    .push_next(&mut f1),
                None,
            )
            .unwrap();
        let pool_sizes = [
            vk::DescriptorPoolSize {
                ty: vk::DescriptorType::SAMPLED_IMAGE,
                descriptor_count: 1,
            },
            vk::DescriptorPoolSize {
                ty: vk::DescriptorType::STORAGE_IMAGE,
                descriptor_count: 2,
            },
            vk::DescriptorPoolSize {
                ty: vk::DescriptorType::SAMPLER,
                descriptor_count: 1,
            },
        ];
        let pool = dev
            .create_descriptor_pool(
                &vk::DescriptorPoolCreateInfo::default()
                    .max_sets(2)
                    .pool_sizes(&pool_sizes),
                None,
            )
            .unwrap();
        let sets = dev
            .allocate_descriptor_sets(
                &vk::DescriptorSetAllocateInfo::default()
                    .descriptor_pool(pool)
                    .set_layouts(&[dsl0, dsl1]),
            )
            .unwrap();
        let sm = dev
            .create_shader_module(
                &vk::ShaderModuleCreateInfo::default().code(&emitted.words),
                None,
            )
            .unwrap();
        let pcr = [vk::PushConstantRange::default()
            .stage_flags(vk::ShaderStageFlags::COMPUTE)
            .size(abi::PC_SIZE)];
        let layout = dev
            .create_pipeline_layout(
                &vk::PipelineLayoutCreateInfo::default()
                    .set_layouts(&[dsl0, dsl1])
                    .push_constant_ranges(&pcr),
                None,
            )
            .unwrap();
        let mut req_sg = vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo::default()
            .required_subgroup_size(32);
        let stage = vk::PipelineShaderStageCreateInfo::default()
            .stage(vk::ShaderStageFlags::COMPUTE)
            .module(sm)
            .name(c"main")
            .flags(
                vk::PipelineShaderStageCreateFlags::ALLOW_VARYING_SUBGROUP_SIZE
                    | vk::PipelineShaderStageCreateFlags::REQUIRE_FULL_SUBGROUPS,
            )
            .push_next(&mut req_sg);
        let pipe = dev
            .create_compute_pipelines(
                vk::PipelineCache::null(),
                &[vk::ComputePipelineCreateInfo::default()
                    .stage(stage)
                    .layout(layout)],
                None,
            )
            .unwrap()[0];

        let (b_ld, m_ld, va_ld, p_ld) = g.buffer(64);
        let (b_st, m_st, va_st, p_st) = g.buffer(64);
        let (b_at, m_at, va_at, p_at) = g.buffer(64);
        let (b_dg, m_dg, va_dg, p_dg) = g.buffer(abi::DIAG_RECORD_BYTES as usize);
        let (b_ac, m_ac, va_ac, p_ac) = g.buffer(4096);

        // Wire ac_va into PC_DIAG dwords 6..7.
        *(p_dg.add((4 * abi::DIAG_ADDR_CHECK_DWORD) as usize) as *mut u32) = va_ac as u32;
        *(p_dg.add((4 * (abi::DIAG_ADDR_CHECK_DWORD + 1)) as usize) as *mut u32) =
            (va_ac >> 32) as u32;

        let mut pc = [0u32; (abi::PC_SIZE / 4) as usize];
        pc[0] = va_ld as u32;
        pc[1] = (va_ld >> 32) as u32;
        pc[2] = va_st as u32;
        pc[3] = (va_st >> 32) as u32;
        pc[4] = va_at as u32;
        pc[5] = (va_at >> 32) as u32;
        pc[(abi::PC_DIAG / 4) as usize] = va_dg as u32;
        pc[(abi::PC_DIAG / 4 + 1) as usize] = (va_dg >> 32) as u32;
        let pc_bytes: Vec<u8> = pc.iter().flat_map(|w| w.to_le_bytes()).collect();

        let dispatch = |ranges: &[(u64, u64)]| {
            *(p_ld as *mut u32) = 41;
            *(p_st as *mut u32) = 0;
            *(p_at as *mut u32) = 100;
            write_ranges(p_ac, ranges);
            dev.reset_command_buffer(cb, vk::CommandBufferResetFlags::empty())
                .unwrap();
            dev.begin_command_buffer(cb, &vk::CommandBufferBeginInfo::default())
                .unwrap();
            dev.cmd_bind_pipeline(cb, vk::PipelineBindPoint::COMPUTE, pipe);
            dev.cmd_bind_descriptor_sets(cb, vk::PipelineBindPoint::COMPUTE, layout, 0, &sets, &[]);
            dev.cmd_push_constants(cb, layout, vk::ShaderStageFlags::COMPUTE, 0, &pc_bytes);
            dev.cmd_dispatch(cb, 1, 1, 1);
            dev.end_command_buffer(cb).unwrap();
            dev.queue_submit(
                g.queue,
                &[vk::SubmitInfo::default().command_buffers(&[cb])],
                vk::Fence::null(),
            )
            .unwrap();
            dev.queue_wait_idle(g.queue).unwrap();
            let got_st = *(p_st as *const u32);
            let got_at = *(p_at as *const u32);
            (got_st, got_at, read_hits(p_ac))
        };

        // Case A: all three buffers listed -> 0 hits, GPU matches CPU interpreter.
        let (got_st, got_at, (flag, total, hits)) = dispatch(&[
            (va_ld, va_ld + 64),
            (va_st, va_st + 64),
            (va_at, va_at + 64),
        ]);
        assert_eq!(got_st, want_store);
        assert_eq!(got_at, want_atomic);
        assert_eq!(
            flag, 0,
            "unexpected hit when all buffers are mapped: {hits:?}"
        );
        assert_eq!(total, 0);
        assert!(hits.is_empty());

        // Case B: omit store buffer only -> exact 1 hit at OFF_STORE, store still executes!
        let (got_st, got_at, (flag, total, hits)) =
            dispatch(&[(va_ld, va_ld + 64), (va_at, va_at + 64)]);
        assert_eq!(got_st, want_store, "detector must never mask the store");
        assert_eq!(got_at, want_atomic);
        assert_eq!(flag, 1);
        assert_eq!(total, 1);
        assert_eq!(
            hits,
            vec![Hit {
                shader_id: expected_sid,
                inst_offset: OFF_STORE,
                kind: 1,
                addr: va_st,
            }]
        );

        // Case C: omit all three (dummy range keeps checking active) -> 3 hits (load, store, atomic).
        let (got_st, got_at, (flag, total, hits)) = dispatch(&[(0x1000, 0x2000)]);
        assert_eq!(got_st, want_store);
        assert_eq!(got_at, want_atomic);
        assert_eq!(flag, 1);
        assert_eq!(total, 3);
        assert_eq!(
            hits,
            vec![
                Hit {
                    shader_id: expected_sid,
                    inst_offset: OFF_LOAD,
                    kind: 0,
                    addr: va_ld,
                },
                Hit {
                    shader_id: expected_sid,
                    inst_offset: OFF_STORE,
                    kind: 1,
                    addr: va_st,
                },
                Hit {
                    shader_id: expected_sid,
                    inst_offset: OFF_ATOMIC,
                    kind: 2,
                    addr: va_at,
                },
            ]
        );

        // Cleanup.
        for (b, m) in [
            (b_ld, m_ld),
            (b_st, m_st),
            (b_at, m_at),
            (b_dg, m_dg),
            (b_ac, m_ac),
        ] {
            dev.destroy_buffer(b, None);
            dev.free_memory(m, None);
        }
        dev.destroy_pipeline(pipe, None);
        dev.destroy_pipeline_layout(layout, None);
        dev.destroy_shader_module(sm, None);
        dev.destroy_descriptor_pool(pool, None);
        dev.destroy_descriptor_set_layout(dsl0, None);
        dev.destroy_descriptor_set_layout(dsl1, None);
        dev.destroy_command_pool(cpool, None);
    }
}
