//! Can long-running compute stall a context switch (NVIDIA Xid 109) on this machine?
//!
//! `cargo run --release -p vispot-rdna2 --example preempt_probe -- <ms per workgroup> <groups> [compete]`
//!
//! Dispatches `groups` workgroups of 32 invocations that each spin (ALU only, finite) for about
//! `ms` milliseconds, calibrated first with one short dispatch. With `compete`, a second
//! VkDevice on the same GPU (its own channel) submits a tiny buffer fill every millisecond
//! while the spin runs and reports its worst wait: a small worst wait means the driver switched
//! contexts mid-dispatch; a wait close to the spin time means it could not. Check
//! `journalctl -k | grep Xid` after a run. Keep durations short and hold the shared run lock.

use ash::vk;
use rspirv::binary::Assemble;
use rspirv::dr::{Builder, Operand};
use rspirv::spirv::{
    AddressingModel, BuiltIn, Capability, Decoration, ExecutionMode, ExecutionModel,
    FunctionControl, LoopControl, MemoryModel, StorageClass,
};
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::{Duration, Instant};

/// `x = gid; for (i = 0; i < pc.iters; i++) x = lcg(x) ^ (x >> 13); buf[gid] = x;`
fn spin_module() -> Vec<u32> {
    let mut b = Builder::new();
    b.set_version(1, 3);
    b.capability(Capability::Shader);
    b.memory_model(AddressingModel::Logical, MemoryModel::GLSL450);
    let void = b.type_void();
    let u32t = b.type_int(32, 0);
    let boolt = b.type_bool();
    let v3 = b.type_vector(u32t, 3);
    let p_in_v3 = b.type_pointer(None, StorageClass::Input, v3);
    let gid = b.variable(p_in_v3, None, StorageClass::Input, None);
    b.decorate(
        gid,
        Decoration::BuiltIn,
        [Operand::BuiltIn(BuiltIn::GlobalInvocationId)],
    );
    let pc_t = b.type_struct([u32t]);
    b.decorate(pc_t, Decoration::Block, []);
    b.member_decorate(pc_t, 0, Decoration::Offset, [Operand::LiteralBit32(0)]);
    let p_pc = b.type_pointer(None, StorageClass::PushConstant, pc_t);
    let pc = b.variable(p_pc, None, StorageClass::PushConstant, None);
    let rta = b.type_runtime_array(u32t);
    b.decorate(rta, Decoration::ArrayStride, [Operand::LiteralBit32(4)]);
    let buf_t = b.type_struct([rta]);
    b.decorate(buf_t, Decoration::Block, []);
    b.member_decorate(buf_t, 0, Decoration::Offset, [Operand::LiteralBit32(0)]);
    let p_buf = b.type_pointer(None, StorageClass::StorageBuffer, buf_t);
    let buf = b.variable(p_buf, None, StorageClass::StorageBuffer, None);
    b.decorate(buf, Decoration::DescriptorSet, [Operand::LiteralBit32(0)]);
    b.decorate(buf, Decoration::Binding, [Operand::LiteralBit32(0)]);
    let p_pc_u32 = b.type_pointer(None, StorageClass::PushConstant, u32t);
    let p_sb_u32 = b.type_pointer(None, StorageClass::StorageBuffer, u32t);
    let p_fn_u32 = b.type_pointer(None, StorageClass::Function, u32t);
    let c0 = b.constant_bit32(u32t, 0);
    let c1 = b.constant_bit32(u32t, 1);
    let c13 = b.constant_bit32(u32t, 13);
    let ca = b.constant_bit32(u32t, 1_664_525);
    let cc = b.constant_bit32(u32t, 1_013_904_223);
    let fnty = b.type_function(void, []);
    let main = b
        .begin_function(void, None, FunctionControl::NONE, fnty)
        .unwrap();
    b.begin_block(None).unwrap();
    let iv = b.variable(p_fn_u32, None, StorageClass::Function, None);
    let xv = b.variable(p_fn_u32, None, StorageClass::Function, None);
    let g = b.load(v3, None, gid, None, []).unwrap();
    let gx = b.composite_extract(u32t, None, g, [0]).unwrap();
    let pit = b.access_chain(p_pc_u32, None, pc, [c0]).unwrap();
    let iters = b.load(u32t, None, pit, None, []).unwrap();
    b.store(iv, c0, None, []).unwrap();
    b.store(xv, gx, None, []).unwrap();
    let (header, body, cont, merge) = (b.id(), b.id(), b.id(), b.id());
    b.branch(header).unwrap();
    b.begin_block(Some(header)).unwrap();
    let i = b.load(u32t, None, iv, None, []).unwrap();
    let go = b.u_less_than(boolt, None, i, iters).unwrap();
    b.loop_merge(merge, cont, LoopControl::NONE, []).unwrap();
    b.branch_conditional(go, body, merge, []).unwrap();
    b.begin_block(Some(body)).unwrap();
    let x = b.load(u32t, None, xv, None, []).unwrap();
    let m = b.i_mul(u32t, None, x, ca).unwrap();
    let a = b.i_add(u32t, None, m, cc).unwrap();
    let s = b.shift_right_logical(u32t, None, x, c13).unwrap();
    let x1 = b.bitwise_xor(u32t, None, a, s).unwrap();
    b.store(xv, x1, None, []).unwrap();
    b.branch(cont).unwrap();
    b.begin_block(Some(cont)).unwrap();
    let i1 = b.i_add(u32t, None, i, c1).unwrap();
    b.store(iv, i1, None, []).unwrap();
    b.branch(header).unwrap();
    b.begin_block(Some(merge)).unwrap();
    let x = b.load(u32t, None, xv, None, []).unwrap();
    let dst = b.access_chain(p_sb_u32, None, buf, [c0, gx]).unwrap();
    b.store(dst, x, None, []).unwrap();
    b.ret().unwrap();
    b.end_function().unwrap();
    b.entry_point(ExecutionModel::GLCompute, main, "main", [gid]);
    b.execution_mode(main, ExecutionMode::LocalSize, [32, 1, 1]);
    b.module().assemble()
}

