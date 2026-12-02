//! C ABI over `vispot-rdna2` (`vispot_rdna2.dll` / `libvispot_rdna2.so`).
//!
//! Used by the PE-side `d3d12_xs` executor (`shims/d3d12_xs/vkexec.c`). All
//! entry points are `extern "C"` (the Win64 ABI on `x86_64-pc-windows-gnu`).
//! Translation is cache-first (`cache_dir` = SPIR-V cache directory, may be NULL).
//!
//! ```c
//! uint32_t vr2_abi_version(void);
//! int vr2_translate(const void *dxbc, size_t len, int ftz32, const char *cache_dir, vr2_module **out);
//! const char *vr2_last_error(void);           /* thread-local, valid until next call */
//! void vr2_info(const vr2_module *, vr2_info *);
//! const uint32_t *vr2_words(const vr2_module *, size_t *count);
//! int vr2_binding(const vr2_module *, uint32_t i, vr2_binding *);
//! int vr2_sampler(const vr2_module *, uint32_t i, uint32_t words[4]);
//! void vr2_free(vr2_module *);
//! /* Graphics (title VS/PS DXBC from the PSO stream; FSSM inside XBCH): */
//! int vr2_translate_graphics(const void *dxbc, size_t len, const void *vs_dxbc, size_t vs_len,
//!                            int ftz32, uint32_t rt_uint_mask, uint32_t rt_sint_mask,
//!                            const char *cache_dir, vr2_module **out);
//! /* vs_dxbc (may be NULL): for a PS, the pipeline's VS container, linking
//!    PS inputs to VS outputs by semantic. */
//! /* Xbox-native compute (device +0x218): the four FSPX section bodies. */
//! int vr2_translate_parts(const void *hw, size_t hw_len, const void *id, size_t id_len,
//!                         const void *code, size_t code_len, const void *bindings, size_t bindings_len,
//!                         int ftz32, const char *cache_dir, vr2_module **out);
//! int vr2_native_compute_desc(const uint64_t *words, size_t n, uint64_t parts[8]); /* layout check */
//! int64_t vr2_title_open(const char *shaders_rpf);   /* digest index, once */
//! uint8_t *vr2_title_dxbc(const uint8_t digest[16], size_t *len); /* free: vr2_free_vspv */
//! uint32_t vr2_stage(const vr2_module *);     /* 0 compute, 1 vertex, 2 fragment, 3 mesh */
//! int vr2_io(const vr2_module *, uint32_t i, vr2_io *); /* interface variables */
//! /* ABI 5: bytes the descriptor fetches from the table in user SGPR `sgpr`
//!    reach (0 none, UINT32_MAX run-time offset); sizes raw-table copies. */
//! uint32_t vr2_table_bytes(const vr2_module *, uint32_t sgpr);
//! ```
//! Compute modules (ABI 4) may also carry `VR2_BIND_SAMPLER_TABLE` (a `0x301`
//! sampler table: the host writes `slot * 16`, a sampler-window offset) and
//! `VR2_BIND_SAMPLER_HEAP` (the bindless sampler heap the code reads with no
//! binding record: the host writes 0); see `abi.rs`. Graphics modules carry
//! them too (ABI 5), with the graphics sampler-window tag (`0x8000_0000 |`).
//! Compute modules (ABI 6) also report `VR2_BIND_RESOURCE_HEAP` (an unrecorded
//! bindless resource-heap SGPR: the host writes 0, after all other bindings).
//! Graphics binding records use the same `vr2_binding` with the extra kinds
//! `VR2_BIND_CBV_TABLE` (CBV in a descriptor table) and `VR2_BIND_ROOT_VSHARP`
//! (root CBV/SRV whose 4-dword V# the host writes into user SGPRs).

use std::cell::RefCell;
use std::ffi::{CStr, CString, c_char};
use vispot_rdna2::accc::BindingClass;
use vispot_rdna2::cache::ShaderCache;
use vispot_rdna2::dxbc::{Container, FourCC};
use vispot_rdna2::spirv::{EmitOptions, Emitted, ModuleStage, emit};
use vispot_rdna2::translator::{ShaderMetadata, frontend};

/// `vr2_translate` result codes.
pub const VR2_OK: i32 = 0;
/// Not a DXBC container with an `ACCC` chunk (e.g. real DXIL, stripped DXIL+PRIV).
pub const VR2_NOT_ACCC: i32 = 1;
pub const VR2_PARSE_ERROR: i32 = 2;
pub const VR2_UNSUPPORTED: i32 = 3;

pub const VR2_BIND_SRV_TABLE: u32 = 0;
pub const VR2_BIND_UAV_TABLE: u32 = 1;
pub const VR2_BIND_ROOT_CBV: u32 = 2;
pub const VR2_BIND_STATIC_SAMPLER: u32 = 3;
pub const VR2_BIND_OTHER: u32 = 4;
pub const VR2_BIND_CBV_TABLE: u32 = 5;
pub const VR2_BIND_ROOT_VSHARP: u32 = 6;
pub const VR2_BIND_SAMPLER_TABLE: u32 = 7;
/// A user SGPR the code uses as the base of S# fetches with no binding
/// record (the title's bindless sampler heap: `s11` in title CS, `s16` in
/// most PS). The host writes the sampler window base (compute ABI 4: 0;
/// graphics ABI 5: `0x8000_0000`); `root_param` is `u32::MAX`.
pub const VR2_BIND_SAMPLER_HEAP: u32 = 8;
/// Compute (ABI 6): a user SGPR the code uses as the base of run-time-offset
/// descriptor fetches with no binding record (the title's bindless resource
/// heap: `s10` in 12-SGPR title CS, `s8` in 10-SGPR ones). The host writes
/// the table-window base (0) there, after every other binding, so that a
/// 4-SGPR root V# whose span covers the register cannot overwrite it;
/// `root_param` is `u32::MAX`. Reported after the hardware records.
pub const VR2_BIND_RESOURCE_HEAP: u32 = 9;

