//! GPU(SPIR-V) vs CPU(RDNA2 interpreter) differential test on the FidelityFX
//! ACCC shaders. Headless Vulkan 1.3 compute via ash; the physical device is
//! chosen dynamically (discrete first; `VISPOT_GPU=<name substring>` overrides).
//! Skipped when the game files or a capable Vulkan device are missing.
//!
//! Run: `cargo test -p vispot-rdna2 --test gpu -- --ignored --nocapture`
//! (optionally `VISPOT_RDNA2_SHADERS=0,2,27` to restrict).

use ash::vk;
use std::collections::BTreeMap;
use vispot_rdna2::abi::{self, SamplerDesc};
use vispot_rdna2::accc::BindingClass;
use vispot_rdna2::corpus;
use vispot_rdna2::interp::{self, Dispatch, Image, Images, Memory};
use vispot_rdna2::resources::{Access, Role};
use vispot_rdna2::spirv::{EmitOptions, Emitted, emit};
use vispot_rdna2::translator::Frontend;

const IMG_W: u32 = 64;
const IMG_H: u32 = 64;
const BUF_BYTES: usize = 32 << 20;
const CB_BYTES: usize = 4096;
const HEAP_SLOTS: u32 = 64;
const UAV_TABLE: u32 = 0;
const SRV_TABLE: u32 = 32 * abi::SLOT_BYTES;

struct Rng(u64);
impl Rng {
    fn next(&mut self) -> u32 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        (self.0 >> 16) as u32
    }
}

#[derive(Clone)]
enum Res {
    Buffer {
        slot: Option<u32>,
        user: Option<u8>,
        data: Vec<u8>,
    },
    Image {
        slot: u32,
        uint: bool,
        img: Image,
    },
}

/// Synthetic inputs for one shader (identical for CPU and GPU).
struct Setup {
    res: Vec<Res>,
    heap: Vec<u8>,
    user: [u32; 16],
    groups: [u32; 3],
}

fn setup(fe: &Frontend, seed: u64, cb_mode: u32) -> Setup {
    let mut rng = Rng(seed | 1);
    let mut res = vec![];
    let mut user = [0u32; 16];
    let images_atomic: std::collections::HashSet<(u32, u32)> = fe
        .resources
        .uses
        .iter()
        .filter(|u| u.access == Access::Atomic && u.op.starts_with("image"))
        .filter_map(|u| {
            u.binding
                .map(|b| (b.user_sgpr as u32, b.table_dword_offset))
        })
        .collect();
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
                    let uint = images_atomic.contains(&(b.user_sgpr as u32, b.table_dword_offset));
                    let n = (IMG_W * IMG_H) as usize;
                    let img = Image {
                        width: IMG_W,
                        height: IMG_H,
                        float: (0..n)
                            .map(|_| [0; 4].map(|_: u8| (rng.next() % 1024) as f32 / 1024.0))
                            .collect(),
                        uint: (0..n).map(|_| rng.next() % 1000).collect(),
                    };
                    res.push(Res::Image { slot, uint, img });
                } else {
                    let data: Vec<u8> = (0..BUF_BYTES).map(|_| rng.next() as u8).collect();
                    res.push(Res::Buffer {
                        slot: Some(slot),
                        user: None,
                        data,
                    });
                }
            }
            BindingClass::RootCbv => {
                // Constant buffers drive loop bounds and addressing: small values.
                let data: Vec<u8> = (0..CB_BYTES / 4)
                    .flat_map(|k| {
                        let v: u32 = match cb_mode {
                            0 => (k % 5 + 1) as u32,
                            1 => 0,
                            3 => 64 + (k % 3) as u32 * 64,
                            _ => (rng.next() % 4) + 1,
                        };
                        v.to_le_bytes()
                    })
                    .collect();
                res.push(Res::Buffer {
                    slot: None,
                    user: Some(b.user_sgpr),
                    data,
                });
            }
            _ => {}
        }
    }
    Setup {
        res,
        heap: vec![0; (HEAP_SLOTS * abi::SLOT_BYTES) as usize],
        user,
        groups: [2, 1, 1],
    }
}

