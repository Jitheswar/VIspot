//! Driver statistics of translated compute modules (VK_KHR_pipeline_executable_properties):
//! registers, local (spill/stack) memory, shared memory, instruction counts as the driver
//! reports them, plus the module's own shape. Outside the title; small text output only.
//!
//! `cargo run --release -p vispot-rdna2 --example pipeline_stats -- [--all] <input>...`
//!
//! An input is a translated module (`<x>.spv`, subgroup from a sibling `<x>.meta` or 32), or a
//! native compute dump prefix (`.cache/pso-dump/<id>-cs`, translated here with the device's
//! fp32 denorm mode). `--all` prints every statistic, otherwise one line per module with
//! the main ones. The pipeline layout matches d3d12_xs vkexec.c (set 0 bindless images,
//! set 1 static samplers, set 2 sampler heap, 96-byte push constants). The device is chosen
//! like the GPU tests (discrete first; `VISPOT_GPU`). Hold the shared run lock while running.

use ash::vk;
use std::time::Instant;
use vispot_rdna2::abi;
use vispot_rdna2::accc::Accc;
use vispot_rdna2::spirv::{EmitOptions, emit};
use vispot_rdna2::translator::frontend_from_accc;

/// Module shape read back from the SPIR-V words.
#[derive(Default)]
struct Shape {
    words: usize,
    fn_vars: usize,
    switch_cases: usize,
    local: [u32; 3],
}

fn shape(w: &[u32]) -> Shape {
    let mut s = Shape {
        words: w.len(),
        ..Shape::default()
    };
    let mut i = 5;
    while i < w.len() {
        let (n, op) = ((w[i] >> 16) as usize, w[i] & 0xffff);
        if n == 0 {
            break;
        }
        match op {
            // OpVariable <type> <id> Function(7)
            59 if w.get(i + 3) == Some(&7) => s.fn_vars += 1,
            // OpSwitch selector default (literal label)*
            251 => s.switch_cases += (n - 3) / 2,
            // OpExecutionMode main LocalSize x y z
            16 if w.get(i + 2) == Some(&17) => s.local = [w[i + 3], w[i + 4], w[i + 5]],
            _ => {}
        }
        i += n;
    }
    s
}

fn load(input: &str, ftz32: bool) -> Result<(Vec<u32>, u32), String> {
    if input.ends_with(".spv") {
        let bytes = std::fs::read(input).map_err(|e| e.to_string())?;
        let words = bytes
            .as_chunks::<4>()
            .0
            .iter()
            .map(|c| u32::from_le_bytes(*c))
            .collect();
        let meta = std::fs::read_to_string(input.replace(".spv", ".meta")).unwrap_or_default();
        let sg = meta
            .lines()
            .find_map(|l| l.strip_prefix("subgroup="))
            .and_then(|v| v.parse().ok())
            .unwrap_or(32);
        return Ok((words, sg));
    }
    let rd = |p: &str| std::fs::read(format!("{input}-{p}.bin")).map_err(|e| format!("{p}: {e}"));
    let (hw, id, code, bind) = (rd("hw")?, rd("id")?, rd("code")?, rd("bind")?);
    let accc = Accc::from_parts(&hw, &id, &code, &bind).map_err(|e| e.to_string())?;
    let fe = frontend_from_accc(accc).map_err(|e| e.to_string())?;
    let opts = EmitOptions {
        ftz32,
        ..EmitOptions::default()
    };
    let m = emit(&fe, opts).map_err(|e| e.to_string())?;
    Ok((m.words, m.subgroup_size))
}

/// NVIDIA 615.78 reports "Local Memory Size" with junk (16) in the high 32 bits: an
/// empty shader reads 0x10_0000_0000, one with a dynamically indexed `uint[512]`
/// 0x10_0000_0800. Only the low 32 bits are the per-thread byte count.
fn stat_str(name: &str, v: &vk::PipelineExecutableStatisticKHR) -> String {
    unsafe {
        if name == "Local Memory Size"
            && v.format == vk::PipelineExecutableStatisticFormatKHR::UINT64
        {
            return (v.value.u64 & 0xffff_ffff).to_string();
        }
        match v.format {
            vk::PipelineExecutableStatisticFormatKHR::BOOL32 => v.value.b32.to_string(),
            vk::PipelineExecutableStatisticFormatKHR::INT64 => v.value.i64.to_string(),
            vk::PipelineExecutableStatisticFormatKHR::UINT64 => v.value.u64.to_string(),
            vk::PipelineExecutableStatisticFormatKHR::FLOAT64 => format!("{:.3}", v.value.f64),
            _ => "?".into(),
        }
    }
}

