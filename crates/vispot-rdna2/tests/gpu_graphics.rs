//! Headless Vulkan graphics reference test: title VS + PS pairs from
//! `shaders.rpf` (read in memory at test time; picked by fixed criteria, no
//! game identifiers in the source) are translated, rendered as a fullscreen
//! triangle through a real Vulkan graphics pipeline (dynamic rendering,
//! D3D-style flipped viewport), and every pixel is compared with the RDNA2
//! CPU interpreter running the same PS on the VS-interpolated inputs.
//! Resources are synthetic (small-valued constant buffers, random textures).
//! Skipped when the game files or a Vulkan 1.3 GPU are missing.
//!
//! Run: `cargo test --release -p vispot-rdna2 --test gpu_graphics -- --ignored --nocapture`

use ash::vk;
use std::collections::HashMap;
use vispot_rdna2::abi::{self, SamplerDesc};
use vispot_rdna2::dxbc::Container;
use vispot_rdna2::interp::{self, GfxWave, Image, Images, Memory};
use vispot_rdna2::isa::Extra;
use vispot_rdna2::spirv::{EmitOptions, Emitted, emit};
use vispot_rdna2::title;
use vispot_rdna2::translator::{Frontend, GraphicsProgram, Stage, graphics_frontend};

const W: u32 = 32;
const H: u32 = 32;
const TEX: u32 = 16;
const MAX_PS: usize = 24;
const SENTINEL: f32 = -77.0;

struct Rng(u64);
impl Rng {
    fn next(&mut self) -> u32 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        (self.0 >> 16) as u32
    }
    fn unit(&mut self) -> f32 {
        (self.next() % 1024) as f32 / 1024.0
    }
}

/// Synthetic resources of one PS, described independently of addresses.
#[derive(Default)]
struct Res {
    bufs: Vec<Vec<u8>>,
    textures: Vec<(u32, Image)>,
    /// Window slot -> content.
    slots: Vec<(u32, Slot)>,
    /// PS user SGPR values.
    user: Vec<User>,
}

#[derive(Clone, Copy)]
enum Slot {
    VSharp(usize),
    Image(u32),
}

#[derive(Clone, Copy)]
enum User {
    Const(u32),
    VSharp(usize, usize),
}

const WINDOW_SLOTS: u32 = 192;

fn vsharp(addr: u64, size: usize) -> [u32; 4] {
    abi::raw_vsharp(addr, size as u32)
}

impl Res {
    fn window(&self, addrs: &[u64]) -> Vec<u8> {
        let mut w = vec![0u8; (WINDOW_SLOTS * 32) as usize];
        for (slot, s) in &self.slots {
            let words = match *s {
                Slot::VSharp(k) => vsharp(addrs[k], self.bufs[k].len()),
                Slot::Image(idx) => [idx, 0, 0, 0],
            };
            for (j, x) in words.iter().enumerate() {
                let at = (*slot * 32) as usize + 4 * j;
                w[at..at + 4].copy_from_slice(&x.to_le_bytes());
            }
        }
        w
    }
    fn user(&self, addrs: &[u64]) -> Vec<u32> {
        self.user
            .iter()
            .map(|u| match *u {
                User::Const(v) => v,
                User::VSharp(k, word) => vsharp(addrs[k], self.bufs[k].len())[word],
            })
            .collect()
    }
}

/// Builds resources from the PS binding records; None if unsupported here.
fn resources(p: &GraphicsProgram, seed: u64) -> Option<Res> {
    let mut rng = Rng(seed | 1);
    let mut r = Res {
        user: vec![User::Const(0); p.user_sgprs as usize],
        ..Default::default()
    };
    let mut tables: HashMap<u8, u32> = HashMap::new();
    let cb = |rng: &mut Rng| -> Vec<u8> {
        (0..1024)
            .flat_map(|k: u32| {
                // Normal floats only: integer-valued dwords would be fp32
                // denormals, whose handling Vulkan leaves to the device.
                let _ = k;
                (0.125 * ((rng.next() % 16) as f32 + 1.0))
                    .to_bits()
                    .to_le_bytes()
            })
            .collect()
    };
    for b in &p.bindings {
        let su = b.user_sgpr;
        match (b.kind, b.dwords) {
            (0x300 | 0x302, _) => {
                let n = tables.len() as u32;
                let base = *tables.entry(su).or_insert(n * 64);
                if (su as usize) >= r.user.len() {
                    return None;
                }
                r.user[su as usize] = User::Const(base * 32);
                let slot = base + b.table_dword_offset / 8;
                if slot >= WINDOW_SLOTS {
                    return None;
                }
                if b.kind == 0x300 && b.dwords == 8 {
                    if b.dimension != 4 {
                        return None;
                    }
                    let n = (TEX * TEX) as usize;
                    let img = Image {
                        width: TEX,
                        height: TEX,
                        float: (0..n).map(|_| [0; 4].map(|_: u8| rng.unit())).collect(),
                        uint: vec![0; n],
                    };
                    r.textures.push((slot, img));
                    r.slots.push((slot, Slot::Image(slot)));
                } else {
                    r.bufs.push(cb(&mut rng));
                    r.slots.push((slot, Slot::VSharp(r.bufs.len() - 1)));
                }
            }
            (0x2 | 0x100, 4) => {
                if su as usize + 4 > r.user.len() {
                    return None;
                }
                r.bufs.push(cb(&mut rng));
                for w in 0..4 {
                    r.user[su as usize + w] = User::VSharp(r.bufs.len() - 1, w);
                }
            }
            (0x401, _) => {}
            _ => return None,
        }
    }
    Some(r)
}

