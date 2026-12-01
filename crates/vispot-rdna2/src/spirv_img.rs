//! Graphics-stage image instructions (MIMG) of the SPIR-V emitter.
//!
//! Descriptor model (graphics ABI, `abi.rs`): an image descriptor slot in the
//! table window carries `dword0 = bindless index`, `dword1 = numeric class`
//! (0 float, 1 uint, 2 sint) instead of a T#; a sampler-heap slot carries
//! `dword0 = sampler index`. The emitter reads those words from the SGPRs the
//! shader loaded them into, so table, dynamic (bindless) and copied
//! descriptors all work. Which Vulkan binding holds which image type is
//! decided only by [`abi::image_binding`] (the pluggable binding model).
//!
//! Address VGPRs follow the hardware order: `[offset] [bias] [z-compare]
//! [derivatives] coords [lod | clamp]`; cube coordinates are the hardware's
//! (s, t, face) and are turned back into a direction vector.

use super::*;
use crate::abi::{ImageDim, ImageKind};

/// Image dimensionality from the MIMG `DIM` field.
fn dim_of(d: u8) -> Option<(ImageDim, u32)> {
    // (kind, coordinate count)
    Some(match d {
        0 => (ImageDim::D1, 1),
        1 => (ImageDim::D2, 2),
        2 => (ImageDim::D3, 3),
        3 => (ImageDim::Cube, 3),
        4 => (ImageDim::D1Array, 2),
        5 => (ImageDim::D2Array, 3),
        _ => return None,
    })
}

fn spv_dim(d: ImageDim) -> (Dim, u32) {
    match d {
        ImageDim::D1 => (Dim::Dim1D, 0),
        ImageDim::D1Array => (Dim::Dim1D, 1),
        ImageDim::D2 => (Dim::Dim2D, 0),
        ImageDim::D2Array => (Dim::Dim2D, 1),
        ImageDim::D3 => (Dim::Dim3D, 0),
        ImageDim::Cube => (Dim::DimCube, 0),
    }
}

/// Derivative components per axis in hardware MIMG address VGPRs for `_d`
/// variants. Cube coordinates are already projected onto a 2D face `(s, t, face)`,
/// so cube gradients carry 2 components per axis `(ds, dt)` (4 dwords total),
/// matching `isa::decode::mimg_addr_words` and `llvm-mc -mcpu=gfx1030`.
fn deriv_count(d: ImageDim) -> u32 {
    match d {
        ImageDim::D1 | ImageDim::D1Array => 1,
        ImageDim::D3 => 3,
        ImageDim::D2 | ImageDim::D2Array | ImageDim::Cube => 2,
    }
}

impl<'a> E<'a> {
    /// Bindless array variable for `kind` (created on first use).
    fn image_array(
        &mut self,
        kind: ImageKind,
        descriptor: Option<vkd3d::Descriptor>,
    ) -> R<(Word, Word)> {
        let descriptor = descriptor.or_else(|| {
            self.hybrid.then_some(vkd3d::Descriptor {
                kind: if kind.storage { 3 } else { 2 },
                space: 0,
                register: 0,
                flags: 10,
            })
        });
        if let Some(&v) = self.img_vars.get(&(kind, descriptor)) {
            return Ok(v);
        }
        let (dim, arrayed) = spv_dim(kind.dim);
        let st = match kind.class {
            1 => self.t.u32,
            2 => self.t.i32,
            _ => self.t.f32,
        };
        let sampled = if kind.storage { 2 } else { 1 };
        let fmt = if kind.storage && kind.class == 1 {
            ImageFormat::R32ui
        } else {
            ImageFormat::Unknown
        };
        let it = self
            .b
            .type_image(st, dim, kind.depth as u32, arrayed, 0, sampled, fmt, None);
        if matches!(kind.dim, ImageDim::D1 | ImageDim::D1Array) {
            self.b.capability(if kind.storage {
                Capability::Image1D
            } else {
                Capability::Sampled1D
            });
        }
        let ra = self.b.type_runtime_array(it);
        let p = self.b.type_pointer(None, StorageClass::UniformConstant, ra);
        let id = if let Some(descriptor) = descriptor {
            self.vkd3d_variable(p, StorageClass::UniformConstant, descriptor)
        } else {
            let id = self.b.id();
            let inst = SInst::new(
                Op::Variable,
                Some(p),
                Some(id),
                vec![SOp::StorageClass(StorageClass::UniformConstant)],
            );
            self.b.module_mut().types_global_values.push(inst);
            let (set, binding) = abi::image_binding(kind);
            self.b
                .decorate(id, Decoration::DescriptorSet, [SOp::LiteralBit32(set)]);
            self.b
                .decorate(id, Decoration::Binding, [SOp::LiteralBit32(binding)]);
            id
        };
        if kind.storage {
            self.b.decorate(id, Decoration::Coherent, []);
        }
        self.img_vars.insert((kind, descriptor), (id, it));
        Ok((id, it))
    }

