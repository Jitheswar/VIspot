//! Shared harness for the per-opcode GPU tests (`gpu_ops.rs`,
//! `isa_conformance.rs`): assembles a snippet with `llvm-mc -mcpu=gfx1030`
//! (offline oracle only), wraps it in a fixed frame that loads per-lane
//! inputs v1..v8 and scalar inputs s16..s23 and stores v10..v17 per lane,
//! and checks it three ways: a reference written from the ISA text, the CPU
//! interpreter, and the translated SPIR-V on the GPU.
#![allow(dead_code)]

use ash::vk;
use std::rc::Rc;
use vispot_rdna2::abi;
use vispot_rdna2::fssm::ComputeProgram;
use vispot_rdna2::interp::{self, Dispatch, Images, Memory};
use vispot_rdna2::spirv::{EmitOptions, Emitted, emit};

pub const LANE_BYTES: usize = 64;
pub const SCALAR_AT: usize = 0x1000;
pub const IN_BYTES: usize = SCALAR_AT + 0x100;
/// Lane outputs, then the loop diagnostic record (`abi::PC_DIAG`).
pub const DIAG_AT: usize = 0x1000;
pub const OUT_BYTES: usize = DIAG_AT + abi::DIAG_RECORD_BYTES as usize;

pub type Lanes = Vec<[u32; 8]>;
/// Reference: (per-lane inputs v1..v8, scalars s16..s23, wave size) ->
/// expected v10..v17 per lane (`None` = not checked).
pub type Reference = fn(&Lanes, &[u32; 8], usize) -> Vec<[Option<u32>; 8]>;
/// A reference that captures state (table-driven cases).
pub type DynReference = Rc<dyn Fn(&Lanes, &[u32; 8], usize) -> Vec<[Option<u32>; 8]>>;

#[derive(Clone, Copy, PartialEq)]
pub enum Check {
    Exact,
    /// f16 halves within this many ulps (both-NaN equal).
    F16(u32),
    /// f32 within `ulps` or `abs` (any NaN equals any NaN; the sign of a
    /// non-zero result must match).
    F32 {
        ulps: u32,
        abs: f32,
    },
}

pub struct Case {
    pub name: &'static str,
    pub body: &'static str,
    pub check: Check,
    pub reference: Option<Reference>,
    pub lds: bool,
    /// Draw v1..v8 and s16..s19 from these values instead of random ones
    /// (lane l of the first seed pairs pool[l % n] with pool[l / n % n]).
    /// s20..s23 (EXEC masks) stay random.
    pub pool: Option<&'static [u32]>,
    /// Flush fp32 denormals in the interpreter (the emitter's default
    /// `DenormFlushToZero`; title FLOAT_MODE 0xc0).
    pub ftz: bool,
    pub dynref: Option<DynReference>,
    /// (lane inputs v1..v8, output index) -> a CPU/GPU difference here is a
    /// known, documented divergence (counted, not a failure).
    pub gpu_known: Option<KnownDiff>,
}

/// See [`Case::gpu_known`].
pub type KnownDiff = Rc<dyn Fn(&[u32; 8], usize) -> bool>;

impl Default for Case {
    fn default() -> Self {
        Case {
            name: "",
            body: "",
            check: Check::Exact,
            reference: None,
            lds: false,
            pool: None,
            ftz: false,
            dynref: None,
            gpu_known: None,
        }
    }
}

// --------------------------------------------------------------- assembly
pub fn tool(name: &str) -> Option<String> {
    let exe = std::env::var(name.to_uppercase().replace('-', "_")).unwrap_or_else(|_| name.into());
    std::process::Command::new(&exe)
        .arg("--version")
        .output()
        .ok()
        .filter(|o| o.status.success())
        .map(|_| exe)
}

pub fn tmp_dir() -> std::path::PathBuf {
    let d = std::path::PathBuf::from(env!("CARGO_TARGET_TMPDIR")).join(format!(
        "gpu-ops-{}-{:?}",
        std::process::id(),
        std::thread::current().id()
    ));
    std::fs::create_dir_all(&d).unwrap();
    d
}

