//! Headless Vulkan mesh-shader test (VK_EXT_mesh_shader).
//!
//! 1. `synthetic_ngg_program_renders_exact_quads`: a hand-written wave64 NGG
//!    program (assembled offline with `llvm-mc -mcpu=gfx1030
//!    -mattr=+wavefrontsize64`; source in the comment below) is translated
//!    to a `MeshEXT` module and drawn with one workgroup. It checks the lane
//!    -> vertex/primitive mapping across both emulated halves and both
//!    console waves (`s3` wave index), the primitive index packing, the
//!    bit-31 cull, and that primitive slots no lane exports stay culled.
//!    Every pixel must be exactly red (left half) or green (right half).
//! 2. `title_mesh_pipelines_compile`: a fixed sample of title mesh shaders
//!    from `shaders.rpf` (read in memory) builds real mesh pipelines on the
//!    driver (output limits, interface). They are not executed: title code
//!    builds unbounded V#s from root addresses, which need real data.
//!
//! Skipped when no Vulkan 1.3 device with mesh shaders is present.
//! Run: `cargo test --release -p vispot-rdna2 --test gpu_mesh -- --ignored --nocapture`

use ash::vk;
use rspirv::dr::{Builder, Operand as SOp};
use rspirv::spirv::{
    AddressingModel, Capability, Decoration, ExecutionMode, ExecutionModel, FunctionControl,
    MemoryModel, StorageClass,
};
use vispot_rdna2::abi;
use vispot_rdna2::fssm::{ParamKind, ParamRecord, VsInfo};
use vispot_rdna2::sig::{CompType, Element, sv};
use vispot_rdna2::spirv::{EmitOptions, Emitted, ModuleStage, emit};
use vispot_rdna2::translator::{
    GraphicsProgram, GraphicsStage, MeshInfo, Stage, graphics_frontend,
};

const W: u32 = 32;
const H: u32 = 32;

/// ```text
/// s_bfe_u32 s3, s3, 0x40018                 ; wave index
/// v_mbcnt_lo_u32_b32 v0, -1, 0
/// v_mbcnt_hi_u32_b32 v0, -1, v0
/// v_lshl_add_u32 v0, s3, 6, v0              ; v0 = thread index
/// ; vertex n: x = -1 + (n>>2) + (n&1), y = (n&2) - 1, colour (1-(n>>2), n>>2, 0, 1)
/// v_lshrrev_b32 v9, 2, v0 ; v_and_b32 v10, 1, v0 ; v_add_nc_u32 v1, v9, v10
/// v_cvt_f32_u32 v1, v1 ; v_subrev_f32 v1, 1.0, v1
/// v_and_b32 v3, 2, v0 ; v_cvt_f32_u32 v3, v3 ; v_subrev_f32 v2, 1.0, v3
/// v_cvt_f32_u32 v5, v9 ; v_sub_f32 v4, 1.0, v5 ; v_mov_b32 v6, 0 ; v_mov_b32 v7, 1.0
/// v_cmpx_gt_u32 8, v0
/// exp param0, v4, v5, v6, v7
/// exp pos0, v1, v2, v6, v7 done
/// s_mov_b64 exec, -1
/// ; primitives: tid 0 (0,1,2), 33 (1,3,2), 34 culled (0,5,6), 64 (4,5,6), 65 (5,7,6)
/// v_mov_b32 v8, 0x200400 ; v_cmp_eq_u32 s[10:11], 33, v0 ; v_cndmask_b32 v8, v8, 0x200c01, s[10:11]
/// v_cmp_eq_u32 s[12:13], 34, v0 ; v_cndmask_b32 v8, v8, 0x80601400, s[12:13] ; s_or_b64 s[10:11], ..
/// v_cmp_eq_u32 s[12:13], 64, v0 ; v_cndmask_b32 v8, v8, 0x601404, s[12:13] ; s_or_b64 ..
/// v_cmp_eq_u32 s[12:13], 65, v0 ; v_cndmask_b32 v8, v8, 0x601c05, s[12:13] ; s_or_b64 ..
/// v_cmp_eq_u32 s[12:13], 0, v0 ; s_or_b64 exec, s[10:11], s[12:13]
/// exp prim, v8, off, off, off done
/// s_endpgm
/// ```
const NGG: [u32; 58] = [
    0x9383ff03, 0x00040018, 0xd7650000, 0x020100c1, 0xd7660000, 0x020200c1, //
    0xd7460000, 0x04010c03, 0x2c120082, 0x36140081, 0x4a021509, 0x7e020d01, //
    0x0a0202f2, 0x36060082, 0x7e060d03, 0x0a0406f2, 0x7e0a0d09, 0x08080af2, //
    0x7e0c0280, 0x7e0e02f2, 0x7da80088, 0xf800020f, 0x07060504, 0xf80008cf, //
    0x07060201, 0xbefe04c1, 0x7e1002ff, 0x00200400, 0xd4c2000a, 0x020200a1, //
    0xd5010008, 0x0029ff08, 0x00200c01, 0xd4c2000c, 0x020200a2, 0xd5010008, //
    0x0031ff08, 0x80601400, 0x888a0c0a, 0xd4c2000c, 0x020200c0, 0xd5010008, //
    0x0031ff08, 0x00601404, 0x888a0c0a, 0xd4c2000c, 0x020200ff, 0x00000041, //
    0xd5010008, 0x0031ff08, 0x00601c05, 0x888a0c0a, 0xd4c2000c, 0x02020080, //
    0x88fe0c0a, 0xf8000941, 0x00000008, 0xbf810000,
];