/// One graphics interface variable (`spirv::IoVar`).
#[repr(C)]
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct Vr2Io {
    /// 0 vertex input, 1 vertex output, 2 pixel input, 3 pixel output.
    pub kind: u32,
    pub location: u32,
    pub mask: u32,
    /// 0 float, 1 uint, 2 sint.
    pub ty: u32,
    /// 0 smooth, 1 noperspective, 2 flat.
    pub interp: u32,
    pub centroid: u32,
    pub sample: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct Vr2Info {
    pub local_size: [u32; 3],
    pub subgroup_size: u32,
    pub wave_size: u32,
    pub lanes_per_invocation: u32,
    pub lds_bytes: u32,
    pub user_sgprs: u32,
    pub nbindings: u32,
    pub nsamplers: u32,
    pub from_cache: u32,
    /// Container chunk FourCCs, packed (first 8), for logging.
    pub fourcc: [u32; 8],
}

#[repr(C)]
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct Vr2Binding {
    pub kind: u32,
    pub user_sgpr: u32,
    pub root_param: u32,
    pub register: u32,
    pub table_byte_offset: u32,
    pub dimension: u32,
}

#[derive(Clone)]
pub struct Vr2Module {
    emitted: Emitted,
    info: Vr2Info,
    bindings: Vec<Vr2Binding>,
    /// (user SGPR, [`vr2_table_bytes`] value) per table SGPR the code reads.
    table_bytes: Vec<(u32, u32)>,
}

/// [`vr2_table_bytes`] values of a resource analysis' table extents.
fn table_bytes(
    extents: &std::collections::BTreeMap<u8, vispot_rdna2::resources::TableExtent>,
) -> Vec<(u32, u32)> {
    extents
        .iter()
        .map(|(&sgpr, e)| (sgpr as u32, if e.dynamic { u32::MAX } else { e.bytes }))
        .collect()
}

/// Binding records of a graphics translation: the FSSM records plus one
/// `VR2_BIND_SAMPLER_HEAP` per bindless sampler-heap SGPR.
fn graphics_bindings(t: &vispot_rdna2::translator::GraphicsTranslation) -> Vec<Vr2Binding> {
    let mut v: Vec<Vr2Binding> = t.bindings.iter().map(binding_of).collect();
    for &sgpr in &t.sampler_heaps {
        v.push(Vr2Binding {
            kind: VR2_BIND_SAMPLER_HEAP,
            user_sgpr: sgpr as u32,
            root_param: u32::MAX,
            ..Default::default()
        });
    }
    v
}

fn binding_of(b: &vispot_rdna2::accc::HwBinding) -> Vr2Binding {
    Vr2Binding {
        kind: match (b.class(), b.kind) {
            (BindingClass::SrvInTable, _) => VR2_BIND_SRV_TABLE,
            (BindingClass::UavInTable, _) => VR2_BIND_UAV_TABLE,
            (BindingClass::RootCbv, _) => VR2_BIND_ROOT_CBV,
            (BindingClass::StaticSampler, _) => VR2_BIND_STATIC_SAMPLER,
            (_, 0x302) => VR2_BIND_CBV_TABLE,
            (_, 0x301) => VR2_BIND_SAMPLER_TABLE,
            // 2-dword root SRV (`0x100`) / root UAV (`0x103`): 64-bit GPU VA
            // in user_sgpr[0..2], same host ABI as 2-dword root CBV (`0x102`).
            (_, 0x100 | 0x103) if b.dwords == 2 => VR2_BIND_ROOT_CBV,
            (_, 0x2 | 0x100 | 0x103) if b.dwords == 4 => VR2_BIND_ROOT_VSHARP,
            _ => VR2_BIND_OTHER,
        },
        user_sgpr: b.user_sgpr as u32,
        root_param: b.root_param as u32,
        register: b.register,
        table_byte_offset: b.table_byte_offset(),
        dimension: b.dimension,
    }
}

fn addr_check_enabled() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| std::env::var("VISPOT_ADDR_CHECK").as_deref() == Ok("1"))
}

/// Safe core of [`vr2_translate_graphics`].
pub fn translate_graphics(
    blob: &[u8],
    vs: Option<&[u8]>,
    ftz32: bool,
    rt_uint: u8,
    rt_sint: u8,
    cache_dir: Option<&str>,
) -> Result<Box<Vr2Module>, (i32, String)> {
    let opts = EmitOptions {
        ftz32,
        rt_uint,
        rt_sint,
        addr_check: addr_check_enabled(),
    };
    let t = vispot_rdna2::translator::translate_graphics_stage(
        blob,
        vs,
        opts,
        cache_dir.map(std::path::Path::new),
    )
    .map_err(|e| match e {
        vispot_rdna2::translator::ShaderError::Parse(_)
        | vispot_rdna2::translator::ShaderError::MissingChunk(_) => {
            (VR2_PARSE_ERROR, e.to_string())
        }
        _ => (VR2_UNSUPPORTED, e.to_string()),
    })?;
    let bindings = graphics_bindings(&t);
    let table_bytes = table_bytes(&t.table_extents);
    let e = &t.emitted;
    let info = Vr2Info {
        local_size: e.local_size,
        subgroup_size: e.subgroup_size,
        wave_size: e.wave_size,
        lanes_per_invocation: e.lanes_per_invocation,
        lds_bytes: e.lds_bytes,
        user_sgprs: t.user_sgprs as u32,
        nbindings: bindings.len() as u32,
        nsamplers: e.samplers.len() as u32,
        from_cache: 0,
        fourcc: [0; 8],
    };
    Ok(Box::new(Vr2Module {
        emitted: t.emitted,
        info,
        bindings,
        table_bytes,
    }))
}

/// # Safety
/// `dxbc` must point to `len` readable bytes; `cache_dir` is NULL or a NUL-terminated
/// UTF-8 path; `out` must be writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn vr2_translate_graphics(
    dxbc: *const u8,
    len: usize,
    vs_dxbc: *const u8,
    vs_len: usize,
    ftz32: i32,
    rt_uint_mask: u32,
    rt_sint_mask: u32,
    cache_dir: *const c_char,
    out: *mut *mut Vr2Module,
) -> i32 {
    if dxbc.is_null() || out.is_null() {
        set_error("null argument".into());
        return VR2_PARSE_ERROR;
    }
    // SAFETY: caller contract.
    let blob = unsafe { std::slice::from_raw_parts(dxbc, len) };
    let vs = (!vs_dxbc.is_null()).then(|| unsafe { std::slice::from_raw_parts(vs_dxbc, vs_len) });
    let dir = if cache_dir.is_null() {
        None
    } else {
        unsafe { CStr::from_ptr(cache_dir) }.to_str().ok()
    };
    let r = std::panic::catch_unwind(|| {
        translate_graphics(
            blob,
            vs,
            ftz32 != 0,
            rt_uint_mask as u8,
            rt_sint_mask as u8,
            dir,
        )
    });
    match r {
        Ok(Ok(m)) => {
            unsafe { *out = Box::into_raw(m) };
            VR2_OK
        }
        Ok(Err((code, msg))) => {
            set_error(msg);
            unsafe { *out = std::ptr::null_mut() };
            code
        }
        Err(_) => {
            set_error("panic in translator".into());
            unsafe { *out = std::ptr::null_mut() };
            VR2_UNSUPPORTED
        }
    }
}

/// # Safety
/// `m` must come from `vr2_translate*`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn vr2_stage(m: *const Vr2Module) -> u32 {
    match unsafe { &*m }.emitted.stage {
        ModuleStage::Compute => 0,
        ModuleStage::Vertex => 1,
        ModuleStage::Fragment => 2,
        ModuleStage::Mesh => 3,
    }
}

/// # Safety
/// `m` must come from `vr2_translate*`; `out` writable. Returns 0 if `i` is out of range.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn vr2_io(m: *const Vr2Module, i: u32, out: *mut Vr2Io) -> i32 {
    use vispot_rdna2::spirv::{Interp, IoKind, IoType};
    let Some(v) = unsafe { &*m }.emitted.io.get(i as usize) else {
        return 0;
    };
    unsafe {
        *out = Vr2Io {
            kind: match v.kind {
                IoKind::VertexInput => 0,
                IoKind::VertexOutput => 1,
                IoKind::PixelInput => 2,
                IoKind::PixelOutput => 3,
            },
            location: v.location,
            mask: v.mask as u32,
            ty: match v.ty {
                IoType::Float => 0,
                IoType::Uint => 1,
                IoType::Sint => 2,
            },
            interp: match v.interp {
                Interp::Smooth => 0,
                Interp::NoPerspective => 1,
                Interp::Flat => 2,
            },
            centroid: v.centroid as u32,
            sample: v.sample as u32,
        }
    };
    1
}

thread_local! {
    static LAST_ERROR: RefCell<CString> = RefCell::new(CString::default());
}

fn set_error(msg: String) {
    LAST_ERROR.with(|e| *e.borrow_mut() = CString::new(msg.replace('\0', " ")).unwrap_or_default());
}

#[unsafe(no_mangle)]
pub extern "C" fn vr2_abi_version() -> u32 {
    vispot_rdna2::abi::TRANSLATOR_ABI
}

#[unsafe(no_mangle)]
pub extern "C" fn vr2_emitter_revision() -> u32 {
    vispot_rdna2::cache::EMITTER_REVISION
}

#[unsafe(no_mangle)]
pub extern "C" fn vr2_last_error() -> *const c_char {
    LAST_ERROR.with(|e| e.borrow().as_ptr())
}

