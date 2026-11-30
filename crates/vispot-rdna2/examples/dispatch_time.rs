//! GPU time of one dispatch of a translated title compute program, outside
//! the title, with synthetic inputs (diagnostics for Xid 109 victims).
//!
//! `cargo run --release -p vispot-rdna2 --example dispatch_time -- <dump prefix> X,Y,Z
//!  [--bounds 64,256,1024,4096,16384] [--fill 0xVALUE] [--cb OFF=VAL,...] [--reps N]`
//!
//! The input is a native compute dump prefix (`.cache/pso-dump/<id>-cs`, from
//! `VISPOT_PSO_DUMP`). The program is translated once per dispatch-loop bound
//! (`spirv::with_cs_trip_bound`) and dispatched `X*Y*Z` groups at a time:
//! a loop that ends by itself takes the same time under every bound, one that
//! runs to the bound takes time proportional to it. Bounds stay small, so no
//! dispatch gets near the GPU watchdog (a runaway at the title's 2^26 bound is
//! extrapolated, never run). Stops raising the bound once a dispatch exceeds
//! 100 ms.
//!
//! Synthetic bindings (same layout as d3d12_xs vkexec.c): every user SGPR that
//! holds a descriptor-table pointer is 0 (table window offset 0); every slot
//! of the 1 MiB table window is a raw V# of one 64 MiB device-local data
//! buffer; root CBV/SRV/UAV pairs hold that buffer's device address; the
//! data buffer is filled with `--fill` (default 0) and `--cb` patches dwords
//! at its start (the root CBV). Every bindless image element is a null
//! descriptor (VK_EXT_robustness2: loads read 0, stores are dropped); every
//! sampler slot holds one linear sampler. Other user SGPRs are 0 and listed.
//! The device is chosen like the GPU tests (discrete first; `VISPOT_GPU`).
//! Hold the shared run lock (`flock .cache/run/run.lock`) while running.

use ash::vk;
use std::collections::BTreeMap;
use vispot_rdna2::abi;
use vispot_rdna2::accc::{Accc, BindingClass};
use vispot_rdna2::resources::Origin;
use vispot_rdna2::spirv::{EmitOptions, Emitted, emit, with_cs_trip_bound};
use vispot_rdna2::translator::frontend_from_accc;

const DATA_BYTES: u64 = 64 << 20;
const WINDOW_BYTES: u64 = 1 << 20;
const SAMPLER_WINDOW_BYTES: u64 = 64 << 10;
const STOP_NS: f64 = 100e6;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum Role {
    Table,
    Sampler,
    RootLo,
    RootHi,
}

fn parse_u(s: &str) -> u64 {
    let s = s.trim();
    s.strip_prefix("0x")
        .map(|h| u64::from_str_radix(h, 16))
        .unwrap_or_else(|| s.parse())
        .unwrap_or_else(|_| panic!("bad number {s}"))
}

struct Gpu {
    instance: ash::Instance,
    pdev: vk::PhysicalDevice,
    dev: ash::Device,
    queue: vk::Queue,
    qfam: u32,
    ftz32: bool,
    max_images: u32,
    ts_period: f64,
    name: String,
}

