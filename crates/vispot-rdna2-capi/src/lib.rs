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
//! ```

use std::cell::RefCell;
use std::ffi::{CStr, CString, c_char};
use vispot_rdna2::accc::BindingClass;
use vispot_rdna2::cache::ShaderCache;
use vispot_rdna2::dxbc::{Container, FourCC};
use vispot_rdna2::spirv::{EmitOptions, Emitted, emit};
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

pub struct Vr2Module {
    emitted: Emitted,
    info: Vr2Info,
    bindings: Vec<Vr2Binding>,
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
    let opts = EmitOptions {
        ftz32,
        ..Default::default()
    };
    let cache = cache_dir.and_then(|d| ShaderCache::open(d).ok());
    let key = meta.hash.map(|h| ShaderCache::key(&h, opts));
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
    let bindings: Vec<Vr2Binding> = fe
        .accc
        .bindings
        .hw()
        .map(|b| Vr2Binding {
            kind: match b.class() {
                BindingClass::SrvInTable => VR2_BIND_SRV_TABLE,
                BindingClass::UavInTable => VR2_BIND_UAV_TABLE,
                BindingClass::RootCbv => VR2_BIND_ROOT_CBV,
                BindingClass::StaticSampler => VR2_BIND_STATIC_SAMPLER,
                BindingClass::Unknown => VR2_BIND_OTHER,
            },
            user_sgpr: b.user_sgpr as u32,
            root_param: b.root_param as u32,
            register: b.register,
            table_byte_offset: b.table_byte_offset(),
            dimension: b.dimension,
        })
        .collect();
    if let Some(b) = bindings.iter().find(|b| b.kind == VR2_BIND_OTHER) {
        return Err((
            VR2_UNSUPPORTED,
            format!("unknown binding kind for user SGPR {}", b.user_sgpr),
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
    }))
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

#[cfg(test)]
mod tests {
    use super::*;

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
}