fn main() {
    let mut args: Vec<String> = std::env::args().skip(1).collect();
    let all = args.first().is_some_and(|a| a == "--all");
    if all {
        args.remove(0);
    }
    assert!(
        !args.is_empty(),
        "usage: pipeline_stats [--all] <module.spv | dump prefix>..."
    );
    unsafe {
        let entry = ash::Entry::load().expect("Vulkan loader");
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
        let qfam = instance
            .get_physical_device_queue_family_properties(pdev)
            .iter()
            .position(|q| q.queue_flags.contains(vk::QueueFlags::COMPUTE))
            .expect("compute queue") as u32;
        let mut p12 = vk::PhysicalDeviceVulkan12Properties::default();
        let mut p2 = vk::PhysicalDeviceProperties2::default().push_next(&mut p12);
        instance.get_physical_device_properties2(pdev, &mut p2);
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
            .shader_float16(true)
            .shader_int8(true);
        let mut f13 = vk::PhysicalDeviceVulkan13Features::default()
            .subgroup_size_control(true)
            .compute_full_subgroups(true);
        let mut fpe = vk::PhysicalDevicePipelineExecutablePropertiesFeaturesKHR::default()
            .pipeline_executable_info(true);
        let core = vk::PhysicalDeviceFeatures::default()
            .shader_int64(true)
            .shader_int16(true)
            .shader_image_gather_extended(true)
            .shader_storage_image_read_without_format(true)
            .shader_storage_image_write_without_format(true);
        let exts = [ash::khr::pipeline_executable_properties::NAME.as_ptr()];
        let dci = vk::DeviceCreateInfo::default()
            .queue_create_infos(&qci)
            .enabled_extension_names(&exts)
            .enabled_features(&core)
            .push_next(&mut f12)
            .push_next(&mut f13)
            .push_next(&mut fpe);
        let dev = instance.create_device(pdev, &dci, None).expect("device");
        let pe = ash::khr::pipeline_executable_properties::Device::new(&instance, &dev);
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
                    .descriptor_count(max_images)
                    .stage_flags(vk::ShaderStageFlags::COMPUTE)
            })
            .collect();
        let mut bfi = vk::DescriptorSetLayoutBindingFlagsCreateInfo::default().binding_flags(&bf);
        let set0 = dev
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
            dev.create_descriptor_set_layout(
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
        let layout = dev
            .create_pipeline_layout(
                &vk::PipelineLayoutCreateInfo::default()
                    .set_layouts(&[set0, set1, set2])
                    .push_constant_ranges(&pcr),
                None,
            )
            .expect("pipeline layout");
        eprintln!("{name}: ftz32 {ftz32}");
        if !all {
            println!(
                "{:<28} {:>8} {:>6} {:>5} {:>11} {:>6} | driver statistics",
                "module", "words", "fnvars", "cases", "local", "comp_s"
            );
        }
        for input in &args {
            let label = std::path::Path::new(input)
                .file_name()
                .map(|f| f.to_string_lossy().into_owned())
                .unwrap_or_default();
            let (words, sg) = match load(input, ftz32) {
                Ok(x) => x,
                Err(e) => {
                    println!("{label}: load failed: {e}");
                    continue;
                }
            };
            let sh = shape(&words);
            let sm = dev
                .create_shader_module(&vk::ShaderModuleCreateInfo::default().code(&words), None)
                .expect("shader module");
            let mut rss = vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo::default()
                .required_subgroup_size(sg);
            let stage = vk::PipelineShaderStageCreateInfo::default()
                .stage(vk::ShaderStageFlags::COMPUTE)
                .module(sm)
                .name(c"main")
                .flags(vk::PipelineShaderStageCreateFlags::REQUIRE_FULL_SUBGROUPS)
                .push_next(&mut rss);
            let t0 = Instant::now();
            let r = dev.create_compute_pipelines(
                vk::PipelineCache::null(),
                &[vk::ComputePipelineCreateInfo::default()
                    .flags(vk::PipelineCreateFlags::CAPTURE_STATISTICS_KHR)
                    .stage(stage)
                    .layout(layout)],
                None,
            );
            let secs = t0.elapsed().as_secs_f64();
            dev.destroy_shader_module(sm, None);
            let pipe = match r {
                Ok(p) => p[0],
                Err((_, e)) => {
                    println!("{label}: pipeline FAILED ({e:?}) after {secs:.1} s");
                    continue;
                }
            };
            let info = vk::PipelineInfoKHR::default().pipeline(pipe);
            let execs = pe
                .get_pipeline_executable_properties(&info)
                .unwrap_or_default();
            let mut stats = String::new();
            for (k, ex) in execs.iter().enumerate() {
                let ei = vk::PipelineExecutableInfoKHR::default()
                    .pipeline(pipe)
                    .executable_index(k as u32);
                for s in pe
                    .get_pipeline_executable_statistics(&ei)
                    .unwrap_or_default()
                {
                    let n = s
                        .name_as_c_str()
                        .map(|c| c.to_string_lossy().into_owned())
                        .unwrap_or_default();
                    if all {
                        let d = s
                            .description_as_c_str()
                            .map(|c| c.to_string_lossy().into_owned())
                            .unwrap_or_default();
                        println!(
                            "{label} [{}] {n} = {} (fmt {:?} raw {:#x}; {d})",
                            ex.name_as_c_str()
                                .map(|c| c.to_string_lossy())
                                .unwrap_or_default(),
                            stat_str(&n, &s),
                            s.format,
                            s.value.u64
                        );
                    } else {
                        stats += &format!(" {n}={}", stat_str(&n, &s));
                    }
                }
            }
            if !all {
                println!(
                    "{:<28} {:>8} {:>6} {:>5} {:>11} {:>6.1} |{stats}",
                    label.trim_end_matches(".spv"),
                    sh.words,
                    sh.fn_vars,
                    sh.switch_cases,
                    format!("{}x{}x{}/sg{sg}", sh.local[0], sh.local[1], sh.local[2]),
                    secs
                );
            }
            dev.destroy_pipeline(pipe, None);
        }
    }
}