unsafe fn gpu() -> Gpu {
    unsafe {
        let entry = Box::leak(Box::new(ash::Entry::load().expect("Vulkan loader")));
        let app = vk::ApplicationInfo::default().api_version(vk::API_VERSION_1_3);
        let instance = entry
            .create_instance(
                &vk::InstanceCreateInfo::default().application_info(&app),
                None,
            )
            .expect("instance");
        let want = std::env::var("VISPOT_GPU").ok();
        let mut devs: Vec<(i32, vk::PhysicalDevice, String)> = instance
            .enumerate_physical_devices()
            .expect("devices")
            .into_iter()
            .map(|p| {
                let pr = instance.get_physical_device_properties(p);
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
                (rank, p, name)
            })
            .collect();
        devs.sort_by_key(|d| d.0);
        let (_, pdev, name) = devs.into_iter().next().expect("no Vulkan device");
        let qprops = instance.get_physical_device_queue_family_properties(pdev);
        let qfam = qprops
            .iter()
            .position(|q| {
                q.queue_flags.contains(vk::QueueFlags::COMPUTE) && q.timestamp_valid_bits > 0
            })
            .expect("compute queue with timestamps") as u32;
        let mut p12 = vk::PhysicalDeviceVulkan12Properties::default();
        let mut p2 = vk::PhysicalDeviceProperties2::default().push_next(&mut p12);
        instance.get_physical_device_properties2(pdev, &mut p2);
        let ts_period = p2.properties.limits.timestamp_period as f64;
        let ftz32 = p12.shader_denorm_flush_to_zero_float32 != 0;
        let max_images = p12
            .max_descriptor_set_update_after_bind_sampled_images
            .min(p12.max_descriptor_set_update_after_bind_storage_images / 2)
            .min(p12.max_per_stage_descriptor_update_after_bind_sampled_images)
            .min(p12.max_per_stage_descriptor_update_after_bind_storage_images / 2)
            .min((p12.max_per_stage_update_after_bind_resources - 1) / 3)
            .min(abi::BINDLESS_IMAGE_CAP);
        let prio = [1.0f32];
        let qci = [vk::DeviceQueueCreateInfo::default()
            .queue_family_index(qfam)
            .queue_priorities(&prio)];
        let mut f12 = vk::PhysicalDeviceVulkan12Features::default()
            .buffer_device_address(true)
            .descriptor_indexing(true)
            .runtime_descriptor_array(true)
            .descriptor_binding_partially_bound(true)
            .descriptor_binding_sampled_image_update_after_bind(true)
            .descriptor_binding_storage_image_update_after_bind(true)
            .descriptor_binding_update_unused_while_pending(true)
            .shader_sampled_image_array_non_uniform_indexing(true)
            .shader_storage_image_array_non_uniform_indexing(true)
            .vulkan_memory_model(true)
            .vulkan_memory_model_device_scope(true)
            .shader_float16(true)
            .shader_int8(true)
            .storage_buffer8_bit_access(true)
            .uniform_and_storage_buffer8_bit_access(true);
        let mut f11 = vk::PhysicalDeviceVulkan11Features::default()
            .storage_buffer16_bit_access(true)
            .uniform_and_storage_buffer16_bit_access(true);
        let mut f13 = vk::PhysicalDeviceVulkan13Features::default()
            .subgroup_size_control(true)
            .compute_full_subgroups(true)
            .maintenance4(true);
        let mut rob2 = vk::PhysicalDeviceRobustness2FeaturesEXT::default().null_descriptor(true);
        let core = vk::PhysicalDeviceFeatures::default()
            .shader_int64(true)
            .shader_int16(true)
            .shader_image_gather_extended(true)
            .shader_storage_image_read_without_format(true)
            .shader_storage_image_write_without_format(true);
        let exts = [ash::ext::robustness2::NAME.as_ptr()];
        let dci = vk::DeviceCreateInfo::default()
            .queue_create_infos(&qci)
            .enabled_extension_names(&exts)
            .enabled_features(&core)
            .push_next(&mut f11)
            .push_next(&mut f12)
            .push_next(&mut f13)
            .push_next(&mut rob2);
        let dev = instance.create_device(pdev, &dci, None).expect("device");
        let queue = dev.get_device_queue(qfam, 0);
        Gpu {
            instance,
            pdev,
            dev,
            queue,
            qfam,
            ftz32,
            max_images,
            ts_period,
            name,
        }
    }
}

struct Buf {
    buf: vk::Buffer,
    addr: u64,
    ptr: *mut u8,
}

