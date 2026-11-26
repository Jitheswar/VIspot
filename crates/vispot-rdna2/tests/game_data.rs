//! Structural invariants checked against the local game files. Every test
//! reads the files read-only into memory at test time and is *skipped* (passes
//! with a note) when the game directory is not available. No game-derived
//! bytes are stored in the repository.

use vispot_rdna2::accc::{BindingClass, PROLOGUE_MARKER, SectionKind};
use vispot_rdna2::corpus::{self, AcccShader};
use vispot_rdna2::dxbc::{FourCC, scan_pe};
use vispot_rdna2::dxil::{DxilChunk, PrivChunk};
use vispot_rdna2::psv0::{Psv0, PsvResourceType, ShaderStage};
use vispot_rdna2::resources::Origin;
use vispot_rdna2::rts0::{ParameterKind, RangeType};
use vispot_rdna2::translator::frontend;

fn load(name: &str) -> Option<Vec<u8>> {
    let d = corpus::read_game_file(name);
    if d.is_none() {
        eprintln!("SKIP: {name} not available (game directory not configured)");
    }
    d
}

fn with_shaders(f: impl Fn(&[AcccShader])) {
    let Some(dll) = load(corpus::FIDELITYFX_DLL) else {
        return;
    };
    let shaders = corpus::accc_shaders(&dll).expect("parse FidelityFX containers");
    f(&shaders);
}

#[test]
fn fidelityfx_container_layout() {
    with_shaders(|shaders| {
        assert_eq!(shaders.len(), 29);
        for s in shaders {
            let c = &s.located.container;
            let cc: Vec<FourCC> = c.fourccs();
            assert_eq!(
                cc,
                [
                    FourCC::SFI0,
                    FourCC::ISG1,
                    FourCC::OSG1,
                    FourCC::PSV0,
                    FourCC::RTS0,
                    FourCC::HASH,
                    FourCC::ACCC
                ],
                "shader {}",
                s.index
            );
            assert_eq!(
                s.located.section.as_deref(),
                Some(".rdata"),
                "shader {}",
                s.index
            );
            let a = &s.accc;
            assert_eq!(a.version, 1);
            let kinds: Vec<SectionKind> = a.sections.iter().map(|x| x.kind).collect();
            assert_eq!(
                kinds,
                [
                    SectionKind::HwState,
                    SectionKind::ShaderId,
                    SectionKind::Code,
                    SectionKind::Bindings
                ]
            );
            assert_eq!(a.hw.ident, [0x4005_cf00, 0x6c09_0102, 0]);
            assert_eq!(a.id.tag, 3);
            assert_eq!(
                a.hw.flags & !0x10,
                0,
                "unknown hw flags in shader {}",
                s.index
            );
            // Hash prologue == HASH chunk digest == binding digest record.
            let p = a.prologue.expect("hash prologue");
            assert_eq!(
                Some(p.digest),
                s.hash,
                "prologue digest, shader {}",
                s.index
            );
            assert_eq!(
                a.bindings.digest(),
                s.hash,
                "binding digest, shader {}",
                s.index
            );
            assert_eq!(p.marker, PROLOGUE_MARKER);
            // Code section bookkeeping.
            assert_eq!(a.bindings.version, 0x403);
            assert_eq!(a.bindings.record_format, 0x440);
            assert_eq!(a.bindings.code_dwords as usize * 4, a.code_section.len());
            assert_eq!(a.code_section.len() % 64, 0);
            let t = a.trailer.expect("post-program trailer");
            assert_eq!(
                (t & 0x1ff, t >> 9),
                (1, a.program_end as u32 / 4 + 5),
                "trailer, shader {}",
                s.index
            );
            // PSV0 agrees with the hardware state.
            let psv = s.psv0.as_ref().unwrap();
            assert_eq!(psv.stage, Some(ShaderStage::Compute));
            assert_eq!(psv.num_threads, Some(a.hw.threads.map(u32::from)));
            assert!(psv.entry_name.as_deref().is_some_and(|n| !n.is_empty()));
            assert!(a.hw.wave_size() == 32 || a.hw.wave_size() == 64);
            assert!(!a.hw.rsrc2.scratch_en, "no scratch expected");
        }
    });
}

