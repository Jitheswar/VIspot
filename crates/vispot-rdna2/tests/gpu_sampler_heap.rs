//! Headless Vulkan reference test of the compute sampler-heap binding model
//! (`abi.rs` ABI 4): a title-layout compute program (12 user SGPRs, `s11` =
//! bindless sampler heap, S# 16 bytes apart) picks its S# per branch from
//! sampler-heap slot 1 (point) or 2 (linear), samples a 2x1 texture and
//! stores the texel. The host side mirrors `d3d12_xs` `vkexec.c`: sampler
//! window with `dword0 = slot`, `sampler[2048]` at set 2, `s11 = 0`.
//! Skipped without a Vulkan 1.3 device with 32-wide subgroups.

use ash::vk;
use vispot_rdna2::abi;
use vispot_rdna2::fssm::ComputeProgram;
use vispot_rdna2::interp;
use vispot_rdna2::resources::{Origin, Role};
use vispot_rdna2::spirv::{EmitOptions, emit};
use vispot_rdna2::translator::title_compute_frontend;

/// llvm-mc -mcpu=gfx1030:
/// ```text
/// s_mov_b32 s22, s4 ; s_mov_b32 s23, 0 ; s_load_dwordx8 s[12:19], s[22:23], 0x0
/// s_mov_b32 s20, s11 ; s_mov_b32 s21, 0 ; s_cmp_eq_u32 s0, 0 ; s_cbranch_scc1 3
/// s_load_dwordx4 s[24:27], s[20:21], 0x20 ; s_branch 2
/// s_load_dwordx4 s[24:27], s[20:21], 0x10
/// v_mov_b32 v1, 0.6 ; v_mov_b32 v2, 0.5 ; s_waitcnt lgkmcnt(0)
/// image_sample_lz v[4:7], v[1:2], s[12:19], s[24:27] dmask:0xf dim:SQ_RSRC_IMG_2D
/// v_mov_b32 v3, 0 ; s_waitcnt vmcnt(0) ; global_store_dwordx4 v3, v[4:7], s[2:3]
/// s_endpgm
/// ```
const PROG: [u32; 24] = [
    0xbe96_0304,
    0xbe97_0380,
    0xf40c_030b,
    0xfa00_0000,
    0xbe94_030b,
    0xbe95_0380,
    0xbf06_8000,
    0xbf85_0003,
    0xf408_060a,
    0xfa00_0020,
    0xbf82_0002,
    0xf408_060a,
    0xfa00_0010,
    0x7e02_02ff,
    0x3f19_999a,
    0x7e04_02f0,
    0xbf8c_c07f,
    0xf09c_0f08,
    0x00c3_0401,
    0x7e06_0280,
    0xbf8c_3f70,
    0xdc78_8000,
    0x0002_0403,
    0xbf81_0000,
];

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

