//! GPU time of one translated compute dispatch with synthetic inputs, outside the title.
//!
//! `cargo run --release -p vispot-rdna2 --example dispatch_time -- <dump prefix> <X>x<Y>x<Z> [zero|small] [cpu] [runaway]`
//! (`cpu`: run only the interpreter gate; needs no GPU or run lock. `runaway`, 1x1x1 only:
//! accept a gate that stops on its instruction budget, to time how long the emitted loop bound
//! lets one runaway workgroup run; never while another GPU context may wait, see
//! `preempt_probe`.)
//!
//! The input is a native compute dump (`.cache/pso-dump/<id>-cs`, d3d12_xs `VISPOT_PSO_DUMP`).
//! Inputs follow the GPU differential test (tests/gpu.rs): every table SRV/UAV gets a 32 MiB
//! buffer (V# in the shadow heap) or a 64x64 image, every root CBV a 4 KiB buffer; `zero`
//! fills all of it with zeros, `small` gives CBs small values (1..5) and buffers random bytes.
//!
//! Safety gate: the whole grid first runs on the CPU interpreter over the same memory. Any
//! access outside the synthetic buffers (`BadAddress`), an unsupported op or a blown budget
//! stops the tool before the GPU sees the module, because an unmapped device load stalls an
//! NVIDIA context (Xid 109). Modules with non-2D image types are refused for the same reason
//! (their descriptor arrays alias the 2D views here). Hold the shared run lock while running.
//!
//! Prints the interpreter's executed wave-instructions and the GPU time (timestamp queries)
//! of one workgroup and of the full grid.

use ash::vk;
use vispot_rdna2::abi;
use vispot_rdna2::accc::{Accc, BindingClass};
use vispot_rdna2::interp::{self, Dispatch, Image, Images, Memory};
use vispot_rdna2::spirv::{EmitOptions, Emitted, emit};

const IMG: u32 = 64;
const BUF_BYTES: usize = 32 << 20;
const CB_BYTES: usize = 4096;
const HEAP_SLOTS: u32 = 64;
const UAV_TABLE: u32 = 0;
const SRV_TABLE: u32 = 32 * abi::SLOT_BYTES;
const BUDGET: u64 = 200_000_000;
/// Gate budget in `runaway` mode (the gate is expected to stop on it).
const RUNAWAY_BUDGET: u64 = 10_000_000;

struct Rng(u64);
impl Rng {
    fn next(&mut self) -> u32 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        (self.0 >> 16) as u32
    }
}

/// Synthetic buffer: heap slot holding its V#, or the user SGPR pair holding its address.
struct Buf {
    slot: Option<u32>,
    user: Option<u8>,
    data: Vec<u8>,
}

