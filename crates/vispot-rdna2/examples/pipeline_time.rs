//! Times the backend compile of one translated compute module, outside the
//! title: `cargo run --release -p vispot-rdna2 --example pipeline_time -- <module.spv> [subgroup]`.
//! The pipeline layout matches d3d12_xs vkexec.c (3 update-after-bind image
//! arrays, 80-byte push constants). Modules come from d3d12_xs's stall
//! diagnostics (`.cache/pso-dump/vkexec-<hash>.spv`, modules over 1 M words).
//! The device is chosen like the GPU tests (discrete first; `VISPOT_GPU`).

use ash::vk;
use std::time::Instant;
use vispot_rdna2::abi;

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let path = args
        .get(1)
        .expect("usage: pipeline_time <module.spv> [subgroup]");
    let subgroup: u32 = args.get(2).and_then(|s| s.parse().ok()).unwrap_or(32);
    let bytes = std::fs::read(path).expect("read module");
    let words: Vec<u32> = bytes
        .as_chunks::<4>()
        .0
        .iter()
        .map(|c| u32::from_le_bytes(*c))
        .collect();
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
        let max_images = p12
            .max_descriptor_set_update_after_bind_sampled_images
            .min(p12.max_descriptor_set_update_after_bind_storage_images / 2)
            .min(p12.max_per_stage_descriptor_update_after_bind_sampled_images)
            .min(p12.max_per_stage_descriptor_update_after_bind_storage_images / 2)
            .min((p12.max_per_stage_update_after_bind_resources - 1) / 3)
            .min(1_000_000);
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
            .shader_float16(true)
            .shader_int8(true);
        let mut f13 = vk::PhysicalDeviceVulkan13Features::default()
            .subgroup_size_control(true)
            .compute_full_subgroups(true);
        let core = vk::PhysicalDeviceFeatures::default()
            .shader_int64(true)
            .shader_int16(true)
            .shader_storage_image_read_without_format(true)
            .shader_storage_image_write_without_format(true);
        let dci = vk::DeviceCreateInfo::default()
            .queue_create_infos(&qci)
            .enabled_features(&core)
            .push_next(&mut f12)
            .push_next(&mut f13);
        let dev = instance.create_device(pdev, &dci, None).expect("device");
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
        let dsl = dev
            .create_descriptor_set_layout(
                &vk::DescriptorSetLayoutCreateInfo::default()
                    .flags(vk::DescriptorSetLayoutCreateFlags::UPDATE_AFTER_BIND_POOL)
                    .bindings(&b)
                    .push_next(&mut bfi),
                None,
            )
            .expect("set layout");
        let pcr = [vk::PushConstantRange::default()
            .stage_flags(vk::ShaderStageFlags::COMPUTE)
            .size(abi::PC_SIZE)];
        let layout = dev
            .create_pipeline_layout(
                &vk::PipelineLayoutCreateInfo::default()
                    .set_layouts(&[dsl])
                    .push_constant_ranges(&pcr),
                None,
            )
            .expect("pipeline layout");
        let t0 = Instant::now();
        let sm = dev
            .create_shader_module(&vk::ShaderModuleCreateInfo::default().code(&words), None)
            .expect("shader module");
        let mut rss = vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo::default()
            .required_subgroup_size(subgroup);
        let stage = vk::PipelineShaderStageCreateInfo::default()
            .stage(vk::ShaderStageFlags::COMPUTE)
            .module(sm)
            .name(c"main")
            .push_next(&mut rss);
        eprintln!("{name}: compiling {} words ({path})", words.len());
        let r = dev.create_compute_pipelines(
            vk::PipelineCache::null(),
            &[vk::ComputePipelineCreateInfo::default()
                .stage(stage)
                .layout(layout)],
            None,
        );
        println!(
            "{path}: {} words, subgroup {subgroup}: {} in {:.1} s",
            words.len(),
            if r.is_ok() { "compiled" } else { "FAILED" },
            t0.elapsed().as_secs_f64()
        );
    }
}