    fn sampler_heap(&mut self) -> Word {
        if self.sampler_heap_var != 0 {
            return self.sampler_heap_var;
        }
        let ra = self.b.type_runtime_array(self.t.sampler);
        let p = self.b.type_pointer(None, StorageClass::UniformConstant, ra);
        if self.hybrid {
            let descriptor = vkd3d::Descriptor {
                kind: 4,
                space: 0,
                register: 0,
                flags: 10,
            };
            let id = self.vkd3d_variable(p, StorageClass::UniformConstant, descriptor);
            self.sampler_heap_var = id;
            return id;
        }
        let id = self.b.id();
        let inst = SInst::new(
            Op::Variable,
            Some(p),
            Some(id),
            vec![SOp::StorageClass(StorageClass::UniformConstant)],
        );
        self.b.module_mut().types_global_values.push(inst);
        let (set, binding) = abi::sampler_heap_binding();
        self.b
            .decorate(id, Decoration::DescriptorSet, [SOp::LiteralBit32(set)]);
        self.b
            .decorate(id, Decoration::Binding, [SOp::LiteralBit32(binding)]);
        self.sampler_heap_var = id;
        id
    }

    /// Loads image `kind` at bindless `index`.
    fn load_image(
        &mut self,
        kind: ImageKind,
        index: Word,
        descriptor: Option<vkd3d::Descriptor>,
    ) -> R<(Word, Word)> {
        let (var, it) = self.image_array(kind, descriptor)?;
        // Our own (non-vkd3d) arrays: clamp into the host's array size.
        let index = if descriptor.is_none() && !self.hybrid {
            self.clamp_image_index(index)?
        } else {
            index
        };
        let p = self.b.type_pointer(None, StorageClass::UniformConstant, it);
        let ip = self.b.access_chain(p, None, var, [index]).map_err(berr)?;
        if kind.storage {
            if descriptor.is_some() || self.hybrid {
                self.vkd3d_nonuniform(ip, Capability::StorageImageArrayNonUniformIndexing);
            }
            return Ok((ip, it));
        }
        let img = self.b.load(it, None, ip, None, vec![]).map_err(berr)?;
        if descriptor.is_some() || self.hybrid {
            self.vkd3d_nonuniform(img, Capability::SampledImageArrayNonUniformIndexing);
        }
        Ok((img, it))
    }

    /// The sampler for a sample/gather instruction.
    fn sampler_for(&mut self, i: &Instruction, k: usize) -> R<Word> {
        if self.vkd3d.is_some() {
            return self.vkd3d_sampler(i, k);
        }
        if self.gfx.is_none() && !self.hybrid {
            return self.compute_sampler(i, k);
        }
        let uses = self.uses.get(&k).cloned().unwrap_or_default();
        let su = uses.iter().find(|u| u.role == Role::Sampler);
        if let Some(su) = su
            && let Origin::Immediate(words) = &su.origin
        {
            let desc = SamplerDesc::decode([words[0], words[1], words[2], words[3]]);
            let si = match self.samplers.iter().position(|s| *s == desc) {
                Some(p) => p,
                None => {
                    self.samplers.push(desc);
                    self.samplers.len() - 1
                }
            } as u32;
            let psamp = self
                .b
                .type_pointer(None, StorageClass::UniformConstant, self.t.sampler);
            let sp = if self.hybrid {
                if let Some(&var) = self.hybrid_samplers.get(si as usize) {
                    var
                } else {
                    let space =
                        if self.gfx.as_ref().unwrap().stage != crate::translator::Stage::Pixel {
                            1
                        } else {
                            2
                        };
                    let descriptor = vkd3d::Descriptor {
                        kind: 4,
                        space,
                        register: si,
                        flags: 2,
                    };
                    let var = self.vkd3d_variable(psamp, StorageClass::UniformConstant, descriptor);
                    self.hybrid_samplers.push(var);
                    var
                }
            } else {
                let sic = self.u(si);
                self.b
                    .access_chain(psamp, None, self.samplers_var, [sic])
                    .map_err(berr)?
            };
            return self
                .b
                .load(self.t.sampler, None, sp, None, vec![])
                .map_err(berr);
        }
        // Sampler-heap descriptor: dword 0 of the S# the shader loaded.
        let Some(Operand::Sreg { idx, .. }) = i.src.last().copied() else {
            return unsup(i, "sampler operand");
        };
        let index = self.rd_s(idx)?;
        let heap = self.sampler_heap();
        let psamp = self
            .b
            .type_pointer(None, StorageClass::UniformConstant, self.t.sampler);
        let sp = self
            .b
            .access_chain(psamp, None, heap, [index])
            .map_err(berr)?;
        let sampler = self
            .b
            .load(self.t.sampler, None, sp, None, vec![])
            .map_err(berr)?;
        if self.hybrid {
            self.vkd3d_nonuniform(sampler, Capability::SampledImageArrayNonUniformIndexing);
        }
        Ok(sampler)
    }