fn non_2d_images(words: &[u32]) -> bool {
    let mut i = 5;
    while i < words.len() {
        let (n, op) = ((words[i] >> 16) as usize, words[i] & 0xffff);
        if n == 0 {
            break;
        }
        // OpTypeImage result sampled-type Dim Depth Arrayed MS Sampled Format
        if op == 25 && (words[i + 3] != 1 || words[i + 5] != 0) {
            return true;
        }
        i += n;
    }
    false
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let (Some(prefix), Some(grid)) = (args.first(), args.get(1)) else {
        panic!("usage: dispatch_time <dump prefix> <X>x<Y>x<Z> [zero|small]");
    };
    let small = args.get(2).is_some_and(|m| m == "small");
    let g: Vec<u32> = grid.split('x').map(|v| v.parse().expect("grid")).collect();
    let groups = [g[0], g[1], g[2]];
    let rd = |p: &str| std::fs::read(format!("{prefix}-{p}.bin")).expect("read part");
    let (hw, id, code, bind) = (rd("hw"), rd("id"), rd("code"), rd("bind"));
    let accc = Accc::from_parts(&hw, &id, &code, &bind).expect("parts");
    let fe = vispot_rdna2::translator::frontend_from_accc(accc).expect("frontend");

    // Synthetic inputs (tests/gpu.rs `setup`).
    let mut rng = Rng(0x5eed);
    let mut bufs: Vec<Buf> = vec![];
    let mut user = [0u32; 16];
    let mut image_slots = vec![];
    for b in fe.accc.bindings.hw() {
        match b.class() {
            BindingClass::SrvInTable | BindingClass::UavInTable => {
                let table = if b.class() == BindingClass::UavInTable {
                    UAV_TABLE
                } else {
                    SRV_TABLE
                };
                user[b.user_sgpr as usize] = table;
                let slot = table / abi::SLOT_BYTES + b.table_dword_offset / 8;
                if b.dimension == 4 {
                    image_slots.push(slot);
                } else {
                    let data = if small {
                        (0..BUF_BYTES).map(|_| rng.next() as u8).collect()
                    } else {
                        vec![0; BUF_BYTES]
                    };
                    bufs.push(Buf {
                        slot: Some(slot),
                        user: None,
                        data,
                    });
                }
            }
            BindingClass::RootCbv => {
                let data = (0..CB_BYTES / 4)
                    .flat_map(|k| (if small { (k % 5 + 1) as u32 } else { 0 }).to_le_bytes())
                    .collect();
                bufs.push(Buf {
                    slot: None,
                    user: Some(b.user_sgpr),
                    data,
                });
            }
            _ => {}
        }
    }
    let image = Image {
        width: IMG,
        height: IMG,
        float: vec![[0.25; 4]; (IMG * IMG) as usize],
        uint: vec![if small { 3 } else { 0 }; (IMG * IMG) as usize],
    };
    // Lays out the heap and user SGPRs for buffer addresses `addrs`.
    let runaway = args.iter().any(|a| a == "runaway");
    let budget = if runaway { RUNAWAY_BUDGET } else { BUDGET };
    let finalize = |addrs: &[u64], heap_addr: u64| {
        let mut heap = vec![0u8; (HEAP_SLOTS * abi::SLOT_BYTES) as usize];
        let mut u = user;
        for (b, &a) in bufs.iter().zip(addrs) {
            if let Some(slot) = b.slot {
                let at = (slot * abi::SLOT_BYTES) as usize;
                for (j, w) in abi::raw_vsharp(a, b.data.len() as u32).iter().enumerate() {
                    heap[at + 4 * j..at + 4 * j + 4].copy_from_slice(&w.to_le_bytes());
                }
            }
            if let Some(s) = b.user {
                u[s as usize] = a as u32;
                u[s as usize + 1] = (a >> 32) as u32;
            }
        }
        (
            heap,
            Dispatch {
                user_sgprs: u,
                table_window: heap_addr,
                groups,
                budget,
                ftz32: false,
            },
        )
    };

    // CPU gate over the whole grid.
    let mut mem = Memory::default();
    let addrs: Vec<u64> = (0..bufs.len())
        .map(|k| 0x10_0000_0000 + k as u64 * 0x1_0000_0000)
        .collect();
    for (b, &a) in bufs.iter().zip(&addrs) {
        mem.regions.push((a, b.data.clone()));
    }
    let heap_addr = 0x7f_0000_0000;
    let (heap, mut d) = finalize(&addrs, heap_addr);
    mem.regions.push((heap_addr, heap));
    let mut imgs = Images::default();
    for &s in &image_slots {
        imgs.by_slot.insert(s, image.clone());
    }
    let t0 = std::time::Instant::now();
    let one = {
        d.groups = [1, 1, 1];
        interp::run(&fe, &mut mem.clone(), &mut imgs.clone(), &d)
    };
    d.groups = groups;
    let full = interp::run(&fe, &mut mem, &mut imgs, &d);
    // `runaway` (one workgroup only): accept a gate that stops on its instruction budget, to
    // time how long the emitted loop bound lets a runaway workgroup run. Only the budget is
    // excused; any bad address still stops the tool. Never with a competing GPU context: a
    // workgroup that runs for seconds blocks context switches (Xid 109).
    assert!(
        !runaway || groups == [1, 1, 1],
        "runaway mode times a single workgroup"
    );
    let (one, full) = match (one, full) {
        (Ok(a), Ok(b)) => (a, b),
        (Err(interp::InterpError::Budget), Err(interp::InterpError::Budget)) if runaway => {
            let s = interp::Stats {
                executed: budget,
                covered: 0,
                total: fe.insts.len(),
            };
            (s, s)
        }
        (a, b) => {
            println!("{prefix}: CPU gate failed (not run on the GPU): one group {a:?}, grid {b:?}");
            return;
        }
    };
    println!(
        "{prefix} {grid} {}: CPU: one group {} wave-instructions, grid {} ({} of {} static covered) in {:.1} s",
        if small { "small" } else { "zero" },
        one.executed,
        full.executed,
        full.covered,
        full.total,
        t0.elapsed().as_secs_f64()
    );

    if args.iter().any(|a| a == "cpu") {
        return;
    }
    let ok = unsafe { gpu(&fe.accc, &fe, &bufs, &image_slots, &finalize, groups) };
    if let Err(e) = ok {
        println!("GPU: {e}");
    }
}