struct Dev {
    _entry: ash::Entry,
    instance: ash::Instance,
    d: ash::Device,
    q: vk::Queue,
    qfam: u32,
    period_ns: f64,
    mp: vk::PhysicalDeviceMemoryProperties,
}

unsafe fn device() -> Dev {
    unsafe {
        let entry = ash::Entry::load().expect("loader");
        let app = vk::ApplicationInfo::default().api_version(vk::API_VERSION_1_3);
        let instance = entry
            .create_instance(
                &vk::InstanceCreateInfo::default().application_info(&app),
                None,
            )
            .expect("instance");
        let want = std::env::var("VISPOT_GPU").ok();
        let mut devs: Vec<(i32, vk::PhysicalDevice)> = instance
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
                (rank, p)
            })
            .collect();
        devs.sort_by_key(|d| d.0);
        let pdev = devs[0].1;
        let props = instance.get_physical_device_properties(pdev);
        let qfam = instance
            .get_physical_device_queue_family_properties(pdev)
            .iter()
            .position(|q| {
                q.queue_flags
                    .contains(vk::QueueFlags::GRAPHICS | vk::QueueFlags::COMPUTE)
            })
            .expect("graphics+compute queue") as u32;
        let prio = [1.0f32];
        let qci = [vk::DeviceQueueCreateInfo::default()
            .queue_family_index(qfam)
            .queue_priorities(&prio)];
        let d = instance
            .create_device(
                pdev,
                &vk::DeviceCreateInfo::default().queue_create_infos(&qci),
                None,
            )
            .expect("device");
        let q = d.get_device_queue(qfam, 0);
        let mp = instance.get_physical_device_memory_properties(pdev);
        Dev {
            _entry: entry,
            instance,
            d,
            q,
            qfam,
            period_ns: props.limits.timestamp_period as f64,
            mp,
        }
    }
}

impl Dev {
    unsafe fn buffer(&self, size: u64) -> (vk::Buffer, vk::DeviceMemory) {
        unsafe {
            let b = self
                .d
                .create_buffer(
                    &vk::BufferCreateInfo::default().size(size).usage(
                        vk::BufferUsageFlags::STORAGE_BUFFER | vk::BufferUsageFlags::TRANSFER_DST,
                    ),
                    None,
                )
                .unwrap();
            let req = self.d.get_buffer_memory_requirements(b);
            let t = (0..self.mp.memory_type_count)
                .find(|&k| req.memory_type_bits >> k & 1 != 0)
                .unwrap();
            let m = self
                .d
                .allocate_memory(
                    &vk::MemoryAllocateInfo::default()
                        .allocation_size(req.size)
                        .memory_type_index(t),
                    None,
                )
                .unwrap();
            self.d.bind_buffer_memory(b, m, 0).unwrap();
            (b, m)
        }
    }