/// Runs the module once per selector value; returns the stored texel of each.
unsafe fn run(g: &Gpu, words: &[u32], selectors: &[u32]) -> Vec<[f32; 4]> {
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
        // 2x1 RGBA8 texture: red, green.
        let fmt = vk::Format::R8G8B8A8_UNORM;
        let im = d
            .create_image(
                &vk::ImageCreateInfo::default()
                    .image_type(vk::ImageType::TYPE_2D)
                    .format(fmt)
                    .extent(vk::Extent3D {
                        width: 2,
                        height: 1,
                        depth: 1,
                    })
                    .mip_levels(1)
                    .array_layers(1)
                    .samples(vk::SampleCountFlags::TYPE_1)
                    .usage(vk::ImageUsageFlags::SAMPLED | vk::ImageUsageFlags::TRANSFER_DST),
                None,
            )
            .unwrap();
        let req = d.get_image_memory_requirements(im);
        let imem = d
            .allocate_memory(
                &vk::MemoryAllocateInfo::default()
                    .allocation_size(req.size)
                    .memory_type_index(
                        g.mem_type(req.memory_type_bits, vk::MemoryPropertyFlags::DEVICE_LOCAL),
                    ),
                None,
            )
            .unwrap();
        d.bind_image_memory(im, imem, 0).unwrap();
        let (sb, sbm, _, sp) = g.buffer(8, vk::BufferUsageFlags::TRANSFER_SRC);
        std::ptr::copy_nonoverlapping([255u8, 0, 0, 255, 0, 255, 0, 255].as_ptr(), sp, 8);
        let range = vk::ImageSubresourceRange::default()
            .aspect_mask(vk::ImageAspectFlags::COLOR)
            .level_count(1)
            .layer_count(1);
        let bar = |old, new, src, dst| {
            vk::ImageMemoryBarrier::default()
                .image(im)
                .subresource_range(range)
                .old_layout(old)
                .new_layout(new)
                .src_access_mask(src)
                .dst_access_mask(dst)
        };
        d.cmd_pipeline_barrier(
            cb,
            vk::PipelineStageFlags::TOP_OF_PIPE,
            vk::PipelineStageFlags::TRANSFER,
            vk::DependencyFlags::empty(),
            &[],
            &[],
            &[bar(
                vk::ImageLayout::UNDEFINED,
                vk::ImageLayout::TRANSFER_DST_OPTIMAL,
                vk::AccessFlags::empty(),
                vk::AccessFlags::TRANSFER_WRITE,
            )],
        );
        let region = vk::BufferImageCopy::default()
            .image_subresource(
                vk::ImageSubresourceLayers::default()
                    .aspect_mask(vk::ImageAspectFlags::COLOR)
                    .layer_count(1),
            )
            .image_extent(vk::Extent3D {
                width: 2,
                height: 1,
                depth: 1,
            });
        d.cmd_copy_buffer_to_image(cb, sb, im, vk::ImageLayout::TRANSFER_DST_OPTIMAL, &[region]);
        d.cmd_pipeline_barrier(
            cb,
            vk::PipelineStageFlags::TRANSFER,
            vk::PipelineStageFlags::COMPUTE_SHADER,
            vk::DependencyFlags::empty(),
            &[],
            &[],
            &[bar(
                vk::ImageLayout::TRANSFER_DST_OPTIMAL,
                vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL,
                vk::AccessFlags::TRANSFER_WRITE,
                vk::AccessFlags::SHADER_READ,
            )],
        );
        let view = d
            .create_image_view(
                &vk::ImageViewCreateInfo::default()
                    .image(im)
                    .view_type(vk::ImageViewType::TYPE_2D)
                    .format(fmt)
                    .subresource_range(range),
                None,
            )
            .unwrap();
        // Samplers: heap slot 0 linear (a decoy), 1 point, 2 linear.
        let mk = |f: vk::Filter| {
            d.create_sampler(
                &vk::SamplerCreateInfo::default()
                    .mag_filter(f)
                    .min_filter(f)
                    .address_mode_u(vk::SamplerAddressMode::CLAMP_TO_EDGE)
                    .address_mode_v(vk::SamplerAddressMode::CLAMP_TO_EDGE)
                    .address_mode_w(vk::SamplerAddressMode::CLAMP_TO_EDGE),
                None,
            )
            .unwrap()
        };
        let (lin, pt) = (mk(vk::Filter::LINEAR), mk(vk::Filter::NEAREST));
        // Set 0 (bindless images), set 1 (static samplers, unused), set 2 (sampler heap).
        let n = 16;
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
        let dsl1 = d
            .create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default().bindings(&l1),
                None,
            )
            .unwrap();
        let l2 = [vk::DescriptorSetLayoutBinding::default()
            .binding(abi::COMPUTE_SAMPLER_HEAP_BINDING)
            .descriptor_type(vk::DescriptorType::SAMPLER)
            .descriptor_count(abi::SAMPLER_HEAP_SLOTS)
            .stage_flags(vk::ShaderStageFlags::COMPUTE)];
        let pb2 = [vk::DescriptorBindingFlags::PARTIALLY_BOUND];
        let mut f2 = vk::DescriptorSetLayoutBindingFlagsCreateInfo::default().binding_flags(&pb2);
        let dsl2 = d
            .create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default()
                    .bindings(&l2)
                    .push_next(&mut f2),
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
                descriptor_count: 1 + abi::SAMPLER_HEAP_SLOTS,
            },
        ];
        let pool = d
            .create_descriptor_pool(
                &vk::DescriptorPoolCreateInfo::default()
                    .max_sets(3)
                    .pool_sizes(&sizes),
                None,
            )
            .unwrap();
        let sets = d
            .allocate_descriptor_sets(
                &vk::DescriptorSetAllocateInfo::default()
                    .descriptor_pool(pool)
                    .set_layouts(&[dsl0, dsl1, dsl2]),
            )
            .unwrap();
        let ii = [vk::DescriptorImageInfo::default()
            .image_view(view)
            .image_layout(vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL)];
        let s1 = [vk::DescriptorImageInfo::default().sampler(lin)];
        let heap: Vec<vk::DescriptorImageInfo> = [lin, pt, lin]
            .iter()
            .map(|&s| vk::DescriptorImageInfo::default().sampler(s))
            .collect();
        d.update_descriptor_sets(
            &[
                vk::WriteDescriptorSet::default()
                    .dst_set(sets[0])
                    .dst_binding(abi::BINDING_SAMPLED)
                    .descriptor_type(vk::DescriptorType::SAMPLED_IMAGE)
                    .image_info(&ii),
                vk::WriteDescriptorSet::default()
                    .dst_set(sets[1])
                    .dst_binding(abi::COMPUTE_SAMPLER_BINDING)
                    .descriptor_type(vk::DescriptorType::SAMPLER)
                    .image_info(&s1),
                vk::WriteDescriptorSet::default()
                    .dst_set(sets[2])
                    .dst_binding(abi::COMPUTE_SAMPLER_HEAP_BINDING)
                    .descriptor_type(vk::DescriptorType::SAMPLER)
                    .image_info(&heap),
            ],
            &[],
        );
        // Table window: slot 0 = {image slot 0, class 0}. Sampler window:
        // 3 slots of 16 bytes, dword 0 = slot index.
        let (tb, tbm, ta, _) = g.buffer(abi::SLOT_BYTES as usize, vk::BufferUsageFlags::empty());
        let sbytes = 3 * abi::SAMPLER_SLOT_BYTES;
        let (wb, wbm, wa, wp) = g.buffer(sbytes as usize, vk::BufferUsageFlags::empty());
        for k in 0..3u32 {
            std::ptr::copy_nonoverlapping(
                k.to_le_bytes().as_ptr(),
                wp.add((k * abi::SAMPLER_SLOT_BYTES) as usize),
                4,
            );
        }
        let outs: Vec<_> = selectors
            .iter()
            .map(|_| g.buffer(16, vk::BufferUsageFlags::empty()))
            .collect();
        let sm = d
            .create_shader_module(&vk::ShaderModuleCreateInfo::default().code(words), None)
            .unwrap();
        let pcr = [vk::PushConstantRange::default()
            .stage_flags(vk::ShaderStageFlags::COMPUTE)
            .size(abi::PC_SIZE)];
        let layout = d
            .create_pipeline_layout(
                &vk::PipelineLayoutCreateInfo::default()
                    .set_layouts(&[dsl0, dsl1, dsl2])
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
        for (sel, out) in selectors.iter().zip(&outs) {
            let mut pc = vec![0u8; abi::PC_SIZE as usize];
            let mut put =
                |at: u32, b: &[u8]| pc[at as usize..at as usize + b.len()].copy_from_slice(b);
            put(0, &sel.to_le_bytes()); // s0: branch selector
            put(8, &out.2.to_le_bytes()); // s[2:3]: output address
            put(16, &0u32.to_le_bytes()); // s4: resource table at window byte 0
            put(44, &0u32.to_le_bytes()); // s11: sampler heap = window base
            put(abi::PC_TABLE_WINDOW, &ta.to_le_bytes());
            put(abi::PC_SAMPLER_WINDOW, &wa.to_le_bytes());
            put(abi::PC_SAMPLER_BYTES, &sbytes.to_le_bytes());
            put(abi::PC_TABLE_BYTES, &abi::SLOT_BYTES.to_le_bytes());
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
                let f = std::slice::from_raw_parts(o.3 as *const f32, 4);
                [f[0], f[1], f[2], f[3]]
            })
            .collect();
        d.destroy_fence(fence, None);
        d.destroy_pipeline(pipe, None);
        d.destroy_pipeline_layout(layout, None);
        d.destroy_shader_module(sm, None);
        d.destroy_descriptor_pool(pool, None);
        for l in [dsl0, dsl1, dsl2] {
            d.destroy_descriptor_set_layout(l, None);
        }
        d.destroy_sampler(lin, None);
        d.destroy_sampler(pt, None);
        d.destroy_image_view(view, None);
        d.destroy_image(im, None);
        d.free_memory(imem, None);
        for (b, m) in [(sb, sbm), (tb, tbm), (wb, wbm)]
            .into_iter()
            .chain(outs.iter().map(|o| (o.0, o.1)))
        {
            d.destroy_buffer(b, None);
            d.free_memory(m, None);
        }
        d.destroy_command_pool(cpool, None);
        res
    }
}

#[test]
fn sampler_heap_selects_samplers_on_the_gpu() {
    let code: Vec<u8> = PROG.iter().flat_map(|w| w.to_le_bytes()).collect();
    let cs = ComputeProgram {
        record: 0,
        code: &code,
        wave32: true,
        user_sgprs: 12,
        rsrc2: 0x998,
        threads: [32, 1, 1],
        bindings: vec![],
    };
    let fe = title_compute_frontend(&cs).unwrap();
    let m = emit(&fe, EmitOptions::default()).unwrap();
    assert!(m.samplers.is_empty());
    let Some(g) = Gpu::new() else {
        eprintln!("SKIP: no Vulkan 1.3 device with 32-wide subgroups");
        return;
    };
    // s0 == 0: point sampler (slot 1) at u = 0.6 -> texel 1 (green);
    // s0 != 0: linear sampler (slot 2) -> 0.3 red + 0.7 green.
    let r = unsafe { run(&g, &m.words, &[0, 1]) };
    eprintln!("sampler heap: point {:?}, linear {:?}", r[0], r[1]);
    let near = |a: [f32; 4], b: [f32; 4]| a.iter().zip(b).all(|(x, y)| (x - y).abs() < 0.02);
    assert!(near(r[0], [0.0, 1.0, 0.0, 1.0]), "point: {:?}", r[0]);
    assert!(near(r[1], [0.3, 0.7, 0.0, 1.0]), "linear: {:?}", r[1]);
}