/// `NGG` with a wave-divergent region before a whole-group barrier, inserted
/// after the thread index (same assembler):
/// ```text
/// s_cmp_lg_u32 s3, 0        ; wave index != 0 ?
/// s_cbranch_scc1 1          ; waves 1+ skip the next instruction
/// v_mov_b32 v11, 0          ; wave 0 only
/// s_barrier                 ; every wave, once
/// ```
/// Title mesh programs have this shape around GS_ALLOC_REQ. Inside the
/// dispatch loop the waves reach the barrier on different iterations, which
/// is not uniform control flow and hung NVIDIA GPUs (Xid 109).
const DIVERGENT_BARRIER: [u32; 4] = [0xbf078003, 0xbf850001, 0x7e160280, 0xbf8a0000];

fn element(name: &str, sv_: u32, register: u32) -> Element {
    Element {
        name: name.into(),
        index: 0,
        system_value: sv_,
        comp: CompType::F32,
        register,
        mask: 0xf,
        rw_mask: 0,
        stream: 0,
    }
}

fn synthetic_program() -> GraphicsProgram {
    GraphicsProgram {
        code: NGG.iter().flat_map(|w| w.to_le_bytes()).collect(),
        user_sgprs: vispot_rdna2::translator::MESH_USER_SGPR_BASE,
        bindings: vec![],
        interface: GraphicsStage {
            stage: Stage::Mesh,
            wave32: false,
            inputs: vec![],
            outputs: vec![
                element("SV_Position", sv::POSITION, 0),
                element("COLOR", 0, 1),
            ],
            vs: Some(VsInfo {
                fetch_shader: false,
                fetch: vec![],
                params: vec![ParamRecord {
                    kind: ParamKind::Generic,
                    reg: 1,
                    param: 0,
                }],
            }),
            ps: None,
            mesh: Some(MeshInfo {
                lanes: 128,
                max_vertices: 128,
                max_primitives: 128,
                lds_bytes: 0,
            }),
            link: None,
        },
        hash: None,
    }
}

fn barrier_program() -> GraphicsProgram {
    let mut words = NGG.to_vec();
    words.splice(8..8, DIVERGENT_BARRIER);
    let mut p = synthetic_program();
    p.code = words.iter().flat_map(|w| w.to_le_bytes()).collect();
    p
}

/// Indices (in function layout order) of the blocks of every structured loop
/// (header up to its merge block) and of the blocks holding a barrier.
fn loops_and_barriers(words: &[u32]) -> (Vec<std::ops::Range<usize>>, Vec<usize>) {
    use rspirv::spirv::Op;
    let m = rspirv::dr::load_words(words).unwrap();
    let f = &m.functions[0];
    let index = |label: u32| {
        f.blocks
            .iter()
            .position(|b| b.label.as_ref().and_then(|l| l.result_id) == Some(label))
            .unwrap()
    };
    let (mut loops, mut barriers) = (vec![], vec![]);
    for (k, b) in f.blocks.iter().enumerate() {
        for i in &b.instructions {
            match i.class.opcode {
                Op::LoopMerge => loops.push(k..index(i.operands[0].unwrap_id_ref())),
                Op::ControlBarrier => barriers.push(k),
                _ => {}
            }
        }
    }
    (loops, barriers)
}