fn ok_ps(p: &GraphicsProgram, fe: &Frontend) -> bool {
    let g = &p.interface;
    let ins = g
        .inputs
        .iter()
        .all(|e| e.is("SV_Position") || (e.is("TEXCOORD") && e.index == 0 && e.mask & !3 == 0));
    let outs = g.outputs.len() == 1 && g.outputs[0].is("SV_Target") && g.outputs[0].index == 0;
    let imgs = fe.insts.iter().all(|i| match i.extra {
        Extra::Mimg { dim, .. } => dim == 1 && matches!(i.name, "image_sample_lz" | "image_load"),
        _ => true,
    });
    let no_side = !fe
        .insts
        .iter()
        .any(|i| i.name.contains("store") || i.name.contains("atomic"));
    // Synthetic constant buffers hold normal floats; a shader converting a
    // CB dword *as an integer* (`v_cvt_f32_i32 vN, sM`) would see ~1e9 and
    // sample at coordinates beyond GPU texture-addressing precision.
    let int_cb = fe.insts.iter().any(|i| {
        matches!(i.name, "v_cvt_f32_i32" | "v_cvt_f32_u32")
            && matches!(i.src.first(), Some(vispot_rdna2::isa::Operand::Sreg { .. }))
    });
    ins && outs && imgs && no_side && !int_cb
}

/// Barycentric interpolation of VS outputs at a pixel centre (D3D viewport).
fn interpolate(
    pos: &[[f32; 4]; 3],
    attr: &[[f32; 4]; 3],
    px: u32,
    py: u32,
) -> Option<([f32; 4], f32, f32)> {
    let x = (px as f32 + 0.5) / W as f32 * 2.0 - 1.0;
    let y = 1.0 - (py as f32 + 0.5) / H as f32 * 2.0;
    let p: Vec<(f32, f32)> = pos.iter().map(|q| (q[0] / q[3], q[1] / q[3])).collect();
    let area = (p[1].0 - p[0].0) * (p[2].1 - p[0].1) - (p[2].0 - p[0].0) * (p[1].1 - p[0].1);
    let e =
        |a: (f32, f32), b: (f32, f32)| ((b.0 - a.0) * (y - a.1) - (b.1 - a.1) * (x - a.0)) / area;
    let (l0, l1, l2) = (e(p[1], p[2]), e(p[2], p[0]), e(p[0], p[1]));
    if l0 < 0.0 || l1 < 0.0 || l2 < 0.0 {
        return None;
    }
    // Perspective-correct weights.
    let ws = [l0 / pos[0][3], l1 / pos[1][3], l2 / pos[2][3]];
    let sum: f32 = ws.iter().sum();
    let mut out = [0f32; 4];
    for (c, o) in out.iter_mut().enumerate() {
        *o = (0..3).map(|k| ws[k] * attr[k][c]).sum::<f32>() / sum;
    }
    let z = (0..3)
        .map(|k| [l0, l1, l2][k] * pos[k][2] / pos[k][3])
        .sum::<f32>();
    Some((out, z, 1.0 / sum))
}

/// `filtered`: the PS takes linearly filtered samples. GPUs quantise
/// bilinear weights (8 fractional bits on NVIDIA), so sums of filtered taps
/// get an absolute allowance of 1/128 on top of the relative 2e-3.
fn close(a: u32, b: u32, filtered: bool) -> bool {
    let (fa, fb) = (f32::from_bits(a), f32::from_bits(b));
    if a == b || (fa.is_nan() && fb.is_nan()) {
        return true;
    }
    let tol = 2e-3 * fa.abs().max(fb.abs()).max(1e-3) + if filtered { 1.0 / 128.0 } else { 0.0 };
    fa.is_finite() && fb.is_finite() && (fa - fb).abs() <= tol
}

// ------------------------------------------------------------------ Vulkan
struct Gpu {
    _entry: ash::Entry,
    _instance: ash::Instance,
    dev: ash::Device,
    queue: vk::Queue,
    qfam: u32,
    name: String,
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
                .position(|q| q.queue_flags.contains(vk::QueueFlags::GRAPHICS))?
                as u32;
            let prio = [1.0f32];
            let qci = [vk::DeviceQueueCreateInfo::default()
                .queue_family_index(qfam)
                .queue_priorities(&prio)];
            let mut f11 =
                vk::PhysicalDeviceVulkan11Features::default().shader_draw_parameters(true);
            let mut f12 = vk::PhysicalDeviceVulkan12Features::default()
                .buffer_device_address(true)
                .descriptor_indexing(true)
                .runtime_descriptor_array(true)
                .descriptor_binding_partially_bound(true)
                .shader_sampled_image_array_non_uniform_indexing(true);
            let mut f13 = vk::PhysicalDeviceVulkan13Features::default()
                .dynamic_rendering(true)
                .shader_demote_to_helper_invocation(true);
            let core = vk::PhysicalDeviceFeatures::default()
                .shader_int64(true)
                .shader_clip_distance(true)
                .shader_storage_image_read_without_format(true)
                .shader_storage_image_write_without_format(true);
            let dci = vk::DeviceCreateInfo::default()
                .queue_create_infos(&qci)
                .enabled_features(&core)
                .push_next(&mut f11)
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
                name,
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

    unsafe fn buffer(
        &self,
        size: usize,
        usage: vk::BufferUsageFlags,
    ) -> (vk::Buffer, u64, *mut u8) {
        unsafe {
            let b = self
                .dev
                .create_buffer(
                    &vk::BufferCreateInfo::default()
                        .size(size.max(16) as u64)
                        .usage(
                            usage
                                | vk::BufferUsageFlags::SHADER_DEVICE_ADDRESS
                                | vk::BufferUsageFlags::STORAGE_BUFFER,
                        ),
                    None,
                )
                .unwrap();
            let req = self.dev.get_buffer_memory_requirements(b);
            let mut fl = vk::MemoryAllocateFlagsInfo::default()
                .flags(vk::MemoryAllocateFlags::DEVICE_ADDRESS);
            let ai = vk::MemoryAllocateInfo::default()
                .allocation_size(req.size)
                .memory_type_index(self.mem_type(
                    req.memory_type_bits,
                    vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT,
                ))
                .push_next(&mut fl);
            let m = self.dev.allocate_memory(&ai, None).unwrap();
            self.dev.bind_buffer_memory(b, m, 0).unwrap();
            let p = self
                .dev
                .map_memory(m, 0, vk::WHOLE_SIZE, vk::MemoryMapFlags::empty())
                .unwrap() as *mut u8;
            let a = self
                .dev
                .get_buffer_device_address(&vk::BufferDeviceAddressInfo::default().buffer(b));
            (b, a, p)
        }
    }