/// Safe core of [`vr2_translate`].
pub fn translate(
    blob: &[u8],
    ftz32: bool,
    cache_dir: Option<&str>,
) -> Result<Box<Vr2Module>, (i32, String)> {
    let c = Container::parse(blob).map_err(|e| (VR2_PARSE_ERROR, format!("DXBC: {e}")))?;
    let mut fourcc = [0u32; 8];
    for (k, f) in c.fourccs().iter().take(8).enumerate() {
        fourcc[k] = u32::from_le_bytes(f.0);
    }
    if c.chunk(FourCC::ACCC).is_none() {
        let list: Vec<String> = c.fourccs().iter().map(|f| f.as_str()).collect();
        return Err((
            VR2_NOT_ACCC,
            format!("no ACCC chunk (chunks {})", list.join(",")),
        ));
    }
    let meta = ShaderMetadata::from_container(&c).map_err(|e| (VR2_PARSE_ERROR, e.to_string()))?;
    let fe = frontend(&c).map_err(|e| (VR2_UNSUPPORTED, e.to_string()))?;
    finish(fe, meta.hash, ftz32, cache_dir, fourcc)
}

/// Emits (cache-first) a compute frontend and collects the host metadata.
fn finish(
    fe: vispot_rdna2::translator::Frontend<'_>,
    hash: Option<[u8; 16]>,
    ftz32: bool,
    cache_dir: Option<&str>,
    fourcc: [u32; 8],
) -> Result<Box<Vr2Module>, (i32, String)> {
    let opts = EmitOptions {
        ftz32,
        addr_check: addr_check_enabled(),
        ..Default::default()
    };
    let cache = cache_dir.and_then(|d| ShaderCache::open(d).ok());
    let key = hash.map(|h| ShaderCache::key(&h, opts));
    let mut from_cache = 0;
    let emitted = match (&cache, &key) {
        (Some(c), Some(k)) if c.get(k).is_some() => {
            from_cache = 1;
            c.get(k).unwrap()
        }
        _ => {
            let e = emit(&fe, opts).map_err(|e| (VR2_UNSUPPORTED, e.to_string()))?;
            if let (Some(c), Some(k)) = (&cache, &key) {
                let _ = c.put(k, &e);
            }
            e
        }
    };
    let mut bindings: Vec<Vr2Binding> = fe.accc.bindings.hw().map(binding_of).collect();
    // ABI 4: sampler tables read without a binding record (the emitter has
    // already rejected a table shared with resources).
    for sgpr in fe.resources.sampler_tables().unwrap_or_default() {
        let sgpr = sgpr as u32;
        if !bindings
            .iter()
            .any(|b| b.kind == VR2_BIND_SAMPLER_TABLE && b.user_sgpr == sgpr)
        {
            bindings.push(Vr2Binding {
                kind: VR2_BIND_SAMPLER_HEAP,
                user_sgpr: sgpr,
                root_param: u32::MAX,
                ..Default::default()
            });
        }
    }
    // ABI 6: unrecorded bindless resource-heap SGPRs, last so the host's
    // window base wins over any root V# span covering them.
    let recorded: Vec<u8> = fe.accc.bindings.hw().map(|b| b.user_sgpr).collect();
    for sgpr in fe
        .resources
        .resource_heaps(&recorded, fe.accc.hw.rsrc2.user_sgpr)
    {
        bindings.push(Vr2Binding {
            kind: VR2_BIND_RESOURCE_HEAP,
            user_sgpr: sgpr as u32,
            root_param: u32::MAX,
            ..Default::default()
        });
    }
    if let Some(b) = fe
        .accc
        .bindings
        .hw()
        .find(|b| binding_of(b).kind == VR2_BIND_OTHER)
    {
        return Err((
            VR2_UNSUPPORTED,
            format!(
                "unknown binding kind {:#x} (dwords {}, root {}, reg {}, off {:#x}, dim {}) for user SGPR {}",
                b.kind,
                b.dwords,
                b.root_param,
                b.register,
                b.table_byte_offset(),
                b.dimension,
                b.user_sgpr
            ),
        ));
    }
    let info = Vr2Info {
        local_size: emitted.local_size,
        subgroup_size: emitted.subgroup_size,
        wave_size: emitted.wave_size,
        lanes_per_invocation: emitted.lanes_per_invocation,
        lds_bytes: emitted.lds_bytes,
        user_sgprs: fe.accc.hw.rsrc2.user_sgpr as u32,
        nbindings: bindings.len() as u32,
        nsamplers: emitted.samplers.len() as u32,
        from_cache,
        fourcc,
    };
    Ok(Box::new(Vr2Module {
        emitted,
        info,
        bindings,
        table_bytes: table_bytes(&fe.resources.table_extents()),
    }))
}

/// Cache digest of a native compute shader: the code's prologue digest (or
/// an FNV-1a hash of the code when it has none), with the HwState and the
/// binding block folded into the last 8 bytes so that a different launch
/// state never reuses another shader's SPIR-V.
pub fn parts_digest(hw: &[u8], code: &[u8], bindings: &[u8]) -> [u8; 16] {
    let fnv = |seed: u64, bytes: &[u8]| {
        bytes
            .iter()
            .fold(seed, |h, &b| (h ^ b as u64).wrapping_mul(0x100_0000_01b3))
    };
    let mut d = match vispot_rdna2::accc::Prologue::parse(code) {
        Some(p) => p.digest,
        None => {
            let a = fnv(0xcbf2_9ce4_8422_2325, code);
            let b = fnv(a ^ 0x9e37_79b9_7f4a_7c15, code);
            let mut d = [0; 16];
            d[..8].copy_from_slice(&a.to_le_bytes());
            d[8..].copy_from_slice(&b.to_le_bytes());
            d
        }
    };
    let state = fnv(fnv(0xcbf2_9ce4_8422_2325, hw), bindings);
    for (k, b) in state.to_le_bytes().iter().enumerate() {
        d[8 + k] ^= b;
    }
    d
}

/// Safe core of [`vr2_translate_parts`]: a native compute shader given as the
/// four FSPX section bodies (HwState, ShaderId, code, bindings).
pub fn translate_parts(
    hw: &[u8],
    id: &[u8],
    code: &[u8],
    bindings: &[u8],
    ftz32: bool,
    cache_dir: Option<&str>,
) -> Result<Box<Vr2Module>, (i32, String)> {
    let accc = vispot_rdna2::accc::Accc::from_parts(hw, id, code, bindings)
        .map_err(|e| (VR2_PARSE_ERROR, format!("native compute parts: {e}")))?;
    let fe = vispot_rdna2::translator::frontend_from_accc(accc)
        .map_err(|e| (VR2_UNSUPPORTED, e.to_string()))?;
    let fourcc = [u32::from_le_bytes(*b"NATV"), 0, 0, 0, 0, 0, 0, 0];
    finish(
        fe,
        Some(parts_digest(hw, code, bindings)),
        ftz32,
        cache_dir,
        fourcc,
    )
}

/// # Safety
/// Each pointer must address its length of readable bytes; `cache_dir` is
/// NULL or a NUL-terminated UTF-8 path; `out` must be writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn vr2_translate_parts(
    hw: *const u8,
    hw_len: usize,
    id: *const u8,
    id_len: usize,
    code: *const u8,
    code_len: usize,
    bindings: *const u8,
    bindings_len: usize,
    ftz32: i32,
    cache_dir: *const c_char,
    out: *mut *mut Vr2Module,
) -> i32 {
    if [hw, id, code, bindings].iter().any(|p| p.is_null()) || out.is_null() {
        set_error("null argument".into());
        return VR2_PARSE_ERROR;
    }
    // SAFETY: caller contract.
    let (hw, id, code, bindings) = unsafe {
        (
            std::slice::from_raw_parts(hw, hw_len),
            std::slice::from_raw_parts(id, id_len),
            std::slice::from_raw_parts(code, code_len),
            std::slice::from_raw_parts(bindings, bindings_len),
        )
    };
    let dir = if cache_dir.is_null() {
        None
    } else {
        unsafe { CStr::from_ptr(cache_dir) }.to_str().ok()
    };
    let r = std::panic::catch_unwind(|| translate_parts(hw, id, code, bindings, ftz32 != 0, dir));
    unsafe { finish_out(r, out) }
}