impl Gpu {
    unsafe fn buffer(&self, size: u64, host: bool) -> Buf {
        unsafe {
            let d = &self.dev;
            let buf = d
                .create_buffer(
                    &vk::BufferCreateInfo::default().size(size).usage(
                        vk::BufferUsageFlags::STORAGE_BUFFER
                            | vk::BufferUsageFlags::SHADER_DEVICE_ADDRESS
                            | vk::BufferUsageFlags::TRANSFER_DST
                            | vk::BufferUsageFlags::TRANSFER_SRC,
                    ),
                    None,
                )
                .expect("buffer");
            let req = d.get_buffer_memory_requirements(buf);
            let want = if host {
                vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT
            } else {
                vk::MemoryPropertyFlags::DEVICE_LOCAL
            };
            let mp = self
                .instance
                .get_physical_device_memory_properties(self.pdev);
            let ty = (0..mp.memory_type_count)
                .find(|&i| {
                    req.memory_type_bits >> i & 1 != 0
                        && mp.memory_types[i as usize].property_flags.contains(want)
                })
                .expect("memory type");
            let mut fl = vk::MemoryAllocateFlagsInfo::default()
                .flags(vk::MemoryAllocateFlags::DEVICE_ADDRESS);
            let mem = d
                .allocate_memory(
                    &vk::MemoryAllocateInfo::default()
                        .allocation_size(req.size)
                        .memory_type_index(ty)
                        .push_next(&mut fl),
                    None,
                )
                .expect("memory");
            d.bind_buffer_memory(buf, mem, 0).expect("bind");
            let ptr = if host {
                d.map_memory(mem, 0, size, vk::MemoryMapFlags::empty())
                    .expect("map") as *mut u8
            } else {
                std::ptr::null_mut()
            };
            let addr =
                d.get_buffer_device_address(&vk::BufferDeviceAddressInfo::default().buffer(buf));
            Buf { buf, addr, ptr }
        }
    }
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let usage = "usage: dispatch_time <dump prefix> X,Y,Z [--bounds a,b,..] [--fill V] [--cb OFF=VAL,..] [--reps N]";
    let prefix = args.first().expect(usage).clone();
    let groups: Vec<u32> = args
        .get(1)
        .expect(usage)
        .split(',')
        .map(|v| parse_u(v) as u32)
        .collect();
    assert_eq!(groups.len(), 3, "{usage}");
    let mut bounds: Vec<u64> = vec![1 << 6, 1 << 8, 1 << 10, 1 << 12, 1 << 14];
    let mut fill = 0u32;
    let mut cb: Vec<(u32, u32)> = vec![];
    let mut reps = 5usize;
    let mut i = 2;
    while i < args.len() {
        let v = args.get(i + 1).expect(usage);
        match args[i].as_str() {
            "--bounds" => bounds = v.split(',').map(parse_u).collect(),
            "--fill" => fill = parse_u(v) as u32,
            "--cb" => {
                cb = v
                    .split(',')
                    .map(|kv| {
                        let (k, x) = kv.split_once('=').expect("--cb OFF=VAL");
                        (parse_u(k) as u32, parse_u(x) as u32)
                    })
                    .collect()
            }
            "--reps" => reps = parse_u(v) as usize,
            _ => panic!("{usage}"),
        }
        i += 2;
    }
    let rd =
        |p: &str| std::fs::read(format!("{prefix}-{p}.bin")).unwrap_or_else(|e| panic!("{p}: {e}"));
    let (hw, id, code, bind) = (rd("hw"), rd("id"), rd("code"), rd("bind"));