    unsafe fn image(
        &self,
        w: u32,
        h: u32,
        fmt: vk::Format,
        usage: vk::ImageUsageFlags,
    ) -> (vk::Image, vk::ImageView) {
        unsafe {
            let img = self
                .dev
                .create_image(
                    &vk::ImageCreateInfo::default()
                        .image_type(vk::ImageType::TYPE_2D)
                        .format(fmt)
                        .extent(vk::Extent3D {
                            width: w,
                            height: h,
                            depth: 1,
                        })
                        .mip_levels(1)
                        .array_layers(1)
                        .samples(vk::SampleCountFlags::TYPE_1)
                        .usage(usage),
                    None,
                )
                .unwrap();
            let req = self.dev.get_image_memory_requirements(img);
            let m =
                self.dev
                    .allocate_memory(
                        &vk::MemoryAllocateInfo::default()
                            .allocation_size(req.size)
                            .memory_type_index(self.mem_type(
                                req.memory_type_bits,
                                vk::MemoryPropertyFlags::DEVICE_LOCAL,
                            )),
                        None,
                    )
                    .unwrap();
            self.dev.bind_image_memory(img, m, 0).unwrap();
            let view = self
                .dev
                .create_image_view(
                    &vk::ImageViewCreateInfo::default()
                        .image(img)
                        .view_type(vk::ImageViewType::TYPE_2D)
                        .format(fmt)
                        .subresource_range(vk::ImageSubresourceRange {
                            aspect_mask: vk::ImageAspectFlags::COLOR,
                            level_count: 1,
                            layer_count: 1,
                            ..Default::default()
                        }),
                    None,
                )
                .unwrap();
            (img, view)
        }
    }
}

fn barrier(
    d: &ash::Device,
    cb: vk::CommandBuffer,
    img: vk::Image,
    old: vk::ImageLayout,
    new: vk::ImageLayout,
) {
    let b = vk::ImageMemoryBarrier::default()
        .src_access_mask(vk::AccessFlags::MEMORY_WRITE)
        .dst_access_mask(vk::AccessFlags::MEMORY_READ | vk::AccessFlags::MEMORY_WRITE)
        .old_layout(old)
        .new_layout(new)
        .image(img)
        .subresource_range(vk::ImageSubresourceRange {
            aspect_mask: vk::ImageAspectFlags::COLOR,
            level_count: 1,
            layer_count: 1,
            ..Default::default()
        });
    unsafe {
        d.cmd_pipeline_barrier(
            cb,
            vk::PipelineStageFlags::ALL_COMMANDS,
            vk::PipelineStageFlags::ALL_COMMANDS,
            vk::DependencyFlags::empty(),
            &[],
            &[],
            &[b],
        )
    };
}

fn sampler_info(sd: &SamplerDesc) -> vk::SamplerCreateInfo<'static> {
    let am = |a: u8| match a {
        0 => vk::SamplerAddressMode::REPEAT,
        1 => vk::SamplerAddressMode::MIRRORED_REPEAT,
        3 => vk::SamplerAddressMode::MIRROR_CLAMP_TO_EDGE,
        _ => vk::SamplerAddressMode::CLAMP_TO_EDGE,
    };
    let lin = |b: bool| {
        if b {
            vk::Filter::LINEAR
        } else {
            vk::Filter::NEAREST
        }
    };
    vk::SamplerCreateInfo::default()
        .mag_filter(lin(sd.mag_linear))
        .min_filter(lin(sd.min_linear))
        .address_mode_u(am(sd.address[0]))
        .address_mode_v(am(sd.address[1]))
        .address_mode_w(am(sd.address[2]))
        .unnormalized_coordinates(sd.force_unnormalized)
        .max_lod(0.0)
}

/// Renders the fullscreen triangle; returns RGBA32F pixels (row-major).
/// Optional vertex buffer: (location, components, per-vertex floats).
type Vertices = Option<(u32, u32, Vec<[f32; 4]>)>;