/// Substitutes the wave-size tokens: `VCC`, `EXEC`, `_bM` (mask op width),
/// `SM<n>` (lane-mask SGPR operand at s<n>).
pub fn wave_text(src: &str, wave64: bool) -> String {
    let mut out = src
        .replace("VCC", if wave64 { "vcc" } else { "vcc_lo" })
        .replace("EXEC", if wave64 { "exec" } else { "exec_lo" })
        .replace("_bM", if wave64 { "_b64" } else { "_b32" })
        .replace("WAVESIZE", if wave64 { "64" } else { "32" });
    while let Some(p) = out.find("SM") {
        let digits: String = out[p + 2..]
            .chars()
            .take_while(|c| c.is_ascii_digit())
            .collect();
        let n: u32 = digits.parse().unwrap();
        let rep = if wave64 {
            format!("s[{n}:{}]", n + 1)
        } else {
            format!("s{n}")
        };
        out.replace_range(p..p + 2 + digits.len(), &rep);
    }
    out
}

pub fn assemble(mc: &str, objcopy: &str, body: &str, wave64: bool) -> Vec<u8> {
    try_assemble(mc, objcopy, body, wave64).unwrap_or_else(|e| panic!("{e}"))
}

pub fn try_assemble(mc: &str, objcopy: &str, body: &str, wave64: bool) -> Result<Vec<u8>, String> {
    let frame = format!(
        "
.text
  v_lshlrev_b32 v100, 6, v0
  global_load_dwordx4 v[1:4], v100, s[0:1]
  global_load_dwordx4 v[5:8], v100, s[0:1] offset:16
  v_mov_b32 v101, 0x{SCALAR_AT:x}
  global_load_dwordx4 v[90:93], v101, s[0:1]
  global_load_dwordx4 v[94:97], v101, s[0:1] offset:16
  s_waitcnt vmcnt(0)
  v_readfirstlane_b32 s16, v90
  v_readfirstlane_b32 s17, v91
  v_readfirstlane_b32 s18, v92
  v_readfirstlane_b32 s19, v93
  v_readfirstlane_b32 s20, v94
  v_readfirstlane_b32 s21, v95
  v_readfirstlane_b32 s22, v96
  v_readfirstlane_b32 s23, v97
  v_mov_b32 v10, v1
  v_mov_b32 v11, v2
  v_mov_b32 v12, v3
  v_mov_b32 v13, v4
  v_mov_b32 v14, v5
  v_mov_b32 v15, v6
  v_mov_b32 v16, v7
  v_mov_b32 v17, v8
{body}
  s_mov_bM EXEC, -1
  global_store_dwordx4 v100, v[10:13], s[2:3]
  global_store_dwordx4 v100, v[14:17], s[2:3] offset:16
  s_endpgm
"
    );
    let text = wave_text(&frame, wave64);
    let d = tmp_dir();
    let (s, o, b) = (d.join("t.s"), d.join("t.o"), d.join("t.bin"));
    std::fs::write(&s, &text).unwrap();
    let attr = if wave64 {
        "+wavefrontsize64"
    } else {
        "+wavefrontsize32"
    };
    let r = std::process::Command::new(mc)
        .args(["-arch=amdgcn", "-mcpu=gfx1030", &format!("-mattr={attr}")])
        .args(["-filetype=obj", "-o"])
        .arg(&o)
        .arg(&s)
        .output()
        .unwrap();
    if !r.status.success() {
        let _ = std::fs::remove_dir_all(&d);
        return Err(format!("llvm-mc:\n{}", String::from_utf8_lossy(&r.stderr)));
    }
    let r = std::process::Command::new(objcopy)
        .args(["-O", "binary", "--only-section=.text"])
        .arg(&o)
        .arg(&b)
        .output()
        .unwrap();
    assert!(r.status.success(), "objcopy failed");
    let bytes = std::fs::read(&b).unwrap();
    let _ = std::fs::remove_dir_all(&d);
    Ok(bytes)
}

pub fn spirv_val(words: &[u32]) -> Result<(), String> {
    let Some(val) = tool("spirv-val") else {
        return Ok(());
    };
    let d = tmp_dir();
    let p = d.join("m.spv");
    let bytes: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
    std::fs::write(&p, bytes).unwrap();
    let out = std::process::Command::new(val)
        .args(["--target-env", "vulkan1.3"])
        .arg(&p)
        .output()
        .unwrap();
    let _ = std::fs::remove_dir_all(&d);
    if out.status.success() {
        Ok(())
    } else {
        Err(String::from_utf8_lossy(&out.stderr).into_owned())
    }
}