/// Title CS layout with 10 user SGPRs (`s8` = bindless resource heap, as in
/// title CS 0xc12c1a1). llvm-mc -mcpu=gfx1030:
/// ```text
/// s_mov_b32 s9, 0 ; s_load_dwordx4 s[12:15], s[8:9], s1 ; s_waitcnt lgkmcnt(0)
/// v_mov_b32 v1, 0 ; buffer_load_dword v2, v1, s[12:15], 0 offen
/// s_waitcnt vmcnt(0) ; global_store_dword v1, v2, s[2:3] ; s_endpgm
/// ```
const HEAP_PROG: [u32; 11] = [
    0xbe89_0380,
    0xf408_0304,
    0x0200_0000,
    0xbf8c_c07f,
    0x7e02_0280,
    0xe030_1000,
    0x8003_0201,
    0xbf8c_3f70,
    0xdc70_8000,
    0x0002_0201,
    0xbf81_0000,
];

/// Runs [`HEAP_PROG`] once per `(s8, s1, table bytes)`: the table window has
/// two 32-byte slots, slot 1 holds a V# of a 4-byte buffer containing
/// 0x1234_5678. Returns the stored dword of each run.
unsafe fn run_heap(g: &Gpu, words: &[u32], cases: &[(u32, u32, u32)]) -> Vec<u32> {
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
        let (db, dbm, da, dp) = g.buffer(4, vk::BufferUsageFlags::empty());
        std::ptr::copy_nonoverlapping(0x1234_5678u32.to_le_bytes().as_ptr(), dp, 4);
        let (tb, tbm, ta, tp) =
            g.buffer(2 * abi::SLOT_BYTES as usize, vk::BufferUsageFlags::empty());
        let v = abi::raw_vsharp(da, 4);
        std::ptr::copy_nonoverlapping(
            v.as_ptr() as *const u8,
            tp.add(abi::SLOT_BYTES as usize),
            16,
        );
        let outs: Vec<_> = cases
            .iter()
            .map(|_| g.buffer(4, vk::BufferUsageFlags::empty()))
            .collect();
        for o in &outs {
            std::ptr::copy_nonoverlapping(0xdead_beefu32.to_le_bytes().as_ptr(), o.3, 4);
        }
        let sm = d
            .create_shader_module(&vk::ShaderModuleCreateInfo::default().code(words), None)
            .unwrap();
        let pcr = [vk::PushConstantRange::default()
            .stage_flags(vk::ShaderStageFlags::COMPUTE)
            .size(abi::PC_SIZE)];
        let layout = d
            .create_pipeline_layout(
                &vk::PipelineLayoutCreateInfo::default().push_constant_ranges(&pcr),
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
        for (&(s8, s1, bytes), out) in cases.iter().zip(&outs) {
            let mut pc = vec![0u8; abi::PC_SIZE as usize];
            let mut put =
                |at: u32, b: &[u8]| pc[at as usize..at as usize + b.len()].copy_from_slice(b);
            put(4, &s1.to_le_bytes()); // s1: run-time byte offset into the heap
            put(8, &out.2.to_le_bytes()); // s[2:3]: output address
            put(32, &s8.to_le_bytes()); // s8: resource heap (window offset)
            put(abi::PC_TABLE_WINDOW, &ta.to_le_bytes());
            put(abi::PC_TABLE_BYTES, &bytes.to_le_bytes());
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
            .map(|o| u32::from_le_bytes(std::slice::from_raw_parts(o.3, 4).try_into().unwrap()))
            .collect();
        d.destroy_fence(fence, None);
        d.destroy_pipeline(pipe, None);
        d.destroy_pipeline_layout(layout, None);
        d.destroy_shader_module(sm, None);
        for (b, m) in [(db, dbm), (tb, tbm)]
            .into_iter()
            .chain(outs.iter().map(|o| (o.0, o.1)))
        {
            d.destroy_buffer(b, None);
            d.free_memory(m, None);
        }
        d.destroy_command_pool(cpool, None);
        res
    }
}

/// ABI 6: table-window descriptor fetches are bounded by `PC_TABLE_BYTES`.
/// Before, a heap SGPR left at 0xffffffff by a 4-SGPR root V# fill (title CS
/// with 10 user SGPRs: root V# s6..s9 over resource heap s8) or a bindless
/// offset past the mirror read device memory ~4 GiB past the window as V#s.
#[test]
fn table_window_fetches_are_bounded() {
    let code: Vec<u8> = HEAP_PROG.iter().flat_map(|w| w.to_le_bytes()).collect();
    let cs = ComputeProgram {
        record: 0,
        code: &code,
        wave32: true,
        user_sgprs: 10,
        rsrc2: 0x994,
        threads: [32, 1, 1],
        bindings: vec![],
    };
    let fe = title_compute_frontend(&cs).unwrap();
    assert_eq!(
        fe.resources
            .resource_heaps(&[], 10)
            .into_iter()
            .collect::<Vec<_>>(),
        [8],
        "s8 is an unrecorded run-time-offset heap"
    );
    let m = emit(&fe, EmitOptions::default()).unwrap();
    let Some(g) = Gpu::new() else {
        eprintln!("SKIP: no Vulkan 1.3 device with 32-wide subgroups");
        return;
    };
    let w = 2 * abi::SLOT_BYTES;
    let r = unsafe {
        run_heap(
            &g,
            &m.words,
            &[
                (0, abi::SLOT_BYTES, w),        // heap base, slot 1: the V#
                (0, abi::SLOT_BYTES, 0),        // no bound (pre-ABI-6 host)
                (u32::MAX, abi::SLOT_BYTES, w), // clobbered heap SGPR
                (0, 2 * abi::SLOT_BYTES, w),    // past the window
                (0, abi::SLOT_BYTES + 8, w),    // V# straddles the window end
            ],
        )
    };
    assert_eq!(r, [0x1234_5678, 0x1234_5678, 0, 0, 0]);
}

/// The CPU reference interpreter models the same compute ABI 4 path as the
/// GPU: the S# comes from the sampler window and its dword 0 indexes the
/// host's sampler heap. No Vulkan device needed, so this runs everywhere.
#[test]
fn sampler_heap_selects_samplers_on_the_cpu() {
    let code: Vec<u8> = PROG.iter().flat_map(|w| w.to_le_bytes()).collect();
    let cs = ComputeProgram {
        record: 0,
        code: &code,
        wave32: true,
        user_sgprs: 12,
        rsrc2: 0x998,
        threads: [32, 1, 1],
        bindings: vec![],
    };
    let fe = title_compute_frontend(&cs).unwrap();
    let pt = abi::SamplerDesc {
        words: [1, 0, 0, 0],
        address: [2, 2, 2],
        mag_linear: false,
        min_linear: false,
        mip: 0,
        force_unnormalized: false,
    };
    let lin = abi::SamplerDesc {
        mag_linear: true,
        min_linear: true,
        ..pt
    };
    // Sampler window: 3 slots of 16 B, dword 0 = the host sampler slot.
    let mut window = vec![0u8; 3 * abi::SAMPLER_SLOT_BYTES as usize];
    for k in 0..3u32 {
        let at = (k * abi::SAMPLER_SLOT_BYTES) as usize;
        window[at..at + 4].copy_from_slice(&k.to_le_bytes());
    }
    let run = |selector: u32, sampler_bytes: u32| -> [f32; 4] {
        let out = 0x10_0000_0000u64;
        let mut mem = interp::Memory::default();
        mem.regions.push((out, vec![0u8; 16]));
        mem.regions
            .push((0x7f_0000_0000, vec![0u8; abi::SLOT_BYTES as usize]));
        mem.regions.push((0x7f_0001_0000, window.clone()));
        let mut user = [0u32; 16];
        user[0] = selector;
        user[2] = out as u32;
        user[3] = (out >> 32) as u32;
        let d = interp::Dispatch {
            user_sgprs: user,
            table_window: 0x7f_0000_0000,
            table_bytes: abi::SLOT_BYTES,
            sampler_window: 0x7f_0001_0000,
            sampler_bytes,
            // Slot 0 is the point/clamp sampler the host leaves in unused slots.
            sampler_heap: vec![pt, pt, lin],
            root_sizes: [0; vispot_rdna2::abi::ROOT_SIZE_SLOTS],
            groups: [1, 1, 1],
            budget: 100_000,
            ftz32: false,
        };
        let mut imgs = interp::Images::default();
        imgs.by_slot.insert(
            0,
            interp::Image {
                width: 2,
                height: 1,
                float: vec![[1.0, 0.0, 0.0, 1.0], [0.0, 1.0, 0.0, 1.0]],
                uint: vec![],
            },
        );
        interp::run(&fe, &mut mem, &mut imgs, &d).unwrap();
        let b = &mem.regions[0].1;
        std::array::from_fn(|k| f32::from_le_bytes(b[4 * k..4 * k + 4].try_into().unwrap()))
    };
    let near = |a: [f32; 4], b: [f32; 4]| a.iter().zip(b).all(|(x, y)| (x - y).abs() < 0.02);
    // s0 == 0 -> S# at +0x10 -> heap slot 1 (point): u = 0.6 -> texel 1.
    assert!(
        near(run(0, 3 * abi::SAMPLER_SLOT_BYTES), [0.0, 1.0, 0.0, 1.0]),
        "S# from sampler window slot 1 must select the point sampler"
    );
    // s0 != 0 -> S# at +0x20 -> heap slot 2 (linear): 0.3 / 0.7.
    assert!(
        near(run(1, 3 * abi::SAMPLER_SLOT_BYTES), [0.3, 0.7, 0.0, 1.0]),
        "S# from sampler window slot 2 must select the linear sampler"
    );
    // A fetch past `PC_SAMPLER_BYTES` reads 0 -> host heap slot 0 (point).
    assert!(
        near(run(1, abi::SAMPLER_SLOT_BYTES), [0.0, 1.0, 0.0, 1.0]),
        "an S# fetch past the sampler window must read 0"
    );
}

/// An S# whose origin the resource analysis does not resolve to a descriptor
/// table must be reported as unsupported, never sampled with the host's
/// default sampler. Only compute table/heap S# may index the sampler heap,
/// matching `spirv.rs` `compute_sampler`.
#[test]
fn unresolved_sampler_is_unsupported_on_the_cpu() {
    // `s[24:27] = {s0, 0, 0, 0}`: a root-VA-shaped S#, so the sampler use has
    // an `Origin::RootVa` and no sampler window is in use.
    let mut prog = PROG.to_vec();
    prog.splice(4..13, [0xbe98_0300, 0xbe99_0380, 0xbe9a_0380, 0xbe9b_0380]);
    let code: Vec<u8> = prog.iter().flat_map(|w| w.to_le_bytes()).collect();
    let cs = ComputeProgram {
        record: 0,
        code: &code,
        wave32: true,
        user_sgprs: 12,
        rsrc2: 0x998,
        threads: [32, 1, 1],
        bindings: vec![],
    };
    let fe = title_compute_frontend(&cs).unwrap();
    let su = fe
        .resources
        .uses
        .iter()
        .find(|u| u.role == Role::Sampler)
        .expect("the image_sample_lz must have a sampler use");
    assert!(
        !matches!(
            su.origin,
            Origin::Immediate(_) | Origin::Table { .. } | Origin::DynamicTable { .. }
        ),
        "fixture must leave the sampler unresolved: {:?}",
        su.origin
    );
    let out = 0x10_0000_0000u64;
    let mut mem = interp::Memory::default();
    mem.regions.push((out, vec![0u8; 16]));
    mem.regions
        .push((0x7f_0000_0000, vec![0u8; abi::SLOT_BYTES as usize]));
    let mut user = [0u32; 16];
    user[2] = out as u32;
    user[3] = (out >> 32) as u32;
    let d = interp::Dispatch {
        user_sgprs: user,
        table_window: 0x7f_0000_0000,
        table_bytes: abi::SLOT_BYTES,
        sampler_window: 0,
        sampler_bytes: 0,
        sampler_heap: vec![],
        root_sizes: [0; vispot_rdna2::abi::ROOT_SIZE_SLOTS],
        groups: [1, 1, 1],
        budget: 100_000,
        ftz32: false,
    };
    let err = interp::run(&fe, &mut mem, &mut interp::Images::default(), &d).unwrap_err();
    assert!(
        matches!(err, interp::InterpError::Unsupported { .. }),
        "expected Unsupported for an unresolved sampler, got {err:?}"
    );
}

/// CPU interpreter honours `SamplerDesc::address` (`SQ_TEX_CLAMP` 0..=3) per
/// active 2D axis, ignores unused W border modes on 2D samples, models
/// `SamplerDesc::force_unnormalized`, and rejects unmodelled U/V border modes.
#[test]
fn sampler_address_modes_on_the_cpu() {
    let run_mode = |u: f32,
                    address: [u8; 3],
                    linear: bool,
                    force_unnormalized: bool|
     -> Result<[f32; 4], interp::InterpError> {
        let mut prog = PROG;
        // Replace the `v_mov_b32 v1, <literal>` coordinate u.
        prog[14] = u.to_bits();
        let code: Vec<u8> = prog.iter().flat_map(|w| w.to_le_bytes()).collect();
        let cs = ComputeProgram {
            record: 0,
            code: &code,
            wave32: true,
            user_sgprs: 12,
            rsrc2: 0x998,
            threads: [32, 1, 1],
            bindings: vec![],
        };
        let fe = title_compute_frontend(&cs).unwrap();
        let smp = abi::SamplerDesc {
            words: [0; 4],
            address,
            mag_linear: linear,
            min_linear: linear,
            mip: 0,
            force_unnormalized,
        };
        let mut window = vec![0u8; 3 * abi::SAMPLER_SLOT_BYTES as usize];
        for k in 0..3u32 {
            let at = (k * abi::SAMPLER_SLOT_BYTES) as usize;
            window[at..at + 4].copy_from_slice(&k.to_le_bytes());
        }
        let out = 0x10_0000_0000u64;
        let mut mem = interp::Memory::default();
        mem.regions.push((out, vec![0u8; 16]));
        mem.regions
            .push((0x7f_0000_0000, vec![0u8; abi::SLOT_BYTES as usize]));
        mem.regions.push((0x7f_0001_0000, window));
        let mut user = [0u32; 16];
        user[0] = 0; // selects S# at +0x10 -> heap slot 1
        user[2] = out as u32;
        user[3] = (out >> 32) as u32;
        let d = interp::Dispatch {
            user_sgprs: user,
            table_window: 0x7f_0000_0000,
            table_bytes: abi::SLOT_BYTES,
            sampler_window: 0x7f_0001_0000,
            sampler_bytes: 3 * abi::SAMPLER_SLOT_BYTES,
            sampler_heap: vec![smp, smp, smp],
            root_sizes: [0; vispot_rdna2::abi::ROOT_SIZE_SLOTS],
            groups: [1, 1, 1],
            budget: 100_000,
            ftz32: false,
        };
        let mut imgs = interp::Images::default();
        imgs.by_slot.insert(
            0,
            interp::Image {
                width: 2,
                height: 1,
                float: vec![[1.0, 0.0, 0.0, 1.0], [0.0, 1.0, 0.0, 1.0]],
                uint: vec![],
            },
        );
        interp::run(&fe, &mut mem, &mut imgs, &d)?;
        let b = &mem.regions[0].1;
        Ok(std::array::from_fn(|k| {
            f32::from_le_bytes(b[4 * k..4 * k + 4].try_into().unwrap())
        }))
    };
    let red = [1.0, 0.0, 0.0, 1.0];
    let green = [0.0, 1.0, 0.0, 1.0];
    // 2x1 point sampling at u = 1.25 (texel index 2):
    // WRAP (0): 2 % 2 = 0 (red).
    assert_eq!(run_mode(1.25, [0, 2, 2], false, false).unwrap(), red);
    // MIRROR (1): r = 2 % 4 = 2 -> 4 - 1 - 2 = 1 (green); at u = 1.75 (idx 3) -> 0 (red).
    assert_eq!(run_mode(1.25, [1, 2, 2], false, false).unwrap(), green);
    assert_eq!(run_mode(1.75, [1, 2, 2], false, false).unwrap(), red);
    // CLAMP_LAST_TEXEL (2): clamp(2, 0, 1) = 1 (green).
    assert_eq!(run_mode(1.25, [2, 2, 2], false, false).unwrap(), green);
    // MIRROR_ONCE_LAST_TEXEL (3): u = -0.25 (idx -1 -> 0 red), u = -0.75 (idx -2 -> 1 green).
    assert_eq!(run_mode(-0.25, [3, 2, 2], false, false).unwrap(), red);
    assert_eq!(run_mode(-0.75, [3, 2, 2], false, false).unwrap(), green);
    // Bilinear WRAP across the seam at u = 1.0 (x = 1.5 -> 50% texel 1, 50% texel 0).
    let mix = run_mode(1.0, [0, 2, 2], true, false).unwrap();
    assert!((mix[0] - 0.5).abs() < 1e-5 && (mix[1] - 0.5).abs() < 1e-5);
    // force_unnormalized: coordinates are already in texel space [0, width).
    assert_eq!(run_mode(0.25, [2, 2, 2], false, true).unwrap(), red);
    assert_eq!(run_mode(1.25, [2, 2, 2], false, true).unwrap(), green);
    assert_eq!(run_mode(2.25, [0, 2, 2], false, true).unwrap(), red);
    let umix = run_mode(1.0, [2, 2, 2], true, true).unwrap();
    assert!((umix[0] - 0.5).abs() < 1e-5 && (umix[1] - 0.5).abs() < 1e-5);
    // Unused W border address modes (4..=7) must NOT reject 2D samples.
    for mode in 4..=7 {
        assert_eq!(run_mode(1.25, [0, 2, mode], false, false).unwrap(), red);
    }
    // Border modes 4..=7 on active U/V axes are unsupported on the CPU interpreter.
    for mode in 4..=7 {
        assert!(matches!(
            run_mode(0.5, [mode, 2, 2], false, false),
            Err(interp::InterpError::Unsupported { .. })
        ));
        assert!(matches!(
            run_mode(0.5, [2, mode, 2], false, false),
            Err(interp::InterpError::Unsupported { .. })
        ));
    }
}

/// Immediate S# built with `s_bfm_b64 s[24:25], 2, 54` + `s_mov_b64 s[26:27],
/// 0x14500000` (WRAP + linear), sampling a 2x1 red/green image at u = 1.25.
const BFM_B64_PROG: [u32; 18] = [
    0xbe96_0304,
    0xbe97_0380,
    0xf40c_030b,
    0xfa00_0000,
    0x9298_b682,
    0xbe9a_04ff,
    0x1450_0000,
    0x7e02_02ff,
    0x3fa0_0000,
    0x7e04_02f0,
    0xbf8c_c07f,
    0xf09c_0f08,
    0x00c3_0401,
    0x7e06_0280,
    0xbf8c_3f70,
    0xdc78_8000,
    0x0002_0403,
    0xbf81_0000,
];

/// Sampler-heap pointer `s11` XOR-swapped with `s0` (32-bit, interleaved),
/// then the fetched S# `s[24:27]` XOR-swapped into `s[28:31]` (64-bit).
const XOR_SWAP_PROG: [u32; 30] = [
    0xbe96_0304,
    0xbe97_0380,
    0xf40c_030b,
    0xfa00_0000,
    0xbe94_030b,
    0x8914_0014,
    0xbe95_0380,
    0x8900_0014,
    0x8914_0014,
    0xbe9e_0300,
    0xbe9f_0380,
    0xf408_060f,
    0xfa00_0020,
    0x899c_181c,
    0x8998_181c,
    0x899c_181c,
    0x899e_1a1e,
    0x899a_1a1e,
    0x899e_1a1e,
    0x7e02_02ff,
    0x3f19_999a,
    0x7e04_02f0,
    0xbf8c_c07f,
    0xf09c_0f08,
    0x00e3_0401,
    0x7e06_0280,
    0xbf8c_3f70,
    0xdc78_8000,
    0x0002_0403,
    0xbf81_0000,
];

fn vk_address_mode(m: u8) -> vk::SamplerAddressMode {
    match m {
        0 => vk::SamplerAddressMode::REPEAT,
        1 => vk::SamplerAddressMode::MIRRORED_REPEAT,
        3 => vk::SamplerAddressMode::MIRROR_CLAMP_TO_EDGE,
        _ => vk::SamplerAddressMode::CLAMP_TO_EDGE,
    }
}

fn check_spirv_val(words: &[u32]) {
    let bytes: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
    let Ok(mut child) = std::process::Command::new("spirv-val")
        .arg("--target-env")
        .arg("vulkan1.3")
        .stdin(std::process::Stdio::piped())
        .stderr(std::process::Stdio::piped())
        .spawn()
    else {
        return;
    };
    use std::io::Write;
    child.stdin.take().unwrap().write_all(&bytes).unwrap();
    let out = child.wait_with_output().unwrap();
    assert!(
        out.status.success(),
        "spirv-val failed: {}",
        String::from_utf8_lossy(&out.stderr)
    );
}

fn run_custom_gpu(
    g: &Gpu,
    words: &[u32],
    static_smp: Option<abi::SamplerDesc>,
    heap_samplers: &[abi::SamplerDesc],
    dispatches: &[(u32, u32)], // (s0, s11)
) -> Vec<[f32; 4]> {
    unsafe {
        let d = &g.dev;
        let cp = d
            .create_command_pool(
                &vk::CommandPoolCreateInfo::default().queue_family_index(g.qfam),
                None,
            )
            .unwrap();
        let cb = d
            .allocate_command_buffers(
                &vk::CommandBufferAllocateInfo::default()
                    .command_pool(cp)
                    .level(vk::CommandBufferLevel::PRIMARY)
                    .command_buffer_count(1),
            )
            .unwrap()[0];
        d.begin_command_buffer(cb, &vk::CommandBufferBeginInfo::default())
            .unwrap();
        let (img, imem, view, sb, smem) = {
            let fmt = vk::Format::R8G8B8A8_UNORM;
            let im = d
                .create_image(
                    &vk::ImageCreateInfo::default()
                        .image_type(vk::ImageType::TYPE_2D)
                        .format(fmt)
                        .extent(vk::Extent3D {
                            width: 2,
                            height: 1,
                            depth: 1,
                        })
                        .mip_levels(1)
                        .array_layers(1)
                        .samples(vk::SampleCountFlags::TYPE_1)
                        .tiling(vk::ImageTiling::OPTIMAL)
                        .usage(vk::ImageUsageFlags::TRANSFER_DST | vk::ImageUsageFlags::SAMPLED),
                    None,
                )
                .unwrap();
            let req = d.get_image_memory_requirements(im);
            let imem = d
                .allocate_memory(
                    &vk::MemoryAllocateInfo::default()
                        .allocation_size(req.size)
                        .memory_type_index(
                            g.mem_type(req.memory_type_bits, vk::MemoryPropertyFlags::DEVICE_LOCAL),
                        ),
                    None,
                )
                .unwrap();
            d.bind_image_memory(im, imem, 0).unwrap();
            let (sb, sbm, _, sp) = g.buffer(8, vk::BufferUsageFlags::TRANSFER_SRC);
            std::ptr::copy_nonoverlapping([255u8, 0, 0, 255, 0, 255, 0, 255].as_ptr(), sp, 8);
            let range = vk::ImageSubresourceRange::default()
                .aspect_mask(vk::ImageAspectFlags::COLOR)
                .level_count(1)
                .layer_count(1);
            let bar = |old, new, src, dst| {
                vk::ImageMemoryBarrier::default()
                    .image(im)
                    .subresource_range(range)
                    .old_layout(old)
                    .new_layout(new)
                    .src_access_mask(src)
                    .dst_access_mask(dst)
            };
            d.cmd_pipeline_barrier(
                cb,
                vk::PipelineStageFlags::TOP_OF_PIPE,
                vk::PipelineStageFlags::TRANSFER,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &[bar(
                    vk::ImageLayout::UNDEFINED,
                    vk::ImageLayout::TRANSFER_DST_OPTIMAL,
                    vk::AccessFlags::empty(),
                    vk::AccessFlags::TRANSFER_WRITE,
                )],
            );
            let region = vk::BufferImageCopy::default()
                .image_subresource(
                    vk::ImageSubresourceLayers::default()
                        .aspect_mask(vk::ImageAspectFlags::COLOR)
                        .layer_count(1),
                )
                .image_extent(vk::Extent3D {
                    width: 2,
                    height: 1,
                    depth: 1,
                });
            d.cmd_copy_buffer_to_image(
                cb,
                sb,
                im,
                vk::ImageLayout::TRANSFER_DST_OPTIMAL,
                &[region],
            );
            d.cmd_pipeline_barrier(
                cb,
                vk::PipelineStageFlags::TRANSFER,
                vk::PipelineStageFlags::COMPUTE_SHADER,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &[bar(
                    vk::ImageLayout::TRANSFER_DST_OPTIMAL,
                    vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL,
                    vk::AccessFlags::TRANSFER_WRITE,
                    vk::AccessFlags::SHADER_READ,
                )],
            );
            let view = d
                .create_image_view(
                    &vk::ImageViewCreateInfo::default()
                        .image(im)
                        .view_type(vk::ImageViewType::TYPE_2D)
                        .format(fmt)
                        .subresource_range(range),
                    None,
                )
                .unwrap();
            (im, imem, view, sb, sbm)
        };
        let mk_smp = |s: abi::SamplerDesc| {
            let f = |lin: bool| {
                if lin {
                    vk::Filter::LINEAR
                } else {
                    vk::Filter::NEAREST
                }
            };
            d.create_sampler(
                &vk::SamplerCreateInfo::default()
                    .mag_filter(f(s.mag_linear))
                    .min_filter(f(s.min_linear))
                    .address_mode_u(vk_address_mode(s.address[0]))
                    .address_mode_v(vk_address_mode(s.address[1]))
                    .address_mode_w(vk_address_mode(s.address[2])),
                None,
            )
            .unwrap()
        };
        let default_s = abi::SamplerDesc {
            words: [0; 4],
            address: [2, 2, 2],
            mag_linear: false,
            min_linear: false,
            mip: 0,
            force_unnormalized: false,
        };
        let vk_static = mk_smp(static_smp.unwrap_or(default_s));
        let vk_heap: Vec<vk::Sampler> = if heap_samplers.is_empty() {
            vec![mk_smp(default_s)]
        } else {
            heap_samplers.iter().copied().map(mk_smp).collect()
        };
        let n = 16;
        let b0: Vec<vk::DescriptorSetLayoutBinding> = [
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
        let flags0 = [vk::DescriptorBindingFlags::PARTIALLY_BOUND; 3];
        let mut bf0 =
            vk::DescriptorSetLayoutBindingFlagsCreateInfo::default().binding_flags(&flags0);
        let b1 = [vk::DescriptorSetLayoutBinding::default()
            .binding(abi::COMPUTE_SAMPLER_BINDING)
            .descriptor_type(vk::DescriptorType::SAMPLER)
            .descriptor_count(1)
            .stage_flags(vk::ShaderStageFlags::COMPUTE)];
        let b2 = [vk::DescriptorSetLayoutBinding::default()
            .binding(abi::COMPUTE_SAMPLER_HEAP_BINDING)
            .descriptor_type(vk::DescriptorType::SAMPLER)
            .descriptor_count(abi::SAMPLER_HEAP_SLOTS)
            .stage_flags(vk::ShaderStageFlags::COMPUTE)];
        let flags2 = [vk::DescriptorBindingFlags::PARTIALLY_BOUND];
        let mut bf2 =
            vk::DescriptorSetLayoutBindingFlagsCreateInfo::default().binding_flags(&flags2);
        let dsl0 = d
            .create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default()
                    .bindings(&b0)
                    .push_next(&mut bf0),
                None,
            )
            .unwrap();
        let dsl1 = d
            .create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default().bindings(&b1),
                None,
            )
            .unwrap();
        let dsl2 = d
            .create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default()
                    .bindings(&b2)
                    .push_next(&mut bf2),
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
                descriptor_count: 1 + abi::SAMPLER_HEAP_SLOTS,
            },
        ];
        let pool = d
            .create_descriptor_pool(
                &vk::DescriptorPoolCreateInfo::default()
                    .max_sets(3)
                    .pool_sizes(&sizes),
                None,
            )
            .unwrap();
        let sets = d
            .allocate_descriptor_sets(
                &vk::DescriptorSetAllocateInfo::default()
                    .descriptor_pool(pool)
                    .set_layouts(&[dsl0, dsl1, dsl2]),
            )
            .unwrap();
        let ii = [vk::DescriptorImageInfo::default()
            .image_view(view)
            .image_layout(vk::ImageLayout::SHADER_READ_ONLY_OPTIMAL)];
        let s1 = [vk::DescriptorImageInfo::default().sampler(vk_static)];
        let heap_ii: Vec<vk::DescriptorImageInfo> = vk_heap
            .iter()
            .map(|&s| vk::DescriptorImageInfo::default().sampler(s))
            .collect();
        d.update_descriptor_sets(
            &[
                vk::WriteDescriptorSet::default()
                    .dst_set(sets[0])
                    .dst_binding(abi::BINDING_SAMPLED)
                    .descriptor_type(vk::DescriptorType::SAMPLED_IMAGE)
                    .image_info(&ii),
                vk::WriteDescriptorSet::default()
                    .dst_set(sets[1])
                    .dst_binding(abi::COMPUTE_SAMPLER_BINDING)
                    .descriptor_type(vk::DescriptorType::SAMPLER)
                    .image_info(&s1),
                vk::WriteDescriptorSet::default()
                    .dst_set(sets[2])
                    .dst_binding(abi::COMPUTE_SAMPLER_HEAP_BINDING)
                    .descriptor_type(vk::DescriptorType::SAMPLER)
                    .image_info(&heap_ii),
            ],
            &[],
        );
        let (tb, tbm, ta, _) = g.buffer(abi::SLOT_BYTES as usize, vk::BufferUsageFlags::empty());
        let sslots = vk_heap.len() as u32;
        let sbytes = sslots * abi::SAMPLER_SLOT_BYTES;
        let (wb, wbm, wa, wp) = g.buffer(sbytes as usize, vk::BufferUsageFlags::empty());
        for k in 0..sslots {
            std::ptr::copy_nonoverlapping(
                k.to_le_bytes().as_ptr(),
                wp.add((k * abi::SAMPLER_SLOT_BYTES) as usize),
                4,
            );
        }
        let outs: Vec<_> = dispatches
            .iter()
            .map(|_| g.buffer(16, vk::BufferUsageFlags::empty()))
            .collect();
        let sm = d
            .create_shader_module(&vk::ShaderModuleCreateInfo::default().code(words), None)
            .unwrap();
        let pcr = [vk::PushConstantRange::default()
            .stage_flags(vk::ShaderStageFlags::COMPUTE)
            .size(abi::PC_SIZE)];
        let layout = d
            .create_pipeline_layout(
                &vk::PipelineLayoutCreateInfo::default()
                    .set_layouts(&[dsl0, dsl1, dsl2])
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
        for (&(s0, s11), out) in dispatches.iter().zip(&outs) {
            let mut pc = vec![0u8; abi::PC_SIZE as usize];
            let mut put =
                |at: u32, b: &[u8]| pc[at as usize..at as usize + b.len()].copy_from_slice(b);
            put(0, &s0.to_le_bytes());
            put(8, &out.2.to_le_bytes());
            put(16, &0u32.to_le_bytes());
            put(44, &s11.to_le_bytes());
            put(abi::PC_TABLE_WINDOW, &ta.to_le_bytes());
            put(abi::PC_SAMPLER_WINDOW, &wa.to_le_bytes());
            put(abi::PC_SAMPLER_BYTES, &sbytes.to_le_bytes());
            put(abi::PC_TABLE_BYTES, &abi::SLOT_BYTES.to_le_bytes());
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
        d.queue_submit(
            g.queue,
            &[vk::SubmitInfo::default().command_buffers(&[cb])],
            vk::Fence::null(),
        )
        .unwrap();
        d.queue_wait_idle(g.queue).unwrap();
        let results: Vec<[f32; 4]> = outs
            .iter()
            .map(|o| {
                let mut f = [0f32; 4];
                std::ptr::copy_nonoverlapping(o.3, f.as_mut_ptr() as *mut u8, 16);
                f
            })
            .collect();
        d.destroy_pipeline(pipe, None);
        d.destroy_pipeline_layout(layout, None);
        d.destroy_shader_module(sm, None);
        d.destroy_descriptor_pool(pool, None);
        for l in [dsl0, dsl1, dsl2] {
            d.destroy_descriptor_set_layout(l, None);
        }
        d.destroy_sampler(vk_static, None);
        for s in vk_heap {
            d.destroy_sampler(s, None);
        }
        d.destroy_image_view(view, None);
        d.destroy_image(img, None);
        d.free_memory(imem, None);
        for (b, m) in [(sb, smem), (tb, tbm), (wb, wbm)] {
            d.destroy_buffer(b, None);
            d.free_memory(m, None);
        }
        for o in outs {
            d.destroy_buffer(o.0, None);
            d.free_memory(o.1, None);
        }
        d.destroy_command_pool(cp, None);
        results
    }
}

