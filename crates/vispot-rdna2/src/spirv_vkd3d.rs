//! Root data and descriptor lowering for the vkd3d-proton VSPV graphics path.
use super::*;
use crate::accc::HwBinding;
use crate::rts0::{APPEND, ParameterKind, RangeType, RootSignature};

/// Layout choices from the pinned vkd3d-proton device.
#[derive(Clone, Copy)]
pub struct Vkd3dLayout {
    pub raw_cbv: bool,
    pub table_cbv_ssbo: bool,
}

#[derive(Clone, Copy, Debug, Eq, Hash, PartialEq)]
pub(super) struct Descriptor {
    pub(super) kind: u32,
    pub(super) space: u32,
    pub(super) register: u32,
    pub(super) flags: u32,
}

#[derive(Clone, Copy)]
pub(super) struct TableDescriptor {
    pub(super) descriptor: Descriptor,
    index: Option<(u32, u32)>,
}

#[derive(Clone, Copy)]
enum RootData {
    Address(u32),
    Constants { word: u32, count: u32 },
    Table(u32),
    Cbv(Descriptor),
}

pub(super) struct Lowering<'a> {
    root: &'a RootSignature,
    data: Vec<RootData>,
    bindings: Vec<HwBinding>,
    resources: Vec<crate::psv0::PsvResource>,
    visibility: u32,
    cbv_ssbo: bool,
    push_words: u32,
}

impl<'a> Lowering<'a> {
    pub(super) fn new(root: &'a RootSignature, fe: &Frontend, layout: Vkd3dLayout) -> R<Self> {
        let stage = fe
            .graphics
            .as_ref()
            .ok_or_else(|| berr("VSPV requires a graphics stage"))?
            .stage;
        let visibility = match stage {
            crate::translator::Stage::Vertex => 1,
            crate::translator::Stage::Pixel => 5,
            crate::translator::Stage::Mesh => 7,
        };
        let raw = |kind: &ParameterKind| {
            matches!(kind, ParameterKind::Srv { .. } | ParameterKind::Uav { .. })
                || (layout.raw_cbv && matches!(kind, ParameterKind::Cbv { .. }))
        };
        let raw_words = (root.parameters.iter().filter(|p| raw(&p.kind)).count() as u32) * 2;
        let const_words = root
            .parameters
            .iter()
            .filter_map(|p| match p.kind {
                ParameterKind::Constants { num_values, .. } => Some(num_values),
                _ => None,
            })
            .try_fold(0u32, u32::checked_add)
            .ok_or_else(|| berr("root constants overflow"))?;
        let tables = root
            .parameters
            .iter()
            .filter(|p| matches!(p.kind, ParameterKind::Table(_)))
            .count() as u32;
        let push_words = raw_words
            .checked_add(const_words)
            .and_then(|v| v.checked_add(tables))
            .filter(|v| *v <= 64)
            .ok_or_else(|| berr("root signature exceeds 64 DWORDs"))?;
        let (mut address, mut constant, mut table) = (0, raw_words, raw_words + const_words);
        let data = root
            .parameters
            .iter()
            .map(|p| {
                if raw(&p.kind) {
                    let d = RootData::Address(address);
                    address += 2;
                    return d;
                }
                match p.kind {
                    ParameterKind::Table(_) => {
                        let d = RootData::Table(table);
                        table += 1;
                        d
                    }
                    ParameterKind::Constants { num_values, .. } => {
                        let d = RootData::Constants {
                            word: constant,
                            count: num_values,
                        };
                        constant += num_values;
                        d
                    }
                    ParameterKind::Cbv {
                        register, space, ..
                    } => RootData::Cbv(Descriptor {
                        kind: 1,
                        space,
                        register,
                        flags: 1,
                    }),
                    _ => unreachable!(),
                }
            })
            .collect();
        Ok(Self {
            root,
            data,
            bindings: fe.accc.bindings.hw().copied().collect(),
            resources: vec![],
            visibility,
            cbv_ssbo: layout.table_cbv_ssbo,
            push_words,
        })
    }

