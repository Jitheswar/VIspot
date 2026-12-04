//! Content-addressed SPIR-V cache (`<repo>/.cache/shaders/`).
//!
//! Key = shader HASH digest + [`crate::abi::TRANSLATOR_ABI`] + crate version +
//! [`EMITTER_REVISION`] + emit options, so any translator or option change
//! invalidates entries.
//! Each entry is `<key>.spv` (little-endian words) plus `<key>.meta` (text,
//! includes an FNV-1a checksum of the module). Both files are written to a
//! temporary name in the same directory and atomically renamed; a reader
//! accepts an entry only if the checksum matches, so torn or stale files are
//! treated as misses.

use crate::abi::{SamplerDesc, TRANSLATOR_ABI};
use crate::spirv::{EmitOptions, Emitted, IoVar, ModuleStage};
use std::fs;
use std::io::{self, Write};
use std::path::{Path, PathBuf};

/// Revision of the emitted code. Bump whenever the SPIR-V emitted for the
/// same input changes (the binding contract, `TRANSLATOR_ABI`, may not).
/// 1: exact LDS ranges, 64-bit scalar buffer ranges, mesh output counts,
/// phase barriers and dispatch-scaled loop bound.
/// 2: code-image tables (`s_getpc_b64`), reachability decoding, GLOBAL
/// memory, SDWA f16, permlane16 and the other title-compute ops.
/// 3: per-invocation dispatch-loop bounds for compute and vertex/pixel
/// (mesh keeps its dispatch-scaled bound).
/// 4: compute bindless image indices clamped to `abi::BINDLESS_IMAGE_CAP`.
/// 5: dispatch-loop bounds 2^22 (compute) and 2^16 (vertex/pixel) trips per
/// invocation (Xid 109: one workgroup or draw past ~4.3 s).
/// 6: typed and sub-dword MUBUF/MTBUF accesses (V# FORMAT / DST_SEL,
/// byte-addressed elements, masked partial-dword stores; ABI 7).
/// 7: compute loop diagnostics (`abi::PC_DIAG`).
/// 8: a table pointer advanced by a run-time value with the carry in the high
/// half (`s_add_u32 lo, s_heap, s_idx` / `s_add_u32 hi, 0, src_scc`) is a
/// bounded table-window fetch, not a raw device address.
/// 9: FLAT/GLOBAL loads from `{table + lane value, 0}` read the bounded table
/// window, not a raw device address (79dd6fcaf1200e1f); unassigned temp SGPRs
/// join as `Sv::Undef` so WQM-guarded `s_mov hi, 0` keeps table provenance.
/// 10: ISA conformance fixes: `s_cmp_eq/lg_u64` compare both dwords, VOP3
/// clamp saturates unsigned integer add/sub, `v_cvt_pkrtz_f16_f32` rounds
/// toward zero (integer arithmetic), `v_cvt_pknorm_i16_f32` NaN -> 0, DPP
/// bank_mask bank k = lanes 4k..4k+3 of a row.
/// 11: integration of 9 + 10 (x109-title-va).
/// 12: buffer accesses through a V# the shader builds from a 4-SGPR root
/// descriptor's address words are bounded by the root size in user SGPR
/// `u + 2` (ABI 8; aa2a2ee0d26579bf, story-loading.md §12.14).
/// 13: buffer accesses through a V# built from a 2-SGPR root CBV/SRV/UAV
/// (`0x102`/`0x100`/`0x103`, `dwords == 2`) are bounded by `PC_ROOT_SIZES[u / 2]`
/// (ABI 9; 99abb051a1854245 / FidelityFX / 57a131cef0ee524b).
/// 14: 64-bit constant folding (`s_bfm_b64`, bitwise/shifts), algebraic
/// XOR-swap tracking (`s_xor_b32`/`s_xor_b64`), VGPR spill-lane joins,
/// 64-bit sampler-window bounds, cube `image_sample_d*` 2D face gradients
/// (`deriv_count = 2`, `cube_grad`), `g16`/`a16` separation, non-prefix
/// `image_store` dmasks, non-2D compute image atomics + `image_atomic_cmpswap`,
/// multi-wave partial groups, `ds_bpermute_b32`, `s_brev_b64`, `v_xnor_b32`,
/// and `v_add_nc_u16`/`v_sub_nc_u16`/`v_mul_lo_u16`.
/// 15: per-basic-block register value forwarding + deferred EXEC-mask OpSelect
/// materialization, intra-block OpBitcast cancellation + exact integer
/// constant folding, and outlined guarded PSB load/store + `vs_in_range`
/// helper functions (cuts giant compute SPIR-V modules and CFG block counts).
/// 16: dispatch-loop cases cover planned regions (`spirv_plan`: block chains
/// and single-entry/single-exit selections) instead of one case per block.
/// 17: structured natural loops inside cases; pixel shaders end a case at a
/// top-level selection merge (NVIDIA PS 9 miscompile, `spirv_plan`
/// `top_level_joins`).
pub const EMITTER_REVISION: u32 = 18;