    /// Graphics MIMG.
    pub(super) fn mimg_gfx(&mut self, i: &Instruction, k: usize) -> R<()> {
        let Extra::Mimg {
            dmask,
            dim,
            a16,
            d16,
            nsa,
            glc,
            ..
        } = i.extra
        else {
            return unsup(i, "MIMG");
        };
        let n = i.name;
        let Some((idim, ncoord)) = dim_of(dim) else {
            return unsup(i, "image dim (MSAA)");
        };
        let store = n.starts_with("image_store");
        let atomic = n.starts_with("image_atomic");
        let sample = n.starts_with("image_sample") || n.starts_with("image_gather4");
        let gather = n.starts_with("image_gather4");
        let regs: Vec<Operand> = if store || atomic {
            i.src.clone()
        } else {
            [i.dst.clone(), i.src.clone()].concat()
        };
        let vdata = regs[0];
        let Operand::Vreg { idx: vd, .. } = vdata else {
            return unsup(i, "image vdata");
        };
        // Resource descriptor SGPRs: dword0 = bindless index, dword1 = class.
        let rsrc_pos = regs.len() - if sample || n == "image_get_lod" { 2 } else { 1 };
        let Operand::Sreg { idx: rs, .. } = regs[rsrc_pos] else {
            return unsup(i, "image resource operand");
        };
        let (index, descriptor) = if self.vkd3d.is_some() {
            // Untyped FSSM MIMG loads/stores need a view numeric class. Samples
            // use float images, and the supported image atomics use R32_UINT.
            if !sample && n != "image_get_lod" && !atomic {
                return unsup(i, "image numeric class unavailable in vkd3d layout");
            }
            let table = self.vkd3d_image_descriptor(i, k, store || atomic)?;
            (self.vkd3d_table_index(table, rs)?, Some(table.descriptor))
        } else {
            (self.rd_s(rs)?, None)
        };
        let addr_regs: Vec<Operand> = regs[1..rsrc_pos].to_vec();
        // Address dword reader (packed 16-bit halves when a16).
        let mut cursor = 0usize;
        let mut half = 0u32;
        let avail = if nsa {
            addr_regs.len()
        } else {
            match addr_regs.first() {
                Some(Operand::Vreg { count, .. }) => *count as usize,
                _ => 0,
            }
        };
        let off = i.offset;
        let take32 = |e: &mut Self, c: &mut usize| -> R<Word> {
            if *c >= avail {
                return Err(EmitError::Unsupported {
                    offset: off,
                    what: format!("image address layout ({avail} address dwords): {}", i.name),
                });
            }
            let w = if nsa {
                e.cval(&addr_regs[*c], 0, false)?
            } else {
                e.cval(&addr_regs[0], *c as u8, false)?
            };
            *c += 1;
            Ok(w)
        };
        let act = self.active()?;
        let comps: Vec<u32> = (0..4).filter(|c| dmask >> c & 1 != 0).collect();
        let f32t = self.t.f32;
        if sample {
            let flags: Vec<&str> = n
                .trim_start_matches("image_sample")
                .trim_start_matches("image_gather4")
                .split('_')
                .collect();
            let has = |f: &str| flags.contains(&f);
            if has("o") {
                return unsup(i, "image sample offsets");
            }
            let bias = if has("b") {
                Some(take32(self, &mut cursor)?)
            } else {
                None
            };
            let dref = if has("c") {
                Some(take32(self, &mut cursor)?)
            } else {
                None
            };
            // 16-bit packed reader (`use_f16`: `g16` for derivatives, `a16` for
            // coordinates and lod/clamp).
            let packed = |e: &mut Self, c: &mut usize, h: &mut u32, use_f16: bool| -> R<Word> {
                if !use_f16 {
                    let w = take32(e, c)?;
                    return e.bc_f(w);
                }
                if *c >= avail {
                    return Err(EmitError::Unsupported {
                        offset: off,
                        what: format!(
                            "image address layout ({avail} address dwords, f16): {}",
                            i.name
                        ),
                    });
                }
                let w = if nsa {
                    e.cval(&addr_regs[*c], 0, false)?
                } else {
                    e.cval(&addr_regs[0], *c as u8, false)?
                };
                let x = e.h2f(w, *h == 1)?;
                if *h == 1 {
                    *c += 1;
                    *h = 0;
                } else {
                    *h = 1;
                }
                Ok(x)
            };
            let g16 = has("g16");
            let nd = deriv_count(idim);
            let mut derivs = vec![];
            if has("d") {
                // In RDNA2 MIMG `_d`, each derivative axis (`dh`, `dv`) holds
                // `nd` components; with `g16` each axis starts on its own dword.
                for _axis in 0..2 {
                    for _ in 0..nd {
                        derivs.push(packed(self, &mut cursor, &mut half, g16)?);
                    }
                    if g16 && half == 1 {
                        cursor += 1;
                        half = 0;
                    }
                }
            }
            let mut coords = vec![];
            for _ in 0..ncoord {
                coords.push(packed(self, &mut cursor, &mut half, a16)?);
            }
            let lod = if has("l") || has("cl") {
                Some(packed(self, &mut cursor, &mut half, a16)?)
            } else {
                None
            };
            let _ = (cursor, half);
            // Cube: (s, t, face) -> direction.
            let coord = if idim == ImageDim::Cube {
                self.cube_dir(coords[0], coords[1], coords[2])?
            } else if ncoord == 1 {
                coords[0]
            } else {
                let vt = self.b.type_vector(f32t, ncoord);
                self.b
                    .composite_construct(vt, None, coords.clone())
                    .map_err(berr)?
            };
            let kind = ImageKind {
                dim: idim,
                class: 0,
                depth: dref.is_some(),
                storage: false,
            };
            let (img, it) = self.load_image(kind, index, descriptor)?;
            let smp = self.sampler_for(i, k)?;
            let sit = self.b.type_sampled_image(it);
            let simg = self.b.sampled_image(sit, None, img, smp).map_err(berr)?;
            if descriptor.is_some() || self.hybrid {
                self.vkd3d_nonuniform(simg, Capability::SampledImageArrayNonUniformIndexing);
            }
            let fragment = self
                .gfx
                .as_ref()
                .is_some_and(|g| g.stage == crate::translator::Stage::Pixel);
            let v4 = self.t.v4f32;
            let texel = if gather {
                let comp = self.u(comps.first().copied().unwrap_or(0));
                let lz = self.fc(0.0);
                // Gathers read the base level (the hardware `_lz` form).
                let _ = lz;
                if let Some(d) = dref {
                    let df = self.bc_f(d)?;
                    self.op(Op::ImageDrefGather, v4, &[simg, coord, df])?
                } else {
                    self.op(Op::ImageGather, v4, &[simg, coord, comp])?
                }
            } else {
                let mut ops: Vec<SOp> = vec![SOp::IdRef(simg), SOp::IdRef(coord)];
                if let Some(d) = dref {
                    let df = self.bc_f(d)?;
                    ops.push(SOp::IdRef(df));
                }
                let explicit = has("lz") || has("l") || has("d") || !fragment;
                let (mask, args): (spirv::ImageOperands, Vec<Word>) = if has("d") {
                    let (dx, dy) = if idim == ImageDim::Cube {
                        (
                            self.cube_grad(derivs[0], derivs[1], coords[2])?,
                            self.cube_grad(derivs[2], derivs[3], coords[2])?,
                        )
                    } else if nd == 1 {
                        (derivs[0], derivs[1])
                    } else {
                        let vt = self.b.type_vector(f32t, nd);
                        (
                            self.b
                                .composite_construct(vt, None, derivs[..nd as usize].to_vec())
                                .map_err(berr)?,
                            self.b
                                .composite_construct(vt, None, derivs[nd as usize..].to_vec())
                                .map_err(berr)?,
                        )
                    };
                    let mut m = spirv::ImageOperands::GRAD;
                    let mut a = vec![dx, dy];
                    if has("cl") {
                        m |= spirv::ImageOperands::MIN_LOD;
                        self.b.capability(Capability::MinLod);
                        a.push(lod.unwrap());
                    }
                    (m, a)
                } else if has("l") {
                    (spirv::ImageOperands::LOD, vec![lod.unwrap()])
                } else if has("lz") || !fragment {
                    (spirv::ImageOperands::LOD, vec![self.fc(0.0)])
                } else if let Some(b) = bias {
                    let bf = self.bc_f(b)?;
                    let mut m = spirv::ImageOperands::BIAS;
                    let mut a = vec![bf];
                    if has("cl") {
                        m |= spirv::ImageOperands::MIN_LOD;
                        self.b.capability(Capability::MinLod);
                        a.push(lod.unwrap());
                    }
                    (m, a)
                } else if has("cl") {
                    self.b.capability(Capability::MinLod);
                    (spirv::ImageOperands::MIN_LOD, vec![lod.unwrap()])
                } else {
                    (spirv::ImageOperands::empty(), vec![])
                };
                if !mask.is_empty() {
                    ops.push(SOp::ImageOperands(mask));
                    ops.extend(args.into_iter().map(SOp::IdRef));
                }
                let (op, rt) = match (dref.is_some(), explicit) {
                    (false, false) => (Op::ImageSampleImplicitLod, v4),
                    (false, true) => (Op::ImageSampleExplicitLod, v4),
                    (true, false) => (Op::ImageSampleDrefImplicitLod, f32t),
                    (true, true) => (Op::ImageSampleDrefExplicitLod, f32t),
                };
                let id = self.b.id();
                let inst = SInst::new(op, Some(rt), Some(id), ops);
                self.b
                    .insert_into_block(InsertPoint::End, inst)
                    .map_err(berr)?;
                if dref.is_some() {
                    let z = self.fc(0.0);
                    let one = self.fc(1.0);
                    self.b
                        .composite_construct(v4, None, [id, z, z, one])
                        .map_err(berr)?
                } else {
                    id
                }
            };
            return self.write_texel(vd as u32, texel, &comps, d16, act);
        }
        if n == "image_get_lod" {
            if !self
                .gfx
                .as_ref()
                .is_some_and(|g| g.stage == crate::translator::Stage::Pixel)
            {
                return unsup(i, "image_get_lod outside a pixel shader");
            }
            let mut coords = vec![];
            for _ in 0..ncoord {
                let w = take32(self, &mut cursor)?;
                coords.push(self.bc_f(w)?);
            }
            let coord = if idim == ImageDim::Cube {
                self.cube_dir(coords[0], coords[1], coords[2])?
            } else if matches!(idim, ImageDim::D1 | ImageDim::D1Array) {
                coords[0]
            } else if idim == ImageDim::D2Array {
                let v2 = self.t.v2f32;
                self.b
                    .composite_construct(v2, None, [coords[0], coords[1]])
                    .map_err(berr)?
            } else {
                let vt = self.b.type_vector(f32t, ncoord);
                self.b.composite_construct(vt, None, coords).map_err(berr)?
            };
            let kind = ImageKind {
                dim: idim,
                class: 0,
                depth: false,
                storage: false,
            };
            let (img, it) = self.load_image(kind, index, descriptor)?;
            let smp = self.sampler_for(i, k)?;
            let sit = self.b.type_sampled_image(it);
            let simg = self.b.sampled_image(sit, None, img, smp).map_err(berr)?;
            if descriptor.is_some() || self.hybrid {
                self.vkd3d_nonuniform(simg, Capability::SampledImageArrayNonUniformIndexing);
            }
            let v2 = self.t.v2f32;
            let q = self.op(Op::ImageQueryLod, v2, &[simg, coord])?;
            let z = self.fc(0.0);
            let x = self.b.composite_extract(f32t, None, q, [0]).map_err(berr)?;
            let y = self.b.composite_extract(f32t, None, q, [1]).map_err(berr)?;
            let v4 = self.t.v4f32;
            let texel = self
                .b
                .composite_construct(v4, None, [x, y, z, z])
                .map_err(berr)?;
            return self.write_texel(vd as u32, texel, &comps, d16, act);
        }
        // Integer-addressed operations (resinfo's only address is the mip).
        let mut coords = vec![];
        let ncoord = if n == "image_get_resinfo" { 0 } else { ncoord };
        for _ in 0..ncoord {
            coords.push(if a16 {
                if cursor >= avail {
                    return unsup(i, "image address layout (a16)");
                }
                let w = if nsa {
                    self.cval(&addr_regs[cursor], 0, false)?
                } else {
                    self.cval(&addr_regs[0], cursor as u8, false)?
                };
                let (o, w16) = (self.u(16 * half), self.u(16));
                let x = self.op(Op::BitFieldUExtract, self.t.u32, &[w, o, w16])?;
                if half == 1 {
                    cursor += 1;
                    half = 0;
                } else {
                    half = 1;
                }
                x
            } else {
                take32(self, &mut cursor)?
            });
        }
        let mip = if n == "image_load_mip" || n == "image_get_resinfo" {
            if n == "image_get_resinfo" {
                Some(take32(self, &mut cursor)?)
            } else {
                Some(if a16 {
                    if cursor >= avail {
                        return unsup(i, "image address layout (a16 mip)");
                    }
                    let w = if nsa {
                        self.cval(&addr_regs[cursor], 0, false)?
                    } else {
                        self.cval(&addr_regs[0], cursor as u8, false)?
                    };
                    let (o, w16) = (self.u(16 * half), self.u(16));
                    self.op(Op::BitFieldUExtract, self.t.u32, &[w, o, w16])?
                } else {
                    take32(self, &mut cursor)?
                })
            }
        } else {
            None
        };
        let u32t = self.t.u32;
        let ct = |e: &mut Self, v: &[Word]| -> R<Word> {
            if v.len() == 1 {
                Ok(v[0])
            } else {
                let vt = e.b.type_vector(u32t, v.len() as u32);
                e.b.composite_construct(vt, None, v.to_vec()).map_err(berr)
            }
        };
        let resolved_uav = self
            .uses
            .get(&k)
            .and_then(|u| u.iter().find(|u| u.role == Role::Resource))
            .and_then(|u| u.binding)
            .is_some_and(|b| b.kind == 0x303);
        if n == "image_get_resinfo" {
            // A UAV (resolved binding) has only a storage view: query that
            // (one level); other views are sampled.
            if resolved_uav && idim == ImageDim::Cube {
                return unsup(i, "image_get_resinfo of a cube UAV");
            }
            let kind = ImageKind {
                dim: idim,
                class: 0,
                depth: false,
                storage: resolved_uav,
            };
            let (img, it) = self.load_image(kind, index, descriptor)?;
            let nsz = match idim {
                ImageDim::D1 => 1,
                ImageDim::D2 | ImageDim::D1Array | ImageDim::Cube => 2,
                _ => 3,
            };
            let st = if nsz == 1 {
                u32t
            } else {
                self.b.type_vector(u32t, nsz)
            };
            let (sz, lv) = if resolved_uav {
                let img = self.b.load(it, None, img, None, vec![]).map_err(berr)?;
                (self.op(Op::ImageQuerySize, st, &[img])?, self.u(1))
            } else {
                (
                    self.op(Op::ImageQuerySizeLod, st, &[img, mip.unwrap()])?,
                    self.op(Op::ImageQueryLevels, u32t, &[img])?,
                )
            };
            let z = self.u(0);
            let mut out = vec![];
            for c in 0..nsz {
                out.push(if nsz == 1 {
                    sz
                } else {
                    self.b
                        .composite_extract(u32t, None, sz, [c])
                        .map_err(berr)?
                });
            }
            while out.len() < 3 {
                out.push(z);
            }
            out.push(lv);
            for (j, c) in comps.iter().enumerate() {
                self.wr_v_pred(vd as u32 + j as u32, out[*c as usize], act)?;
            }
            return Ok(());
        }
        let _ = ncoord;
        if store || atomic || resolved_uav {
            let class = if atomic { 1 } else { 0 };
            let kind = ImageKind {
                dim: idim,
                class,
                depth: false,
                storage: true,
            };
            let (ptr, it) = self.load_image(kind, index, descriptor)?;
            let xy = ct(self, &coords)?;
            if atomic {
                let val = self.rd_v(vd as u32)?;
                let pt = self.b.type_pointer(None, StorageClass::Image, u32t);
                let z = self.u(0);
                let sc = self.u(spirv::Scope::Device as u32);
                let sem = self.u(0);
                let op = match n {
                    "image_atomic_add" => Op::AtomicIAdd,
                    "image_atomic_sub" => Op::AtomicISub,
                    "image_atomic_or" => Op::AtomicOr,
                    "image_atomic_and" => Op::AtomicAnd,
                    "image_atomic_xor" => Op::AtomicXor,
                    "image_atomic_umin" => Op::AtomicUMin,
                    "image_atomic_umax" => Op::AtomicUMax,
                    "image_atomic_smin" => Op::AtomicSMin,
                    "image_atomic_smax" => Op::AtomicSMax,
                    "image_atomic_swap" => Op::AtomicExchange,
                    "image_atomic_cmpswap" => Op::AtomicCompareExchange,
                    _ => return unsup(i, "image atomic"),
                };
                let cmp = if op == Op::AtomicCompareExchange {
                    Some(self.rd_v(vd as u32 + 1)?)
                } else {
                    None
                };
                let r = self.if_load(act, 1, |e| {
                    let p =
                        e.b.image_texel_pointer(pt, None, ptr, xy, z)
                            .map_err(berr)?;
                    let v = if let Some(cmp) = cmp {
                        e.op(op, u32t, &[p, sc, sem, sem, val, cmp])?
                    } else {
                        e.op(op, u32t, &[p, sc, sem, val])?
                    };
                    Ok(vec![v])
                })?;
                if glc {
                    self.wr_v_pred(vd as u32, r[0], act)?;
                }
                return Ok(());
            }
            let img = self.b.load(it, None, ptr, None, vec![]).map_err(berr)?;
            if store {
                if dmask == 0 {
                    return unsup(i, "zero image store dmask");
                }
                let mut src_idx = 0u32;
                let mut c = vec![];
                for d in 0..4u32 {
                    let f = if (dmask >> d) & 1 == 0 {
                        self.fc(0.0)
                    } else {
                        let v = if d16 {
                            let w = self.rd_v(vd as u32 + src_idx / 2)?;
                            self.h2f(w, src_idx % 2 == 1)?
                        } else {
                            let w = self.rd_v(vd as u32 + src_idx)?;
                            self.bc_f(w)?
                        };
                        src_idx += 1;
                        v
                    };
                    c.push(f);
                }
                let texel = self
                    .b
                    .composite_construct(self.t.v4f32, None, c)
                    .map_err(berr)?;
                return self.if_then(act, |e| {
                    e.b.image_write(img, xy, texel, None, vec![]).map_err(berr)
                });
            }
            let v4 = self.t.v4f32;
            let t = self
                .b
                .image_read(v4, None, img, xy, None, vec![])
                .map_err(berr)?;
            return self.write_texel(vd as u32, t, &comps, d16, act);
        }
        // image_load / image_load_mip on a sampled view: fetch from the array
        // matching the view's numeric class (descriptor dword 1).
        let class = self.rd_s(rs + 1)?;
        let xy = ct(self, &coords)?;
        let lodv = mip.unwrap_or_else(|| self.u(0));
        let mut texels = vec![];
        for cl in 0..3u32 {
            let kind = ImageKind {
                dim: if idim == ImageDim::Cube {
                    ImageDim::D2Array
                } else {
                    idim
                },
                class: cl,
                depth: false,
                storage: false,
            };
            let (img, _) = self.load_image(kind, index, descriptor)?;
            let vt = match cl {
                1 => self.t.v4u32,
                2 => {
                    let i32t = self.t.i32;
                    self.b.type_vector(i32t, 4)
                }
                _ => self.t.v4f32,
            };
            let ok = {
                let c = self.u(cl);
                let same = self.bin(Op::IEqual, class, c)?;
                self.bin(Op::LogicalAnd, same, act)?
            };
            let ncs = coords.len() as u32;
            let coords_c = coords.clone();
            let vals = self.if_load(ok, 4, |e| {
                // Hardware returns 0 for out-of-bounds loads; Vulkan fetches
                // out of bounds are undefined, so bounds-check explicitly.
                let u32t = e.t.u32;
                let st = if ncs == 1 {
                    u32t
                } else {
                    e.b.type_vector(u32t, ncs)
                };
                let sz = e.op(Op::ImageQuerySizeLod, st, &[img, lodv])?;
                let lv = e.op(Op::ImageQueryLevels, u32t, &[img])?;
                let mut inb = e.bin(Op::ULessThan, lodv, lv)?;
                for (c, &x) in coords_c.iter().enumerate() {
                    let m = if ncs == 1 {
                        sz
                    } else {
                        e.b.composite_extract(u32t, None, sz, [c as u32])
                            .map_err(berr)?
                    };
                    let lt = e.bin(Op::ULessThan, x, m)?;
                    inb = e.bin(Op::LogicalAnd, inb, lt)?;
                }
                let t =
                    e.b.image_fetch(
                        vt,
                        None,
                        img,
                        xy,
                        Some(spirv::ImageOperands::LOD),
                        [SOp::IdRef(lodv)],
                    )
                    .map_err(berr)?;
                let mut out = vec![];
                let z = e.u(0);
                for c in 0..4 {
                    let et = match cl {
                        1 => e.t.u32,
                        2 => e.t.i32,
                        _ => e.t.f32,
                    };
                    let x = e.b.composite_extract(et, None, t, [c]).map_err(berr)?;
                    let x = if cl == 1 { x } else { e.bc_u(x)? };
                    out.push(e.sel(u32t, inb, x, z)?);
                }
                Ok(out)
            })?;
            texels.push(vals);
        }
        // Merge (exactly one class matched; the others yield 0).
        let mut fs = vec![];
        for c in 0..4 {
            let a = self.bin(Op::BitwiseOr, texels[0][c], texels[1][c])?;
            let a = self.bin(Op::BitwiseOr, a, texels[2][c])?;
            fs.push(self.bc_f(a)?);
        }
        let texel = self
            .b
            .composite_construct(self.t.v4f32, None, fs)
            .map_err(berr)?;
        self.write_texel(vd as u32, texel, &comps, d16, act)
    }