    pub(super) fn with_resources(mut self, resources: &[crate::psv0::PsvResource]) -> Self {
        self.resources = resources.to_vec();
        self
    }

    fn reflected_in(&self, ty: RangeType, register: u32, space: u32) -> bool {
        self.resources.iter().any(|r| {
            r.res_type.register_class() == ty.register_class()
                && r.space == space
                && (r.lower_bound..=r.upper_bound).contains(&register)
        })
    }

    fn visible(&self, visibility: u32) -> bool {
        visibility == 0 || visibility == self.visibility
    }

    fn param(&self, idx: u8) -> Option<RootData> {
        let idx = idx as usize;
        self.visible(self.root.parameters.get(idx)?.visibility)
            .then(|| self.data[idx])
    }

    fn table_word(&self, sgpr: u8) -> Option<u32> {
        self.bindings
            .iter()
            .filter(|b| b.user_sgpr == sgpr && b.kind & 0xf00 == 0x300)
            .find_map(|b| match self.param(b.root_param)? {
                RootData::Table(word) => Some(word),
                _ => None,
            })
    }

    fn root_binding(&self, sgpr: u8) -> Option<(HwBinding, RootData)> {
        self.bindings
            .iter()
            .filter(|b| b.user_sgpr == sgpr && matches!(b.kind, 0x2 | 0x100 | 0x102 | 0x103))
            .find_map(|&b| Some((b, self.param(b.root_param)?)))
    }

    fn table_descriptor(
        &self,
        use_: &ResourceUse,
        ty: RangeType,
        flags: u32,
    ) -> Option<TableDescriptor> {
        let (sgpr, xbox_byte) = match use_.origin {
            Origin::Table {
                user_sgpr,
                byte_offset,
            } if byte_offset >= 0 && byte_offset % 32 == 0 => (user_sgpr, Some(byte_offset as u32)),
            Origin::DynamicTable { user_sgpr } => (user_sgpr, None),
            _ => return None,
        };
        let kind = match ty {
            RangeType::Cbv => 1,
            RangeType::Srv => 2,
            RangeType::Uav => 3,
            RangeType::Sampler => 4,
        };
        // Find the exact native record before interpreting desktop offsets. The
        // Scarlett table slot can differ from the position serialized in RTS0.
        let native_kind = match ty {
            RangeType::Cbv => 0x302,
            RangeType::Srv => 0x300,
            RangeType::Uav => 0x303,
            RangeType::Sampler => 0x301,
        };
        let exact = xbox_byte.and_then(|byte| {
            self.bindings.iter().find(|b| {
                b.user_sgpr == sgpr && b.kind == native_kind && b.table_dword_offset == byte / 4
            })
        });
        let table = exact
            .or_else(|| {
                self.bindings
                    .iter()
                    .find(|b| b.user_sgpr == sgpr && b.kind & 0xf00 == 0x300)
            })?
            .root_param;
        if let Some(mapped) = self.table_range(table, ty, flags, kind, exact, xbox_byte) {
            return Some(mapped);
        }
        // A stage's compiler-side table numbering can differ after the title
        // combines stage layouts. Recover only an unambiguous register in
        // the actual stage-visible root layout, never an arbitrary table slot.
        let exact = exact?;
        let mut candidates = (0..self.root.parameters.len())
            .filter(|&param| param != table as usize)
            .filter_map(|param| {
                self.table_range(param as u8, ty, flags, kind, Some(exact), xbox_byte)
                    .filter(|m| self.reflected_in(ty, exact.register, m.descriptor.space))
            });
        let mapped = candidates.next()?;
        candidates.next().is_none().then_some(mapped)
    }