    unsafe {
        let g = gpu();
        let d = &g.dev;
        // User SGPR roles from the binding records and the resource analysis.
        let accc = Accc::from_parts(&hw, &id, &code, &bind).expect("parts");
        let n_user = accc.hw.rsrc2.user_sgpr as usize;
        let mut roles: BTreeMap<u8, Role> = BTreeMap::new();
        for b in accc.bindings.hw() {
            match b.class() {
                BindingClass::RootCbv => {
                    roles.insert(b.user_sgpr, Role::RootLo);
                    roles.insert(b.user_sgpr + 1, Role::RootHi);
                }
                BindingClass::SrvInTable | BindingClass::UavInTable => {
                    roles.entry(b.user_sgpr).or_insert(Role::Table);
                }
                _ => {}
            }
        }
        let fe = frontend_from_accc(accc).expect("frontend");
        for u in &fe.resources.uses {
            match u.origin {
                Origin::RootVa { user_sgpr, .. } => {
                    roles.insert(user_sgpr, Role::RootLo);
                    roles.insert(user_sgpr + 1, Role::RootHi);
                }
                Origin::Table { user_sgpr, .. } | Origin::DynamicTable { user_sgpr } => {
                    roles.entry(user_sgpr).or_insert(Role::Table);
                }
                _ => {}
            }
        }
        for f in &fe.resources.fetches {
            roles.entry(f.user_sgpr).or_insert(Role::Table);
        }
        if let Ok(st) = fe.resources.sampler_tables() {
            for s in st {
                roles.insert(s, Role::Sampler);
            }
        }
        let other: Vec<usize> = (0..n_user)
            .filter(|k| !roles.contains_key(&(*k as u8)))
            .collect();
        eprintln!(
            "{}: {} user SGPRs, roles {:?}, zero (unassigned) {:?}",
            g.name, n_user, roles, other
        );

        // Buffers.
        let data = g.buffer(DATA_BYTES, false);
        let window = g.buffer(WINDOW_BYTES, false);
        let swindow = g.buffer(SAMPLER_WINDOW_BYTES, false);
        let staging = g.buffer(WINDOW_BYTES, true);
        let vs = abi::raw_vsharp(data.addr, DATA_BYTES as u32);
        let words =
            std::slice::from_raw_parts_mut(staging.ptr as *mut u32, (WINDOW_BYTES / 4) as usize);
        for (k, w) in words.iter_mut().enumerate() {
            *w = if k % 8 < 4 { vs[k % 8] } else { 0 };
        }

        // Layout as vkexec.c, all image elements null, all samplers valid.
        let flags = vk::DescriptorBindingFlags::PARTIALLY_BOUND
            | vk::DescriptorBindingFlags::UPDATE_AFTER_BIND
            | vk::DescriptorBindingFlags::UPDATE_UNUSED_WHILE_PENDING;
        let bf = [flags; 3];
        let types = [
            vk::DescriptorType::SAMPLED_IMAGE,
            vk::DescriptorType::STORAGE_IMAGE,
            vk::DescriptorType::STORAGE_IMAGE,
        ];
        let b: Vec<_> = types
            .iter()
            .enumerate()
            .map(|(i, t)| {
                vk::DescriptorSetLayoutBinding::default()
                    .binding(i as u32)
                    .descriptor_type(*t)
                    .descriptor_count(g.max_images)
                    .stage_flags(vk::ShaderStageFlags::COMPUTE)
            })
            .collect();
        let mut bfi = vk::DescriptorSetLayoutBindingFlagsCreateInfo::default().binding_flags(&bf);
        let set0 = d
            .create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default()
                    .flags(vk::DescriptorSetLayoutCreateFlags::UPDATE_AFTER_BIND_POOL)
                    .bindings(&b)
                    .push_next(&mut bfi),
                None,
            )
            .expect("set 0");
        let sampler_set = |count: u32| {
            let b = [vk::DescriptorSetLayoutBinding::default()
                .binding(0)
                .descriptor_type(vk::DescriptorType::SAMPLER)
                .descriptor_count(count)
                .stage_flags(vk::ShaderStageFlags::COMPUTE)];
            d.create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default().bindings(&b),
                None,
            )
            .expect("sampler set")
        };
        let set1 = sampler_set(256);
        let set2 = sampler_set(abi::SAMPLER_HEAP_SLOTS);
        let pcr = [vk::PushConstantRange::default()
            .stage_flags(vk::ShaderStageFlags::COMPUTE)
            .size(abi::PC_SIZE)];
        let layout = d
            .create_pipeline_layout(
                &vk::PipelineLayoutCreateInfo::default()
                    .set_layouts(&[set0, set1, set2])
                    .push_constant_ranges(&pcr),
                None,
            )
            .expect("pipeline layout");
        let pool0 = d
            .create_descriptor_pool(
                &vk::DescriptorPoolCreateInfo::default()
                    .flags(vk::DescriptorPoolCreateFlags::UPDATE_AFTER_BIND)
                    .max_sets(1)
                    .pool_sizes(&[
                        vk::DescriptorPoolSize::default()
                            .ty(vk::DescriptorType::SAMPLED_IMAGE)
                            .descriptor_count(g.max_images),
                        vk::DescriptorPoolSize::default()
                            .ty(vk::DescriptorType::STORAGE_IMAGE)
                            .descriptor_count(2 * g.max_images),
                    ]),
                None,
            )
            .expect("pool 0");
        let pool1 = d
            .create_descriptor_pool(
                &vk::DescriptorPoolCreateInfo::default()
                    .max_sets(2)
                    .pool_sizes(&[vk::DescriptorPoolSize::default()
                        .ty(vk::DescriptorType::SAMPLER)
                        .descriptor_count(256 + abi::SAMPLER_HEAP_SLOTS)]),
                None,
            )
            .expect("pool 1");
        let ds0 = d
            .allocate_descriptor_sets(
                &vk::DescriptorSetAllocateInfo::default()
                    .descriptor_pool(pool0)
                    .set_layouts(&[set0]),
            )
            .expect("set 0")[0];
        let ds12 = d
            .allocate_descriptor_sets(
                &vk::DescriptorSetAllocateInfo::default()
                    .descriptor_pool(pool1)
                    .set_layouts(&[set1, set2]),
            )
            .expect("sets 1, 2");
        let nulls = vec![vk::DescriptorImageInfo::default(); g.max_images as usize];
        let writes: Vec<_> = types
            .iter()
            .enumerate()
            .map(|(k, t)| {
                vk::WriteDescriptorSet::default()
                    .dst_set(ds0)
                    .dst_binding(k as u32)
                    .descriptor_type(*t)
                    .image_info(&nulls)
            })
            .collect();
        d.update_descriptor_sets(&writes, &[]);
        let sampler = d
            .create_sampler(
                &vk::SamplerCreateInfo::default()
                    .mag_filter(vk::Filter::LINEAR)
                    .min_filter(vk::Filter::LINEAR)
                    .mipmap_mode(vk::SamplerMipmapMode::LINEAR)
                    .max_lod(vk::LOD_CLAMP_NONE),
                None,
            )
            .expect("sampler");
        let sinfo = vec![
            vk::DescriptorImageInfo::default().sampler(sampler);
            abi::SAMPLER_HEAP_SLOTS as usize
        ];
        let sw = [
            vk::WriteDescriptorSet::default()
                .dst_set(ds12[0])
                .dst_binding(0)
                .descriptor_type(vk::DescriptorType::SAMPLER)
                .image_info(&sinfo[..256]),
            vk::WriteDescriptorSet::default()
                .dst_set(ds12[1])
                .dst_binding(0)
                .descriptor_type(vk::DescriptorType::SAMPLER)
                .image_info(&sinfo),
        ];
        d.update_descriptor_sets(&sw, &[]);

        // Push constants.
        let mut pc = [0u8; abi::PC_SIZE as usize];
        for (&s, &r) in &roles {
            let v = match r {
                Role::Table | Role::Sampler => 0,
                Role::RootLo => data.addr as u32,
                Role::RootHi => (data.addr >> 32) as u32,
            };
            if (s as usize) < abi::MAX_USER_SGPRS {
                pc[s as usize * 4..][..4].copy_from_slice(&v.to_le_bytes());
            }
        }
        pc[abi::PC_TABLE_WINDOW as usize..][..8].copy_from_slice(&window.addr.to_le_bytes());
        pc[abi::PC_TABLE_BYTES as usize..][..4]
            .copy_from_slice(&(WINDOW_BYTES as u32).to_le_bytes());
        pc[abi::PC_SAMPLER_WINDOW as usize..][..8].copy_from_slice(&swindow.addr.to_le_bytes());
        pc[abi::PC_SAMPLER_BYTES as usize..][..4]
            .copy_from_slice(&(SAMPLER_WINDOW_BYTES as u32).to_le_bytes());

        let pool = d
            .create_command_pool(
                &vk::CommandPoolCreateInfo::default()
                    .queue_family_index(g.qfam)
                    .flags(vk::CommandPoolCreateFlags::RESET_COMMAND_BUFFER),
                None,
            )
            .expect("command pool");
        let cmd = d
            .allocate_command_buffers(
                &vk::CommandBufferAllocateInfo::default()
                    .command_pool(pool)
                    .command_buffer_count(1),
            )
            .expect("command buffer")[0];
        let qp = d
            .create_query_pool(
                &vk::QueryPoolCreateInfo::default()
                    .query_type(vk::QueryType::TIMESTAMP)
                    .query_count(2),
                None,
            )
            .expect("query pool");
        let fence = d
            .create_fence(&vk::FenceCreateInfo::default(), None)
            .expect("fence");
        let cbytes: Vec<u8> = {
            let mut v = vec![0u8; 4096];
            for (o, x) in &cb {
                v[*o as usize..][..4].copy_from_slice(&x.to_le_bytes());
            }
            v
        };
        let n_groups = groups.iter().map(|&x| x as u64).product::<u64>();
        println!(
            "{} groups {:?} fill {fill:#x} cb {:?}",
            prefix.rsplit('/').next().unwrap_or(&prefix),
            groups,
            cb
        );
        for &bound in &bounds {
            let m: Emitted = with_cs_trip_bound(bound, || {
                emit(
                    &fe,
                    EmitOptions {
                        ftz32: g.ftz32,
                        ..EmitOptions::default()
                    },
                )
            })
            .expect("emit");
            let sm = d
                .create_shader_module(&vk::ShaderModuleCreateInfo::default().code(&m.words), None)
                .expect("shader module");
            let mut rss = vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo::default()
                .required_subgroup_size(m.subgroup_size);
            let stage = vk::PipelineShaderStageCreateInfo::default()
                .stage(vk::ShaderStageFlags::COMPUTE)
                .module(sm)
                .name(c"main")
                .flags(vk::PipelineShaderStageCreateFlags::REQUIRE_FULL_SUBGROUPS)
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
                .expect("pipeline")[0];
            d.destroy_shader_module(sm, None);
            let mut times = vec![];
            let mut wall_max = 0f64;
            for _ in 0..reps {
                d.begin_command_buffer(cmd, &vk::CommandBufferBeginInfo::default())
                    .expect("begin");
                d.cmd_copy_buffer(
                    cmd,
                    staging.buf,
                    window.buf,
                    &[vk::BufferCopy::default().size(WINDOW_BYTES)],
                );
                d.cmd_fill_buffer(cmd, swindow.buf, 0, SAMPLER_WINDOW_BYTES, 0);
                d.cmd_fill_buffer(cmd, data.buf, 0, DATA_BYTES, fill);
                if !cb.is_empty() {
                    d.cmd_update_buffer(cmd, data.buf, 0, &cbytes);
                }
                let mb = [vk::MemoryBarrier::default()
                    .src_access_mask(vk::AccessFlags::TRANSFER_WRITE)
                    .dst_access_mask(vk::AccessFlags::SHADER_READ | vk::AccessFlags::SHADER_WRITE)];
                d.cmd_pipeline_barrier(
                    cmd,
                    vk::PipelineStageFlags::TRANSFER,
                    vk::PipelineStageFlags::COMPUTE_SHADER,
                    vk::DependencyFlags::empty(),
                    &mb,
                    &[],
                    &[],
                );
                d.cmd_reset_query_pool(cmd, qp, 0, 2);
                d.cmd_bind_pipeline(cmd, vk::PipelineBindPoint::COMPUTE, pipe);
                let sets = [ds0, ds12[0], ds12[1]];
                d.cmd_bind_descriptor_sets(
                    cmd,
                    vk::PipelineBindPoint::COMPUTE,
                    layout,
                    0,
                    &sets,
                    &[],
                );
                d.cmd_push_constants(cmd, layout, vk::ShaderStageFlags::COMPUTE, 0, &pc);
                d.cmd_write_timestamp(cmd, vk::PipelineStageFlags::TOP_OF_PIPE, qp, 0);
                d.cmd_dispatch(cmd, groups[0], groups[1], groups[2]);
                d.cmd_write_timestamp(cmd, vk::PipelineStageFlags::BOTTOM_OF_PIPE, qp, 1);
                d.end_command_buffer(cmd).expect("end");
                let cbs = [cmd];
                let t0 = std::time::Instant::now();
                d.queue_submit(
                    g.queue,
                    &[vk::SubmitInfo::default().command_buffers(&cbs)],
                    fence,
                )
                .expect("submit");
                if let Err(e) = d.wait_for_fences(&[fence], true, 20_000_000_000) {
                    println!("  bound {bound}: wait failed ({e:?}); stopping");
                    std::process::exit(2);
                }
                wall_max = wall_max.max(t0.elapsed().as_secs_f64() * 1e3);
                d.reset_fences(&[fence]).expect("reset fence");
                let mut ts = [0u64; 2];
                d.get_query_pool_results(
                    qp,
                    0,
                    &mut ts,
                    vk::QueryResultFlags::TYPE_64 | vk::QueryResultFlags::WAIT,
                )
                .expect("timestamps");
                times.push(ts[1].wrapping_sub(ts[0]) as f64 * g.ts_period);
            }
            d.destroy_pipeline(pipe, None);
            times.sort_by(|a, b| a.total_cmp(b));
            let med = times[times.len() / 2];
            println!(
                "  bound {bound:>9}: median {:>10.3} ms  (min {:.3}, max {:.3}, submit-to-fence max {:.3} ms; {} groups x {} invocations, wave{} lanes {})",
                med / 1e6,
                times[0] / 1e6,
                times[times.len() - 1] / 1e6,
                wall_max,
                n_groups,
                m.local_size[0] * m.local_size[1] * m.local_size[2],
                m.wave_size,
                m.lanes_per_invocation
            );
            if med > STOP_NS {
                println!("  stopping: dispatch over {} ms", STOP_NS / 1e6);
                break;
            }
        }
        d.device_wait_idle().ok();
    }
}