// ----------------------------------------------------------------- inputs
pub struct Rng(pub u64);
impl Rng {
    pub fn next(&mut self) -> u32 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        (self.0 >> 16) as u32
    }
    pub fn f16(&mut self) -> u32 {
        let x = (self.next() % 2048) as f32 / 256.0 - 4.0;
        interp::f32_to_f16(x) as u32
    }
}

pub fn inputs(seed: u64, lanes: usize, pool: Option<&[u32]>) -> (Lanes, [u32; 8], Vec<u8>) {
    let mut r = Rng(seed | 1);
    let first = seed == SEEDS[0];
    let lv: Lanes = (0..lanes)
        .map(|l| {
            let mut v = [0u32; 8];
            for (k, x) in v.iter_mut().enumerate() {
                *x = match pool {
                    Some(p) if first && k == 0 => p[l % p.len()],
                    Some(p) if first && k == 1 => p[l / p.len() % p.len()],
                    Some(p) => p[r.next() as usize % p.len()],
                    None if k < 4 => r.next(),
                    None => r.f16() | r.f16() << 16,
                };
            }
            v
        })
        .collect();
    let mut sc = [0u32; 8];
    for (k, x) in sc.iter_mut().enumerate() {
        *x = match pool {
            Some(p) if k < 4 => p[r.next() as usize % p.len()],
            _ => r.next(),
        };
    }
    let mut bytes = vec![0u8; IN_BYTES];
    for (l, v) in lv.iter().enumerate() {
        for (k, x) in v.iter().enumerate() {
            let at = l * LANE_BYTES + 4 * k;
            bytes[at..at + 4].copy_from_slice(&x.to_le_bytes());
        }
    }
    for (k, x) in sc.iter().enumerate() {
        let at = SCALAR_AT + 4 * k;
        bytes[at..at + 4].copy_from_slice(&x.to_le_bytes());
    }
    (lv, sc, bytes)
}

pub fn out_words(b: &[u8], lanes: usize) -> Vec<[u32; 8]> {
    (0..lanes)
        .map(|l| {
            let mut v = [0u32; 8];
            for (k, x) in v.iter_mut().enumerate() {
                let at = l * LANE_BYTES + 4 * k;
                *x = u32::from_le_bytes(b[at..at + 4].try_into().unwrap());
            }
            v
        })
        .collect()
}

pub fn f16_close(a: u16, b: u16, ulps: u32) -> bool {
    let nan = |h: u16| h & 0x7c00 == 0x7c00 && h & 0x3ff != 0;
    if nan(a) || nan(b) {
        return nan(a) && nan(b);
    }
    if a == b || (a & 0x7fff == 0 && b & 0x7fff == 0) {
        return true;
    }
    // Transcendentals (sin/cos of whole revolutions): absolute error of the
    // f32 evaluation below 2^-12 lands in f16 denormals.
    let (fa, fb) = (interp::f16_to_f32(a), interp::f16_to_f32(b));
    if fa.abs() < 1.0 / 4096.0 && fb.abs() < 1.0 / 4096.0 {
        return true;
    }
    if (a ^ b) & 0x8000 != 0 {
        return false;
    }
    ((a & 0x7fff) as i32 - (b & 0x7fff) as i32).unsigned_abs() <= ulps
}

pub fn same(a: u32, b: u32, c: Check) -> bool {
    match c {
        Check::Exact => a == b,
        Check::F16(u) => {
            f16_close(a as u16, b as u16, u) && f16_close((a >> 16) as u16, (b >> 16) as u16, u)
        }
        Check::F32 { ulps, abs } => {
            let (fa, fb) = (f32::from_bits(a), f32::from_bits(b));
            if fa.is_nan() || fb.is_nan() {
                return fa.is_nan() && fb.is_nan();
            }
            if a == b || (abs > 0.0 && (fa - fb).abs() <= abs) {
                return true;
            }
            if (a ^ b) & 0x8000_0000 != 0 {
                return false;
            }
            ((a & 0x7fff_ffff) as i64 - (b & 0x7fff_ffff) as i64).unsigned_abs() <= ulps as u64
        }
    }
}