    /// Hardware cube coordinates (s, t in [1, 2] after `sc/ma + 1.5`, face
    /// id, + 8 * layer) back to a direction vector.
    fn cube_dir(&mut self, s: Word, t: Word, face: Word) -> R<Word> {
        let f = self.t.f32;
        let (c15, c2) = (self.fc(1.5), self.fc(2.0));
        let sc = self.bin(Op::FSub, s, c15)?;
        let sc = self.bin(Op::FMul, sc, c2)?;
        let tc = self.bin(Op::FSub, t, c15)?;
        let tc = self.bin(Op::FMul, tc, c2)?;
        let one = self.fc(1.0);
        let m1 = self.fc(-1.0);
        let nsc = self.op(Op::FNegate, f, &[sc])?;
        let ntc = self.op(Op::FNegate, f, &[tc])?;
        let fr = self.ext(f, GLOp::RoundEven, &[face])?;
        let fu = self.op(Op::ConvertFToU, self.t.u32, &[fr])?;
        let c7 = self.u(7);
        let fu = self.bin(Op::BitwiseAnd, fu, c7)?;
        // face: 0 +X (1,-t,-s) 1 -X (-1,-t,s) 2 +Y (s,1,t) 3 -Y (s,-1,-t) 4 +Z (s,-t,1) 5 -Z (-s,-t,-1)
        let table: [[Word; 3]; 6] = [
            [one, ntc, nsc],
            [m1, ntc, sc],
            [sc, one, tc],
            [sc, m1, ntc],
            [sc, ntc, one],
            [nsc, ntc, m1],
        ];
        let mut out = [table[0][0], table[0][1], table[0][2]];
        for (fi, row) in table.iter().enumerate().skip(1) {
            let c = self.u(fi as u32);
            let is = self.bin(Op::IEqual, fu, c)?;
            for a in 0..3 {
                out[a] = self.sel(f, is, row[a], out[a])?;
            }
        }
        let v3 = self.b.type_vector(f, 3);
        self.b.composite_construct(v3, None, out).map_err(berr)
    }