/// Stores a translation result into `out` (C convention).
///
/// # Safety
/// `out` must be writable.
unsafe fn finish_out(
    r: std::thread::Result<Result<Box<Vr2Module>, (i32, String)>>,
    out: *mut *mut Vr2Module,
) -> i32 {
    match r {
        Ok(Ok(m)) => {
            unsafe { *out = Box::into_raw(m) };
            VR2_OK
        }
        Ok(Err((code, msg))) => {
            set_error(msg);
            unsafe { *out = std::ptr::null_mut() };
            code
        }
        Err(_) => {
            set_error("panic in translator".into());
            unsafe { *out = std::ptr::null_mut() };
            VR2_UNSUPPORTED
        }
    }
}

/// # Safety
/// `dxbc` must point to `len` readable bytes; `cache_dir` is NULL or a NUL-terminated
/// UTF-8 path; `out` must be writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn vr2_translate(
    dxbc: *const u8,
    len: usize,
    ftz32: i32,
    cache_dir: *const c_char,
    out: *mut *mut Vr2Module,
) -> i32 {
    if dxbc.is_null() || out.is_null() {
        set_error("null argument".into());
        return VR2_PARSE_ERROR;
    }
    // SAFETY: caller contract.
    let blob = unsafe { std::slice::from_raw_parts(dxbc, len) };
    let dir = if cache_dir.is_null() {
        None
    } else {
        unsafe { CStr::from_ptr(cache_dir) }.to_str().ok()
    };
    let r = std::panic::catch_unwind(|| translate(blob, ftz32 != 0, dir));
    unsafe { finish_out(r, out) }
}

/// # Safety
/// `m` must come from `vr2_translate`; `out` writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn vr2_info(m: *const Vr2Module, out: *mut Vr2Info) {
    unsafe { *out = (*m).info };
}

/// # Safety
/// `m` must come from `vr2_translate`; `count` writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn vr2_words(m: *const Vr2Module, count: *mut usize) -> *const u32 {
    let m = unsafe { &*m };
    unsafe { *count = m.emitted.words.len() };
    m.emitted.words.as_ptr()
}

/// # Safety
/// `m` must come from `vr2_translate`; `out` writable. Returns 0 if `i` is out of range.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn vr2_binding(m: *const Vr2Module, i: u32, out: *mut Vr2Binding) -> i32 {
    match unsafe { &*m }.bindings.get(i as usize) {
        Some(b) => {
            unsafe { *out = *b };
            1
        }
        None => 0,
    }
}

/// ABI 5: how far (bytes from the table base) the descriptor fetches from the
/// table pointer in user SGPR `user_sgpr` reach: the max of `byte offset +
/// size` over the code's descriptor loads from it; 0 when it reads none;
/// `u32::MAX` when some load has a run-time offset (no static bound). The
/// host copies that much of a raw descriptor table.
///
/// # Safety
/// `m` must come from a `vr2_translate*` call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn vr2_table_bytes(m: *const Vr2Module, user_sgpr: u32) -> u32 {
    unsafe { &*m }
        .table_bytes
        .iter()
        .find(|t| t.0 == user_sgpr)
        .map_or(0, |t| t.1)
}

/// # Safety
/// `m` must come from `vr2_translate`; `words` must hold 4 u32.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn vr2_sampler(m: *const Vr2Module, i: u32, words: *mut u32) -> i32 {
    match unsafe { &*m }.emitted.samplers.get(i as usize) {
        Some(s) => {
            unsafe { std::ptr::copy_nonoverlapping(s.words.as_ptr(), words, 4) };
            1
        }
        None => 0,
    }
}

/// # Safety
/// `m` must come from `vr2_translate` (or be NULL) and not be used afterwards.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn vr2_free(m: *mut Vr2Module) {
    if !m.is_null() {
        drop(unsafe { Box::from_raw(m) });
    }
}

/// Inflates one packed `shaders.rpf` record payload (raw deflate, the bytes
/// after the 12-byte `0xdce7` header) into `out` (`unpacked` bytes). Returns 1
/// on success (a DXBC container of exactly `unpacked` bytes), else 0.
///
/// # Safety
/// `packed` must point to `len` readable bytes and `out` to `unpacked` writable bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn vr2_inflate_record(
    packed: *const u8,
    len: usize,
    unpacked: usize,
    out: *mut u8,
) -> i32 {
    if packed.is_null() || out.is_null() {
        return 0;
    }
    let src = unsafe { std::slice::from_raw_parts(packed, len) };
    let rec = vispot_rdna2::title::PackedRecord {
        offset: 0,
        packed: src,
        unpacked_size: unpacked,
    };
    match rec.inflate() {
        Some(v) => {
            unsafe { std::ptr::copy_nonoverlapping(v.as_ptr(), out, v.len()) };
            1
        }
        None => 0,
    }
}

/// Builds a DXBC envelope with stage signatures and the VSPV v1 payload.
fn pack_vspv(c: &Container<'_>, words: &[u32], relocations: &[[u32; 6]]) -> Option<Vec<u8>> {
    let signatures: Vec<_> = c
        .chunks
        .iter()
        .filter(|ch| {
            matches!(
                &ch.fourcc.0,
                b"ISGN" | b"ISG1" | b"OSGN" | b"OSG1" | b"OSG5"
            )
        })
        .collect();
    let count = signatures.len() + 1;
    let mut out = vec![0; 32 + 4 * count];
    out[..4].copy_from_slice(b"DXBC");
    out[20..24].copy_from_slice(&1u32.to_le_bytes());
    out[28..32].copy_from_slice(&(count as u32).to_le_bytes());
    for (i, ch) in signatures.iter().enumerate() {
        let offset = u32::try_from(out.len()).ok()?;
        out[32 + 4 * i..36 + 4 * i].copy_from_slice(&offset.to_le_bytes());
        out.extend(ch.fourcc.0);
        out.extend(u32::try_from(ch.data.len()).ok()?.to_le_bytes());
        out.extend(ch.data);
        out.resize(out.len().next_multiple_of(4), 0);
    }
    let offset = u32::try_from(out.len()).ok()?;
    out[28 + 4 * count..32 + 4 * count].copy_from_slice(&offset.to_le_bytes());
    out.extend(b"VSPV");
    let payload_bytes = 4 * (2 + 6 * relocations.len() + words.len());
    out.extend(u32::try_from(payload_bytes).ok()?.to_le_bytes());
    out.extend(1u32.to_le_bytes());
    out.extend(u32::try_from(relocations.len()).ok()?.to_le_bytes());
    for w in relocations.iter().flatten().chain(words) {
        out.extend(w.to_le_bytes());
    }
    let size = u32::try_from(out.len()).ok()?;
    out[24..28].copy_from_slice(&size.to_le_bytes());
    Some(out)
}

// Many distinct graphics states share the same stages and layout. Keep a
// bounded process-local memo of translation failures. The stage and linked
// VS retain no raw pointers across calls, and nothing is stored on disk.
static VSPV_FAILURES: std::sync::LazyLock<
    std::sync::Mutex<std::collections::HashMap<u64, String>>,
> = std::sync::LazyLock::new(Default::default);