// --------------------------------------------------------------- programs
pub fn run_cpu(
    fe: &vispot_rdna2::translator::Frontend,
    input: &[u8],
    ftz32: bool,
) -> Result<Vec<u8>, String> {
    let (ia, oa) = (0x10_0000_0000u64, 0x20_0000_0000u64);
    let mut mem = Memory::default();
    mem.regions.push((ia, input.to_vec()));
    mem.regions.push((oa, vec![0; OUT_BYTES]));
    mem.regions.push((0x7f_0000_0000, vec![0; 4096]));
    let mut user = [0u32; 16];
    user[0] = ia as u32;
    user[1] = (ia >> 32) as u32;
    user[2] = oa as u32;
    user[3] = (oa >> 32) as u32;
    let d = Dispatch {
        user_sgprs: user,
        root_sizes: [0; abi::ROOT_SIZE_SLOTS],
        table_window: 0x7f_0000_0000,
        table_bytes: 0,
        sampler_window: 0,
        sampler_bytes: 0,
        sampler_heap: vec![],
        groups: [1, 1, 1],
        budget: 1_000_000,
        ftz32,
    };
    interp::run(fe, &mut mem, &mut Images::default(), &d).map_err(|e| format!("{e:?}"))?;
    Ok(mem.regions[1].1.clone())
}

pub fn each(lv: &Lanes, f: impl Fn(usize, &[u32; 8]) -> [Option<u32>; 8]) -> Vec<[Option<u32>; 8]> {
    lv.iter().enumerate().map(|(l, v)| f(l, v)).collect()
}

pub fn all(v: [u32; 8]) -> [Option<u32>; 8] {
    v.map(Some)
}

// ----------------------------------------------------------------- Vulkan
pub struct Gpu {
    _entry: ash::Entry,
    _instance: ash::Instance,
    dev: ash::Device,
    queue: vk::Queue,
    qfam: u32,
    mem_props: vk::PhysicalDeviceMemoryProperties,
    pub name: String,
}