/// Lays out device addresses: `addrs[k]` for buffer resource k, heap at `heap_addr`.
fn finalize(s: &mut Setup, addrs: &[u64], heap_addr: u64) -> (Dispatch, u64) {
    let mut user = s.user;
    let mut root_sizes = [0u32; abi::ROOT_SIZE_SLOTS];
    for (k, r) in s.res.iter().enumerate() {
        if let Res::Buffer {
            slot,
            user: u,
            data,
        } = r
        {
            if let Some(slot) = slot {
                let v = abi::raw_vsharp(addrs[k], data.len() as u32);
                let at = (*slot * abi::SLOT_BYTES) as usize;
                for (j, w) in v.iter().enumerate() {
                    s.heap[at + 4 * j..at + 4 * j + 4].copy_from_slice(&w.to_le_bytes());
                }
            }
            if let Some(u) = u {
                user[*u as usize] = addrs[k] as u32;
                user[*u as usize + 1] = (addrs[k] >> 32) as u32;
                root_sizes[*u as usize / 2] = data.len() as u32;
            }
        }
    }
    (
        Dispatch {
            user_sgprs: user,
            root_sizes,
            table_window: heap_addr,
            // The GPU side pushes this same value as `PC_TABLE_BYTES`.
            table_bytes: s.heap.len() as u32,
            sampler_window: 0,
            sampler_bytes: 0,
            sampler_heap: vec![],
            groups: s.groups,
            budget: 40_000_000,
            ftz32: true,
        },
        heap_addr,
    )
}

type CpuOut = (Vec<Vec<u8>>, BTreeMap<u32, Image>, interp::Stats);

fn run_cpu(fe: &Frontend, s: &Setup, ftz32: bool) -> Result<CpuOut, interp::InterpError> {
    let mut mem = Memory::default();
    let mut addrs = vec![0u64; s.res.len()];
    for (k, r) in s.res.iter().enumerate() {
        if let Res::Buffer { data, .. } = r {
            addrs[k] = 0x10_0000_0000 + (k as u64) * 0x1_0000_0000;
            mem.regions.push((addrs[k], data.clone()));
        }
    }
    let heap_addr = 0x7f_0000_0000;
    let mut s2 = Setup {
        res: s.res.clone(),
        heap: s.heap.clone(),
        user: s.user,
        groups: s.groups,
    };
    let (mut d, _) = finalize(&mut s2, &addrs, heap_addr);
    d.ftz32 = ftz32;
    mem.regions.push((heap_addr, s2.heap.clone()));
    let mut imgs = Images::default();
    for r in &s.res {
        if let Res::Image { slot, img, .. } = r {
            imgs.by_slot.insert(*slot, img.clone());
        }
    }
    let n = interp::run(fe, &mut mem, &mut imgs, &d)?;
    let mut bufs = vec![];
    let mut it = mem.regions.into_iter();
    for r in &s.res {
        if let Res::Buffer { .. } = r {
            bufs.push(it.next().unwrap().1);
        }
    }
    Ok((bufs, imgs.by_slot.into_iter().collect(), n))
}