/// Translates a title VS/PS into a VSPV DXBC for the live vkd3d root layout.
/// The result (if non-null) must be released with `vr2_free_vspv`.
///
/// # Safety
/// Each non-null input must point to its specified length of readable bytes.
/// `size` must point to a writable `usize`. The VS link and root blob may be
/// null (length zero); the latter represents an empty root signature.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn vr2_translate_vspv(
    dxbc: *const u8,
    len: usize,
    vs_dxbc: *const u8,
    vs_len: usize,
    root_dxbc: *const u8,
    root_len: usize,
    flags: u32,
    rt_uint_mask: u32,
    rt_sint_mask: u32,
    size: *mut usize,
) -> *mut u8 {
    use vispot_rdna2::rts0::RootSignature;
    use vispot_rdna2::spirv::Vkd3dLayout;
    if dxbc.is_null() || size.is_null() {
        set_error("null VSPV argument".into());
        return std::ptr::null_mut();
    }
    unsafe { *size = 0 };
    let blob = unsafe { std::slice::from_raw_parts(dxbc, len) };
    let vs = (!vs_dxbc.is_null()).then(|| unsafe { std::slice::from_raw_parts(vs_dxbc, vs_len) });
    let root =
        (!root_dxbc.is_null()).then(|| unsafe { std::slice::from_raw_parts(root_dxbc, root_len) });
    use std::hash::{Hash, Hasher};
    let mut fingerprint = std::hash::DefaultHasher::new();
    (blob, vs, root, flags, rt_uint_mask, rt_sint_mask).hash(&mut fingerprint);
    let key = fingerprint.finish();
    if let Some(error) = VSPV_FAILURES.lock().unwrap().get(&key).cloned() {
        set_error(error);
        return std::ptr::null_mut();
    }
    let result = std::panic::catch_unwind(|| -> Result<_, String> {
        let c = Container::parse(blob).map_err(|e| e.to_string())?;
        let root = if let Some(bytes) = root {
            let rs_dxbc = Container::parse(bytes).map_err(|e| e.to_string())?;
            let rts0 = rs_dxbc.chunk(FourCC::RTS0).ok_or("root blob has no RTS0")?;
            RootSignature::parse(rts0.data).map_err(|e| e.to_string())?
        } else {
            RootSignature {
                version: 1,
                flags: 0,
                parameters: vec![],
                static_samplers: vec![],
            }
        };
        let opts = EmitOptions {
            ftz32: flags & 1 != 0,
            rt_uint: rt_uint_mask as u8,
            rt_sint: rt_sint_mask as u8,
            addr_check: false,
        };
        let layout = Vkd3dLayout {
            raw_cbv: flags & 2 != 0,
            table_cbv_ssbo: flags & 4 != 0,
        };
        let (stage, relocations) =
            vispot_rdna2::translator::translate_graphics_vkd3d(blob, vs, opts, &root, layout)
                .map_err(|e| e.to_string())?;
        pack_vspv(&c, &stage.emitted.words, &relocations)
            .ok_or_else(|| "VSPV container is too large".into())
    });
    match result {
        Ok(Ok(bytes)) => {
            unsafe { *size = bytes.len() };
            Box::into_raw(bytes.into_boxed_slice()).cast::<u8>()
        }
        Ok(Err(err)) => {
            let mut failures = VSPV_FAILURES.lock().unwrap();
            if failures.len() < 4096 {
                failures.entry(key).or_insert_with(|| err.clone());
            }
            set_error(err);
            std::ptr::null_mut()
        }
        Err(_) => {
            set_error("panic in VSPV translator".into());
            std::ptr::null_mut()
        }
    }
}

type HybridResult = Result<(Vec<u8>, Vr2Module), String>;
#[derive(Default)]
struct HybridCache {
    entries: std::collections::HashMap<u64, std::sync::Arc<HybridResult>>,
    bytes: usize,
}
static HYBRID_CACHE: std::sync::LazyLock<std::sync::Mutex<HybridCache>> =
    std::sync::LazyLock::new(Default::default);

/// Emits a VSPV container plus the ABI v1 bindings and static samplers.
///
/// # Safety
/// Input spans must be readable and output pointers must be writable. Free
/// the returned bytecode with `vr2_free_vspv` and the metadata with `vr2_free`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn vr2_translate_vspv_hybrid(
    dxbc: *const u8,
    len: usize,
    vs: *const u8,
    vs_len: usize,
    flags: u32,
    rt_uint: u32,
    rt_sint: u32,
    size: *mut usize,
    meta: *mut *mut Vr2Module,
) -> *mut u8 {
    if dxbc.is_null() || size.is_null() || meta.is_null() {
        set_error("null hybrid argument".into());
        return std::ptr::null_mut();
    }
    unsafe {
        *size = 0;
        *meta = std::ptr::null_mut();
    }
    let blob = unsafe { std::slice::from_raw_parts(dxbc, len) };
    let link = (!vs.is_null()).then(|| unsafe { std::slice::from_raw_parts(vs, vs_len) });
    use std::hash::{Hash, Hasher};
    let mut fingerprint = std::hash::DefaultHasher::new();
    let ac = addr_check_enabled();
    (blob, link, flags, rt_uint, rt_sint, ac).hash(&mut fingerprint);
    let key = fingerprint.finish();
    let cached = HYBRID_CACHE.lock().unwrap().entries.get(&key).cloned();
    let result = match cached {
        Some(result) => Ok(result),
        None => {
            let result = std::panic::catch_unwind(|| -> HybridResult {
                let opts = EmitOptions {
                    ftz32: flags & 1 != 0,
                    rt_uint: rt_uint as u8,
                    rt_sint: rt_sint as u8,
                    addr_check: ac,
                };
                let (mut t, reloc) =
                    vispot_rdna2::translator::translate_graphics_hybrid(blob, link, opts)
                        .map_err(|e| e.to_string())?;
                let container = Container::parse(blob).map_err(|e| e.to_string())?;
                let bytes = pack_vspv(&container, &t.emitted.words, &reloc)
                    .ok_or("hybrid container too large")?;
                t.emitted.words = vec![]; // this API returns bytecode separately
                let bindings = graphics_bindings(&t);
                let table_bytes = table_bytes(&t.table_extents);
                let e = &t.emitted;
                let info = Vr2Info {
                    local_size: e.local_size,
                    subgroup_size: e.subgroup_size,
                    wave_size: e.wave_size,
                    lanes_per_invocation: e.lanes_per_invocation,
                    lds_bytes: e.lds_bytes,
                    user_sgprs: t.user_sgprs as u32,
                    nbindings: bindings.len() as u32,
                    nsamplers: e.samplers.len() as u32,
                    from_cache: 0,
                    fourcc: [0; 8],
                };
                Ok((
                    bytes,
                    Vr2Module {
                        emitted: t.emitted,
                        info,
                        bindings,
                        table_bytes,
                    },
                ))
            });
            result.map(|result| {
                let result = std::sync::Arc::new(result);
                let bytes = match result.as_ref() {
                    Ok((code, metadata)) => {
                        code.len()
                            + 24 * metadata.bindings.len()
                            + 64 * metadata.emitted.samplers.len()
                    }
                    Err(error) => error.len(),
                };
                let mut cache = HYBRID_CACHE.lock().unwrap();
                if cache.entries.len() < 4096
                    && cache.bytes + bytes <= 64 * 1024 * 1024
                    && !cache.entries.contains_key(&key)
                {
                    cache.entries.insert(key, result.clone());
                    cache.bytes += bytes;
                }
                result
            })
        }
    };
    match result {
        Ok(result) => match result.as_ref() {
            Ok((bytes, module)) => {
                unsafe {
                    *size = bytes.len();
                    *meta = Box::into_raw(Box::new(module.clone()));
                }
                Box::into_raw(bytes.clone().into_boxed_slice()).cast::<u8>()
            }
            Err(err) => {
                set_error(err.clone());
                std::ptr::null_mut()
            }
        },
        Err(_) => {
            set_error("panic in hybrid translator".into());
            std::ptr::null_mut()
        }
    }
}