    unsafe fn one_shot(&self, rec: impl FnOnce(vk::CommandBuffer)) -> Result<(), vk::Result> {
        unsafe {
            let pool = self.d.create_command_pool(
                &vk::CommandPoolCreateInfo::default().queue_family_index(self.qfam),
                None,
            )?;
            let cb = self.d.allocate_command_buffers(
                &vk::CommandBufferAllocateInfo::default()
                    .command_pool(pool)
                    .command_buffer_count(1),
            )?[0];
            self.d
                .begin_command_buffer(cb, &vk::CommandBufferBeginInfo::default())?;
            rec(cb);
            self.d.end_command_buffer(cb)?;
            let f = self.d.create_fence(&vk::FenceCreateInfo::default(), None)?;
            let r = self
                .d
                .queue_submit(
                    self.q,
                    &[vk::SubmitInfo::default().command_buffers(&[cb])],
                    f,
                )
                .and_then(|_| self.d.wait_for_fences(&[f], true, 30_000_000_000));
            self.d.destroy_fence(f, None);
            self.d.destroy_command_pool(pool, None);
            r
        }
    }
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let ms: f64 = args
        .first()
        .and_then(|v| v.parse().ok())
        .expect("ms per workgroup");
    let groups: u32 = args.get(1).and_then(|v| v.parse().ok()).expect("groups");
    let compete = args.get(2).is_some_and(|a| a == "compete");
    assert!(ms <= 8000.0, "keep probes short");
    unsafe {
        let dv = device();
        let d = &dv.d;
        let words = spin_module();
        if let Ok(p) = std::env::var("PREEMPT_PROBE_SPV") {
            let bytes: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
            std::fs::write(p, bytes).expect("write module");
        }
        let sm = d
            .create_shader_module(&vk::ShaderModuleCreateInfo::default().code(&words), None)
            .unwrap();
        let lb = [vk::DescriptorSetLayoutBinding::default()
            .binding(0)
            .descriptor_type(vk::DescriptorType::STORAGE_BUFFER)
            .descriptor_count(1)
            .stage_flags(vk::ShaderStageFlags::COMPUTE)];
        let dsl = d
            .create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default().bindings(&lb),
                None,
            )
            .unwrap();
        let pcr = [vk::PushConstantRange::default()
            .stage_flags(vk::ShaderStageFlags::COMPUTE)
            .size(4)];
        let layout = d
            .create_pipeline_layout(
                &vk::PipelineLayoutCreateInfo::default()
                    .set_layouts(&[dsl])
                    .push_constant_ranges(&pcr),
                None,
            )
            .unwrap();
        let pipe = d
            .create_compute_pipelines(
                vk::PipelineCache::null(),
                &[vk::ComputePipelineCreateInfo::default()
                    .stage(
                        vk::PipelineShaderStageCreateInfo::default()
                            .stage(vk::ShaderStageFlags::COMPUTE)
                            .module(sm)
                            .name(c"main"),
                    )
                    .layout(layout)],
                None,
            )
            .unwrap()[0];
        let (buf, bmem) = dv.buffer(4 * 32 * groups.max(1) as u64);
        let ps = [vk::DescriptorPoolSize {
            ty: vk::DescriptorType::STORAGE_BUFFER,
            descriptor_count: 1,
        }];
        let pool = d
            .create_descriptor_pool(
                &vk::DescriptorPoolCreateInfo::default()
                    .max_sets(1)
                    .pool_sizes(&ps),
                None,
            )
            .unwrap();
        let set = d
            .allocate_descriptor_sets(
                &vk::DescriptorSetAllocateInfo::default()
                    .descriptor_pool(pool)
                    .set_layouts(&[dsl]),
            )
            .unwrap()[0];
        let bi = [vk::DescriptorBufferInfo::default()
            .buffer(buf)
            .range(vk::WHOLE_SIZE)];
        d.update_descriptor_sets(
            &[vk::WriteDescriptorSet::default()
                .dst_set(set)
                .dst_binding(0)
                .descriptor_type(vk::DescriptorType::STORAGE_BUFFER)
                .buffer_info(&bi)],
            &[],
        );
        let qp = d
            .create_query_pool(
                &vk::QueryPoolCreateInfo::default()
                    .query_type(vk::QueryType::TIMESTAMP)
                    .query_count(2),
                None,
            )
            .unwrap();
        // GPU time of one dispatch of `g` groups spinning `iters`.
        let run = |iters: u32, g: u32| -> Result<f64, vk::Result> {
            dv.one_shot(|cb| {
                d.cmd_reset_query_pool(cb, qp, 0, 2);
                d.cmd_bind_pipeline(cb, vk::PipelineBindPoint::COMPUTE, pipe);
                d.cmd_bind_descriptor_sets(
                    cb,
                    vk::PipelineBindPoint::COMPUTE,
                    layout,
                    0,
                    &[set],
                    &[],
                );
                d.cmd_push_constants(
                    cb,
                    layout,
                    vk::ShaderStageFlags::COMPUTE,
                    0,
                    &iters.to_le_bytes(),
                );
                d.cmd_write_timestamp(cb, vk::PipelineStageFlags::TOP_OF_PIPE, qp, 0);
                d.cmd_dispatch(cb, g, 1, 1);
                d.cmd_write_timestamp(cb, vk::PipelineStageFlags::BOTTOM_OF_PIPE, qp, 1);
            })?;
            let mut ts = [0u64; 2];
            d.get_query_pool_results(
                qp,
                0,
                &mut ts,
                vk::QueryResultFlags::TYPE_64 | vk::QueryResultFlags::WAIT,
            )?;
            Ok((ts[1] - ts[0]) as f64 * dv.period_ns / 1e6)
        };
        let cal_iters = 1u32 << 20;
        let cal = run(cal_iters, 1).expect("calibration");
        let iters = ((ms / cal) * cal_iters as f64).clamp(1.0, u32::MAX as f64) as u32;
        println!(
            "calibration: {cal_iters} iterations in {cal:.3} ms; spinning {iters} per invocation"
        );