// ------------------------------------------------------------------ Vulkan
struct Gpu {
    _entry: ash::Entry,
    instance: ash::Instance,
    dev: ash::Device,
    pdev: vk::PhysicalDevice,
    queue: vk::Queue,
    qfam: u32,
    name: String,
    ftz32: bool,
    mem_props: vk::PhysicalDeviceMemoryProperties,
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
                .filter(|d| {
                    instance.get_physical_device_properties(d.1).api_version >= vk::API_VERSION_1_3
                })
                .collect();
            devs.sort_by_key(|d| d.0);
            let (_, pdev, name) = devs.into_iter().next()?;
            let qfam = instance
                .get_physical_device_queue_family_properties(pdev)
                .iter()
                .position(|q| q.queue_flags.contains(vk::QueueFlags::COMPUTE))?
                as u32;
            let mut fc = vk::PhysicalDeviceFloatControlsProperties::default();
            let mut sp = vk::PhysicalDeviceSubgroupSizeControlProperties::default();
            let mut p2 = vk::PhysicalDeviceProperties2::default()
                .push_next(&mut fc)
                .push_next(&mut sp);
            instance.get_physical_device_properties2(pdev, &mut p2);
            if sp.min_subgroup_size > 32 || sp.max_subgroup_size < 32 {
                return None;
            }
            let ftz32 = fc.shader_denorm_flush_to_zero_float32 == vk::TRUE;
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
            let mem_props = instance.get_physical_device_memory_properties(pdev);
            Some(Gpu {
                _entry: entry,
                instance,
                dev,
                pdev,
                queue,
                qfam,
                name,
                ftz32,
                mem_props,
            })
        }
    }

    fn mem_type(&self, bits: u32, flags: vk::MemoryPropertyFlags) -> u32 {
        (0..self.mem_props.memory_type_count)
            .find(|&k| {
                bits >> k & 1 != 0
                    && self.mem_props.memory_types[k as usize]
                        .property_flags
                        .contains(flags)
            })
            .expect("memory type")
    }

    unsafe fn buffer(
        &self,
        size: usize,
        usage: vk::BufferUsageFlags,
    ) -> (vk::Buffer, vk::DeviceMemory, u64, *mut u8) {
        unsafe {
            let b = self
                .dev
                .create_buffer(
                    &vk::BufferCreateInfo::default().size(size as u64).usage(
                        usage
                            | vk::BufferUsageFlags::SHADER_DEVICE_ADDRESS
                            | vk::BufferUsageFlags::STORAGE_BUFFER,
                    ),
                    None,
                )
                .unwrap();
            let req = self.dev.get_buffer_memory_requirements(b);
            let mut flags = vk::MemoryAllocateFlagsInfo::default()
                .flags(vk::MemoryAllocateFlags::DEVICE_ADDRESS);
            let ai = vk::MemoryAllocateInfo::default()
                .allocation_size(req.size)
                .memory_type_index(self.mem_type(
                    req.memory_type_bits,
                    vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT,
                ))
                .push_next(&mut flags);
            let m = self.dev.allocate_memory(&ai, None).unwrap();
            self.dev.bind_buffer_memory(b, m, 0).unwrap();
            let p = self
                .dev
                .map_memory(m, 0, vk::WHOLE_SIZE, vk::MemoryMapFlags::empty())
                .unwrap() as *mut u8;
            let addr = self
                .dev
                .get_buffer_device_address(&vk::BufferDeviceAddressInfo::default().buffer(b));
            (b, m, addr, p)
        }
    }
}

struct GpuOut {
    bufs: Vec<Vec<u8>>,
    imgs: BTreeMap<u32, Image>,
}