    fn table_range(
        &self,
        table: u8,
        ty: RangeType,
        flags: u32,
        kind: u32,
        exact: Option<&HwBinding>,
        xbox_byte: Option<u32>,
    ) -> Option<TableDescriptor> {
        let p = self.root.parameters.get(table as usize)?;
        let RootData::Table(word) = self.param(table)? else {
            return None;
        };
        let ParameterKind::Table(ranges) = &p.kind else {
            return None;
        };
        let mut next = Some(0u32);
        let mut found = None;
        for range in ranges {
            let start = if range.offset_in_table == APPEND {
                next?
            } else {
                range.offset_in_table
            };
            next = (range.num_descriptors != u32::MAX)
                .then(|| start.checked_add(range.num_descriptors))
                .flatten();
            if range.range_type != ty {
                continue;
            }
            let (register, index) = if let Some(binding) = exact {
                let Some(delta) = binding.register.checked_sub(range.base_register) else {
                    continue;
                };
                if delta >= range.num_descriptors {
                    continue;
                }
                (binding.register, Some((word, start.checked_add(delta)?)))
            } else if let Some(byte) = xbox_byte {
                let slot = byte / 32;
                let Some(delta) = slot.checked_sub(start) else {
                    continue;
                };
                if delta >= range.num_descriptors {
                    continue;
                }
                (range.base_register.checked_add(delta)?, Some((word, slot)))
            } else if ranges.len() == 1 && start == 0 {
                // Only one descriptor kind can be reached by the dynamic offset.
                (range.base_register, None)
            } else {
                continue;
            };
            if exact.is_some()
                && self.resources.iter().any(|r| {
                    r.res_type.register_class() == ty.register_class()
                        && (r.lower_bound..=r.upper_bound).contains(&register)
                })
                && !self.reflected_in(ty, register, range.space)
            {
                continue;
            }
            if found.is_some() {
                return None;
            }
            found = Some(TableDescriptor {
                descriptor: Descriptor {
                    kind,
                    space: range.space,
                    register,
                    flags,
                },
                index,
            });
        }
        found
    }

    fn static_sampler(&self) -> Option<Descriptor> {
        let mut records = self.bindings.iter().filter(|b| b.kind == 0x401);
        let record = records.next().filter(|_| records.next().is_none());
        let mut samplers = self.root.static_samplers.iter().filter(|s| {
            self.visible(s.visibility) && record.is_none_or(|b| b.register == s.register)
        });
        let sampler = samplers.next()?;
        if samplers.next().is_some() {
            // Multiple baked S# words need an independently verified mapping.
            return None;
        }
        Some(Descriptor {
            kind: 4,
            space: sampler.space,
            register: sampler.register,
            flags: 2,
        })
    }
}