pub struct ShaderCache {
    dir: PathBuf,
}

fn fnv1a(words: &[u32]) -> u64 {
    let mut h = 0xcbf2_9ce4_8422_2325u64;
    for w in words {
        for b in w.to_le_bytes() {
            h ^= b as u64;
            h = h.wrapping_mul(0x0100_0000_01b3);
        }
    }
    h
}

/// Finds `<repo>/.cache/shaders`: `VISPOT_CACHE_DIR` if set, else the nearest
/// ancestor of the current directory containing `.vispot.local` or `AGENTS.md`.
pub fn default_dir() -> Option<PathBuf> {
    if let Ok(d) = std::env::var("VISPOT_CACHE_DIR")
        && !d.trim().is_empty()
    {
        return Some(PathBuf::from(d).join("shaders"));
    }
    let cwd = std::env::current_dir().ok()?;
    cwd.ancestors()
        .find(|a| a.join(".vispot.local").is_file() || a.join("AGENTS.md").is_file())
        .map(|r| r.join(".cache").join("shaders"))
}

impl ShaderCache {
    pub fn open(dir: impl AsRef<Path>) -> io::Result<Self> {
        fs::create_dir_all(dir.as_ref())?;
        Ok(ShaderCache {
            dir: dir.as_ref().to_path_buf(),
        })
    }

    pub fn key(hash: &[u8; 16], opts: EmitOptions) -> String {
        let h: String = hash.iter().map(|b| format!("{b:02x}")).collect();
        let rt = if opts.rt_uint | opts.rt_sint != 0 {
            format!("-rt{:02x}{:02x}", opts.rt_uint, opts.rt_sint)
        } else {
            String::new()
        };
        let ac = if opts.addr_check { "-ac1" } else { "" };
        format!(
            "{h}-abi{TRANSLATOR_ABI}-v{}-e{EMITTER_REVISION}-ftz{}{rt}{ac}",
            env!("CARGO_PKG_VERSION"),
            opts.ftz32 as u8
        )
    }

    fn paths(&self, key: &str) -> (PathBuf, PathBuf) {
        (
            self.dir.join(format!("{key}.spv")),
            self.dir.join(format!("{key}.meta")),
        )
    }

    pub fn get(&self, key: &str) -> Option<Emitted> {
        let (spv, meta) = self.paths(key);
        let bytes = fs::read(spv).ok()?;
        let text = fs::read_to_string(meta).ok()?;
        if bytes.len() % 4 != 0 {
            return None;
        }
        let words: Vec<u32> = bytes
            .as_chunks::<4>()
            .0
            .iter()
            .map(|c| u32::from_le_bytes(*c))
            .collect();
        let mut e = Emitted {
            words,
            local_size: [0; 3],
            group_size: [0; 3],
            subgroup_size: 0,
            wave_size: 0,
            lanes_per_invocation: 0,
            lds_bytes: 0,
            samplers: vec![],
            stage: Default::default(),
            io: vec![],
        };
        let mut checksum = None;
        for line in text.lines() {
            let (k, v) = line.split_once('=')?;
            let nums = |v: &str| {
                v.split(',')
                    .map(|x| x.parse::<u64>().ok())
                    .collect::<Option<Vec<u64>>>()
            };
            match k {
                "abi" if v.parse::<u32>().ok()? != TRANSLATOR_ABI => return None,
                "fnv" => checksum = u64::from_str_radix(v, 16).ok(),
                "local" => {
                    let n = nums(v)?;
                    e.local_size = [n[0] as u32, n[1] as u32, n[2] as u32];
                }
                "group" => {
                    let n = nums(v)?;
                    e.group_size = [*n.first()? as u32, *n.get(1)? as u32, *n.get(2)? as u32];
                }
                "subgroup" => e.subgroup_size = v.parse().ok()?,
                "wave" => e.wave_size = v.parse().ok()?,
                "lanes" => e.lanes_per_invocation = v.parse().ok()?,
                "lds" => e.lds_bytes = v.parse().ok()?,
                "stage" => {
                    e.stage = match v {
                        "vertex" => ModuleStage::Vertex,
                        "fragment" => ModuleStage::Fragment,
                        "mesh" => ModuleStage::Mesh,
                        _ => ModuleStage::Compute,
                    }
                }
                "io" => e.io.push(IoVar::decode(v)?),
                "sampler" => {
                    let n = nums(v)?;
                    e.samplers.push(SamplerDesc::decode([
                        n[0] as u32,
                        n[1] as u32,
                        n[2] as u32,
                        n[3] as u32,
                    ]));
                }
                _ => {}
            }
        }
        (checksum? == fnv1a(&e.words)).then_some(e)
    }