/// # Safety
/// A non-null `data` must come from `vr2_translate_vspv` and `size` must be
/// its original length. The result must not be used again after this call.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn vr2_free_vspv(data: *mut u8, size: usize) {
    if !data.is_null() {
        unsafe {
            drop(Box::from_raw(std::ptr::slice_from_raw_parts_mut(
                data, size,
            )))
        };
    }
}

/// Validates a device `+0x218` native compute descriptor (`words` u64 words)
/// and stores its four parts as `{address, length}` pairs (HwState,
/// ShaderId, code, bindings) into `parts[8]`. Returns 1, or 0 with
/// `vr2_last_error` set. Memory is not touched.
///
/// # Safety
/// `words` must point to `n` readable u64 and `parts` to 8 writable u64.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn vr2_native_compute_desc(
    words: *const u64,
    n: usize,
    parts: *mut u64,
) -> i32 {
    if words.is_null() || parts.is_null() {
        set_error("null argument".into());
        return 0;
    }
    let w = unsafe { std::slice::from_raw_parts(words, n) };
    match vispot_rdna2::native::ComputeDesc::parse(w) {
        Ok(d) => {
            for (k, s) in d.parts().iter().enumerate() {
                unsafe {
                    *parts.add(2 * k) = s.addr;
                    *parts.add(2 * k + 1) = s.len;
                }
            }
            1
        }
        Err(e) => {
            set_error(format!("native compute descriptor: {e}"));
            0
        }
    }
}

/// Title shader index: digest of a stage program -> its `shaders.rpf` record.
struct TitleIndex {
    path: std::path::PathBuf,
    map: std::collections::HashMap<[u8; 16], vispot_rdna2::title::IndexEntry>,
}
static TITLE_INDEX: std::sync::OnceLock<Option<TitleIndex>> = std::sync::OnceLock::new();

/// Indexes `shaders.rpf` at `rpf_path` (read-only; the archive is read into
/// memory once and dropped). Idempotent; the first call's path wins. Returns
/// the number of distinct digests, or -1.
///
/// # Safety
/// `rpf_path` must be a NUL-terminated UTF-8 path.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn vr2_title_open(rpf_path: *const c_char) -> i64 {
    if rpf_path.is_null() {
        return -1;
    }
    let Ok(path) = unsafe { CStr::from_ptr(rpf_path) }.to_str() else {
        return -1;
    };
    let path = std::path::PathBuf::from(path);
    let idx = TITLE_INDEX.get_or_init(|| {
        let r = std::panic::catch_unwind(|| {
            let file = std::fs::read(&path).ok()?;
            let map = vispot_rdna2::title::build_index(&file)
                .into_iter()
                .map(|e| (e.digest, e))
                .collect();
            Some(TitleIndex {
                path: path.clone(),
                map,
            })
        });
        r.ok().flatten()
    });
    match idx {
        Some(i) => i.map.len() as i64,
        None => {
            set_error("title shader archive unreadable".into());
            -1
        }
    }
}

/// The DXBC container whose stage program carries `digest` (16 bytes), read
/// and inflated in memory. Free with `vr2_free_vspv`; NULL if unknown.
///
/// # Safety
/// `digest` must point to 16 readable bytes and `len` to a writable `usize`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn vr2_title_dxbc(digest: *const u8, len: *mut usize) -> *mut u8 {
    if digest.is_null() || len.is_null() {
        return std::ptr::null_mut();
    }
    unsafe { *len = 0 };
    let d: [u8; 16] = unsafe { std::slice::from_raw_parts(digest, 16) }
        .try_into()
        .unwrap();
    let Some(Some(idx)) = TITLE_INDEX.get() else {
        set_error("title shader index not open".into());
        return std::ptr::null_mut();
    };
    let Some(e) = idx.map.get(&d) else {
        set_error("digest not in shaders.rpf".into());
        return std::ptr::null_mut();
    };
    match vispot_rdna2::title::read_record(&idx.path, e) {
        Some(v) => {
            unsafe { *len = v.len() };
            Box::into_raw(v.into_boxed_slice()).cast::<u8>()
        }
        None => {
            set_error("shaders.rpf record unreadable".into());
            std::ptr::null_mut()
        }
    }
}

/// Owned RDNA2 compute shader entry scanned read-only from game files for
/// offline precompilation (`vispot precompile`).
enum GameComputeEntry {
    /// FidelityFX ACCC DXBC container from `amd_fidelityfx_upscaler_xbox.dll`.
    AcccDxbc { bytes: Vec<u8>, code_id: u64 },
    /// Title FSSM compute shader from `shaders.rpf`.
    TitleFssm {
        code: Vec<u8>,
        wave32: bool,
        rsrc2: u32,
        threads: [u32; 3],
        bindings: Vec<vispot_rdna2::accc::HwBinding>,
        hash: Option<[u8; 16]>,
        code_id: u64,
    },
}

pub struct Vr2GameCorpus {
    entries: Vec<GameComputeEntry>,
}

fn fnv1a_bytes(bytes: &[u8]) -> u64 {
    bytes.iter().fold(0xcbf2_9ce4_8422_2325u64, |h, &b| {
        (h ^ b as u64).wrapping_mul(0x100_0000_01b3)
    })
}

/// Scans `game_dir` read-only in memory for all RDNA2 compute shaders in
/// `amd_fidelityfx_upscaler_xbox.dll` and `shaders.rpf`. Nothing is modified
/// or extracted to disk. Returns NULL if `game_dir` is unreadable.
///
/// # Safety
/// `game_dir` must be a NUL-terminated UTF-8 path.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn vr2_game_compute_open(game_dir: *const c_char) -> *mut Vr2GameCorpus {
    if game_dir.is_null() {
        return std::ptr::null_mut();
    }
    let Ok(dir) = unsafe { CStr::from_ptr(game_dir) }.to_str() else {
        return std::ptr::null_mut();
    };
    let dir = std::path::PathBuf::from(dir);
    let r = std::panic::catch_unwind(|| {
        let mut entries = Vec::new();
        let ffx = dir.join(vispot_rdna2::corpus::FIDELITYFX_DLL);
        if let Ok(pe) = std::fs::read(&ffx)
            && let Ok(shaders) = vispot_rdna2::corpus::accc_shaders(&pe)
        {
            for s in shaders {
                let bytes = s.located.container.bytes.to_vec();
                let code_id = fnv1a_bytes(&bytes);
                entries.push(GameComputeEntry::AcccDxbc { bytes, code_id });
            }
        }
        let rpf = dir.join(vispot_rdna2::title::SHADERS_RPF);
        if let Ok(file) = std::fs::read(&rpf) {
            let recs = vispot_rdna2::title::scan(&file);
            let threads = std::thread::available_parallelism().map_or(4, |n| n.get());
            let mut found: Vec<GameComputeEntry> = std::thread::scope(|sc| {
                let hs: Vec<_> = recs
                    .chunks(recs.len().div_ceil(threads).max(1))
                    .map(|chunk| {
                        sc.spawn(move || {
                            let mut v = Vec::new();
                            for rec in chunk {
                                let Some(dxbc) = rec.inflate() else { continue };
                                let Ok(c) = Container::parse(&dxbc) else {
                                    continue;
                                };
                                if vispot_rdna2::title::shader_kind(&c) != Some(5) {
                                    continue;
                                }
                                let Ok(raw) = vispot_rdna2::title::fssm_bytes(&c) else {
                                    continue;
                                };
                                let Ok(f) = vispot_rdna2::fssm::Fssm::parse(&raw) else {
                                    continue;
                                };
                                let Some(cs) = f.compute else { continue };
                                let hash = c
                                    .chunk(FourCC::HASH)
                                    .and_then(|h| h.data.get(4..20))
                                    .map(|d| d.try_into().unwrap());
                                let code = cs.code.to_vec();
                                let code_id = fnv1a_bytes(&code);
                                v.push(GameComputeEntry::TitleFssm {
                                    code,
                                    wave32: cs.wave32,
                                    rsrc2: cs.rsrc2,
                                    threads: cs.threads,
                                    bindings: cs.bindings,
                                    hash,
                                    code_id,
                                });
                            }
                            v
                        })
                    })
                    .collect();
                hs.into_iter()
                    .flat_map(|h| h.join().unwrap_or_default())
                    .collect()
            });
            // Deduplicate identical code + launch state before compiling.
            let mut seen = std::collections::HashSet::new();
            found.retain(|e| match e {
                GameComputeEntry::TitleFssm {
                    code_id,
                    wave32,
                    rsrc2,
                    threads,
                    ..
                } => seen.insert((*code_id, *wave32, *rsrc2, *threads)),
                GameComputeEntry::AcccDxbc { code_id, .. } => {
                    seen.insert((*code_id, false, 0, [0; 3]))
                }
            });
            entries.extend(found);
        }
        Box::new(Vr2GameCorpus { entries })
    });
    match r {
        Ok(c) => Box::into_raw(c),
        Err(_) => std::ptr::null_mut(),
    }
}