impl E<'_> {
    pub(super) fn vkd3d_table_index(&mut self, table: TableDescriptor, sgpr: u8) -> R<Word> {
        match table.index {
            Some((word, slot)) => {
                let word = self.u(word);
                let base = self.vkd3d_push(word)?;
                let slot = self.u(slot);
                self.bin(Op::IAdd, base, slot)
            }
            None => self.rd_s(sgpr),
        }
    }

    pub(super) fn vkd3d_user_word(&mut self, sgpr: usize) -> R<Word> {
        let lowering = self.vkd3d.as_ref().unwrap();
        if let Some(word) = lowering.table_word(sgpr as u8) {
            let w = self.u(word);
            let index = self.vkd3d_push(w)?;
            let five = self.u(5);
            return self.bin(Op::ShiftLeftLogical, index, five);
        }
        for d in 0..4.min(sgpr + 1) {
            let Some((binding, RootData::Address(word))) = lowering.root_binding((sgpr - d) as u8)
            else {
                continue;
            };
            return match d {
                0 | 1 => {
                    let w = self.u(word + d as u32);
                    self.vkd3d_push(w)
                }
                2 if binding.dwords == 4 => {
                    Ok(self.u(if binding.kind == 0x2 { 65536 } else { u32::MAX }))
                }
                3 if binding.dwords == 4 => Ok(self.u(abi::RAW_VSHARP_WORD3)),
                _ => Ok(self.u(0)),
            };
        }
        Ok(self.u(0))
    }

    fn vkd3d_push(&mut self, word: Word) -> R<Word> {
        let zero = self.u(0);
        let ptr = self
            .b
            .access_chain(self.t.ptr_pc_u32, None, self.root_pc, [zero, word])
            .map_err(berr)?;
        self.b
            .load(self.t.u32, None, ptr, None, vec![])
            .map_err(berr)
    }

    pub(super) fn vkd3d_smem(
        &mut self,
        i: &Instruction,
        k: usize,
        base: u8,
        dst: u8,
        count: u8,
        off: Word,
    ) -> R<bool> {
        let layout = self.vkd3d.as_ref().unwrap();
        let Some(fetch) = self.fe.resources.fetches.iter().find(|f| f.inst == k) else {
            return unsup(i, "unresolved vkd3d scalar address");
        };
        if layout.table_word(fetch.user_sgpr).is_some() {
            let lo = self.rd_s(base)?;
            let bytes = self.bin(Op::IAdd, lo, off)?;
            for d in 0..count {
                let disp = self.u(4 * d as u32);
                let byte = self.bin(Op::IAdd, bytes, disp)?;
                let shift = self.u(5);
                let idx = self.bin(Op::ShiftRightLogical, byte, shift)?;
                self.wr_s(dst + d, idx)?;
            }
            return Ok(true);
        }
        let Some((_, data)) = layout.root_binding(fetch.user_sgpr) else {
            return unsup(
                i,
                &format!("unmapped vkd3d scalar address s{}", fetch.user_sgpr),
            );
        };
        if matches!(data, RootData::Address(_)) {
            return Ok(false);
        }
        let Some(byte_offset) = fetch.byte_offset else {
            return unsup(i, "dynamic scalar offset on a non-BDA root argument");
        };
        for d in 0..count {
            let off = self.u((byte_offset as u32).wrapping_add(4 * d as u32));
            let val = match data {
                RootData::Constants { word, count } => self.vkd3d_constant(word, count, off)?,
                RootData::Cbv(desc) => self.vkd3d_cbv_load(desc, None, false, off)?,
                _ => return unsup(i, "unsupported vkd3d scalar address"),
            };
            self.wr_s(dst + d, val)?;
        }
        Ok(true)
    }

    pub(super) fn vkd3d_vector_buffer_error(&self, i: &Instruction, k: usize) -> EmitError {
        let origin = self
            .uses
            .get(&k)
            .and_then(|uses| uses.iter().find(|u| u.role == Role::Resource))
            .map(|u| (&u.origin, u.binding));
        EmitError::Unsupported {
            offset: i.offset,
            what: format!(
                "vkd3d vector buffer needs a mapped root address or byte-addressed CBV ({origin:?})"
            ),
        }
    }

    pub(super) fn vkd3d_is_root_address(&self, k: usize) -> bool {
        let lowering = self.vkd3d.as_ref().unwrap();
        matches!(
            self.uses.get(&k).and_then(|v| v.iter().find(|u| u.role == Role::Resource)).map(|u| &u.origin),
            Some(Origin::RootVa { user_sgpr, .. })
                if matches!(lowering.root_binding(*user_sgpr), Some((_, RootData::Address(_))))
        )
    }

    fn vkd3d_constant(&mut self, word: u32, count: u32, byte: Word) -> R<Word> {
        let shift = self.u(2);
        let dword = self.bin(Op::ShiftRightLogical, byte, shift)?;
        let base = self.u(word);
        let limit = self.u(count);
        let ok = self.bin(Op::ULessThan, dword, limit)?;
        Ok(self.if_load(ok, 1, |e| {
            let idx = e.bin(Op::IAdd, base, dword)?;
            Ok(vec![e.vkd3d_push(idx)?])
        })?[0])
    }

    pub(super) fn vkd3d_buffer_word(
        &mut self,
        i: &Instruction,
        k: usize,
        off: Word,
        descriptor_sgpr: u8,
    ) -> R<Option<Word>> {
        let layout = self.vkd3d.as_ref().unwrap();
        let use_ = self
            .uses
            .get(&k)
            .and_then(|v| v.iter().find(|u| u.role == Role::Resource))
            .ok_or_else(|| berr("unresolved scalar buffer"))?;
        let (descriptor, index, ssbo) = match use_.origin {
            Origin::RootVa {
                user_sgpr,
                byte_offset,
            } => {
                let Some((_, data)) = layout.root_binding(user_sgpr) else {
                    return unsup(i, "unmapped root buffer");
                };
                match data {
                    RootData::Address(_) => return Ok(None),
                    RootData::Constants { word, count } => {
                        let bias = self.u(byte_offset as u32);
                        let off = self.bin(Op::IAdd, off, bias)?;
                        return self.vkd3d_constant(word, count, off).map(Some);
                    }
                    RootData::Cbv(d) if byte_offset == 0 => (d, None, false),
                    _ => return unsup(i, "unsupported root buffer"),
                }
            }
            Origin::Table { .. } | Origin::DynamicTable { .. } => {
                let d = layout
                    .table_descriptor(use_, RangeType::Cbv, 9)
                    .ok_or_else(|| {
                        let native = match use_.origin {
                            Origin::Table {
                                user_sgpr,
                                byte_offset,
                            } => layout.bindings.iter().find(|b| {
                                b.user_sgpr == user_sgpr
                                    && b.table_dword_offset as i64 * 4 == byte_offset as i64
                            }),
                            _ => None,
                        };
                        let record = native.map(|b| (b.kind, b.register, b.root_param));
                        berr(format!(
                            "unmapped CBV table slot {:?}, FSSM (kind, register, param) {record:?}",
                            use_.origin
                        ))
                    })?;
                if use_.modified {
                    return unsup(i, "modified table CBV");
                }
                let ssbo = layout.cbv_ssbo;
                (
                    d.descriptor,
                    Some(self.vkd3d_table_index(d, descriptor_sgpr)?),
                    ssbo,
                )
            }
            _ => {
                return unsup(
                    i,
                    &format!("unresolved vkd3d buffer origin {:?}", use_.origin),
                );
            }
        };
        self.vkd3d_cbv_load(descriptor, index, ssbo, off).map(Some)
    }

    fn vkd3d_cbv_load(
        &mut self,
        descriptor: Descriptor,
        index: Option<Word>,
        ssbo: bool,
        byte: Word,
    ) -> R<Word> {
        let storage = if ssbo {
            StorageClass::StorageBuffer
        } else {
            StorageClass::Uniform
        };
        let (vec_ty, size) = if ssbo {
            (self.t.u32, 16384)
        } else {
            (self.t.v4u32, 4096)
        };
        let var = if let Some(&var) = self.vkd3d_buffers.get(&descriptor) {
            var
        } else {
            let n = self.u(size);
            let arr = self.b.type_array(vec_ty, n);
            self.b.decorate(
                arr,
                Decoration::ArrayStride,
                [SOp::LiteralBit32(if ssbo { 4 } else { 16 })],
            );
            let block = self.b.type_struct([arr]);
            self.b.decorate(block, Decoration::Block, []);
            self.b
                .member_decorate(block, 0, Decoration::Offset, [SOp::LiteralBit32(0)]);
            if ssbo {
                self.b
                    .member_decorate(block, 0, Decoration::NonWritable, []);
            }
            let ty = if index.is_some() {
                self.b.type_runtime_array(block)
            } else {
                block
            };
            let ptr = self.b.type_pointer(None, storage, ty);
            let var = self.vkd3d_variable(ptr, storage, descriptor);
            self.vkd3d_buffers.insert(descriptor, var);
            var
        };
        let zero = self.u(0);
        let shift = self.u(if ssbo { 2 } else { 4 });
        let dword = self.bin(Op::ShiftRightLogical, byte, shift)?;
        let mut indices: Vec<_> = index.into_iter().chain([zero, dword]).collect();
        if !ssbo {
            let two = self.u(2);
            let word = self.bin(Op::ShiftRightLogical, byte, two)?;
            let three = self.u(3);
            indices.push(self.bin(Op::BitwiseAnd, word, three)?);
        }
        let ptr_ty = self.b.type_pointer(None, storage, self.t.u32);
        let ptr = self
            .b
            .access_chain(ptr_ty, None, var, indices)
            .map_err(berr)?;
        if index.is_some() {
            self.vkd3d_nonuniform(
                ptr,
                if ssbo {
                    Capability::StorageBufferArrayNonUniformIndexing
                } else {
                    Capability::UniformBufferArrayNonUniformIndexing
                },
            );
        }
        self.b
            .load(self.t.u32, None, ptr, None, vec![])
            .map_err(berr)
    }

    pub(super) fn vkd3d_nonuniform(&mut self, id: Word, capability: Capability) {
        self.b.capability(Capability::ShaderNonUniform);
        self.b.capability(capability);
        self.b.decorate(id, Decoration::NonUniform, []);
    }

    pub(super) fn vkd3d_variable(
        &mut self,
        ptr: Word,
        storage: StorageClass,
        descriptor: Descriptor,
    ) -> Word {
        let var = self.b.id();
        self.b.module_mut().types_global_values.push(SInst::new(
            Op::Variable,
            Some(ptr),
            Some(var),
            vec![SOp::StorageClass(storage)],
        ));
        // Set and binding placeholders are patched by vkd3d after compilation.
        self.b.decorate(
            var,
            Decoration::DescriptorSet,
            [SOp::LiteralBit32(u32::MAX)],
        );
        self.b
            .decorate(var, Decoration::Binding, [SOp::LiteralBit32(u32::MAX)]);
        self.relocations.push((var, descriptor));
        var
    }

    pub(super) fn vkd3d_image_descriptor(
        &self,
        i: &Instruction,
        k: usize,
        storage: bool,
    ) -> R<TableDescriptor> {
        let use_ = self
            .uses
            .get(&k)
            .and_then(|v| v.iter().find(|u| u.role == Role::Resource))
            .ok_or_else(|| berr("unresolved image resource"))?;
        if use_.modified {
            return unsup(i, "modified image descriptor");
        }
        self.vkd3d
            .as_ref()
            .unwrap()
            .table_descriptor(
                use_,
                if storage {
                    RangeType::Uav
                } else {
                    RangeType::Srv
                },
                10,
            )
            .ok_or_else(|| EmitError::Unsupported {
                offset: i.offset,
                what: format!("unmapped image table ({:?})", use_.origin),
            })
    }

    pub(super) fn vkd3d_sampler(&mut self, i: &Instruction, k: usize) -> R<Word> {
        let layout = self.vkd3d.as_ref().unwrap();
        let use_ = self
            .uses
            .get(&k)
            .and_then(|v| v.iter().find(|u| u.role == Role::Sampler))
            .ok_or_else(|| berr("unresolved sampler"))?;
        let (desc, index) = if matches!(use_.origin, Origin::Immediate(_)) {
            (
                layout
                    .static_sampler()
                    .ok_or_else(|| berr("ambiguous static sampler"))?,
                None,
            )
        } else {
            let desc = layout
                .table_descriptor(use_, RangeType::Sampler, 10)
                .ok_or_else(|| berr("unmapped sampler table"))?;
            let Some(Operand::Sreg { idx, .. }) = i.src.last().copied() else {
                return unsup(i, "sampler operand");
            };
            (desc.descriptor, Some(self.vkd3d_table_index(desc, idx)?))
        };
        let storage = StorageClass::UniformConstant;
        let ty = self.t.sampler;
        let var = if let Some(&v) = self.vkd3d_buffers.get(&desc) {
            v
        } else {
            let desc_ty = if index.is_some() {
                self.b.type_runtime_array(ty)
            } else {
                ty
            };
            let ptr = self.b.type_pointer(None, storage, desc_ty);
            let v = self.vkd3d_variable(ptr, storage, desc);
            self.vkd3d_buffers.insert(desc, v);
            v
        };
        let ptr = if let Some(index) = index {
            let ty = self.b.type_pointer(None, storage, ty);
            self.b.access_chain(ty, None, var, [index]).map_err(berr)?
        } else {
            var
        };
        let value = self.b.load(ty, None, ptr, None, vec![]).map_err(berr)?;
        if index.is_some() {
            self.vkd3d_nonuniform(value, Capability::SampledImageArrayNonUniformIndexing);
        }
        Ok(value)
    }
}