/// Immediate S# built with `s_bfm_b64` + `s_mov_b64` (WRAP + linear) translates,
/// passes `spirv-val`, and matches between CPU `interp.rs` and Vulkan GPU.
#[test]
fn bfm_b64_immediate_sampler_matches_cpu_and_gpu() {
    let code: Vec<u8> = BFM_B64_PROG.iter().flat_map(|w| w.to_le_bytes()).collect();
    let cs = ComputeProgram {
        record: 0,
        code: &code,
        wave32: true,
        user_sgprs: 12,
        rsrc2: 0x998,
        threads: [32, 1, 1],
        bindings: vec![],
    };
    let fe = title_compute_frontend(&cs).unwrap();
    let m = emit(&fe, EmitOptions::default()).unwrap();
    check_spirv_val(&m.words);
    assert_eq!(m.samplers.len(), 1);
    assert_eq!(m.samplers[0].address, [0, 0, 0]);
    assert!(m.samplers[0].mag_linear && m.samplers[0].min_linear);

    let out = 0x10_0000_0000u64;
    let mut mem = interp::Memory::default();
    mem.regions.push((out, vec![0u8; 16]));
    mem.regions
        .push((0x7f_0000_0000, vec![0u8; abi::SLOT_BYTES as usize]));
    let mut user = [0u32; 16];
    user[2] = out as u32;
    user[3] = (out >> 32) as u32;
    let d = interp::Dispatch {
        user_sgprs: user,
        table_window: 0x7f_0000_0000,
        table_bytes: abi::SLOT_BYTES,
        sampler_window: 0,
        sampler_bytes: 0,
        sampler_heap: vec![],
        root_sizes: [0; vispot_rdna2::abi::ROOT_SIZE_SLOTS],
        groups: [1, 1, 1],
        budget: 100_000,
        ftz32: false,
    };
    let mut imgs = interp::Images::default();
    imgs.by_slot.insert(
        0,
        interp::Image {
            width: 2,
            height: 1,
            float: vec![[1.0, 0.0, 0.0, 1.0], [0.0, 1.0, 0.0, 1.0]],
            uint: vec![],
        },
    );
    interp::run(&fe, &mut mem, &mut imgs, &d).unwrap();
    let b = &mem.regions[0].1;
    let cpu: [f32; 4] =
        std::array::from_fn(|k| f32::from_le_bytes(b[4 * k..4 * k + 4].try_into().unwrap()));
    let near = |a: [f32; 4], b: [f32; 4]| a.iter().zip(b).all(|(x, y)| (x - y).abs() < 0.02);
    assert!(
        near(cpu, [1.0, 0.0, 0.0, 1.0]),
        "CPU WRAP at u=1.25 must give texel 0 (red), got {cpu:?}"
    );
    let Some(g) = Gpu::new() else {
        eprintln!("SKIP: no Vulkan 1.3 device");
        return;
    };
    let gpu = run_custom_gpu(&g, &m.words, Some(m.samplers[0]), &[], &[(0, 0)])[0];
    assert!(near(gpu, cpu), "GPU {gpu:?} != CPU {cpu:?}");
}