    /// Maps hardware cube-face derivatives `(ds, dt)` on `face` into the
    /// 3-component cube direction gradient expected by SPIR-V `Grad`: the
    /// Jacobian of [`Self::cube_dir`] (`sc = 2*(s - 1.5)`, `tc = 2*(t - 1.5)`,
    /// constant major axis `|ma| = 1`), so Vulkan's `0.5 * d(sc, tc) / |ma|`
    /// recovers `(ds, dt)` identically on all 6 faces.
    fn cube_grad(&mut self, ds: Word, dt: Word, face: Word) -> R<Word> {
        let f = self.t.f32;
        let c2 = self.fc(2.0);
        let z = self.fc(0.0);
        let dsc = self.bin(Op::FMul, ds, c2)?;
        let dtc = self.bin(Op::FMul, dt, c2)?;
        let ndsc = self.op(Op::FNegate, f, &[dsc])?;
        let ndtc = self.op(Op::FNegate, f, &[dtc])?;
        let fr = self.ext(f, GLOp::RoundEven, &[face])?;
        let fu = self.op(Op::ConvertFToU, self.t.u32, &[fr])?;
        let c7 = self.u(7);
        let fu = self.bin(Op::BitwiseAnd, fu, c7)?;
        let table: [[Word; 3]; 6] = [
            [z, ndtc, ndsc],
            [z, ndtc, dsc],
            [dsc, z, dtc],
            [dsc, z, ndtc],
            [dsc, ndtc, z],
            [ndsc, ndtc, z],
        ];
        let mut out = table[0];
        for (fi, row) in table.iter().enumerate().skip(1) {
            let c = self.u(fi as u32);
            let is = self.bin(Op::IEqual, fu, c)?;
            for a in 0..3 {
                out[a] = self.sel(f, is, row[a], out[a])?;
            }
        }
        let v3 = self.b.type_vector(f, 3);
        self.b.composite_construct(v3, None, out).map_err(berr)
    }
}