/// # Safety
/// `c` must come from `vr2_game_compute_open` (or be NULL).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn vr2_game_compute_count(c: *const Vr2GameCorpus) -> usize {
    if c.is_null() {
        return 0;
    }
    unsafe { &*c }.entries.len()
}

/// Translates entry `idx` of `c` (thread-safe across distinct workers).
///
/// # Safety
/// `c` must come from `vr2_game_compute_open`; `cache_dir` is NULL or a
/// NUL-terminated UTF-8 path; `code_id` may be NULL; `out` must be writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn vr2_game_compute_translate(
    c: *const Vr2GameCorpus,
    idx: usize,
    ftz32: i32,
    cache_dir: *const c_char,
    code_id: *mut u64,
    out: *mut *mut Vr2Module,
) -> i32 {
    if c.is_null() || out.is_null() {
        set_error("null argument".into());
        return VR2_PARSE_ERROR;
    }
    let corpus = unsafe { &*c };
    let Some(entry) = corpus.entries.get(idx) else {
        set_error("corpus index out of range".into());
        unsafe { *out = std::ptr::null_mut() };
        return VR2_PARSE_ERROR;
    };
    let dir = if cache_dir.is_null() {
        None
    } else {
        unsafe { CStr::from_ptr(cache_dir) }.to_str().ok()
    };
    let r = std::panic::catch_unwind(|| match entry {
        GameComputeEntry::AcccDxbc { bytes, code_id: id } => {
            if !code_id.is_null() {
                unsafe { *code_id = *id };
            }
            translate(bytes, ftz32 != 0, dir)
        }
        GameComputeEntry::TitleFssm {
            code,
            wave32,
            rsrc2,
            threads,
            bindings,
            hash,
            code_id: id,
        } => {
            if !code_id.is_null() {
                unsafe { *code_id = *id };
            }
            let prog = vispot_rdna2::fssm::ComputeProgram {
                record: 0,
                code,
                wave32: *wave32,
                user_sgprs: ((*rsrc2 >> 1) & 0x1f) as u8,
                rsrc2: *rsrc2,
                threads: *threads,
                bindings: bindings.clone(),
            };
            let fe = vispot_rdna2::translator::title_compute_frontend(&prog)
                .map_err(|e| (VR2_UNSUPPORTED, e.to_string()))?;
            let fourcc = [u32::from_le_bytes(*b"FSSM"), 0, 0, 0, 0, 0, 0, 0];
            finish(fe, *hash, ftz32 != 0, dir, fourcc)
        }
    });
    unsafe { finish_out(r, out) }
}