        let stop = Arc::new(AtomicBool::new(false));
        let competitor = compete.then(|| {
            let stop = stop.clone();
            std::thread::spawn(move || {
                let c = device();
                let (b, m) = c.buffer(4096);
                let (mut worst, mut n, mut errs) = (Duration::ZERO, 0u32, 0u32);
                while !stop.load(Ordering::Relaxed) {
                    let t = Instant::now();
                    if c.one_shot(|cb| c.d.cmd_fill_buffer(cb, b, 0, 4096, n))
                        .is_err()
                    {
                        errs += 1;
                        break;
                    }
                    worst = worst.max(t.elapsed());
                    n += 1;
                    std::thread::sleep(Duration::from_millis(1));
                }
                c.d.destroy_buffer(b, None);
                c.d.free_memory(m, None);
                c.d.destroy_device(None);
                c.instance.destroy_instance(None);
                (worst, n, errs)
            })
        });
        if competitor.is_some() {
            std::thread::sleep(Duration::from_millis(300));
        }
        let t = Instant::now();
        let r = run(iters, groups);
        let wall = t.elapsed();
        stop.store(true, Ordering::Relaxed);
        match r {
            Ok(gpu) => println!(
                "spin: {groups} groups x {ms} ms target: GPU {gpu:.1} ms, wall {:.1} ms",
                wall.as_secs_f64() * 1e3
            ),
            Err(e) => println!(
                "spin: {groups} groups x {ms} ms target: FAILED {e:?} after {:.1} ms",
                wall.as_secs_f64() * 1e3
            ),
        }
        if let Some(h) = competitor {
            let (worst, n, errs) = h.join().unwrap();
            println!(
                "competitor: {n} fills, worst wait {:.1} ms, errors {errs}",
                worst.as_secs_f64() * 1e3
            );
        }
        d.device_wait_idle().ok();
        d.destroy_query_pool(qp, None);
        d.destroy_descriptor_pool(pool, None);
        d.destroy_buffer(buf, None);
        d.free_memory(bmem, None);
        d.destroy_pipeline(pipe, None);
        d.destroy_pipeline_layout(layout, None);
        d.destroy_descriptor_set_layout(dsl, None);
        d.destroy_shader_module(sm, None);
        d.destroy_device(None);
        dv.instance.destroy_instance(None);
    }
}