unsafe fn render(
    g: &Gpu,
    vs: &Emitted,
    ps: &Emitted,
    res: &Res,
    verts: &Vertices,
) -> Result<Vec<[u32; 4]>, String> {
    unsafe {
        let d = &g.dev;
        let mut addrs = vec![];
        for b in &res.bufs {
            let (_, a, p) = g.buffer(b.len(), vk::BufferUsageFlags::empty());
            std::ptr::copy_nonoverlapping(b.as_ptr(), p, b.len());
            addrs.push(a);
        }
        let win = res.window(&addrs);
        let (_, waddr, wp) = g.buffer(win.len(), vk::BufferUsageFlags::empty());
        std::ptr::copy_nonoverlapping(win.as_ptr(), wp, win.len());
        let user = res.user(&addrs);

        // Descriptor layouts (graphics ABI bindings used by these shaders).
        let stages = vk::ShaderStageFlags::VERTEX | vk::ShaderStageFlags::FRAGMENT;
        let ty_of = |b: u32| {
            if b == 4 {
                vk::DescriptorType::SAMPLER
            } else {
                vk::DescriptorType::SAMPLED_IMAGE
            }
        };
        let mut set0: Vec<u32> = vec![
            abi::image_binding(abi::ImageKind {
                dim: abi::ImageDim::D2,
                class: 0,
                depth: false,
                storage: false,
            })
            .1,
            abi::sampler_heap_binding().1,
        ];
        set0.dedup();
        let lb: Vec<vk::DescriptorSetLayoutBinding> = set0
            .iter()
            .map(|&b| {
                vk::DescriptorSetLayoutBinding::default()
                    .binding(b)
                    .descriptor_type(ty_of(b))
                    .descriptor_count(WINDOW_SLOTS)
                    .stage_flags(stages)
            })
            .collect();
        let bf = vec![vk::DescriptorBindingFlags::PARTIALLY_BOUND; lb.len()];
        let mut fi = vk::DescriptorSetLayoutBindingFlagsCreateInfo::default().binding_flags(&bf);
        let dsl0 = d
            .create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default()
                    .bindings(&lb)
                    .push_next(&mut fi),
                None,
            )
            .unwrap();
        let nsamp = ps.samplers.len().max(1) as u32;
        let lb1 = [vk::DescriptorSetLayoutBinding::default()
            .binding(abi::GFX_SAMPLER_BINDING_PS)
            .descriptor_type(vk::DescriptorType::SAMPLER)
            .descriptor_count(nsamp)
            .stage_flags(stages)];
        let bf1 = [vk::DescriptorBindingFlags::PARTIALLY_BOUND];
        let mut fi1 = vk::DescriptorSetLayoutBindingFlagsCreateInfo::default().binding_flags(&bf1);
        let dsl1 = d
            .create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default()
                    .bindings(&lb1)
                    .push_next(&mut fi1),
                None,
            )
            .unwrap();
        let sizes = [
            vk::DescriptorPoolSize {
                ty: vk::DescriptorType::SAMPLED_IMAGE,
                descriptor_count: 3 * WINDOW_SLOTS,
            },
            vk::DescriptorPoolSize {
                ty: vk::DescriptorType::SAMPLER,
                descriptor_count: WINDOW_SLOTS + nsamp,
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
        let samplers: Vec<vk::Sampler> = ps
            .samplers
            .iter()
            .map(|sd| d.create_sampler(&sampler_info(sd), None).unwrap())
            .collect();
        for (k, s) in samplers.iter().enumerate() {
            let info = [vk::DescriptorImageInfo::default().sampler(*s)];
            d.update_descriptor_sets(
                &[vk::WriteDescriptorSet::default()
                    .dst_set(sets[1])
                    .dst_binding(abi::GFX_SAMPLER_BINDING_PS)
                    .dst_array_element(k as u32)
                    .descriptor_type(vk::DescriptorType::SAMPLER)
                    .image_info(&info)],
                &[],
            );
        }

        // Command buffer: texture uploads, render, readback.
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
        for (slot, img) in &res.textures {
            let (vi, view) = g.image(
                img.width,
                img.height,
                vk::Format::R32G32B32A32_SFLOAT,
                vk::ImageUsageFlags::SAMPLED | vk::ImageUsageFlags::TRANSFER_DST,
            );
            let data: Vec<u8> = img
                .float
                .iter()
                .flat_map(|t| t.iter().flat_map(|f| f.to_le_bytes()))
                .collect();
            let (sb, _, sp) = g.buffer(data.len(), vk::BufferUsageFlags::TRANSFER_SRC);
            std::ptr::copy_nonoverlapping(data.as_ptr(), sp, data.len());
            barrier(
                d,
                cb,
                vi,
                vk::ImageLayout::UNDEFINED,
                vk::ImageLayout::GENERAL,
            );
            d.cmd_copy_buffer_to_image(
                cb,
                sb,
                vi,
                vk::ImageLayout::GENERAL,
                &[vk::BufferImageCopy::default()
                    .image_subresource(vk::ImageSubresourceLayers {
                        aspect_mask: vk::ImageAspectFlags::COLOR,
                        layer_count: 1,
                        ..Default::default()
                    })
                    .image_extent(vk::Extent3D {
                        width: img.width,
                        height: img.height,
                        depth: 1,
                    })],
            );
            barrier(
                d,
                cb,
                vi,
                vk::ImageLayout::GENERAL,
                vk::ImageLayout::GENERAL,
            );
            let info = [vk::DescriptorImageInfo::default()
                .image_view(view)
                .image_layout(vk::ImageLayout::GENERAL)];
            d.update_descriptor_sets(
                &[vk::WriteDescriptorSet::default()
                    .dst_set(sets[0])
                    .dst_binding(set0[0])
                    .dst_array_element(*slot)
                    .descriptor_type(vk::DescriptorType::SAMPLED_IMAGE)
                    .image_info(&info)],
                &[],
            );
        }
        let (rt, rtv) = g.image(
            W,
            H,
            vk::Format::R32G32B32A32_SFLOAT,
            vk::ImageUsageFlags::COLOR_ATTACHMENT | vk::ImageUsageFlags::TRANSFER_SRC,
        );
        // Pipeline.
        let pcr = [vk::PushConstantRange::default()
            .stage_flags(stages)
            .size(abi::GFX_PC_SIZE)];
        let layout = d
            .create_pipeline_layout(
                &vk::PipelineLayoutCreateInfo::default()
                    .set_layouts(&[dsl0, dsl1])
                    .push_constant_ranges(&pcr),
                None,
            )
            .unwrap();
        let sm = |m: &Emitted| {
            d.create_shader_module(&vk::ShaderModuleCreateInfo::default().code(&m.words), None)
                .unwrap()
        };
        let (vsm, psm) = (sm(vs), sm(ps));
        let st = [
            vk::PipelineShaderStageCreateInfo::default()
                .stage(vk::ShaderStageFlags::VERTEX)
                .module(vsm)
                .name(c"main"),
            vk::PipelineShaderStageCreateInfo::default()
                .stage(vk::ShaderStageFlags::FRAGMENT)
                .module(psm)
                .name(c"main"),
        ];
        let (vbind, vattr) = match verts {
            Some((loc, n, _)) => (
                vec![vk::VertexInputBindingDescription {
                    binding: 0,
                    stride: 16,
                    input_rate: vk::VertexInputRate::VERTEX,
                }],
                vec![vk::VertexInputAttributeDescription {
                    location: *loc,
                    binding: 0,
                    format: [
                        vk::Format::R32_SFLOAT,
                        vk::Format::R32G32_SFLOAT,
                        vk::Format::R32G32B32_SFLOAT,
                        vk::Format::R32G32B32A32_SFLOAT,
                    ][*n as usize - 1],
                    offset: 0,
                }],
            ),
            None => (vec![], vec![]),
        };
        let vin = vk::PipelineVertexInputStateCreateInfo::default()
            .vertex_binding_descriptions(&vbind)
            .vertex_attribute_descriptions(&vattr);
        let ia = vk::PipelineInputAssemblyStateCreateInfo::default()
            .topology(vk::PrimitiveTopology::TRIANGLE_LIST);
        let vp = [vk::Viewport {
            x: 0.0,
            y: H as f32,
            width: W as f32,
            height: -(H as f32),
            min_depth: 0.0,
            max_depth: 1.0,
        }];
        let sc = [vk::Rect2D {
            offset: vk::Offset2D::default(),
            extent: vk::Extent2D {
                width: W,
                height: H,
            },
        }];
        let vps = vk::PipelineViewportStateCreateInfo::default()
            .viewports(&vp)
            .scissors(&sc);
        let rs = vk::PipelineRasterizationStateCreateInfo::default()
            .polygon_mode(vk::PolygonMode::FILL)
            .cull_mode(vk::CullModeFlags::NONE)
            .line_width(1.0);
        let ms = vk::PipelineMultisampleStateCreateInfo::default()
            .rasterization_samples(vk::SampleCountFlags::TYPE_1);
        let att = [vk::PipelineColorBlendAttachmentState::default()
            .color_write_mask(vk::ColorComponentFlags::RGBA)];
        let cbs = vk::PipelineColorBlendStateCreateInfo::default().attachments(&att);
        let fmts = [vk::Format::R32G32B32A32_SFLOAT];
        let mut rinfo = vk::PipelineRenderingCreateInfo::default().color_attachment_formats(&fmts);
        let pci = vk::GraphicsPipelineCreateInfo::default()
            .stages(&st)
            .vertex_input_state(&vin)
            .input_assembly_state(&ia)
            .viewport_state(&vps)
            .rasterization_state(&rs)
            .multisample_state(&ms)
            .color_blend_state(&cbs)
            .layout(layout)
            .push_next(&mut rinfo);
        let pipe = d
            .create_graphics_pipelines(vk::PipelineCache::null(), &[pci], None)
            .map_err(|e| format!("pipeline: {:?}", e.1))?[0];
        barrier(
            d,
            cb,
            rt,
            vk::ImageLayout::UNDEFINED,
            vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL,
        );
        let clear = vk::ClearValue {
            color: vk::ClearColorValue {
                float32: [SENTINEL; 4],
            },
        };
        let ca = [vk::RenderingAttachmentInfo::default()
            .image_view(rtv)
            .image_layout(vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL)
            .load_op(vk::AttachmentLoadOp::CLEAR)
            .store_op(vk::AttachmentStoreOp::STORE)
            .clear_value(clear)];
        d.cmd_begin_rendering(
            cb,
            &vk::RenderingInfo::default()
                .render_area(sc[0])
                .layer_count(1)
                .color_attachments(&ca),
        );
        d.cmd_bind_pipeline(cb, vk::PipelineBindPoint::GRAPHICS, pipe);
        d.cmd_bind_descriptor_sets(cb, vk::PipelineBindPoint::GRAPHICS, layout, 0, &sets, &[]);
        let mut pc = vec![0u8; abi::GFX_PC_SIZE as usize];
        pc[0..8].copy_from_slice(&waddr.to_le_bytes());
        for (k, v) in user.iter().enumerate() {
            let at = abi::GFX_PC_USER as usize + 4 * (abi::GFX_PS_USER_BASE + k);
            pc[at..at + 4].copy_from_slice(&v.to_le_bytes());
        }
        d.cmd_push_constants(cb, layout, stages, 0, &pc);
        if let Some((_, _, v)) = verts {
            let data: Vec<u8> = v
                .iter()
                .flat_map(|t| t.iter().flat_map(|f| f.to_le_bytes()))
                .collect();
            let (vb, _, vp) = g.buffer(data.len(), vk::BufferUsageFlags::VERTEX_BUFFER);
            std::ptr::copy_nonoverlapping(data.as_ptr(), vp, data.len());
            d.cmd_bind_vertex_buffers(cb, 0, &[vb], &[0]);
        }
        d.cmd_draw(cb, 3, 1, 0, 0);
        d.cmd_end_rendering(cb);
        barrier(
            d,
            cb,
            rt,
            vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL,
            vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
        );
        let bytes = (W * H * 16) as usize;
        let (rb, _, rp) = g.buffer(bytes, vk::BufferUsageFlags::TRANSFER_DST);
        d.cmd_copy_image_to_buffer(
            cb,
            rt,
            vk::ImageLayout::TRANSFER_SRC_OPTIMAL,
            rb,
            &[vk::BufferImageCopy::default()
                .image_subresource(vk::ImageSubresourceLayers {
                    aspect_mask: vk::ImageAspectFlags::COLOR,
                    layer_count: 1,
                    ..Default::default()
                })
                .image_extent(vk::Extent3D {
                    width: W,
                    height: H,
                    depth: 1,
                })],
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
        let raw = std::slice::from_raw_parts(rp, bytes);
        Ok(raw
            .as_chunks::<16>()
            .0
            .iter()
            .map(|t| {
                [0, 1, 2, 3].map(|c| u32::from_le_bytes(t[4 * c..4 * c + 4].try_into().unwrap()))
            })
            .collect())
    }
}

/// CPU reference: VS on the 3 vertices, then the PS per pixel (waves of
/// `wave` lanes, row-major).
fn cpu(
    vs: &Frontend,
    ps_p: &GraphicsProgram,
    ps: &Frontend,
    res: &Res,
) -> Result<Vec<Option<[Option<u32>; 4]>>, String> {
    cpu_v(vs, &None, ps_p, ps, res)
}

fn cpu_v(
    vs: &Frontend,
    verts: &Vertices,
    ps_p: &GraphicsProgram,
    ps: &Frontend,
    res: &Res,
) -> Result<Vec<Option<[Option<u32>; 4]>>, String> {
    let vertex_inputs = match verts {
        Some((_, _, v)) => vec![v.iter().map(|t| t.map(f32::to_bits)).collect()],
        None => vec![],
    };
    let vout = interp::run_graphics_wave(
        vs,
        &mut Memory::default(),
        &mut Images::default(),
        &GfxWave {
            lanes: 3,
            vgprs: vec![(0, vec![0, 1, 2])],
            vertex_inputs,
            budget: 100_000,
            ..Default::default()
        },
    )
    .map_err(|e| format!("VS CPU: {e}"))?;
    let comp = |t: u8, l: usize| -> [f32; 4] {
        let e = &vout.exports[&t];
        [0, 1, 2, 3].map(|c| e[l][c].map_or(0.0, f32::from_bits))
    };
    let pos = [comp(12, 0), comp(12, 1), comp(12, 2)];
    // TEXCOORD0 is the VS param whose register is 1.
    let pnum = vs
        .graphics
        .as_ref()
        .unwrap()
        .vs
        .as_ref()
        .unwrap()
        .params
        .iter()
        .find(|p| p.reg == 1)
        .map(|p| p.param)
        .unwrap_or(0);
    let tc = if vout.exports.contains_key(&(32 + pnum)) {
        [comp(32 + pnum, 0), comp(32 + pnum, 1), comp(32 + pnum, 2)]
    } else {
        [[0.0; 4]; 3]
    };
    let g = &ps_p.interface;
    let pinfo = g.ps.as_ref().unwrap();
    let lay = vispot_rdna2::fssm::ps_vgpr_layout(pinfo.input_ena);
    let wave = if g.wave32 { 32 } else { 64 };
    let mut mem = Memory::default();
    let addrs: Vec<u64> = (0..res.bufs.len())
        .map(|k| 0x10_0000_0000 + k as u64 * 0x1_0000_0000)
        .collect();
    for (k, b) in res.bufs.iter().enumerate() {
        mem.regions.push((addrs[k], b.clone()));
    }
    let waddr = 0x7f_0000_0000;
    mem.regions.push((waddr, res.window(&addrs)));
    let mut imgs = Images::default();
    for (slot, img) in &res.textures {
        imgs.by_slot.insert(*slot, img.clone());
    }
    let user = res.user(&addrs);
    let npix = (W * H) as usize;
    let mut out = vec![None; npix];
    for base in (0..npix).step_by(wave) {
        let lanes = wave.min(npix - base);
        let mut attrs: HashMap<u8, Vec<[u32; 4]>> = HashMap::new();
        let mut vg: Vec<(u32, Vec<u32>)> = vec![];
        let mut posv = vec![[0f32; 4]; lanes];
        let mut inside = vec![false; lanes];
        for l in 0..lanes {
            let (px, py) = ((base + l) as u32 % W, (base + l) as u32 / W);
            let Some((a, z, w)) = interpolate(&pos, &tc, px, py) else {
                continue;
            };
            inside[l] = true;
            posv[l] = [px as f32 + 0.5, py as f32 + 0.5, z, w];
            for r in &pinfo.interps {
                attrs.entry(r.slot).or_insert_with(|| vec![[0; 4]; lanes])[l] = a.map(f32::to_bits);
            }
        }
        for (c, bit) in (8..12).enumerate() {
            if let Some(r) = lay[bit] {
                vg.push((r, posv.iter().map(|p| p[c].to_bits()).collect()));
            }
        }
        let gw = GfxWave {
            user_sgprs: user.clone(),
            lanes,
            vgprs: vg,
            attrs,
            table_window: waddr,
            budget: 4_000_000,
            ..Default::default()
        };
        let o = interp::run_graphics_wave(ps, &mut mem, &mut imgs, &gw)
            .map_err(|e| format!("PS CPU: {e}"))?;
        for l in 0..lanes {
            if inside[l] && !o.discarded[l] {
                out[base + l] = Some(o.exports.get(&0).map_or([None; 4], |e| e[l]));
            }
        }
    }
    Ok(out)
}

#[test]
#[ignore = "local: needs game files and a Vulkan 1.3 GPU"]
fn title_vs_ps_render_matches_cpu_interpreter() {
    let Some(file) = title::read_archive() else {
        eprintln!("SKIP: game files not available");
        return;
    };
    let Some(gpu) = Gpu::new() else {
        eprintln!("SKIP: no Vulkan 1.3 device");
        return;
    };
    println!("device: {}", gpu.name);
    let opts = EmitOptions {
        ftz32: false,
        ..Default::default()
    };
    let mut vs_pick: Option<GraphicsProgram> = None;
    let mut ps_cands: Vec<GraphicsProgram> = vec![];
    for rec in title::scan(&file) {
        let Some(dxbc) = rec.inflate() else { continue };
        let Ok(c) = Container::parse(&dxbc) else {
            continue;
        };
        let Ok(p) = GraphicsProgram::from_container(&c) else {
            continue;
        };
        let Ok(fe) = graphics_frontend(&p) else {
            continue;
        };
        let g = &p.interface;
        match g.stage {
            Stage::Vertex if vs_pick.is_none() => {
                let v = g.vs.as_ref().unwrap();
                if !v.fetch_shader
                    && p.bindings.is_empty()
                    && v.params.iter().any(|q| q.reg == 1)
                    && g.outputs
                        .iter()
                        .any(|e| e.is("TEXCOORD") && e.index == 0 && e.register == 1)
                    && emit(&fe, opts).is_ok()
                {
                    vs_pick = Some(p);
                }
            }
            Stage::Pixel if ok_ps(&p, &fe) && emit(&fe, opts).is_ok() => ps_cands.push(p),
            _ => {}
        }
    }
    let vsp = vs_pick.clone().expect("a fullscreen VS candidate");
    let vfe0 = graphics_frontend(&vsp).unwrap();
    let mut ps_picks: Vec<GraphicsProgram> = vec![];
    let (mut with_res, mut without) = (0, 0);
    let mut why: HashMap<String, usize> = HashMap::new();
    for p in ps_cands {
        if ps_picks.len() >= MAX_PS {
            break;
        }
        let has = !p.bindings.is_empty();
        // Mostly shaders with resources; a few resource-free ones.
        if !((has && with_res < MAX_PS - 4) || (!has && without < 4)) {
            continue;
        }
        let fe = graphics_frontend(&p).unwrap();
        let Some(r) = resources(&p, 1) else {
            *why.entry("resource kinds".into()).or_default() += 1;
            continue;
        };
        match cpu(&vfe0, &p, &fe, &r) {
            Ok(_) => {
                if has {
                    with_res += 1
                } else {
                    without += 1
                }
                ps_picks.push(p);
            }
            Err(e) => *why.entry(e.chars().take(60).collect()).or_default() += 1,
        }
    }
    println!("PS rejected: {why:?}");
    let vfe = graphics_frontend(&vsp).unwrap();
    let vsm = emit(&vfe, opts).unwrap();
    println!(
        "VS: {} instructions, wave{}; {} PS picked",
        vfe.insts.len(),
        vfe.accc.hw.wave_size(),
        ps_picks.len()
    );
    assert!(ps_picks.len() >= 8, "too few PS candidates");
    let (mut pass, mut exact, mut approx, mut bad, mut written) =
        (0, 0usize, 0usize, 0usize, 0usize);
    for (k, p) in ps_picks.iter().enumerate() {
        let fe = graphics_frontend(p).unwrap();
        if std::env::var("VISPOT_DUMP")
            .ok()
            .and_then(|v| v.parse::<usize>().ok())
            == Some(k)
        {
            println!(
                "PS {k}: ena {:#x} interps {:?} bindings {:?}",
                p.interface.ps.as_ref().unwrap().input_ena,
                p.interface.ps.as_ref().unwrap().interps,
                p.bindings
            );
            for i in &fe.insts {
                println!("    {:4x} {}", i.offset, i.to_llvm());
            }
        }
        let psm = emit(&fe, opts).unwrap();
        let res = resources(p, 1).unwrap();
        let want = cpu(&vfe, p, &fe, &res).unwrap();
        let got = unsafe { render(&gpu, &vsm, &psm, &res, &None) }
            .unwrap_or_else(|e| panic!("PS {k}: {e}"));
        let (mut e, mut a, mut b, mut disc) = (0, 0, 0, 0);
        let filtered =
            !psm.samplers.is_empty() && fe.insts.iter().any(|i| i.name.starts_with("image_sample"));
        for (px, w) in want.iter().enumerate() {
            match w {
                None => {
                    disc += 1;
                    if got[px] != [SENTINEL.to_bits(); 4] {
                        b += 1;
                    }
                }
                Some(c) => {
                    for ch in 0..4 {
                        let Some(x) = c[ch] else { continue };
                        written += 1;
                        if x == got[px][ch] {
                            e += 1;
                        } else if close(x, got[px][ch], filtered) {
                            a += 1;
                        } else {
                            if b < 3 {
                                println!(
                                    "  PS {k} px {px} ch {ch}: cpu {} gpu {}",
                                    f32::from_bits(x),
                                    f32::from_bits(got[px][ch])
                                );
                            }
                            b += 1;
                        }
                    }
                }
            }
        }
        println!(
            "PS {k:2}: wave{} {:4} insts, {} bindings, discarded {disc:4}: exact {e:5} approx {a:4} mismatch {b}",
            fe.accc.hw.wave_size(),
            fe.insts.len(),
            p.bindings.len(),
        );
        exact += e;
        approx += a;
        bad += b;
        pass += (b == 0) as usize;
    }
    println!(
        "graphics GPU vs CPU: {pass}/{} PS pass; {written} components, exact {exact} approx {approx} mismatch {bad}",
        ps_picks.len()
    );
    assert_eq!(bad, 0);
}

#[test]
#[ignore = "local: needs game files and a Vulkan 1.3 GPU"]
fn title_fetch_vs_renders_a_vertex_buffer_triangle() {
    let Some(file) = title::read_archive() else {
        eprintln!("SKIP: game files not available");
        return;
    };
    let Some(gpu) = Gpu::new() else {
        eprintln!("SKIP: no Vulkan 1.3 device");
        return;
    };
    let opts = EmitOptions {
        ftz32: false,
        ..Default::default()
    };
    // A fetch-shader VS with one float attribute and no resources, and a
    // resource-free PS without interpolants (its colour is a constant).
    let (mut vsp, mut psp) = (None, None);
    for rec in title::scan(&file) {
        if vsp.is_some() && psp.is_some() {
            break;
        }
        let Some(dxbc) = rec.inflate() else { continue };
        let Ok(c) = Container::parse(&dxbc) else {
            continue;
        };
        let Ok(p) = GraphicsProgram::from_container(&c) else {
            continue;
        };
        let Ok(fe) = graphics_frontend(&p) else {
            continue;
        };
        if emit(&fe, opts).is_err() {
            continue;
        }
        let g = &p.interface;
        match g.stage {
            Stage::Vertex if vsp.is_none() => {
                let v = g.vs.as_ref().unwrap();
                let float_in = g
                    .inputs
                    .iter()
                    .all(|e| e.comp == vispot_rdna2::sig::CompType::F32 || e.system_value != 0);
                if v.fetch_shader
                    && v.fetch.len() == 1
                    && v.fetch[0].ncomp >= 2
                    && p.bindings.is_empty()
                    && float_in
                {
                    vsp = Some(p);
                }
            }
            Stage::Pixel
                if psp.is_none()
                    && p.bindings.is_empty()
                    && g.ps.as_ref().unwrap().interps.is_empty()
                    && ok_ps(&p, &fe) =>
            {
                psp = Some(p);
            }
            _ => {}
        }
    }
    let (vsp, psp) = (vsp.expect("fetch VS"), psp.expect("constant PS"));
    let (vfe, pfe) = (
        graphics_frontend(&vsp).unwrap(),
        graphics_frontend(&psp).unwrap(),
    );
    let (vsm, psm) = (emit(&vfe, opts).unwrap(), emit(&pfe, opts).unwrap());
    let f = vsp.interface.vs.as_ref().unwrap().fetch[0];
    let verts: Vertices = Some((
        f.reg as u32,
        f.ncomp as u32,
        vec![
            [0.1, 0.15, 0.25, 1.0],
            [0.85, 0.3, 0.25, 1.0],
            [0.35, 0.9, 0.25, 1.0],
        ],
    ));
    let res = Res::default();
    let want = cpu_v(&vfe, &verts, &psp, &pfe, &res).unwrap();
    let got = unsafe { render(&gpu, &vsm, &psm, &res, &verts) }.unwrap();
    let (mut covered, mut bad, mut edge) = (0, 0, 0);
    for (px, w) in want.iter().enumerate() {
        let gpu_cov = got[px] != [SENTINEL.to_bits(); 4];
        match w {
            Some(c) => {
                if !gpu_cov {
                    edge += 1;
                    continue;
                }
                covered += 1;
                for ch in 0..4 {
                    if let Some(x) = c[ch]
                        && !close(x, got[px][ch], false)
                    {
                        bad += 1;
                    }
                }
            }
            None => edge += gpu_cov as usize,
        }
    }
    println!(
        "fetch VS ({} insts, attribute r{} x{} at v{}) + PS: {covered} covered pixels agree, {edge} edge-rule differences, {bad} colour mismatches",
        vfe.insts.len(),
        f.reg,
        f.ncomp,
        f.vgpr
    );
    // Coverage must agree except along edges (top-left rule vs this CPU raster).
    assert!(covered > 100 && bad == 0 && edge <= 2 * (W + H) as usize);
}

#[test]
#[ignore = "local: produces read-only archive offsets for the Windows slot-86 test"]
fn slot86_fixture() {
    use std::io::{Read, Seek, SeekFrom};
    // Two verified records in the current Scarlett dump. The Windows side
    // independently reads the same byte ranges through the launcher's G: drive.
    const VS_OFFSET: u64 = 69_238;
    const PS_OFFSET: u64 = 271_895_811;
    let Some(dir) = vispot_rdna2::corpus::game_dir() else {
        println!("SKIP slot86: game files unavailable");
        return;
    };
    let Ok(mut archive) = std::fs::File::open(dir.join(title::SHADERS_RPF)) else {
        println!("SKIP slot86: game files unavailable");
        return;
    };
    let mut read = |offset| {
        archive.seek(SeekFrom::Start(offset)).unwrap();
        let mut header = [0; 12];
        archive.read_exact(&mut header).unwrap();
        assert_eq!(
            header[..4],
            title::RECORD_MAGIC,
            "fixture record at {offset}"
        );
        let packed_len = u32::from_le_bytes(header[4..8].try_into().unwrap()) as usize;
        let unpacked_size = u32::from_le_bytes(header[8..12].try_into().unwrap()) as usize;
        assert!(packed_len <= 1 << 20 && unpacked_size <= 1 << 20);
        let mut packed = vec![0; packed_len];
        archive.read_exact(&mut packed).unwrap();
        title::PackedRecord {
            offset: offset as usize,
            packed: &packed,
            unpacked_size,
        }
        .inflate()
        .expect("fixture DXBC")
    };
    fn validate(words: &[u32]) {
        use std::io::Write;
        use std::process::{Command, Stdio};
        let mut child = Command::new("spirv-val")
            .args(["--target-env", "vulkan1.3", "-"])
            .stdin(Stdio::piped())
            .spawn()
            .expect("SPIR-V Tools validator");
        let bytes: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
        child.stdin.take().unwrap().write_all(&bytes).unwrap();
        assert!(child.wait().unwrap().success());
    }
    let vs = read(VS_OFFSET);
    let ps = read(PS_OFFSET);
    let vp = GraphicsProgram::from_container(&Container::parse(&vs).unwrap()).unwrap();
    let pp = GraphicsProgram::from_container(&Container::parse(&ps).unwrap()).unwrap();
    assert_eq!(vp.interface.stage, Stage::Vertex);
    assert_eq!(pp.interface.stage, Stage::Pixel);
    assert!(vp.bindings.is_empty() && pp.bindings.is_empty());

    let opts = EmitOptions {
        ftz32: false,
        ..Default::default()
    };
    let root = vispot_rdna2::rts0::RootSignature {
        version: 1,
        flags: 0,
        parameters: vec![],
        static_samplers: vec![],
    };
    let layout = vispot_rdna2::spirv::Vkd3dLayout {
        raw_cbv: false,
        table_cbv_ssbo: false,
    };
    for (bytes, link) in [(&vs, None), (&ps, Some(vs.as_slice()))] {
        let (t, relocations) =
            vispot_rdna2::translator::translate_graphics_vkd3d(bytes, link, opts, &root, layout)
                .unwrap();
        assert!(relocations.is_empty());
        validate(&t.emitted.words);
        let (t, relocations) =
            vispot_rdna2::translator::translate_graphics_hybrid(bytes, link, opts).unwrap();
        assert!(relocations.is_empty());
        validate(&t.emitted.words);
    }

    let vf = graphics_frontend(&vp).unwrap();
    let pf = graphics_frontend(&pp).unwrap();
    let result = cpu(&vf, &pp, &pf, &Res::default()).expect("CPU reference");
    let center = result[((H / 2) * W + W / 2) as usize].expect("center pixel covered");
    let rgba = center.map(|c| c.expect("shader writes RGBA"));
    println!(
        "slot86 {VS_OFFSET} {PS_OFFSET} {W} {H} {} {} {} {}",
        rgba[0], rgba[1], rgba[2], rgba[3]
    );
}