/// # Safety
/// `c` must come from `vr2_game_compute_open` (or be NULL) and not be used afterwards.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn vr2_game_compute_close(c: *mut Vr2GameCorpus) {
    if !c.is_null() {
        drop(unsafe { Box::from_raw(c) });
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn translates_native_compute_parts() {
        // HwState: 64x1x1, wave64, RSRC2 with 2 user SGPRs (s0 = 0 ; s_endpgm).
        let hw: Vec<u8> = [
            0x4005_cf00u32,
            0x6c09_0102,
            0,
            0x0001_0040,
            1,
            0x402c_0343,
            2 << 1,
        ]
        .iter()
        .flat_map(|w| w.to_le_bytes())
        .collect();
        let id: Vec<u8> = [0x1234u32, 3, 0, 0, 0]
            .iter()
            .flat_map(|w| w.to_le_bytes())
            .collect();
        let code: Vec<u8> = [0xbe80_0380u32, 0xbf81_0000, 0xbf9f_0000, 0xbf9f_0000]
            .iter()
            .flat_map(|w| w.to_le_bytes())
            .collect();
        // Bindings header (version 0x403, payload size, code dwords, 0, 0, no records).
        let bind: Vec<u8> = [0x403u32, 4, 4, 0, 0, 0x440]
            .iter()
            .flat_map(|w| w.to_le_bytes())
            .collect();
        let m = translate_parts(&hw, &id, &code, &bind, false, None).unwrap();
        assert_eq!(m.info.local_size, [32, 1, 1]); // wave64: one invocation per lane pair
        assert_eq!(m.info.nbindings, 0);
        assert_eq!(m.info.fourcc[0], u32::from_le_bytes(*b"NATV"));
        // The cache digest depends on the launch state, not only the code.
        let mut hw2 = hw.clone();
        hw2[12] = 0x20;
        assert_ne!(
            parts_digest(&hw, &code, &bind),
            parts_digest(&hw2, &code, &bind)
        );
        assert!(translate_parts(&hw[..20], &id, &code, &bind, false, None).is_err());
        let words = [1u64, 0x100, 0x1c, 0x11c, 0x14, 0x2000, 0x10, 0x130, 24];
        let mut parts = [0u64; 8];
        assert_eq!(
            unsafe { vr2_native_compute_desc(words.as_ptr(), 9, parts.as_mut_ptr()) },
            1
        );
        assert_eq!(parts, [0x100, 0x1c, 0x11c, 0x14, 0x2000, 0x10, 0x130, 24]);
        assert_eq!(
            unsafe { vr2_native_compute_desc(words.as_ptr(), 8, parts.as_mut_ptr()) },
            0
        );
    }

    #[test]
    fn reports_table_extents() {
        // 64x1x1 wave64, 5 user SGPRs. s_mov_b32 s8, s4 ; s_mov_b32 s9, 0 ;
        // s_load_dwordx4 s[8:11], s[8:9], 0x180 (a V# past the first 256
        // bytes, as in title CS 55ab169b915b1436) ; s_endpgm.
        let hw: Vec<u8> = [
            0x4005_cf00u32,
            0x6c09_0102,
            0,
            0x0001_0040,
            1,
            0x402c_0343,
            5 << 1,
        ]
        .iter()
        .flat_map(|w| w.to_le_bytes())
        .collect();
        let id: Vec<u8> = [0x1235u32, 3, 0, 0, 0]
            .iter()
            .flat_map(|w| w.to_le_bytes())
            .collect();
        let words = [
            0xbe88_0304u32,
            0xbe89_0380,
            0xf408_0204,
            0xfa00_0180,
            0xbf81_0000,
            0xbf9f_0000,
            0xbf9f_0000,
        ];
        let code: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
        let bind: Vec<u8> = [0x403u32, 4, words.len() as u32, 0, 0, 0x440]
            .iter()
            .flat_map(|w| w.to_le_bytes())
            .collect();
        let m = translate_parts(&hw, &id, &code, &bind, false, None).unwrap();
        assert_eq!(unsafe { vr2_table_bytes(&*m, 4) }, 0x190);
        assert_eq!(unsafe { vr2_table_bytes(&*m, 0) }, 0, "no fetch from s0");
    }

    #[test]
    fn reports_resource_heap_after_root_vsharp() {
        // Title CS layout with 10 user SGPRs (e.g. 0xc12c1a1): a 4-dword root
        // binding (kind 2) at s6 whose host V# spans s6..s9, while the code
        // uses s8 as the bindless resource heap. llvm-mc -mcpu=gfx1030:
        // s_mov_b32 s9, 0 ; s_load_dwordx4 s[12:15], s[8:9], s0 ;
        // s_load_dwordx4 s[16:19], s[8:9], 0x40 ; s_endpgm.
        let hw: Vec<u8> = [
            0x4005_cf00u32,
            0x6c09_0102,
            0,
            0x0001_0040,
            1,
            0x402c_0343,
            10 << 1,
        ]
        .iter()
        .flat_map(|w| w.to_le_bytes())
        .collect();
        let id: Vec<u8> = [0x1236u32, 3, 0, 0, 0]
            .iter()
            .flat_map(|w| w.to_le_bytes())
            .collect();
        let words = [
            0xbe89_0380u32,
            0xf408_0304,
            0x0000_0000,
            0xf408_0404,
            0xfa00_0040,
            0xbf81_0000,
            0xbf9f_0000,
            0xbf9f_0000,
        ];
        let code: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
        let record = [0x41u32, 0x2, 0, 500, 0, 4 | 6 << 8 | 2 << 16, u32::MAX, 0];
        let mut bind = vec![0x403u32, 0, words.len() as u32, 0, 0, 1 << 15 | 0x440];
        bind.extend(record);
        bind[1] = (bind.len() * 4 - 20) as u32;
        let bind: Vec<u8> = bind.iter().flat_map(|w| w.to_le_bytes()).collect();
        let m = translate_parts(&hw, &id, &code, &bind, false, None).unwrap();
        let kinds: Vec<(u32, u32)> = m.bindings.iter().map(|b| (b.kind, b.user_sgpr)).collect();
        assert_eq!(
            kinds,
            [(VR2_BIND_ROOT_VSHARP, 6), (VR2_BIND_RESOURCE_HEAP, 8)],
            "the heap SGPR is reported after the root V# that covers it"
        );
        assert_eq!(m.bindings[1].root_param, u32::MAX);
    }

    #[test]
    fn maps_two_dword_root_srv_and_uav_bindings() {
        // Title CS pattern (observed in 32 native PSOs): 64-bit Root SRV
        // (kind 0x100, 2 dwords) at s[7:8] or Root UAV (kind 0x103, 2 dwords)
        // at s[6:7], turned into an inline V# (`s_mov_b32` + `-1` + `0x31016fac`)
        // and read via `s_buffer_load_dword`. llvm-mc -mcpu=gfx1030:
        //   s_mov_b32 s20, s7 ; s_mov_b32 s21, s8 ; s_mov_b32 s22, -1 ;
        //   s_mov_b32 s23, 0x31016fac ; s_buffer_load_dword s24, s[20:23], 0x0 ;
        //   s_waitcnt lgkmcnt(0) ; s_endpgm
        let hw: Vec<u8> = [
            0x4005_cf00u32,
            0x6c09_0102,
            0,
            0x0001_0040,
            1,
            0x402c_0343,
            9 << 1,
        ]
        .iter()
        .flat_map(|w| w.to_le_bytes())
        .collect();
        let id: Vec<u8> = [0x1237u32, 3, 0, 0, 0]
            .iter()
            .flat_map(|w| w.to_le_bytes())
            .collect();
        let words = [
            0xbe94_0307u32,
            0xbe95_0308,
            0xbe96_03c1,
            0xbe97_03ff,
            0x3101_6fac,
            0xf420_060a,
            0xfa00_0000,
            0xbf8c_c07f,
            0xbf81_0000,
            0xbf9f_0000,
        ];
        let code: Vec<u8> = words.iter().flat_map(|w| w.to_le_bytes()).collect();
        for (kind, user_sgpr, root_param) in [(0x100u32, 7u32, 3u32), (0x103u32, 6u32, 2u32)] {
            let record = [
                0x41u32,
                kind,
                0,
                0,
                0,
                2 | user_sgpr << 8 | root_param << 16,
                u32::MAX,
                0,
            ];
            let mut bind = vec![0x403u32, 0, words.len() as u32, 0, 0, 1 << 15 | 0x440];
            bind.extend(record);
            bind[1] = (bind.len() * 4 - 20) as u32;
            let bind: Vec<u8> = bind.iter().flat_map(|w| w.to_le_bytes()).collect();
            let m = translate_parts(&hw, &id, &code, &bind, false, None).unwrap();
            assert_eq!(m.bindings.len(), 1);
            assert_eq!(m.bindings[0].kind, VR2_BIND_ROOT_CBV);
            assert_eq!(m.bindings[0].user_sgpr, user_sgpr);
            assert_eq!(m.bindings[0].root_param, root_param);
            assert_eq!(m.bindings[0].table_byte_offset, 0);
        }
        // Unknown binding kind still fails closed with diagnostic details.
        let bad = [0x41u32, 0x777, 0, 0, 0, 2 | 6 << 8 | 2 << 16, u32::MAX, 0];
        let mut bind = vec![0x403u32, 0, words.len() as u32, 0, 0, 1 << 15 | 0x440];
        bind.extend(bad);
        bind[1] = (bind.len() * 4 - 20) as u32;
        let bind: Vec<u8> = bind.iter().flat_map(|w| w.to_le_bytes()).collect();
        let err = match translate_parts(&hw, &id, &code, &bind, false, None) {
            Ok(_) => panic!("unknown binding kind must fail"),
            Err(e) => e,
        };
        assert_eq!(err.0, VR2_UNSUPPORTED);
        assert!(
            err.1.contains("0x777") && err.1.contains("user SGPR 6"),
            "{}",
            err.1
        );
    }

    #[test]
    fn rejects_non_accc_and_garbage() {
        let err = |b: &[u8]| match translate(b, false, None) {
            Ok(_) => panic!("expected error"),
            Err(e) => e,
        };
        assert_eq!(err(b"nope").0, VR2_PARSE_ERROR);
        // Minimal valid container with one SFI0 chunk.
        let mut c = b"DXBC".to_vec();
        c.extend([0u8; 16]);
        c.extend(1u16.to_le_bytes());
        c.extend(0u16.to_le_bytes());
        c.extend(52u32.to_le_bytes());
        c.extend(1u32.to_le_bytes());
        c.extend(36u32.to_le_bytes());
        c.extend(b"SFI0");
        c.extend(8u32.to_le_bytes());
        c.extend([0u8; 8]);
        let e = err(&c);
        assert_eq!(e.0, VR2_NOT_ACCC);
        assert!(e.1.contains("SFI0"));
        let mut out = std::ptr::null_mut();
        let rc = unsafe { vr2_translate(c.as_ptr(), c.len(), 0, std::ptr::null(), &mut out) };
        assert_eq!(rc, VR2_NOT_ACCC);
        assert!(out.is_null());
        let msg = unsafe { CStr::from_ptr(vr2_last_error()) }
            .to_str()
            .unwrap()
            .to_string();
        assert!(msg.contains("no ACCC"));
        assert_eq!(vr2_abi_version(), vispot_rdna2::abi::TRANSLATOR_ABI);
    }

    #[test]
    fn two_dword_root_srv_uav_maps_to_root_cbv_not_other() {
        for kind in [0x100u32, 0x102, 0x103] {
            let b = vispot_rdna2::accc::HwBinding {
                kind,
                table_dword_offset: 0,
                register: 1,
                dimension: 1,
                dwords: 2,
                user_sgpr: 7,
                root_param: 3,
            };
            assert_eq!(binding_of(&b).kind, VR2_BIND_ROOT_CBV, "kind {kind:#x}");
        }
    }
}