impl Gpu {
    pub fn new() -> Option<Gpu> {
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
            let mut sp = vk::PhysicalDeviceSubgroupSizeControlProperties::default();
            let mut p2 = vk::PhysicalDeviceProperties2::default().push_next(&mut sp);
            instance.get_physical_device_properties2(pdev, &mut p2);
            if sp.min_subgroup_size > 32 || sp.max_subgroup_size < 32 {
                return None;
            }
            let prio = [1.0f32];
            let qci = [vk::DeviceQueueCreateInfo::default()
                .queue_family_index(qfam)
                .queue_priorities(&prio)];
            // 16-bit arithmetic for the DXIL (dxil-spirv) tests, where the device has it.
            let mut q12 = vk::PhysicalDeviceVulkan12Features::default();
            let mut qf2 = vk::PhysicalDeviceFeatures2::default().push_next(&mut q12);
            instance.get_physical_device_features2(pdev, &mut qf2);
            let int16 = qf2.features.shader_int16 == vk::TRUE;
            let float16 = q12.shader_float16 == vk::TRUE;
            let mut f12 = vk::PhysicalDeviceVulkan12Features::default()
                .shader_float16(float16)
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
                .shader_int16(int16)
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
                _instance: instance,
                dev,
                queue,
                qfam,
                mem_props,
                name,
            })
        }
    }

    pub unsafe fn buffer(&self, size: usize) -> (vk::Buffer, vk::DeviceMemory, u64, *mut u8) {
        unsafe {
            let b = self
                .dev
                .create_buffer(
                    &vk::BufferCreateInfo::default().size(size as u64).usage(
                        vk::BufferUsageFlags::SHADER_DEVICE_ADDRESS
                            | vk::BufferUsageFlags::STORAGE_BUFFER,
                    ),
                    None,
                )
                .unwrap();
            let req = self.dev.get_buffer_memory_requirements(b);
            let want =
                vk::MemoryPropertyFlags::HOST_VISIBLE | vk::MemoryPropertyFlags::HOST_COHERENT;
            let ty = (0..self.mem_props.memory_type_count)
                .find(|&k| {
                    req.memory_type_bits >> k & 1 != 0
                        && self.mem_props.memory_types[k as usize]
                            .property_flags
                            .contains(want)
                })
                .unwrap();
            let mut flags = vk::MemoryAllocateFlagsInfo::default()
                .flags(vk::MemoryAllocateFlags::DEVICE_ADDRESS);
            let m = self
                .dev
                .allocate_memory(
                    &vk::MemoryAllocateInfo::default()
                        .allocation_size(req.size)
                        .memory_type_index(ty)
                        .push_next(&mut flags),
                    None,
                )
                .unwrap();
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

    /// Runs one workgroup of `m` with s[0:1] = input, s[2:3] = output.
    pub fn run(&self, m: &Emitted, input: &[u8]) -> Result<Vec<u8>, String> {
        self.run_dispatch(m, input, [1, 1, 1], [0; 3])
    }

    /// Runs `groups` workgroups of `m` with `abi::PC_THREAD_LIMIT` =
    /// `thread_limit` (ABI 10; `[0; 3]` = an ordinary dispatch).
    pub fn run_dispatch(
        &self,
        m: &Emitted,
        input: &[u8],
        groups: [u32; 3],
        thread_limit: [u32; 3],
    ) -> Result<Vec<u8>, String> {
        self.run_with_va_map(m, input, groups, thread_limit, &[])
    }

    /// Each synthetic range maps a title VA to an offset in the input buffer.
    pub fn run_with_va_map(
        &self,
        m: &Emitted,
        input: &[u8],
        groups: [u32; 3],
        thread_limit: [u32; 3],
        ranges: &[(u64, u64, u64)],
    ) -> Result<Vec<u8>, String> {
        self.run_with_va_map_at(m, input, groups, thread_limit, ranges, abi::PC_VA_MAP, None)
    }

    /// As [`Gpu::run_with_va_map`], with the control-cell BDA pushed at byte
    /// `cell_at` (the DXIL converter's root-descriptor slot). The cell is
    /// `{u64 table, u64 debug}`; `debug` is the output buffer at byte offset
    /// `miss_record`, or 0.
    #[allow(clippy::too_many_arguments)]
    pub fn run_with_va_map_at(
        &self,
        m: &Emitted,
        input: &[u8],
        groups: [u32; 3],
        thread_limit: [u32; 3],
        ranges: &[(u64, u64, u64)],
        cell_at: u32,
        miss_record: Option<u64>,
    ) -> Result<Vec<u8>, String> {
        unsafe {
            let d = &self.dev;
            let (ib, im, ia, ip) = self.buffer(input.len());
            std::ptr::copy_nonoverlapping(input.as_ptr(), ip, input.len());
            let (ob, om, oa, op) = self.buffer(OUT_BYTES);
            std::ptr::write_bytes(op, 0, OUT_BYTES);
            let va_map = (!ranges.is_empty()).then(|| {
                let (b, mem, va, map) = self.buffer(24 + 24 * ranges.len());
                let debug = miss_record.map_or(0, |off| oa + off);
                let mut words = vec![va + 16, debug, ranges.len() as u64];
                for &(lo, hi, off) in ranges {
                    assert!(lo < hi && off + (hi - lo) <= input.len() as u64);
                    words.extend([lo, hi, ia + off]);
                }
                std::ptr::copy_nonoverlapping(words.as_ptr(), map.cast(), words.len());
                (b, mem, va)
            });
            let n = 16u32;
            let lb: Vec<vk::DescriptorSetLayoutBinding> = [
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
            let slb = [vk::DescriptorSetLayoutBinding::default()
                .binding(abi::COMPUTE_SAMPLER_BINDING)
                .descriptor_type(vk::DescriptorType::SAMPLER)
                .descriptor_count(1)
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
                    descriptor_count: 1,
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
                        .set_layouts(&[dsl, sdsl]),
                )
                .unwrap();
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
            let mut pc = [0u8; abi::PC_SIZE as usize];
            for (k, v) in [ia as u32, (ia >> 32) as u32, oa as u32, (oa >> 32) as u32]
                .iter()
                .enumerate()
            {
                pc[4 * k..4 * k + 4].copy_from_slice(&v.to_le_bytes());
            }
            if let Some((_, _, va)) = va_map {
                let at = cell_at as usize;
                pc[at..at + 8].copy_from_slice(&va.to_le_bytes());
            }
            let diag = oa + DIAG_AT as u64;
            pc[abi::PC_DIAG as usize..abi::PC_DIAG as usize + 8]
                .copy_from_slice(&diag.to_le_bytes());
            for (k, v) in thread_limit.iter().enumerate() {
                let at = abi::PC_THREAD_LIMIT as usize + 4 * k;
                pc[at..at + 4].copy_from_slice(&v.to_le_bytes());
            }
            d.cmd_bind_pipeline(cb, vk::PipelineBindPoint::COMPUTE, pipe);
            d.cmd_bind_descriptor_sets(cb, vk::PipelineBindPoint::COMPUTE, layout, 0, &sets, &[]);
            d.cmd_push_constants(cb, layout, vk::ShaderStageFlags::COMPUTE, 0, &pc);
            d.cmd_dispatch(cb, groups[0], groups[1], groups[2]);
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
                self.queue,
                &[vk::SubmitInfo::default().command_buffers(&[cb])],
                fence,
            )
            .map_err(|e| format!("{e:?}"))?;
            d.wait_for_fences(&[fence], true, 10_000_000_000)
                .map_err(|e| format!("GPU timeout/fault: {e:?}"))?;
            let out = std::slice::from_raw_parts(op, OUT_BYTES).to_vec();
            d.destroy_fence(fence, None);
            d.destroy_command_pool(cpool, None);
            d.destroy_pipeline(pipe, None);
            d.destroy_pipeline_layout(layout, None);
            d.destroy_shader_module(sm, None);
            d.destroy_descriptor_pool(pool, None);
            d.destroy_descriptor_set_layout(dsl, None);
            d.destroy_descriptor_set_layout(sdsl, None);
            for (b, mm) in [(ib, im), (ob, om)]
                .into_iter()
                .chain(va_map.map(|(b, m, _)| (b, m)))
            {
                d.destroy_buffer(b, None);
                d.free_memory(mm, None);
            }
            Ok(out)
        }
    }
}

// ----------------------------------------------------------------- runner
pub const SEEDS: [u64; 3] = [1, 0x9e37_79b9_7f4a_7c15, 77];

/// The compute program of one snippet: s[0:1] = input, s[2:3] = output.
pub fn program(code: &[u8], wave64: bool, lds: bool) -> ComputeProgram<'_> {
    let ws = if wave64 { 64 } else { 32 };
    ComputeProgram {
        record: 0,
        code,
        wave32: !wave64,
        user_sgprs: 4,
        rsrc2: 4 << 1 | if lds { 2 << 15 } else { 0 },
        threads: [ws, 1, 1],
        // s[0:1] / s[2:3]: 64-bit addresses (root-CBV class).
        bindings: [0u8, 2]
            .iter()
            .map(|&u| vispot_rdna2::accc::HwBinding {
                kind: 0x102,
                table_dword_offset: 0,
                register: u as u32,
                dimension: 0,
                dwords: 2,
                user_sgpr: u,
                root_param: u / 2,
            })
            .collect(),
    }
}