type Finalize<'a> = dyn Fn(&[u64], u64) -> (Vec<u8>, Dispatch) + 'a;

unsafe fn gpu(
    _accc: &Accc,
    fe: &vispot_rdna2::translator::Frontend,
    bufs: &[Buf],
    image_slots: &[u32],
    finalize: &Finalize,
    groups: [u32; 3],
) -> Result<(), String> {
    unsafe {
        let entry = ash::Entry::load().map_err(|e| e.to_string())?;
        let app = vk::ApplicationInfo::default().api_version(vk::API_VERSION_1_3);
        let instance = entry
            .create_instance(
                &vk::InstanceCreateInfo::default().application_info(&app),
                None,
            )
            .map_err(|e| e.to_string())?;
        let want = std::env::var("VISPOT_GPU").ok();
        let mut devs: Vec<(i32, vk::PhysicalDevice, String)> = instance
            .enumerate_physical_devices()
            .map_err(|e| e.to_string())?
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
        let (_, pdev, name) = devs.into_iter().next().ok_or("no device")?;
        let props = instance.get_physical_device_properties(pdev);
        let qfam = instance
            .get_physical_device_queue_family_properties(pdev)
            .iter()
            .position(|q| {
                q.queue_flags.contains(vk::QueueFlags::COMPUTE) && q.timestamp_valid_bits > 0
            })
            .ok_or("no compute queue with timestamps")? as u32;
        let mut fc = vk::PhysicalDeviceFloatControlsProperties::default();
        let mut p2 = vk::PhysicalDeviceProperties2::default().push_next(&mut fc);
        instance.get_physical_device_properties2(pdev, &mut p2);
        let ftz32 = fc.shader_denorm_flush_to_zero_float32 == vk::TRUE;
        let m: Emitted = emit(
            fe,
            EmitOptions {
                ftz32,
                ..EmitOptions::default()
            },
        )
        .map_err(|e| e.to_string())?;
        if non_2d_images(&m.words) {
            return Err("module declares non-2D image types: not run".into());
        }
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
            .shader_storage_image_array_non_uniform_indexing(true)
            .vulkan_memory_model(true)
            .shader_float16(true)
            .shader_int8(true);
        let mut f13 = vk::PhysicalDeviceVulkan13Features::default()
            .subgroup_size_control(true)
            .compute_full_subgroups(true);
        let core = vk::PhysicalDeviceFeatures::default()
            .shader_int64(true)
            .shader_int16(true)
            .shader_image_gather_extended(true)
            .shader_storage_image_read_without_format(true)
            .shader_storage_image_write_without_format(true);
        let dci = vk::DeviceCreateInfo::default()
            .queue_create_infos(&qci)
            .enabled_features(&core)
            .push_next(&mut f12)
            .push_next(&mut f13);
        let d = instance
            .create_device(pdev, &dci, None)
            .map_err(|e| e.to_string())?;
        let queue = d.get_device_queue(qfam, 0);
        let mp = instance.get_physical_device_memory_properties(pdev);
        let mem_type = |bits: u32, f: vk::MemoryPropertyFlags| {
            (0..mp.memory_type_count)
                .find(|&k| {
                    bits >> k & 1 != 0 && mp.memory_types[k as usize].property_flags.contains(f)
                })
                .expect("memory type")
        };
        let buffer = |size: usize, usage: vk::BufferUsageFlags| {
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
            let mm = d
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
            d.bind_buffer_memory(b, mm, 0).unwrap();
            let p = d
                .map_memory(mm, 0, vk::WHOLE_SIZE, vk::MemoryMapFlags::empty())
                .unwrap() as *mut u8;
            let a = d.get_buffer_device_address(&vk::BufferDeviceAddressInfo::default().buffer(b));
            (b, mm, a, p)
        };
        let mut addrs = vec![];
        let mut live = vec![];
        for b in bufs {
            let (vb, mm, a, p) = buffer(b.data.len(), vk::BufferUsageFlags::empty());
            std::ptr::copy_nonoverlapping(b.data.as_ptr(), p, b.data.len());
            addrs.push(a);
            live.push((vb, mm));
        }
        let heap_bytes = (HEAP_SLOTS * abi::SLOT_BYTES) as usize;
        let (hb, hm, haddr, hp) = buffer(heap_bytes, vk::BufferUsageFlags::empty());
        live.push((hb, hm));
        let (heap, disp) = finalize(&addrs, haddr);
        std::ptr::copy_nonoverlapping(heap.as_ptr(), hp, heap.len());
        // A sampler window of zeros (slot 0) for programs that read S# through it.
        let (sb, sm_, saddr, _) = buffer(4096, vk::BufferUsageFlags::empty());
        live.push((sb, sm_));

        // One float and one uint image, in every array element the heap can name.
        let cpool = d
            .create_command_pool(
                &vk::CommandPoolCreateInfo::default().queue_family_index(qfam),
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
        let mut views = vec![];
        let range = vk::ImageSubresourceRange::default()
            .aspect_mask(vk::ImageAspectFlags::COLOR)
            .level_count(1)
            .layer_count(1);
        let mut barriers = vec![];
        let mut images = vec![];
        for fmt in [vk::Format::R32G32B32A32_SFLOAT, vk::Format::R32_UINT] {
            let im = d
                .create_image(
                    &vk::ImageCreateInfo::default()
                        .image_type(vk::ImageType::TYPE_2D)
                        .format(fmt)
                        .extent(vk::Extent3D {
                            width: IMG,
                            height: IMG,
                            depth: 1,
                        })
                        .mip_levels(1)
                        .array_layers(1)
                        .samples(vk::SampleCountFlags::TYPE_1)
                        .usage(vk::ImageUsageFlags::STORAGE | vk::ImageUsageFlags::SAMPLED),
                    None,
                )
                .unwrap();
            let req = d.get_image_memory_requirements(im);
            let mem = d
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
            d.bind_image_memory(im, mem, 0).unwrap();
            barriers.push(
                vk::ImageMemoryBarrier::default()
                    .image(im)
                    .subresource_range(range)
                    .old_layout(vk::ImageLayout::UNDEFINED)
                    .new_layout(vk::ImageLayout::GENERAL)
                    .dst_access_mask(vk::AccessFlags::SHADER_READ | vk::AccessFlags::SHADER_WRITE),
            );
            views.push(
                d.create_image_view(
                    &vk::ImageViewCreateInfo::default()
                        .image(im)
                        .view_type(vk::ImageViewType::TYPE_2D)
                        .format(fmt)
                        .subresource_range(range),
                    None,
                )
                .unwrap(),
            );
            images.push((im, mem));
        }
        let _ = image_slots;

        // Layout as d3d12_xs: set 0 bindless images, set 1 static samplers, set 2 sampler heap.
        let n = HEAP_SLOTS;
        let lb: Vec<_> = [
            vk::DescriptorType::SAMPLED_IMAGE,
            vk::DescriptorType::STORAGE_IMAGE,
            vk::DescriptorType::STORAGE_IMAGE,
        ]
        .iter()
        .enumerate()
        .map(|(b, &t)| {
            vk::DescriptorSetLayoutBinding::default()
                .binding(b as u32)
                .descriptor_type(t)
                .descriptor_count(n)
                .stage_flags(vk::ShaderStageFlags::COMPUTE)
        })
        .collect();
        let bflags = [vk::DescriptorBindingFlags::PARTIALLY_BOUND; 3];
        let mut fi =
            vk::DescriptorSetLayoutBindingFlagsCreateInfo::default().binding_flags(&bflags);
        let dsl0 = d
            .create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default()
                    .bindings(&lb)
                    .push_next(&mut fi),
                None,
            )
            .unwrap();
        let nsamp = m.samplers.len().max(1) as u32;
        let sampler_layout = |count: u32| {
            let b = [vk::DescriptorSetLayoutBinding::default()
                .binding(0)
                .descriptor_type(vk::DescriptorType::SAMPLER)
                .descriptor_count(count)
                .stage_flags(vk::ShaderStageFlags::COMPUTE)];
            d.create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default().bindings(&b),
                None,
            )
            .unwrap()
        };
        let dsl1 = sampler_layout(nsamp);
        let dsl2 = sampler_layout(abi::SAMPLER_HEAP_SLOTS);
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
                descriptor_count: nsamp + abi::SAMPLER_HEAP_SLOTS,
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
        for (b, t, v) in [
            (
                abi::BINDING_SAMPLED,
                vk::DescriptorType::SAMPLED_IMAGE,
                views[0],
            ),
            (
                abi::BINDING_STORAGE,
                vk::DescriptorType::STORAGE_IMAGE,
                views[0],
            ),
            (
                abi::BINDING_STORAGE_U32,
                vk::DescriptorType::STORAGE_IMAGE,
                views[1],
            ),
        ] {
            let info: Vec<_> = (0..n)
                .map(|_| {
                    vk::DescriptorImageInfo::default()
                        .image_view(v)
                        .image_layout(vk::ImageLayout::GENERAL)
                })
                .collect();
            d.update_descriptor_sets(
                &[vk::WriteDescriptorSet::default()
                    .dst_set(sets[0])
                    .dst_binding(b)
                    .descriptor_type(t)
                    .image_info(&info)],
                &[],
            );
        }
        let sampler = d
            .create_sampler(&vk::SamplerCreateInfo::default().max_lod(0.0), None)
            .unwrap();
        for (set, count) in [(sets[1], nsamp), (sets[2], abi::SAMPLER_HEAP_SLOTS)] {
            let info: Vec<_> = (0..count)
                .map(|_| vk::DescriptorImageInfo::default().sampler(sampler))
                .collect();
            d.update_descriptor_sets(
                &[vk::WriteDescriptorSet::default()
                    .dst_set(set)
                    .dst_binding(0)
                    .descriptor_type(vk::DescriptorType::SAMPLER)
                    .image_info(&info)],
                &[],
            );
        }

        let sm = d
            .create_shader_module(&vk::ShaderModuleCreateInfo::default().code(&m.words), None)
            .map_err(|e| format!("{e:?}"))?;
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
            .map_err(|e| format!("pipeline: {:?}", e.1))?[0];
        let qp = d
            .create_query_pool(
                &vk::QueryPoolCreateInfo::default()
                    .query_type(vk::QueryType::TIMESTAMP)
                    .query_count(4),
                None,
            )
            .unwrap();

        let mut pc = [0u8; abi::PC_SIZE as usize];
        for (k, v) in disp.user_sgprs.iter().enumerate() {
            pc[4 * k..4 * k + 4].copy_from_slice(&v.to_le_bytes());
        }
        pc[abi::PC_TABLE_WINDOW as usize..][..8].copy_from_slice(&haddr.to_le_bytes());
        pc[abi::PC_SAMPLER_WINDOW as usize..][..8].copy_from_slice(&saddr.to_le_bytes());
        pc[abi::PC_SAMPLER_BYTES as usize..][..4].copy_from_slice(&4096u32.to_le_bytes());

        d.begin_command_buffer(cb, &vk::CommandBufferBeginInfo::default())
            .unwrap();
        d.cmd_reset_query_pool(cb, qp, 0, 4);
        d.cmd_pipeline_barrier(
            cb,
            vk::PipelineStageFlags::TOP_OF_PIPE,
            vk::PipelineStageFlags::COMPUTE_SHADER,
            vk::DependencyFlags::empty(),
            &[],
            &[],
            &barriers,
        );
        d.cmd_bind_pipeline(cb, vk::PipelineBindPoint::COMPUTE, pipe);
        d.cmd_bind_descriptor_sets(cb, vk::PipelineBindPoint::COMPUTE, layout, 0, &sets, &[]);
        d.cmd_push_constants(cb, layout, vk::ShaderStageFlags::COMPUTE, 0, &pc);
        let mb = vk::MemoryBarrier::default()
            .src_access_mask(vk::AccessFlags::SHADER_WRITE)
            .dst_access_mask(vk::AccessFlags::SHADER_READ | vk::AccessFlags::SHADER_WRITE);
        for (q, g) in [(0, [1, 1, 1]), (2, groups)] {
            d.cmd_write_timestamp(cb, vk::PipelineStageFlags::COMPUTE_SHADER, qp, q);
            d.cmd_dispatch(cb, g[0], g[1], g[2]);
            d.cmd_write_timestamp(cb, vk::PipelineStageFlags::COMPUTE_SHADER, qp, q + 1);
            d.cmd_pipeline_barrier(
                cb,
                vk::PipelineStageFlags::COMPUTE_SHADER,
                vk::PipelineStageFlags::COMPUTE_SHADER,
                vk::DependencyFlags::empty(),
                &[mb],
                &[],
                &[],
            );
        }
        d.end_command_buffer(cb).unwrap();
        let fence = d
            .create_fence(&vk::FenceCreateInfo::default(), None)
            .unwrap();
        d.queue_submit(
            queue,
            &[vk::SubmitInfo::default().command_buffers(&[cb])],
            fence,
        )
        .map_err(|e| format!("{e:?}"))?;
        d.wait_for_fences(&[fence], true, 20_000_000_000)
            .map_err(|e| format!("GPU timeout/fault: {e:?}"))?;
        let mut ts = [0u64; 4];
        d.get_query_pool_results(
            qp,
            0,
            &mut ts,
            vk::QueryResultFlags::TYPE_64 | vk::QueryResultFlags::WAIT,
        )
        .map_err(|e| format!("{e:?}"))?;
        let ms = |a: u64, b: u64| {
            (b.wrapping_sub(a)) as f64 * props.limits.timestamp_period as f64 / 1e6
        };
        println!(
            "GPU {name}: local {:?} (wave{}), one group {:.3} ms, grid {:?} {:.3} ms",
            m.local_size,
            m.wave_size,
            ms(ts[0], ts[1]),
            groups,
            ms(ts[2], ts[3])
        );
        d.device_wait_idle().ok();
        d.destroy_fence(fence, None);
        d.destroy_query_pool(qp, None);
        d.destroy_pipeline(pipe, None);
        d.destroy_pipeline_layout(layout, None);
        d.destroy_shader_module(sm, None);
        d.destroy_sampler(sampler, None);
        d.destroy_descriptor_pool(pool, None);
        for l in [dsl0, dsl1, dsl2] {
            d.destroy_descriptor_set_layout(l, None);
        }
        for v in views {
            d.destroy_image_view(v, None);
        }
        for (im, mem) in images {
            d.destroy_image(im, None);
            d.free_memory(mem, None);
        }
        for (b, mm) in live {
            d.destroy_buffer(b, None);
            d.free_memory(mm, None);
        }
        d.destroy_command_pool(cpool, None);
        d.destroy_device(None);
        instance.destroy_instance(None);
        Ok(())
    }
}