#[test]
fn divergent_barrier_runs_in_uniform_control_flow() {
    let p = barrier_program();
    let fe = graphics_frontend(&p).unwrap();
    let m = emit(&fe, EmitOptions::default()).unwrap();
    let (loops, barriers) = loops_and_barriers(&m.words);
    assert_eq!(barriers.len(), 1, "one workgroup barrier");
    assert_eq!(loops.len(), 2, "one dispatch loop per barrier phase");
    for l in &loops {
        assert!(
            !l.contains(&barriers[0]),
            "barrier block {} inside dispatch loop {l:?}",
            barriers[0]
        );
    }
    let ok = std::process::Command::new("spirv-val")
        .arg("--version")
        .output()
        .is_ok_and(|o| o.status.success());
    if !ok {
        eprintln!("SKIP spirv-val: not installed");
        return;
    }
    let path = std::path::PathBuf::from(env!("CARGO_TARGET_TMPDIR"))
        .join(format!("ngg-barrier-{}.spv", std::process::id()));
    let bytes: Vec<u8> = m.words.iter().flat_map(|w| w.to_le_bytes()).collect();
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

/// Fragment shader: `out[0] = in[location]` (or constant white with no input).
fn fragment(location: Option<u32>) -> Vec<u32> {
    let mut b = Builder::new();
    b.set_version(1, 6);
    b.capability(Capability::Shader);
    b.memory_model(AddressingModel::Logical, MemoryModel::GLSL450);
    let void = b.type_void();
    let f32t = b.type_float(32, None);
    let v4 = b.type_vector(f32t, 4);
    let po = b.type_pointer(None, StorageClass::Output, v4);
    let out = b.variable(po, None, StorageClass::Output, None);
    b.decorate(out, Decoration::Location, [SOp::LiteralBit32(0)]);
    let mut iface = vec![out];
    let input = location.map(|l| {
        let pi = b.type_pointer(None, StorageClass::Input, v4);
        let v = b.variable(pi, None, StorageClass::Input, None);
        b.decorate(v, Decoration::Location, [SOp::LiteralBit32(l)]);
        iface.push(v);
        v
    });
    let one = b.constant_bit32(f32t, 1.0f32.to_bits());
    let white = b.constant_composite(v4, [one, one, one, one]);
    let fnty = b.type_function(void, []);
    let f = b
        .begin_function(void, None, FunctionControl::NONE, fnty)
        .unwrap();
    b.begin_block(None).unwrap();
    let val = match input {
        Some(v) => b.load(v4, None, v, None, vec![]).unwrap(),
        None => white,
    };
    b.store(out, val, None, vec![]).unwrap();
    b.ret().unwrap();
    b.end_function().unwrap();
    b.entry_point(ExecutionModel::Fragment, f, "main", iface);
    b.execution_mode(f, ExecutionMode::OriginUpperLeft, []);
    use rspirv::binary::Assemble;
    b.module().assemble()
}

struct Gpu {
    _entry: ash::Entry,
    _instance: ash::Instance,
    dev: ash::Device,
    mesh: ash::ext::mesh_shader::Device,
    queue: vk::Queue,
    qfam: u32,
    name: String,
    mem: vk::PhysicalDeviceMemoryProperties,
    /// Mesh stage can require 32-wide subgroups (the translation's wave model).
    sized_mesh: bool,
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
                    let exts = instance.enumerate_device_extension_properties(p).ok()?;
                    if !exts
                        .iter()
                        .any(|e| e.extension_name_as_c_str() == Ok(ash::ext::mesh_shader::NAME))
                    {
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
            let mut sub = vk::PhysicalDeviceSubgroupSizeControlProperties::default();
            let mut p2 = vk::PhysicalDeviceProperties2::default().push_next(&mut sub);
            instance.get_physical_device_properties2(pdev, &mut p2);
            let sized_mesh = sub.min_subgroup_size <= 32
                && sub.max_subgroup_size >= 32
                && sub
                    .required_subgroup_size_stages
                    .contains(vk::ShaderStageFlags::MESH_EXT);
            if !sized_mesh && !(sub.min_subgroup_size == 32 && sub.max_subgroup_size == 32) {
                eprintln!("SKIP: mesh stage cannot run 32-wide subgroups");
                return None;
            }
            let qfam = instance
                .get_physical_device_queue_family_properties(pdev)
                .iter()
                .position(|q| q.queue_flags.contains(vk::QueueFlags::GRAPHICS))?
                as u32;
            let prio = [1.0f32];
            let qci = [vk::DeviceQueueCreateInfo::default()
                .queue_family_index(qfam)
                .queue_priorities(&prio)];
            let mut f12 = vk::PhysicalDeviceVulkan12Features::default()
                .buffer_device_address(true)
                .runtime_descriptor_array(true);
            let mut f13 = vk::PhysicalDeviceVulkan13Features::default()
                .dynamic_rendering(true)
                .subgroup_size_control(true)
                .maintenance4(true);
            let mut fm = vk::PhysicalDeviceMeshShaderFeaturesEXT::default().mesh_shader(true);
            let core = vk::PhysicalDeviceFeatures::default()
                .shader_int64(true)
                .shader_clip_distance(true)
                .shader_cull_distance(true);
            let exts = [ash::ext::mesh_shader::NAME.as_ptr()];
            let dci = vk::DeviceCreateInfo::default()
                .queue_create_infos(&qci)
                .enabled_extension_names(&exts)
                .enabled_features(&core)
                .push_next(&mut f12)
                .push_next(&mut f13)
                .push_next(&mut fm);
            let dev = instance.create_device(pdev, &dci, None).ok()?;
            let queue = dev.get_device_queue(qfam, 0);
            let mem = instance.get_physical_device_memory_properties(pdev);
            let mesh = ash::ext::mesh_shader::Device::new(&instance, &dev);
            Some(Gpu {
                _entry: entry,
                _instance: instance,
                dev,
                mesh,
                queue,
                qfam,
                name,
                mem,
                sized_mesh,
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

    /// Draws `groups` mesh workgroups into a cleared RGBA32F target; returns
    /// the pixels (row-major) or an error for pipeline / device failures.
    unsafe fn draw(
        &self,
        ms: &Emitted,
        fs: &[u32],
        groups: u32,
        push: &[u8],
    ) -> Result<Vec<[f32; 4]>, String> {
        unsafe {
            let d = &self.dev;
            let (img, view, _m) = {
                let img = d
                    .create_image(
                        &vk::ImageCreateInfo::default()
                            .image_type(vk::ImageType::TYPE_2D)
                            .format(vk::Format::R32G32B32A32_SFLOAT)
                            .extent(vk::Extent3D {
                                width: W,
                                height: H,
                                depth: 1,
                            })
                            .mip_levels(1)
                            .array_layers(1)
                            .samples(vk::SampleCountFlags::TYPE_1)
                            .usage(
                                vk::ImageUsageFlags::COLOR_ATTACHMENT
                                    | vk::ImageUsageFlags::TRANSFER_SRC,
                            ),
                        None,
                    )
                    .unwrap();
                let req = d.get_image_memory_requirements(img);
                let m = d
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
                d.bind_image_memory(img, m, 0).unwrap();
                let view = d
                    .create_image_view(
                        &vk::ImageViewCreateInfo::default()
                            .image(img)
                            .view_type(vk::ImageViewType::TYPE_2D)
                            .format(vk::Format::R32G32B32A32_SFLOAT)
                            .subresource_range(vk::ImageSubresourceRange {
                                aspect_mask: vk::ImageAspectFlags::COLOR,
                                level_count: 1,
                                layer_count: 1,
                                ..Default::default()
                            }),
                        None,
                    )
                    .unwrap();
                (img, view, m)
            };
            let bytes = (W * H * 16) as usize;
            let rb = d
                .create_buffer(
                    &vk::BufferCreateInfo::default()
                        .size(bytes as u64)
                        .usage(vk::BufferUsageFlags::TRANSFER_DST),
                    None,
                )
                .unwrap();
            let req = d.get_buffer_memory_requirements(rb);
            let rm = d
                .allocate_memory(
                    &vk::MemoryAllocateInfo::default()
                        .allocation_size(req.size)
                        .memory_type_index(self.mem_type(
                            req.memory_type_bits,
                            vk::MemoryPropertyFlags::HOST_VISIBLE
                                | vk::MemoryPropertyFlags::HOST_COHERENT,
                        )),
                    None,
                )
                .unwrap();
            d.bind_buffer_memory(rb, rm, 0).unwrap();

            let stages = vk::ShaderStageFlags::MESH_EXT | vk::ShaderStageFlags::FRAGMENT;
            let pcr = [vk::PushConstantRange::default()
                .stage_flags(stages)
                .size(abi::GFX_PC_SIZE)];
            let layout = d
                .create_pipeline_layout(
                    &vk::PipelineLayoutCreateInfo::default().push_constant_ranges(&pcr),
                    None,
                )
                .unwrap();
            let msm = d
                .create_shader_module(&vk::ShaderModuleCreateInfo::default().code(&ms.words), None)
                .unwrap();
            let fsm = d
                .create_shader_module(&vk::ShaderModuleCreateInfo::default().code(fs), None)
                .unwrap();
            let mut req32 = vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo::default()
                .required_subgroup_size(32);
            let mut mstage = vk::PipelineShaderStageCreateInfo::default()
                .stage(vk::ShaderStageFlags::MESH_EXT)
                .module(msm)
                .name(c"main");
            if self.sized_mesh {
                mstage = mstage.push_next(&mut req32);
            }
            let st = [
                mstage,
                vk::PipelineShaderStageCreateInfo::default()
                    .stage(vk::ShaderStageFlags::FRAGMENT)
                    .module(fsm)
                    .name(c"main"),
            ];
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
            let msi = vk::PipelineMultisampleStateCreateInfo::default()
                .rasterization_samples(vk::SampleCountFlags::TYPE_1);
            let att = [vk::PipelineColorBlendAttachmentState::default()
                .color_write_mask(vk::ColorComponentFlags::RGBA)];
            let cbs = vk::PipelineColorBlendStateCreateInfo::default().attachments(&att);
            let fmts = [vk::Format::R32G32B32A32_SFLOAT];
            let mut rinfo =
                vk::PipelineRenderingCreateInfo::default().color_attachment_formats(&fmts);
            let pci = vk::GraphicsPipelineCreateInfo::default()
                .stages(&st)
                .viewport_state(&vps)
                .rasterization_state(&rs)
                .multisample_state(&msi)
                .color_blend_state(&cbs)
                .layout(layout)
                .push_next(&mut rinfo);
            let pipe = d
                .create_graphics_pipelines(vk::PipelineCache::null(), &[pci], None)
                .map_err(|e| format!("pipeline: {:?}", e.1))?[0];

            let cpool = d
                .create_command_pool(
                    &vk::CommandPoolCreateInfo::default().queue_family_index(self.qfam),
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
            let range = vk::ImageSubresourceRange {
                aspect_mask: vk::ImageAspectFlags::COLOR,
                level_count: 1,
                layer_count: 1,
                ..Default::default()
            };
            let to_att = vk::ImageMemoryBarrier::default()
                .dst_access_mask(vk::AccessFlags::COLOR_ATTACHMENT_WRITE)
                .old_layout(vk::ImageLayout::UNDEFINED)
                .new_layout(vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL)
                .image(img)
                .subresource_range(range);
            d.cmd_pipeline_barrier(
                cb,
                vk::PipelineStageFlags::TOP_OF_PIPE,
                vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &[to_att],
            );
            let ca = [vk::RenderingAttachmentInfo::default()
                .image_view(view)
                .image_layout(vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL)
                .load_op(vk::AttachmentLoadOp::CLEAR)
                .store_op(vk::AttachmentStoreOp::STORE)
                .clear_value(vk::ClearValue {
                    color: vk::ClearColorValue { float32: [0.0; 4] },
                })];
            d.cmd_begin_rendering(
                cb,
                &vk::RenderingInfo::default()
                    .render_area(sc[0])
                    .layer_count(1)
                    .color_attachments(&ca),
            );
            d.cmd_bind_pipeline(cb, vk::PipelineBindPoint::GRAPHICS, pipe);
            d.cmd_push_constants(cb, layout, stages, 0, push);
            if groups != 0 {
                self.mesh.cmd_draw_mesh_tasks(cb, groups, 1, 1);
            }
            d.cmd_end_rendering(cb);
            let to_src = vk::ImageMemoryBarrier::default()
                .src_access_mask(vk::AccessFlags::COLOR_ATTACHMENT_WRITE)
                .dst_access_mask(vk::AccessFlags::TRANSFER_READ)
                .old_layout(vk::ImageLayout::COLOR_ATTACHMENT_OPTIMAL)
                .new_layout(vk::ImageLayout::TRANSFER_SRC_OPTIMAL)
                .image(img)
                .subresource_range(range);
            d.cmd_pipeline_barrier(
                cb,
                vk::PipelineStageFlags::COLOR_ATTACHMENT_OUTPUT,
                vk::PipelineStageFlags::TRANSFER,
                vk::DependencyFlags::empty(),
                &[],
                &[],
                &[to_src],
            );
            d.cmd_copy_image_to_buffer(
                cb,
                img,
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
                self.queue,
                &[vk::SubmitInfo::default().command_buffers(&[cb])],
                fence,
            )
            .map_err(|e| format!("{e:?}"))?;
            d.wait_for_fences(&[fence], true, 20_000_000_000)
                .map_err(|e| format!("GPU timeout/fault: {e:?}"))?;
            let p = d
                .map_memory(rm, 0, vk::WHOLE_SIZE, vk::MemoryMapFlags::empty())
                .unwrap() as *const u8;
            let raw = std::slice::from_raw_parts(p, bytes);
            let out = raw
                .as_chunks::<16>()
                .0
                .iter()
                .map(|t| {
                    [0, 1, 2, 3]
                        .map(|c| f32::from_le_bytes(t[4 * c..4 * c + 4].try_into().unwrap()))
                })
                .collect();
            d.unmap_memory(rm);
            d.destroy_fence(fence, None);
            d.destroy_command_pool(cpool, None);
            d.destroy_pipeline(pipe, None);
            d.destroy_shader_module(msm, None);
            d.destroy_shader_module(fsm, None);
            d.destroy_pipeline_layout(layout, None);
            d.destroy_buffer(rb, None);
            d.free_memory(rm, None);
            d.destroy_image_view(view, None);
            d.destroy_image(img, None);
            Ok(out)
        }
    }
}

#[test]
fn synthetic_ngg_module_validates() {
    let p = synthetic_program();
    let fe = graphics_frontend(&p).unwrap();
    let m = emit(&fe, EmitOptions::default()).unwrap();
    assert_eq!(m.stage, ModuleStage::Mesh);
    assert_eq!(m.local_size, [64, 1, 1]);
    let ok = std::process::Command::new("spirv-val")
        .arg("--version")
        .output()
        .is_ok_and(|o| o.status.success());
    if !ok {
        eprintln!("SKIP spirv-val: not installed");
        return;
    }
    let path = std::path::PathBuf::from(env!("CARGO_TARGET_TMPDIR"))
        .join(format!("ngg-{}.spv", std::process::id()));
    let bytes: Vec<u8> = m.words.iter().flat_map(|w| w.to_le_bytes()).collect();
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

#[test]
#[ignore = "local: needs a Vulkan 1.3 GPU with VK_EXT_mesh_shader"]
fn synthetic_ngg_program_renders_exact_quads() {
    renders_exact_quads(synthetic_program(), "synthetic NGG program");
}

/// The divergent-barrier program completes (no GPU hang) and draws the same.
#[test]
#[ignore = "local: needs a Vulkan 1.3 GPU with VK_EXT_mesh_shader"]
fn divergent_barrier_program_renders_exact_quads() {
    renders_exact_quads(barrier_program(), "divergent-barrier NGG program");
}

fn renders_exact_quads(p: GraphicsProgram, what: &str) {
    let Some(g) = Gpu::new() else {
        eprintln!("SKIP: no Vulkan 1.3 mesh-shader device");
        return;
    };
    let fe = graphics_frontend(&p).unwrap();
    let m = emit(&fe, EmitOptions::default()).unwrap();
    let fs = fragment(Some(1));
    let push = vec![0u8; abi::GFX_PC_SIZE as usize];
    let px = unsafe { g.draw(&m, &fs, 1, &push) }.unwrap();
    let (red, green) = ([1.0, 0.0, 0.0, 1.0], [0.0, 1.0, 0.0, 1.0]);
    let mut bad = vec![];
    for y in 0..H {
        for x in 0..W {
            let want = if x < W / 2 { red } else { green };
            let got = px[(y * W + x) as usize];
            if got != want {
                bad.push((x, y, got));
            }
        }
    }
    println!(
        "{}: {what}, {} of {} pixels wrong",
        g.name,
        bad.len(),
        W * H
    );
    assert!(
        bad.is_empty(),
        "first mismatches: {:?}",
        &bad[..bad.len().min(8)]
    );
}

/// Every 97th title mesh program that translates builds a mesh pipeline on
/// the driver (with a recording that binds it and draws zero groups).
#[test]
#[ignore = "local: needs game files and a Vulkan 1.3 GPU with VK_EXT_mesh_shader"]
fn title_mesh_pipelines_compile() {
    let Some(file) = vispot_rdna2::title::read_archive() else {
        eprintln!("SKIP: game files not available");
        return;
    };
    let Some(g) = Gpu::new() else {
        eprintln!("SKIP: no Vulkan 1.3 mesh-shader device");
        return;
    };
    let fs = fragment(None);
    let push = vec![0u8; abi::GFX_PC_SIZE as usize];
    let (mut built, mut seen) = (0, 0usize);
    for rec in vispot_rdna2::title::scan(&file) {
        let dxbc = rec.inflate().unwrap();
        let c = vispot_rdna2::dxbc::Container::parse(&dxbc).unwrap();
        if vispot_rdna2::title::shader_kind(&c) != Some(13) {
            continue;
        }
        seen += 1;
        if seen % 97 != 0 {
            continue;
        }
        let Ok(p) = GraphicsProgram::from_container(&c) else {
            continue;
        };
        let Ok(fe) = graphics_frontend(&p) else {
            continue;
        };
        let Ok(m) = emit(&fe, EmitOptions::default()) else {
            continue;
        };
        unsafe { g.draw(&m, &fs, 0, &push) }
            .unwrap_or_else(|e| panic!("mesh program #{seen}: {e}"));
        built += 1;
    }
    println!("{}: {built} title mesh pipelines built", g.name);
    assert!(built >= 50);
}

// ---------------------------------------------------------------------------
// Robustness programs (hang and fault classes seen on NVIDIA). All assembled
// offline with `llvm-mc -mcpu=gfx1030 -mattr=+wavefrontsize64`; none is
// built from game bytes. Each is `HEAD + <variant> + BODY + s_endpgm`.

/// Thread index: `v0 = wave * 64 + lane` (as in `NGG`).
const HEAD: [u32; 8] = [
    0x9383ff03, 0x00040018, 0xd7650000, 0x020100c1, 0xd7660000, 0x020200c1, //
    0xd7460000, 0x04010c03,
];

/// Every lane exports a vertex and a primitive (no EXEC mask):
/// ```text
/// ; vertex n: as in `NGG` (quad 0 = vertices 0-3 red, quad 1 = 4-7 green)
/// v_lshrrev_b32 v9, 2, v0 ; v_and_b32 v10, 1, v0 ; v_add_nc_u32 v1, v9, v10
/// v_cvt_f32_u32 v1, v1 ; v_subrev_f32 v1, 1.0, v1
/// v_and_b32 v3, 2, v0 ; v_cvt_f32_u32 v3, v3 ; v_subrev_f32 v2, 1.0, v3
/// v_cvt_f32_u32 v5, v9 ; v_sub_f32 v4, 1.0, v5 ; v_mov_b32 v6, 0 ; v_mov_b32 v7, 1.0
/// exp param0, v4, v5, v6, v7          ; BODY[12..14]
/// exp pos0, v1, v2, v6, v7 done
/// ; primitive n: b = 4 * (n >> 1), o = n & 1: (b + o, b + 1 + 2o, b + 2)
/// v_lshrrev_b32 v11, 1, v0 ; v_lshlrev_b32 v12, 2, v11 ; v_and_b32 v13, 1, v0
/// v_add_nc_u32 v14, v12, v13 ; v_lshl_add_u32 v15, v13, 1, v12 ; v_add_nc_u32 v15, 1, v15
/// v_add_nc_u32 v16, 2, v12
/// v_lshl_or_b32 v17, v15, 10, v14 ; v_lshl_or_b32 v17, v16, 20, v17
/// exp prim, v17, off, off, off done   ; BODY[28..30]
/// ```
/// Primitives 0-3 are the two quads; primitive 4+ names vertices 8 and up.
const BODY: [u32; 30] = [
    0x2c120082, 0x36140081, 0x4a021509, 0x7e020d01, 0x0a0202f2, 0x36060082, //
    0x7e060d03, 0x0a0406f2, 0x7e0a0d09, 0x08080af2, 0x7e0c0280, 0x7e0e02f2, //
    0xf800020f, 0x07060504, 0xf80008cf, 0x07060201, 0x2c160081, 0x34181682, //
    0x361a0081, 0x4a1c1b0c, 0xd746000f, 0x0431030d, 0x4a1e1e81, 0x4a201882, //
    0xd76f0011, 0x0439150f, 0xd76f0011, 0x04452910, 0xf8000941, 0x00000011,
];
const ENDPGM: u32 = 0xbf810000;
const S_BARRIER: u32 = 0xbf8a0000;

fn program(words: &[u32], lanes: u16, max_v: u16, max_p: u16) -> GraphicsProgram {
    let mut p = synthetic_program();
    p.code = words.iter().flat_map(|w| w.to_le_bytes()).collect();
    p.interface.mesh = Some(MeshInfo {
        lanes,
        max_vertices: max_v,
        max_primitives: max_p,
        lds_bytes: 0,
    });
    p
}

fn concat(parts: &[&[u32]]) -> Vec<u32> {
    parts.iter().flat_map(|p| p.iter().copied()).collect()
}

/// Every lane exports, but only 8 vertices / 8 primitives are declared:
/// lanes 8+ write past both maxima, and primitives 4-7 name vertices 8-15
/// (past the vertex count). The NVIDIA references hit MMU faults on such
/// writes; hardware drops them.
fn overrun_program() -> GraphicsProgram {
    program(&concat(&[&HEAD, &BODY, &[ENDPGM]]), 128, 8, 8)
}

/// Wave 1 ends before a whole-group barrier (an early exit around it):
/// ```text
/// s_cmp_eq_u32 s3, 1 ; s_cbranch_scc1 31 (-> s_endpgm) ; s_barrier
/// ```
fn early_exit_program() -> GraphicsProgram {
    let pre = [0xbf068103, 0xbf85001f, S_BARRIER];
    program(&concat(&[&HEAD, &pre, &BODY, &[ENDPGM]]), 128, 8, 8)
}

/// Early exit, a barrier, a wave-divergent region, a second barrier:
/// ```text
/// s_cmp_eq_u32 s3, 1 ; s_cbranch_scc1 35 (-> s_endpgm) ; s_barrier
/// s_cmp_eq_u32 s3, 0 ; s_cbranch_scc1 1 ; v_mov_b32 v11, 0 ; s_barrier
/// ```
fn two_barrier_program() -> GraphicsProgram {
    let pre = [
        0xbf068103, 0xbf850023, S_BARRIER, 0xbf068003, 0xbf850001, 0x7e160280, S_BARRIER,
    ];
    program(&concat(&[&HEAD, &pre, &BODY, &[ENDPGM]]), 128, 8, 8)
}

/// A wave-divergent barrier the branches rejoin after (wave 0 runs one
/// barrier fewer): no uniform placement exists.
/// ```text
/// s_cmp_eq_u32 s3, 0 ; s_cbranch_scc1 1 ; s_barrier ; s_barrier
/// ```
fn rejoining_barrier_program() -> GraphicsProgram {
    let pre = [0xbf068003, 0xbf850001, S_BARRIER, S_BARRIER];
    program(&concat(&[&HEAD, &pre, &BODY, &[ENDPGM]]), 128, 8, 8)
}

/// A barrier inside a (uniform) loop:
/// ```text
/// s_mov_b32 s20, 2
/// L: s_barrier ; s_sub_u32 s20, s20, 1 ; s_cmp_lg_u32 s20, 0 ; s_cbranch_scc1 L (-4)
/// ```
fn loop_barrier_program() -> GraphicsProgram {
    let pre = [0xbe940382, S_BARRIER, 0x80948114, 0xbf078014, 0xbf85fffc];
    program(&concat(&[&HEAD, &pre, &BODY, &[ENDPGM]]), 128, 8, 8)
}

/// Exports, then a loop that never ends (`L: s_branch L`).
fn runaway_program() -> GraphicsProgram {
    program(&concat(&[&HEAD, &BODY, &[0xbf82ffff, ENDPGM]]), 128, 8, 8)
}

/// A legitimate 100,000-iteration scalar loop before the exports:
/// ```text
/// s_mov_b32 s20, 100000
/// L: s_sub_u32 s20, s20, 1 ; s_cmp_lg_u32 s20, 0 ; s_cbranch_scc1 L (-3)
/// ```
fn long_loop_program() -> GraphicsProgram {
    let pre = [0xbe9403ff, 100_000, 0x80948114, 0xbf078014, 0xbf85fffd];
    program(&concat(&[&HEAD, &pre, &BODY, &[ENDPGM]]), 128, 8, 8)
}

/// A 32-thread wave64 group whose quads come from lanes 32-39 (lanes 0-7
/// take thread indices 32-39 and export only culled or off-screen data):
/// ```text
/// v_xor_b32 v0, 32, v0                      ; after HEAD
/// v_add_nc_u32 v17, 0x2008020, v17          ; before `exp prim`: indices + 32
/// ```
fn upper_lanes_program() -> GraphicsProgram {
    let words = concat(&[
        &HEAD,
        &[0x3a0000a0],
        &BODY[..28],
        &[0x4a2222ff, 0x02008020],
        &BODY[28..],
        &[ENDPGM],
    ]);
    program(&words, 32, 64, 64)
}

/// LDS ranges: writes 1.0 at byte 512, at 0xfffffffc (its end wraps to 0)
/// and at 0; reads all three back. Red gets the first two reads added (they
/// must be 0), blue is the read of byte 0 (1.0 when LDS is allocated, 0 with
/// no LDS):
/// ```text
/// v_mov_b32 v20, 1.0 ; v_mov_b32 v21, 0x200 ; v_mov_b32 v22, -4 ; v_mov_b32 v25, 0
/// ds_write_b32 v21, v20 ; ds_write_b32 v22, v20 ; ds_write_b32 v25, v20
/// s_waitcnt lgkmcnt(0)
/// ds_read_b32 v23, v21 ; ds_read_b32 v24, v22 ; ds_read_b32 v26, v25
/// v_add_f32 v4, v4, v23 ; v_add_f32 v4, v4, v24
/// exp param0, v4, v5, v26, v7               ; replaces BODY[12..14]
/// ```
fn lds_range_program(lds: u32) -> GraphicsProgram {
    let lds_part = [
        0x7e2802f2, 0x7e2a02ff, 0x00000200, 0x7e2c02c4, 0x7e320280, //
        0xd8340000, 0x00001415, 0xd8340000, 0x00001416, 0xd8340000, 0x00001419, //
        0xbf8cc07f, //
        0xd8d80000, 0x17000015, 0xd8d80000, 0x18000016, 0xd8d80000, 0x1a000019, //
        0x06082f04, 0x06083104, //
        0xf800020f, 0x071a0504,
    ];
    let words = concat(&[&HEAD, &BODY[..12], &lds_part, &BODY[14..], &[ENDPGM]]);
    let mut p = program(&words, 128, 8, 8);
    p.interface.mesh.as_mut().unwrap().lds_bytes = lds;
    p
}

fn spirv_val(words: &[u32], what: &str) {
    let ok = std::process::Command::new("spirv-val")
        .arg("--version")
        .output()
        .is_ok_and(|o| o.status.success());
    if !ok {
        eprintln!("SKIP spirv-val: not installed");
        return;
    }
    let path = std::path::PathBuf::from(env!("CARGO_TARGET_TMPDIR")).join(format!(
        "ngg-{}-{}.spv",
        what.replace(' ', "-"),
        std::process::id()
    ));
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
        "{what}: {}",
        String::from_utf8_lossy(&out.stderr)
    );
}

/// Operands (as constants) of the module's `OpSetMeshOutputsEXT`.
fn mesh_output_counts(words: &[u32]) -> (u32, u32) {
    use rspirv::spirv::Op;
    let m = rspirv::dr::load_words(words).unwrap();
    let konst = |id: u32| {
        m.types_global_values
            .iter()
            .find(|i| i.result_id == Some(id) && i.class.opcode == Op::Constant)
            .map(|i| match i.operands[0] {
                SOp::LiteralBit32(v) => v,
                _ => unreachable!(),
            })
            .unwrap()
    };
    let i = m.functions[0]
        .blocks
        .iter()
        .flat_map(|b| b.instructions.iter())
        .find(|i| i.class.opcode == Op::SetMeshOutputsEXT)
        .expect("SetMeshOutputsEXT");
    (
        konst(i.operands[0].unwrap_id_ref()),
        konst(i.operands[1].unwrap_id_ref()),
    )
}

#[test]
fn mesh_output_counts_follow_maxima_and_threads() {
    // Declared maxima below the thread count: the maxima.
    let m = emit(
        &graphics_frontend(&overrun_program()).unwrap(),
        EmitOptions::default(),
    )
    .unwrap();
    assert_eq!(mesh_output_counts(&m.words), (8, 8));
    spirv_val(&m.words, "overrun");
    // Maxima above the thread count: no lane can export past the threads.
    let p = program(&concat(&[&HEAD, &BODY, &[ENDPGM]]), 64, 256, 256);
    let m = emit(&graphics_frontend(&p).unwrap(), EmitOptions::default()).unwrap();
    assert_eq!(mesh_output_counts(&m.words), (64, 64));
    spirv_val(&m.words, "maxima over threads");
}

/// A 32-thread wave64 mesh group runs as one whole wave (lanes 32-63
/// present), not refused as a partial wave.
#[test]
fn partial_wave64_mesh_group_spans_whole_wave() {
    let m = emit(
        &graphics_frontend(&upper_lanes_program()).unwrap(),
        EmitOptions::default(),
    )
    .unwrap();
    assert_eq!(m.local_size, [32, 1, 1], "one console wave in two halves");
    assert_eq!(mesh_output_counts(&m.words), (64, 64));
    spirv_val(&m.words, "upper lanes");
}

/// Barrier placements: an early exit around a barrier and a second barrier
/// after a divergent region are dispatch phases (barriers at function
/// level, outside every loop); barriers without a uniform placement are
/// refused instead of being left in a dispatch loop.
#[test]
fn mesh_barrier_variants_are_uniform_or_refused() {
    for (p, what, nbar) in [
        (early_exit_program(), "early exit", 1),
        (two_barrier_program(), "two barriers", 2),
    ] {
        let fe = graphics_frontend(&p).unwrap();
        let plan = vispot_rdna2::spirv::mesh_barrier_plan(&fe);
        assert_eq!(plan.phase.len(), nbar, "{what}: {plan:?}");
        assert!(plan.residual.is_empty(), "{what}: {plan:?}");
        let m = emit(&fe, EmitOptions::default()).unwrap();
        let (loops, barriers) = loops_and_barriers(&m.words);
        assert_eq!(barriers.len(), nbar, "{what}");
        assert_eq!(loops.len(), nbar + 1, "{what}: one dispatch loop per phase");
        for b in &barriers {
            assert!(
                !loops.iter().any(|l| l.contains(b)),
                "{what}: barrier in a loop"
            );
        }
        spirv_val(&m.words, what);
    }
    for (p, what) in [
        (rejoining_barrier_program(), "rejoining branch"),
        (loop_barrier_program(), "loop"),
    ] {
        let fe = graphics_frontend(&p).unwrap();
        assert!(
            !vispot_rdna2::spirv::mesh_barrier_plan(&fe)
                .residual
                .is_empty(),
            "{what}"
        );
        let err = emit(&fe, EmitOptions::default()).unwrap_err().to_string();
        assert!(err.contains("uniform control flow"), "{what}: {err}");
    }
}

/// The dispatch-loop bound reads the dispatch size (`NumWorkgroups`).
#[test]
fn mesh_loop_bound_scales_with_dispatch() {
    let m = emit(
        &graphics_frontend(&runaway_program()).unwrap(),
        EmitOptions::default(),
    )
    .unwrap();
    let md = rspirv::dr::load_words(&m.words).unwrap();
    let nwg = md.annotations.iter().any(|i| {
        i.class.opcode == rspirv::spirv::Op::Decorate
            && i.operands.get(1) == Some(&SOp::Decoration(Decoration::BuiltIn))
            && i.operands.get(2) == Some(&SOp::BuiltIn(rspirv::spirv::BuiltIn::NumWorkgroups))
    });
    assert!(nwg, "NumWorkgroups built-in");
    spirv_val(&m.words, "runaway");
}

#[test]
fn lds_range_modules_validate() {
    for lds in [0, 512] {
        let m = emit(
            &graphics_frontend(&lds_range_program(lds)).unwrap(),
            EmitOptions::default(),
        )
        .unwrap();
        spirv_val(&m.words, &format!("lds {lds}"));
    }
}

/// Draws `groups` groups and checks every pixel: `left` / `right` halves.
fn renders_quads(m: &Emitted, groups: u32, what: &str, left: [f32; 4], right: [f32; 4]) {
    let Some(g) = Gpu::new() else {
        eprintln!("SKIP: no Vulkan 1.3 mesh-shader device");
        return;
    };
    let fs = fragment(Some(1));
    let push = vec![0u8; abi::GFX_PC_SIZE as usize];
    let t = std::time::Instant::now();
    let px = unsafe { g.draw(m, &fs, groups, &push) }.unwrap();
    let mut bad = vec![];
    for y in 0..H {
        for x in 0..W {
            let want = if x < W / 2 { left } else { right };
            let got = px[(y * W + x) as usize];
            if got != want {
                bad.push((x, y, got));
            }
        }
    }
    println!(
        "{}: {what}, {groups} groups, {:?}, {} of {} pixels wrong",
        g.name,
        t.elapsed(),
        bad.len(),
        W * H
    );
    assert!(
        bad.is_empty(),
        "{what}: first mismatches {:?}",
        &bad[..bad.len().min(8)]
    );
}

const RED: [f32; 4] = [1.0, 0.0, 0.0, 1.0];
const GREEN: [f32; 4] = [0.0, 1.0, 0.0, 1.0];

fn emitted(p: &GraphicsProgram) -> Emitted {
    emit(&graphics_frontend(p).unwrap(), EmitOptions::default()).unwrap()
}

/// Exports past the maxima and primitives naming vertices past the count
/// are dropped / culled: exactly the two quads, no device fault.
#[test]
#[ignore = "local: needs a Vulkan 1.3 GPU with VK_EXT_mesh_shader"]
fn overrun_exports_are_bounded_on_gpu() {
    renders_quads(
        &emitted(&overrun_program()),
        64,
        "overrun exports",
        RED,
        GREEN,
    );
}

#[test]
#[ignore = "local: needs a Vulkan 1.3 GPU with VK_EXT_mesh_shader"]
fn barrier_variants_complete_on_gpu() {
    renders_quads(
        &emitted(&early_exit_program()),
        64,
        "early exit",
        RED,
        GREEN,
    );
    renders_quads(
        &emitted(&two_barrier_program()),
        64,
        "two barriers",
        RED,
        GREEN,
    );
}

#[test]
#[ignore = "local: needs a Vulkan 1.3 GPU with VK_EXT_mesh_shader"]
fn upper_lanes_export_on_gpu() {
    renders_quads(
        &emitted(&upper_lanes_program()),
        1,
        "lanes 32-63",
        RED,
        GREEN,
    );
}

/// A runaway loop ends at a (test-sized) dispatch budget: 64 groups share
/// 4,096 iterations, 64 each. The exports before it land.
#[test]
#[ignore = "local: needs a Vulkan 1.3 GPU with VK_EXT_mesh_shader"]
fn runaway_loop_ends_at_dispatch_budget_on_gpu() {
    let m =
        vispot_rdna2::spirv::with_mesh_trip_bounds(
            4096,
            1,
            1 << 20,
            || emitted(&runaway_program()),
        );
    renders_quads(&m, 64, "runaway loop", RED, GREEN);
}

/// A legitimate long loop is not cut by the default bound.
#[test]
#[ignore = "local: needs a Vulkan 1.3 GPU with VK_EXT_mesh_shader"]
fn long_loop_completes_on_gpu() {
    renders_quads(
        &emitted(&long_loop_program()),
        4,
        "100k-iteration loop",
        RED,
        GREEN,
    );
}

/// LDS reads past the allocation (or with no LDS) return 0 and such writes
/// are dropped (they must not alias byte 0).
#[test]
#[ignore = "local: needs a Vulkan 1.3 GPU with VK_EXT_mesh_shader"]
fn lds_out_of_range_reads_zero_on_gpu() {
    let blue = |c: [f32; 4]| [c[0], c[1], 1.0, c[3]];
    renders_quads(
        &emitted(&lds_range_program(512)),
        4,
        "LDS 512 B",
        blue(RED),
        blue(GREEN),
    );
    renders_quads(&emitted(&lds_range_program(0)), 4, "no LDS", RED, GREEN);
}