pub(super) fn push_block(b: &mut Builder, u32t: Word, layout: &Lowering) -> (Word, u32, u32) {
    let words = b.constant_bit32(u32t, layout.push_words.max(1));
    let arr = b.type_array(u32t, words);
    b.decorate(arr, Decoration::ArrayStride, [SOp::LiteralBit32(4)]);
    let st = b.type_struct([arr]);
    b.member_decorate(st, 0, Decoration::Offset, [SOp::LiteralBit32(0)]);
    (st, 0, 0)
}

pub(super) fn relocation_words(words: &[u32], descriptors: &[(Word, Descriptor)]) -> Vec<[u32; 6]> {
    if descriptors.is_empty() {
        return vec![];
    }
    let mut positions = HashMap::<Word, [u32; 2]>::new();
    let mut i = 5;
    while i < words.len() {
        let len = (words[i] >> 16) as usize;
        if len == 4 && words[i] & 0xffff == Op::Decorate as u32 {
            let kind = words[i + 2];
            if kind == Decoration::DescriptorSet as u32 || kind == Decoration::Binding as u32 {
                positions.entry(words[i + 1]).or_default()
                    [(kind == Decoration::Binding as u32) as usize] = (i + 3) as u32;
            }
        }
        i += len;
    }
    descriptors
        .iter()
        .map(|(var, d)| {
            let [set, binding] = positions[var];
            debug_assert_ne!(set, 0);
            debug_assert_ne!(binding, 0);
            [set, binding, d.kind, d.space, d.register, d.flags]
        })
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::rts0::{DescriptorRange, Parameter};
    use crate::translator::{GraphicsProgram, GraphicsStage, Stage, graphics_frontend};

    #[test]
    fn root_data_and_scarlett_to_desktop_table_slot() {
        let root = RootSignature {
            version: 2,
            flags: 0,
            static_samplers: vec![],
            parameters: vec![
                Parameter {
                    visibility: 0,
                    kind: ParameterKind::Table(vec![
                        DescriptorRange {
                            range_type: RangeType::Srv,
                            num_descriptors: 1,
                            base_register: 2,
                            space: 1,
                            flags: 0,
                            offset_in_table: 2,
                        },
                        DescriptorRange {
                            range_type: RangeType::Cbv,
                            num_descriptors: 1,
                            base_register: 5,
                            space: 3,
                            flags: 0,
                            offset_in_table: APPEND,
                        },
                    ]),
                },
                Parameter {
                    visibility: 0,
                    kind: ParameterKind::Constants {
                        register: 1,
                        space: 0,
                        num_values: 3,
                    },
                },
                Parameter {
                    visibility: 0,
                    kind: ParameterKind::Srv {
                        register: 0,
                        space: 0,
                        flags: 0,
                    },
                },
                Parameter {
                    visibility: 0,
                    kind: ParameterKind::Cbv {
                        register: 0,
                        space: 0,
                        flags: 0,
                    },
                },
            ],
        };
        let binding = HwBinding {
            kind: 0x302,
            table_dword_offset: 56,
            register: 5,
            dimension: 0,
            dwords: 4,
            user_sgpr: 8,
            root_param: 0,
        };
        let program = GraphicsProgram {
            // s_load_dwordx4 s[0:3], s[8:9], 224
            // s_buffer_load_dword s4, s[0:3], 0; s_endpgm
            code: [
                0xf408_0004u32,
                0xfa00_00e0,
                0xf420_0100,
                0xfa00_0000,
                0xbf81_0000,
            ]
            .into_iter()
            .flat_map(u32::to_le_bytes)
            .collect(),
            user_sgprs: 10,
            bindings: vec![binding],
            hash: None,
            interface: GraphicsStage {
                stage: Stage::Vertex,
                wave32: false,
                inputs: vec![],
                outputs: vec![],
                vs: None,
                ps: None,
                mesh: None,
                link: None,
            },
        };
        let fe = graphics_frontend(&program).unwrap();
        let resource = ResourceUse {
            inst: 0,
            offset: 0,
            op: "s_buffer_load_dword",
            access: crate::resources::Access::ScalarLoad,
            role: Role::Resource,
            origin: Origin::Table {
                user_sgpr: 8,
                byte_offset: 224,
            },
            modified: false,
            binding: None,
            decl: None,
        };
        for (raw_cbv, table_word) in [(true, 7), (false, 5)] {
            let layout = Lowering::new(
                &root,
                &fe,
                Vkd3dLayout {
                    raw_cbv,
                    table_cbv_ssbo: false,
                },
            )
            .unwrap();
            assert_eq!(layout.push_words, table_word + 1);
            let table = layout
                .table_descriptor(&resource, RangeType::Cbv, 9)
                .unwrap();
            assert_eq!(table.index, Some((table_word, 3)));
            assert_eq!(
                table.descriptor,
                Descriptor {
                    kind: 1,
                    space: 3,
                    register: 5,
                    flags: 9
                }
            );
        }
        // Combined root layouts may move the stage's descriptor range to
        // another parameter. PSV0 supplies the space required to recover it.
        let mut merged = root.clone();
        merged.parameters.swap(0, 1);
        let d3d = Vkd3dLayout {
            raw_cbv: true,
            table_cbv_ssbo: false,
        };
        let moved = Lowering::new(&merged, &fe, d3d).unwrap();
        assert!(
            moved
                .table_descriptor(&resource, RangeType::Cbv, 9)
                .is_none()
        );
        let moved = moved.with_resources(&[crate::psv0::PsvResource {
            res_type: crate::psv0::PsvResourceType::Cbv,
            space: 3,
            lower_bound: 5,
            upper_bound: 5,
            kind: None,
            flags: None,
        }]);
        assert_eq!(
            moved
                .table_descriptor(&resource, RangeType::Cbv, 9)
                .unwrap()
                .index,
            Some((7, 3))
        );
        for table_cbv_ssbo in [false, true] {
            use std::io::Write;
            use std::process::{Command, Stdio};
            let opts = EmitOptions {
                ftz32: false,
                ..Default::default()
            };
            let layout = Vkd3dLayout {
                raw_cbv: true,
                table_cbv_ssbo,
            };
            let (mut module, records) = emit_vkd3d(&fe, opts, &root, layout).unwrap();
            let [[set_word, binding_word, 1, 3, 5, 9]] = records.as_slice() else {
                panic!("unexpected VSPV relocations {records:?}");
            };
            let (set_word, binding_word) = (*set_word as usize, *binding_word as usize);
            assert_eq!(module.words[set_word], u32::MAX);
            assert_eq!(module.words[binding_word], u32::MAX);
            // Validate with arbitrary concrete decorations. The vkd3d hook
            // supplies their actual values after selecting the descriptor.
            module.words[set_word] = 1;
            module.words[binding_word] = 0;
            let Ok(mut process) = Command::new("spirv-val")
                .args(["--target-env", "vulkan1.3", "-"])
                .stdin(Stdio::piped())
                .spawn()
            else {
                continue;
            };
            let bytes: Vec<_> = module
                .words
                .into_iter()
                .flat_map(u32::to_le_bytes)
                .collect();
            process.stdin.take().unwrap().write_all(&bytes).unwrap();
            assert!(process.wait().unwrap().success());
        }
    }
}