/// XOR-swapped sampler-heap pointer (`s_xor_b32`) and 64-bit XOR-swapped S#
/// (`s_xor_b64`) translate, pass `spirv-val`, and agree between CPU `interp.rs`
/// and Vulkan GPU for both in-window and 32-bit-wrapping out-of-window bases.
#[test]
fn xor_swapped_sampler_heap_matches_cpu_and_gpu() {
    let code: Vec<u8> = XOR_SWAP_PROG.iter().flat_map(|w| w.to_le_bytes()).collect();
    let cs = ComputeProgram {
        record: 0,
        code: &code,
        wave32: true,
        user_sgprs: 12,
        rsrc2: 0x998,
        threads: [32, 1, 1],
        bindings: vec![],
    };
    let fe = title_compute_frontend(&cs).unwrap();
    let m = emit(&fe, EmitOptions::default()).unwrap();
    check_spirv_val(&m.words);

    let pt = abi::SamplerDesc {
        words: [0; 4],
        address: [2, 2, 2],
        mag_linear: false,
        min_linear: false,
        mip: 0,
        force_unnormalized: false,
    };
    let lin = abi::SamplerDesc {
        mag_linear: true,
        min_linear: true,
        ..pt
    };
    // Heap: slot 0 = point (OOB default), slot 1 = point, slot 2 = linear.
    let heap = vec![pt, pt, lin];
    let mut window = vec![0u8; 3 * abi::SAMPLER_SLOT_BYTES as usize];
    for k in 0..3u32 {
        let at = (k * abi::SAMPLER_SLOT_BYTES) as usize;
        window[at..at + 4].copy_from_slice(&k.to_le_bytes());
    }
    let cases = [(0u32, 0u32), (0u32, 0xffff_fff0u32)];
    let run_cpu = |s0: u32, s11: u32| -> [f32; 4] {
        let out = 0x10_0000_0000u64;
        let mut mem = interp::Memory::default();
        mem.regions.push((out, vec![0u8; 16]));
        mem.regions
            .push((0x7f_0000_0000, vec![0u8; abi::SLOT_BYTES as usize]));
        mem.regions.push((0x7f_0001_0000, window.clone()));
        let mut user = [0u32; 16];
        user[0] = s0;
        user[2] = out as u32;
        user[3] = (out >> 32) as u32;
        user[11] = s11;
        let d = interp::Dispatch {
            user_sgprs: user,
            table_window: 0x7f_0000_0000,
            table_bytes: abi::SLOT_BYTES,
            sampler_window: 0x7f_0001_0000,
            sampler_bytes: 3 * abi::SAMPLER_SLOT_BYTES,
            sampler_heap: heap.clone(),
            root_sizes: [0; vispot_rdna2::abi::ROOT_SIZE_SLOTS],
            groups: [1, 1, 1],
            budget: 100_000,
            ftz32: false,
        };
        let mut imgs = interp::Images::default();
        imgs.by_slot.insert(
            0,
            interp::Image {
                width: 2,
                height: 1,
                float: vec![[1.0, 0.0, 0.0, 1.0], [0.0, 1.0, 0.0, 1.0]],
                uint: vec![],
            },
        );
        interp::run(&fe, &mut mem, &mut imgs, &d).unwrap();
        let b = &mem.regions[0].1;
        std::array::from_fn(|k| f32::from_le_bytes(b[4 * k..4 * k + 4].try_into().unwrap()))
    };
    let cpu: Vec<[f32; 4]> = cases.iter().map(|&(s0, s11)| run_cpu(s0, s11)).collect();
    let near = |a: [f32; 4], b: [f32; 4]| a.iter().zip(b).all(|(x, y)| (x - y).abs() < 0.02);
    // In-window s11=0 + 0x20 -> slot 2 (linear) at u=0.6 -> 0.3 / 0.7.
    assert!(near(cpu[0], [0.3, 0.7, 0.0, 1.0]), "cpu[0] = {:?}", cpu[0]);
    // 32-bit wrap s11=0xffff_fff0 + 0x20 -> past window in 64-bit -> slot 0 (point) -> green.
    assert!(near(cpu[1], [0.0, 1.0, 0.0, 1.0]), "cpu[1] = {:?}", cpu[1]);
    let Some(g) = Gpu::new() else {
        eprintln!("SKIP: no Vulkan 1.3 device");
        return;
    };
    let gpu = run_custom_gpu(&g, &m.words, None, &heap, &cases);
    for (idx, (&gv, &cv)) in gpu.iter().zip(&cpu).enumerate() {
        assert!(near(gv, cv), "case {idx}: GPU {gv:?} != CPU {cv:?}");
    }
}