#[test]
fn fidelityfx_bindings_match_root_signature_and_psv0() {
    with_shaders(|shaders| {
        for s in shaders {
            let rs = s.rts0.as_ref().unwrap();
            let psv = s.psv0.as_ref().unwrap();
            let a = &s.accc;
            for b in a.bindings.hw() {
                let end = b.user_sgpr as u32
                    + match b.class() {
                        BindingClass::RootCbv => 2,
                        BindingClass::StaticSampler => 0,
                        _ => 1,
                    };
                assert!(
                    end <= a.hw.rsrc2.user_sgpr as u32,
                    "user SGPR out of range in shader {}",
                    s.index
                );
                match b.class() {
                    BindingClass::SrvInTable | BindingClass::UavInTable => {
                        let class = if b.class() == BindingClass::SrvInTable {
                            RangeType::Srv
                        } else {
                            RangeType::Uav
                        };
                        let (param, slot) = rs
                            .table_slot(class, b.register, 0)
                            .expect("register in a table");
                        assert_eq!(param, b.root_param as usize, "shader {}", s.index);
                        assert_eq!(
                            slot * 8,
                            b.table_dword_offset,
                            "32-byte descriptor stride, shader {}",
                            s.index
                        );
                        assert!(matches!(rs.parameters[param].kind, ParameterKind::Table(_)));
                        assert!(b.dwords == 4 || b.dwords == 8);
                        assert_eq!(
                            b.dwords == 8,
                            b.dimension == 4,
                            "T# <=> TEXTURE2D, shader {}",
                            s.index
                        );
                    }
                    BindingClass::RootCbv => {
                        assert_eq!(
                            rs.root_cbv(b.register, 0),
                            Some(b.root_param as usize),
                            "shader {}",
                            s.index
                        );
                        assert_eq!(b.dwords, 2);
                    }
                    BindingClass::StaticSampler => {
                        assert!(rs.static_samplers.iter().any(|x| x.register == b.register));
                        assert_eq!(b.dwords, 4);
                    }
                    BindingClass::Unknown => {
                        panic!("unknown binding kind {:#x} in shader {}", b.kind, s.index)
                    }
                }
            }
            // Every HLSL declaration appears in PSV0 with the same register and kind.
            for d in a.bindings.decls() {
                let found = psv.resources.iter().any(|r| {
                    let class = match r.res_type {
                        PsvResourceType::SrvTyped
                        | PsvResourceType::SrvRaw
                        | PsvResourceType::SrvStructured => 0,
                        PsvResourceType::UavTyped
                        | PsvResourceType::UavRaw
                        | PsvResourceType::UavStructured => 1,
                        _ => 9,
                    };
                    class == d.class && r.lower_bound == d.register && r.kind == Some(d.kind as u32)
                });
                assert!(found, "decl {d:?} missing from PSV0 in shader {}", s.index);
            }
        }
    });
}

#[test]
fn fidelityfx_frontend_decodes_structures_and_resolves_everything() {
    with_shaders(|shaders| {
        let (mut insts, mut uses) = (0, 0);
        for s in shaders {
            let fe = frontend(&s.located.container)
                .unwrap_or_else(|e| panic!("shader {}: {e}", s.index));
            let bytes: usize = fe.insts.iter().map(|i| i.size as usize).sum();
            assert_eq!(
                bytes,
                s.accc.program().len(),
                "decode covers the program, shader {}",
                s.index
            );
            assert!(fe.insts.last().unwrap().is_terminator());
            assert!(fe.cfg.is_reducible(), "shader {}", s.index);
            assert!(
                fe.structure.problems.is_empty(),
                "shader {}: {:?}",
                s.index,
                fe.structure.problems
            );
            for u in &fe.resources.uses {
                let ok = u.binding.is_some() || matches!(u.origin, Origin::Immediate(_));
                assert!(
                    ok,
                    "unresolved descriptor at +{:#x} in shader {}: {:?}",
                    u.offset, s.index, u.origin
                );
            }
            insts += fe.insts.len();
            uses += fe.resources.uses.len();
        }
        assert_eq!(insts, 46_373);
        assert_eq!(uses, 1_884);
    });
}

#[test]
fn executable_stripped_dxil_containers() {
    let Some(exe) = load(corpus::GAME_EXE) else {
        return;
    };
    let found = scan_pe(&exe).expect("PE");
    assert_eq!(found.len(), 10);
    for l in &found {
        let c = &l.container;
        assert_eq!(
            c.fourccs(),
            [
                FourCC::SFI0,
                FourCC::ISG1,
                FourCC::OSG1,
                FourCC::PSV0,
                FourCC::HASH,
                FourCC::DXIL,
                FourCC::PRIV
            ]
        );
        let dxil = DxilChunk::parse(c.chunk(FourCC::DXIL).unwrap().data).unwrap();
        assert!(dxil.stripped && !dxil.has_llvm_bitcode);
        assert_eq!(dxil.shader_model, (6, 6));
        assert!(matches!(dxil.shader_kind, 0 | 1), "VS/PS only");
        let ids: Vec<u32> = dxil.xdat.iter().map(|e| e.id).collect();
        assert_eq!(ids, [0x12, 0x0d, 0x07]);
        let x = dxil.xbch.expect("XBCH");
        assert!(x.zlib && x.unpacked_size > x.packed_size);
        let p = PrivChunk::parse(c.chunk(FourCC::PRIV).unwrap().data).unwrap();
        assert!(p.has_xbox_tag());
        let psv = Psv0::parse(c.chunk(FourCC::PSV0).unwrap().data).unwrap();
        assert!(matches!(
            psv.stage,
            Some(ShaderStage::Vertex | ShaderStage::Pixel)
        ));
    }
}

#[test]
fn bvh_builder_has_full_dxil() {
    let Some(dll) = load("XboxBvhBuilder.dll") else {
        return;
    };
    let found = scan_pe(&dll).expect("PE");
    assert_eq!(found.len(), 52);
    for l in &found {
        let d = DxilChunk::parse(l.container.chunk(FourCC::DXIL).unwrap().data).unwrap();
        assert!(d.has_llvm_bitcode && !d.stripped);
        assert_eq!(d.shader_model, (6, 5));
        assert!(l.container.chunk(FourCC::ACCC).is_none());
    }
}