/// Totals of one suite run.
#[derive(Default, Debug)]
pub struct Checked {
    pub runs: usize,
    pub vs_reference: usize,
    pub cpu_vs_gpu: usize,
    /// CPU/GPU differences accepted by a case's `gpu_known`.
    pub known: usize,
    pub gpu: bool,
}

/// Runs every case (wave32 and wave64, three seeds) against its reference,
/// the interpreter and the GPU. `filter_env` names an environment variable
/// whose value selects cases by substring. Returns the failures (`None`
/// when llvm-mc is missing).
pub fn run_suite(cases: Vec<Case>, filter_env: &str) -> Option<(Vec<String>, Checked)> {
    let (Some(mc), Some(objcopy)) = (tool("llvm-mc"), tool("llvm-objcopy")) else {
        eprintln!("SKIP: llvm-mc / llvm-objcopy not available");
        return None;
    };
    // VISPOT_OPS_CPU_ONLY=1: reference and interpreter only (no Vulkan
    // device is created, so no run lock is needed).
    let gpu = if std::env::var_os("VISPOT_OPS_CPU_ONLY").is_some() {
        None
    } else {
        Gpu::new()
    };
    match &gpu {
        Some(g) => eprintln!("GPU: {}", g.name),
        None => eprintln!("no suitable Vulkan device: CPU-only checks"),
    }
    let only = std::env::var(filter_env).ok();
    let mut failures = vec![];
    let mut checked = Checked {
        gpu: gpu.is_some(),
        ..Default::default()
    };
    let max: usize = std::env::var("VISPOT_OPS_MAX_FAILURES")
        .ok()
        .and_then(|v| v.parse().ok())
        .unwrap_or(400);
    for case in cases {
        if only
            .as_ref()
            .is_some_and(|o| !case.name.contains(o.as_str()))
        {
            continue;
        }
        for wave64 in [false, true] {
            let ws = if wave64 { 64 } else { 32 };
            let tag = format!("{} (wave{ws})", case.name);
            let code = match try_assemble(&mc, &objcopy, case.body, wave64) {
                Ok(c) => c,
                Err(e) => {
                    failures.push(format!("{tag}: {e}"));
                    continue;
                }
            };
            let cp = program(&code, wave64, case.lds);
            let fe = vispot_rdna2::translator::title_compute_frontend(&cp).expect("frontend");
            let m = match emit(&fe, EmitOptions::default()) {
                Ok(m) => m,
                Err(e) => {
                    failures.push(format!("{tag}: emit: {e}"));
                    continue;
                }
            };
            if let Err(e) = spirv_val(&m.words) {
                failures.push(format!("{tag}: spirv-val: {e}"));
                continue;
            }
            for seed in SEEDS {
                let (lv, sc, input) = inputs(seed, ws, case.pool);
                let mut sc = sc;
                // Partial EXEC masks (s20..s23): never empty.
                sc[4] |= 1;
                sc[6] |= 2;
                let mut input = input;
                for k in [4, 6] {
                    let at = SCALAR_AT + 4 * k;
                    input[at..at + 4].copy_from_slice(&sc[k].to_le_bytes());
                }
                let cpu = match run_cpu(&fe, &input, case.ftz) {
                    Ok(b) => out_words(&b, ws),
                    Err(e) => {
                        failures.push(format!("{tag}: interpreter: {e}"));
                        continue;
                    }
                };
                let want = match (&case.reference, &case.dynref) {
                    (Some(r), _) => Some(r(&lv, &sc, ws)),
                    (None, Some(r)) => Some(r(&lv, &sc, ws)),
                    _ => None,
                };
                if let Some(want) = want {
                    for (l, (w, c)) in want.iter().zip(&cpu).enumerate() {
                        for k in 0..8 {
                            if let Some(x) = w[k] {
                                checked.vs_reference += 1;
                                if !same(x, c[k], case.check) && failures.len() < max {
                                    failures.push(format!(
                                        "{tag} seed {seed:#x} lane {l} v{}: in {:08x?} reference {x:#010x} cpu {:#010x}",
                                        10 + k,
                                        lv[l],
                                        c[k]
                                    ));
                                }
                            }
                        }
                    }
                }
                if let Some(g) = &gpu {
                    match g.run(&m, &input) {
                        Ok(out) => {
                            let gw = out_words(&out, ws);
                            for (l, (a, b)) in cpu.iter().zip(&gw).enumerate() {
                                for k in 0..8 {
                                    checked.cpu_vs_gpu += 1;
                                    if same(a[k], b[k], case.check) {
                                        continue;
                                    }
                                    if case.gpu_known.as_ref().is_some_and(|f| f(&lv[l], k)) {
                                        checked.known += 1;
                                        continue;
                                    }
                                    if failures.len() < max {
                                        failures.push(format!(
                                            "{tag} seed {seed:#x} lane {l} v{}: in {:08x?} cpu {:#010x} gpu {:#010x}",
                                            10 + k,
                                            lv[l],
                                            a[k],
                                            b[k]
                                        ));
                                    }
                                }
                            }
                        }
                        Err(e) => failures.push(format!("{tag}: GPU: {e}")),
                    }
                }
                checked.runs += 1;
            }
        }
    }
    eprintln!(
        "{} runs; {} dwords vs reference, {} dwords CPU vs GPU ({} known divergences)",
        checked.runs, checked.vs_reference, checked.cpu_vs_gpu, checked.known
    );
    Some((failures, checked))
}