    fn atomic_write(&self, path: &Path, data: &[u8]) -> io::Result<()> {
        use std::sync::atomic::{AtomicU64, Ordering};
        static SEQ: AtomicU64 = AtomicU64::new(0);
        let seq = SEQ.fetch_add(1, Ordering::Relaxed);
        let tmp = path.with_extension(format!("tmp{}-{seq}", std::process::id()));
        {
            let mut f = fs::File::create(&tmp)?;
            f.write_all(data)?;
            f.sync_all()?;
        }
        fs::rename(&tmp, path)
    }

    pub fn put(&self, key: &str, e: &Emitted) -> io::Result<()> {
        let (spv, meta) = self.paths(key);
        let bytes: Vec<u8> = e.words.iter().flat_map(|w| w.to_le_bytes()).collect();
        let mut m = format!(
            "abi={TRANSLATOR_ABI}\nfnv={:016x}\nlocal={},{},{}\ngroup={},{},{}\nsubgroup={}\nwave={}\nlanes={}\nlds={}\n",
            fnv1a(&e.words),
            e.local_size[0],
            e.local_size[1],
            e.local_size[2],
            e.group_size[0],
            e.group_size[1],
            e.group_size[2],
            e.subgroup_size,
            e.wave_size,
            e.lanes_per_invocation,
            e.lds_bytes
        );
        m.push_str(match e.stage {
            ModuleStage::Compute => "stage=compute\n",
            ModuleStage::Vertex => "stage=vertex\n",
            ModuleStage::Fragment => "stage=fragment\n",
            ModuleStage::Mesh => "stage=mesh\n",
        });
        for io in &e.io {
            m.push_str(&format!("io={}\n", io.encode()));
        }
        for s in &e.samplers {
            m.push_str(&format!(
                "sampler={},{},{},{}\n",
                s.words[0], s.words[1], s.words[2], s.words[3]
            ));
        }
        self.atomic_write(&spv, &bytes)?;
        self.atomic_write(&meta, m.as_bytes())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sample() -> Emitted {
        Emitted {
            words: vec![0x0723_0203, 1, 2, 3],
            local_size: [32, 1, 1],
            group_size: [64, 1, 1],
            subgroup_size: 32,
            wave_size: 64,
            lanes_per_invocation: 2,
            lds_bytes: 512,
            samplers: vec![SamplerDesc::decode([0x3092, 0x00ff_f000, 0x1850_0000, 0])],
            stage: ModuleStage::Fragment,
            io: vec![IoVar {
                kind: crate::spirv::IoKind::PixelInput,
                location: 3,
                mask: 0xf,
                ty: crate::spirv::IoType::Float,
                interp: crate::spirv::Interp::NoPerspective,
                centroid: true,
                sample: false,
            }],
        }
    }

    #[test]
    fn round_trip_and_invalidation() {
        let dir = crate::test_tmp("rdna2-cache");
        let c = ShaderCache::open(&dir).unwrap();
        let k1 = ShaderCache::key(
            &[7; 16],
            EmitOptions {
                ftz32: true,
                ..Default::default()
            },
        );
        let k2 = ShaderCache::key(
            &[7; 16],
            EmitOptions {
                ftz32: false,
                ..Default::default()
            },
        );
        let k3 = ShaderCache::key(
            &[7; 16],
            EmitOptions {
                ftz32: true,
                addr_check: true,
                ..Default::default()
            },
        );
        assert_ne!(k1, k2);
        assert_ne!(k1, k3);
        assert!(k3.ends_with("-ac1"));
        assert!(c.get(&k1).is_none());
        c.put(&k1, &sample()).unwrap();
        assert_eq!(c.get(&k1), Some(sample()));
        // Corrupt the module: checksum mismatch -> miss.
        fs::write(dir.join(format!("{k1}.spv")), [0u8; 8]).unwrap();
        assert!(c.get(&k1).is_none());
        assert!(
            fs::read_dir(&dir).unwrap().all(|e| !e
                .unwrap()
                .file_name()
                .to_string_lossy()
                .contains(".tmp"))
        );
        fs::remove_dir_all(&dir).unwrap();
    }
}