unsafe fn run_gpu(g: &Gpu, m: &Emitted, s: &Setup) -> Result<GpuOut, String> {
    unsafe {
        let d = &g.dev;
        let mut addrs = vec![0u64; s.res.len()];
        let mut bufs = vec![];
        for (k, r) in s.res.iter().enumerate() {
            if let Res::Buffer { data, .. } = r {
                let (b, mm, a, p) = g.buffer(data.len(), vk::BufferUsageFlags::empty());
                std::ptr::copy_nonoverlapping(data.as_ptr(), p, data.len());
                addrs[k] = a;
                bufs.push((k, b, mm, p, data.len()));
            }
        }
        let (hb, hm, haddr, hp) = g.buffer(s.heap.len(), vk::BufferUsageFlags::empty());
        let mut s2 = Setup {
            res: s.res.clone(),
            heap: s.heap.clone(),
            user: s.user,
            groups: s.groups,
        };
        let (disp, _) = finalize(&mut s2, &addrs, haddr);
        std::ptr::copy_nonoverlapping(s2.heap.as_ptr(), hp, s2.heap.len());

        // Images.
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
        let mut images = vec![];
        let texel_bytes = |uint: bool| if uint { 4usize } else { 16 };
        for r in &s.res {
            let Res::Image { slot, uint, img } = r else {
                continue;
            };
            let fmt = if *uint {
                vk::Format::R32_UINT
            } else {
                vk::Format::R32G32B32A32_SFLOAT
            };
            let usage = vk::ImageUsageFlags::STORAGE
                | vk::ImageUsageFlags::SAMPLED
                | vk::ImageUsageFlags::TRANSFER_DST
                | vk::ImageUsageFlags::TRANSFER_SRC;
            let im = d
                .create_image(
                    &vk::ImageCreateInfo::default()
                        .image_type(vk::ImageType::TYPE_2D)
                        .format(fmt)
                        .extent(vk::Extent3D {
                            width: img.width,
                            height: img.height,
                            depth: 1,
                        })
                        .mip_levels(1)
                        .array_layers(1)
                        .samples(vk::SampleCountFlags::TYPE_1)
                        .usage(usage),
                    None,
                )
                .unwrap();
            let req = d.get_image_memory_requirements(im);
            let mem = d
                .allocate_memory(
                    &vk::MemoryAllocateInfo::default()
                        .allocation_size(req.size)
                        .memory_type_index(
                            g.mem_type(req.memory_type_bits, vk::MemoryPropertyFlags::DEVICE_LOCAL),
                        ),
                    None,
                )
                .unwrap();
            d.bind_image_memory(im, mem, 0).unwrap();
            let bytes = (img.width * img.height) as usize * texel_bytes(*uint);
            let (sb, sm, _, sp) = g.buffer(
                bytes,
                vk::BufferUsageFlags::TRANSFER_SRC | vk::BufferUsageFlags::TRANSFER_DST,
            );
            let raw: Vec<u8> = if *uint {
                img.uint.iter().flat_map(|v| v.to_le_bytes()).collect()
            } else {
                img.float
                    .iter()
                    .flat_map(|t| t.iter().flat_map(|c| c.to_le_bytes()))
                    .collect()
            };
            std::ptr::copy_nonoverlapping(raw.as_ptr(), sp, bytes);
            let range = vk::ImageSubresourceRange::default()
                .aspect_mask(vk::ImageAspectFlags::COLOR)
                .level_count(1)
                .layer_count(1);
            let to_dst = vk::ImageMemoryBarrier::default()
                .image(im)
                .subresource_range(range)
                .old_layout(vk::ImageLayout::UNDEFINED)
                .new_layout(vk::ImageLayout::TRANSFER_DST_OPTIMAL)
                .dst_access_mask(vk::AccessFlags::TRANSFER_WRITE);
            d.cmd_pipeline_barrier(
                cb,
                vk::PipelineStageFlags::TOP_OF_PIPE,
                vk::PipelineStageFlags::TRANSFER,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &[to_dst],
            );
            let region = vk::BufferImageCopy::default()
                .image_subresource(
                    vk::ImageSubresourceLayers::default()
                        .aspect_mask(vk::ImageAspectFlags::COLOR)
                        .layer_count(1),
                )
                .image_extent(vk::Extent3D {
                    width: img.width,
                    height: img.height,
                    depth: 1,
                });
            d.cmd_copy_buffer_to_image(
                cb,
                sb,
                im,
                vk::ImageLayout::TRANSFER_DST_OPTIMAL,
                &[region],
            );
            let to_gen = vk::ImageMemoryBarrier::default()
                .image(im)
                .subresource_range(range)
                .old_layout(vk::ImageLayout::TRANSFER_DST_OPTIMAL)
                .new_layout(vk::ImageLayout::GENERAL)
                .src_access_mask(vk::AccessFlags::TRANSFER_WRITE)
                .dst_access_mask(vk::AccessFlags::SHADER_READ | vk::AccessFlags::SHADER_WRITE);
            d.cmd_pipeline_barrier(
                cb,
                vk::PipelineStageFlags::TRANSFER,
                vk::PipelineStageFlags::COMPUTE_SHADER,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &[to_gen],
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
            images.push((
                *slot, *uint, im, mem, view, sb, sm, sp, bytes, img.width, img.height, region,
            ));
        }

        // Descriptor set.
        let n = HEAP_SLOTS;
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
        let bindings = [
            (abi::BINDING_SAMPLED, vk::DescriptorType::SAMPLED_IMAGE, n),
            (abi::BINDING_STORAGE, vk::DescriptorType::STORAGE_IMAGE, n),
            (
                abi::BINDING_STORAGE_U32,
                vk::DescriptorType::STORAGE_IMAGE,
                n,
            ),
        ];
        let lb: Vec<vk::DescriptorSetLayoutBinding> = bindings
            .iter()
            .map(|&(b, t, c)| {
                vk::DescriptorSetLayoutBinding::default()
                    .binding(b)
                    .descriptor_type(t)
                    .descriptor_count(c)
                    .stage_flags(vk::ShaderStageFlags::COMPUTE)
            })
            .collect();
        let bflags = [vk::DescriptorBindingFlags::PARTIALLY_BOUND; 3];
        let mut fi =
            vk::DescriptorSetLayoutBindingFlagsCreateInfo::default().binding_flags(&bflags);
        let dsl = d
            .create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default()
                    .bindings(&lb)
                    .push_next(&mut fi),
                None,
            )
            .unwrap();
        // ABI 2: static samplers in their own per-pipeline set.
        let slb = [vk::DescriptorSetLayoutBinding::default()
            .binding(abi::COMPUTE_SAMPLER_BINDING)
            .descriptor_type(vk::DescriptorType::SAMPLER)
            .descriptor_count(nsamp)
            .stage_flags(vk::ShaderStageFlags::COMPUTE)];
        let sdsl = d
            .create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default().bindings(&slb),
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
                descriptor_count: nsamp,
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
        let set = d
            .allocate_descriptor_sets(
                &vk::DescriptorSetAllocateInfo::default()
                    .descriptor_pool(pool)
                    .set_layouts(&[dsl, sdsl]),
            )
            .unwrap();
        let (set, sset) = (set[0], set[1]);
        for img in &images {
            let info = [vk::DescriptorImageInfo::default()
                .image_view(img.4)
                .image_layout(vk::ImageLayout::GENERAL)];
            let targets: &[(u32, vk::DescriptorType)] = if img.1 {
                &[(abi::BINDING_STORAGE_U32, vk::DescriptorType::STORAGE_IMAGE)]
            } else {
                &[
                    (abi::BINDING_SAMPLED, vk::DescriptorType::SAMPLED_IMAGE),
                    (abi::BINDING_STORAGE, vk::DescriptorType::STORAGE_IMAGE),
                ]
            };
            for &(b, t) in targets {
                let w = vk::WriteDescriptorSet::default()
                    .dst_set(set)
                    .dst_binding(b)
                    .dst_array_element(img.0)
                    .descriptor_type(t)
                    .image_info(&info);
                d.update_descriptor_sets(&[w], &[]);
            }
        }
        for (k, smp) in samplers.iter().enumerate() {
            let info = [vk::DescriptorImageInfo::default().sampler(*smp)];
            let w = vk::WriteDescriptorSet::default()
                .dst_set(sset)
                .dst_binding(abi::COMPUTE_SAMPLER_BINDING)
                .dst_array_element(k as u32)
                .descriptor_type(vk::DescriptorType::SAMPLER)
                .image_info(&info);
            d.update_descriptor_sets(&[w], &[]);
        }

        // Pipeline.
        let sm = d
            .create_shader_module(&vk::ShaderModuleCreateInfo::default().code(&m.words), None)
            .map_err(|e| format!("{e:?}"))?;
        let pcr = [vk::PushConstantRange::default()
            .stage_flags(vk::ShaderStageFlags::COMPUTE)
            .size(abi::PC_SIZE)];
        let layout = d
            .create_pipeline_layout(
                &vk::PipelineLayoutCreateInfo::default()
                    .set_layouts(&[dsl, sdsl])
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

        let mut pc = [0u8; abi::PC_SIZE as usize];
        for (k, v) in disp.user_sgprs.iter().enumerate() {
            pc[4 * k..4 * k + 4].copy_from_slice(&v.to_le_bytes());
        }
        pc[64..72].copy_from_slice(&disp.table_window.to_le_bytes());
        let table_bytes = HEAP_SLOTS * abi::SLOT_BYTES;
        pc[abi::PC_TABLE_BYTES as usize..][..4].copy_from_slice(&table_bytes.to_le_bytes());
        for (k, v) in disp.root_sizes.iter().enumerate() {
            pc[abi::PC_ROOT_SIZES as usize + 4 * k..][..4].copy_from_slice(&v.to_le_bytes());
        }
        d.cmd_bind_pipeline(cb, vk::PipelineBindPoint::COMPUTE, pipe);
        d.cmd_bind_descriptor_sets(
            cb,
            vk::PipelineBindPoint::COMPUTE,
            layout,
            0,
            &[set, sset],
            &[],
        );
        d.cmd_push_constants(cb, layout, vk::ShaderStageFlags::COMPUTE, 0, &pc);
        d.cmd_dispatch(cb, s.groups[0], s.groups[1], s.groups[2]);
        let mb = vk::MemoryBarrier::default()
            .src_access_mask(vk::AccessFlags::SHADER_WRITE)
            .dst_access_mask(vk::AccessFlags::TRANSFER_READ | vk::AccessFlags::HOST_READ);
        d.cmd_pipeline_barrier(
            cb,
            vk::PipelineStageFlags::COMPUTE_SHADER,
            vk::PipelineStageFlags::TRANSFER | vk::PipelineStageFlags::HOST,
            vk::DependencyFlags::empty(),
            &[mb],
            &[],
            &[],
        );
        for img in &images {
            d.cmd_copy_image_to_buffer(cb, img.2, vk::ImageLayout::GENERAL, img.5, &[img.11]);
        }
        let mb2 = vk::MemoryBarrier::default()
            .src_access_mask(vk::AccessFlags::TRANSFER_WRITE)
            .dst_access_mask(vk::AccessFlags::HOST_READ);
        d.cmd_pipeline_barrier(
            cb,
            vk::PipelineStageFlags::TRANSFER,
            vk::PipelineStageFlags::HOST,
            vk::DependencyFlags::empty(),
            &[mb2],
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
        .map_err(|e| format!("{e:?}"))?;
        d.wait_for_fences(&[fence], true, 20_000_000_000)
            .map_err(|e| format!("GPU timeout/fault: {e:?}"))?;

        let mut out = GpuOut {
            bufs: vec![],
            imgs: BTreeMap::new(),
        };
        for (_, _, _, p, len) in &bufs {
            out.bufs.push(std::slice::from_raw_parts(*p, *len).to_vec());
        }
        for img in &images {
            let raw = std::slice::from_raw_parts(img.7, img.8);
            let n = (img.9 * img.10) as usize;
            let mut o = Image {
                width: img.9,
                height: img.10,
                float: vec![[0.0; 4]; n],
                uint: vec![0; n],
            };
            if img.1 {
                for t in 0..n {
                    o.uint[t] = u32::from_le_bytes(raw[4 * t..4 * t + 4].try_into().unwrap());
                }
            } else {
                for t in 0..n {
                    for c in 0..4 {
                        o.float[t][c] = f32::from_le_bytes(
                            raw[16 * t + 4 * c..16 * t + 4 * c + 4].try_into().unwrap(),
                        );
                    }
                }
            }
            out.imgs.insert(img.0, o);
        }
        // Teardown.
        d.destroy_fence(fence, None);
        d.destroy_pipeline(pipe, None);
        d.destroy_pipeline_layout(layout, None);
        d.destroy_shader_module(sm, None);
        d.destroy_descriptor_pool(pool, None);
        d.destroy_descriptor_set_layout(dsl, None);
        d.destroy_descriptor_set_layout(sdsl, None);
        for smp in samplers {
            d.destroy_sampler(smp, None);
        }
        for img in images {
            d.destroy_image_view(img.4, None);
            d.destroy_image(img.2, None);
            d.free_memory(img.3, None);
            d.destroy_buffer(img.5, None);
            d.free_memory(img.6, None);
        }
        for (_, b, mm, _, _) in bufs {
            d.destroy_buffer(b, None);
            d.free_memory(mm, None);
        }
        d.destroy_buffer(hb, None);
        d.free_memory(hm, None);
        d.destroy_command_pool(cpool, None);
        let _ = (g.pdev, &g.instance);
        Ok(out)
    }
}

#[derive(Default, Debug, Clone, Copy)]
struct Cmp {
    exact: usize,
    approx: usize,
    bad: usize,
}

fn close_u32(a: u32, b: u32) -> bool {
    let (fa, fb) = (f32::from_bits(a), f32::from_bits(b));
    if fa.is_nan() && fb.is_nan() {
        return true;
    }
    if fa.is_finite() && fb.is_finite() && fa.is_normal() && fb.is_normal() {
        let d = (fa - fb).abs();
        if d <= 2e-3 * fa.abs().max(fb.abs()) {
            return true;
        }
    }
    // Packed u8 / f16 lanes within one quantisation step.
    let bytes_close =
        (0..4).all(|k| ((a >> (8 * k)) as u8 as i32 - (b >> (8 * k)) as u8 as i32).abs() <= 1);
    let halves_close = (0..2).all(|k| {
        let (x, y) = (
            interp::f16_to_f32((a >> (16 * k)) as u16),
            interp::f16_to_f32((b >> (16 * k)) as u16),
        );
        (x.is_nan() && y.is_nan()) || (x - y).abs() <= 4e-3 * x.abs().max(y.abs()).max(1e-3)
    });
    bytes_close || halves_close
}

fn compare(cpu: &[u32], gpu: &[u32], c: &mut Cmp) {
    for (a, b) in cpu.iter().zip(gpu) {
        if a == b {
            c.exact += 1;
        } else if close_u32(*a, *b) {
            c.approx += 1;
        } else {
            c.bad += 1;
        }
    }
}

fn words(b: &[u8]) -> Vec<u32> {
    b.as_chunks::<4>()
        .0
        .iter()
        .map(|c| u32::from_le_bytes(*c))
        .collect()
}

#[test]
#[ignore = "local: needs game files and a Vulkan 1.3 GPU"]
fn fidelityfx_gpu_matches_cpu_interpreter() {
    let Some(dll) = corpus::read_game_file(corpus::FIDELITYFX_DLL) else {
        eprintln!("SKIP: game files not available");
        return;
    };
    let Some(gpu) = Gpu::new() else {
        eprintln!("SKIP: no Vulkan 1.3 device with subgroup size 32");
        return;
    };
    println!("device: {} (ftz32 {})", gpu.name, gpu.ftz32);
    let only: Option<Vec<usize>> = std::env::var("VISPOT_RDNA2_SHADERS")
        .ok()
        .map(|s| s.split(',').filter_map(|x| x.parse().ok()).collect());
    let shaders = corpus::accc_shaders(&dll).unwrap();
    let mut passed = 0;
    let mut ran = 0;
    let mut total_written = 0usize;
    let mut report = vec![];
    for s in &shaders {
        if only.as_ref().is_some_and(|o| !o.contains(&s.index)) {
            continue;
        }
        let fe = vispot_rdna2::translator::frontend(&s.located.container).unwrap();
        let m = emit(
            &fe,
            EmitOptions {
                ftz32: gpu.ftz32,
                ..Default::default()
            },
        )
        .unwrap();
        // Two constant-buffer fills (structured small values, random small
        // values); a fill the CPU reference cannot finish within budget is skipped.
        let modes: &[u32] = if fe.accc.hw.threads[0] == 256 && !fe.accc.hw.wave32() {
            &[0, 2, 3]
        } else {
            &[0, 2]
        };
        for &mode in modes {
            let st = setup(&fe, 0x5eed + s.index as u64 + 977 * mode as u64, mode);
            let (cbufs, cimgs, n) = match run_cpu(&fe, &st, gpu.ftz32) {
                Ok(r) => r,
                Err(e) => {
                    report.push(format!("shader {:2}: cpu cb-mode {mode}: {e}", s.index));
                    continue;
                }
            };
            ran += 1;
            let g = match unsafe { run_gpu(&gpu, &m, &st) } {
                Ok(g) => g,
                Err(e) => {
                    report.push(format!("shader {:2}: GPU error {e}", s.index));
                    continue;
                }
            };
            let mut c = Cmp::default();
            let mut written = 0usize;
            let inputs: Vec<&Vec<u8>> = st
                .res
                .iter()
                .filter_map(|r| {
                    if let Res::Buffer { data, .. } = r {
                        Some(data)
                    } else {
                        None
                    }
                })
                .collect();
            for ((a, b), inp) in cbufs.iter().zip(&g.bufs).zip(&inputs) {
                compare(&words(a), &words(b), &mut c);
                written += words(a)
                    .iter()
                    .zip(words(inp))
                    .filter(|(x, y)| *x != y)
                    .count();
            }
            for (slot, ci) in &cimgs {
                let gi = &g.imgs[slot];
                let orig = st.res.iter().find_map(|r| match r {
                    Res::Image {
                        slot: s2,
                        uint,
                        img,
                    } if s2 == slot => Some((*uint, img)),
                    _ => None,
                });
                let (uint, oi) = orig.unwrap();
                if uint {
                    compare(&ci.uint, &gi.uint, &mut c);
                    written += ci.uint.iter().zip(&oi.uint).filter(|(x, y)| x != y).count();
                } else {
                    let f = |i: &Image| {
                        i.float
                            .iter()
                            .flat_map(|t| t.map(f32::to_bits))
                            .collect::<Vec<u32>>()
                    };
                    compare(&f(ci), &f(gi), &mut c);
                    written += f(ci).iter().zip(f(oi)).filter(|(x, y)| **x != *y).count();
                }
            }
            let ok = c.bad == 0;
            passed += ok as usize;
            total_written += written;
            let sampled = fe.resources.uses.iter().any(|u| u.role == Role::Sampler);
            println!(
                "shader {:2} {:<38} w{} cb{mode} insts {:>9} cover {:>3}% written {:>6}  exact {:>7} approx {:>4} mismatch {:>4} {}{}",
                s.index,
                s.entry(),
                fe.accc.hw.wave_size(),
                n.executed,
                100 * n.covered / n.total,
                written,
                c.exact,
                c.approx,
                c.bad,
                if ok { "PASS" } else { "FAIL" },
                if sampled { " (sampled)" } else { "" }
            );
        }
    }
    for r in &report {
        println!("{r}");
    }
    println!(
        "GPU vs CPU: {passed}/{ran} runs pass; {total_written} output dwords written by the shaders"
    );
    assert!(ran > 0);
    assert_eq!(passed, ran, "mismatching shaders");
}
