use super::*;
use crate::access::{AccessClass as C, BoundReason as B, BoundStatus as S};

/// Only traversal modules use this ABI. Other shaders keep their existing
/// address lowering and have no lookup overhead.
pub fn uses_title_va_map(fe: &Frontend) -> bool {
    fe.graphics.is_none() && fe.insts.iter().any(|i| i.name.starts_with("image_bvh"))
}

/// Table-window accesses, embedded code and proven host-translated addresses
/// bypass the map. Unknown addresses have no device-address fallback.
pub(super) fn title_accesses(fe: &Frontend) -> HashSet<usize> {
    crate::access::unbounded_accesses(fe)
        .accesses
        .into_iter()
        .filter(|a| {
            let root2 = fe
                .resources
                .root_bound(a.inst)
                .is_some_and(|r| r.source == crate::resources::RootSizeSource::RootSizeSlot);
            !a.mirrored_buffer_base
                && !root2
                && !matches!(
                    a.status,
                    S::Bounded(B::TableWindowFetch | B::CodeImage)
                        | S::Unbounded(
                            C::SmemRootCbv2
                                | C::SmemRootSrvUav2
                                | C::FlatRootVa
                                | C::VsharpRootCbv2
                                | C::VsharpRootSrvUav2
                        )
                )
        })
        .map(|a| a.inst)
        .collect()
}

impl E<'_> {
    fn psb_load_u64(&mut self, addr: Word) -> R<Word> {
        let ty = self.t.u64;
        let ptr = self
            .b
            .type_pointer(None, StorageClass::PhysicalStorageBuffer, ty);
        let p = self.op(Op::ConvertUToPtr, ptr, &[addr])?;
        self.b
            .load(
                ty,
                None,
                p,
                Some(spirv::MemoryAccess::ALIGNED),
                vec![SOp::LiteralBit32(8)],
            )
            .map_err(berr)
    }

    pub(super) fn va_map_init(&mut self, pcv: Word) -> R<()> {
        let member = self.u(8);
        let ptr = self
            .b
            .access_chain(self.t.ptr_pc_u64, None, pcv, [member])
            .map_err(berr)?;
        let cell = self
            .b
            .load(self.t.u64, None, ptr, None, vec![])
            .map_err(berr)?;
        let zero = self.c(self.t.u64, 0);
        self.st(self.va_table, zero)?;
        self.st(self.va_debug, zero)?;
        let present = self.op(Op::INotEqual, self.t.bool_, &[cell, zero])?;
        self.if_then(present, |e| {
            let table = e.psb_load_u64(cell)?;
            e.st(e.va_table, table)?;
            let offset = e.u(8);
            let addr = e.add64(cell, offset)?;
            let debug = e.psb_load_u64(addr)?;
            e.st(e.va_debug, debug)
        })
    }

    /// Resolve one entire physical access. Predicating the search avoids any
    /// table traffic on inactive lanes. A miss produces a null BDA.
    pub(super) fn translate_va(
        &mut self,
        addr: Word,
        bytes: Word,
        active: Word,
    ) -> R<(Word, Word)> {
        let f = *self.va_fn.get_or_insert_with(|| self.b.id());
        let va = self
            .b
            .function_call(self.t.u64, None, f, [addr, bytes, active])
            .map_err(berr)?;
        let zero = self.c(self.t.u64, 0);
        let mapped = self.op(Op::INotEqual, self.t.bool_, &[va, zero])?;
        Ok((va, mapped))
    }

    pub(super) fn map_if_title(
        &mut self,
        inst: usize,
        addr: Word,
        bytes: u32,
        active: Word,
    ) -> R<(Word, Word)> {
        if self.title_accesses.contains(&inst) {
            let bytes = self.u(bytes);
            self.translate_va(addr, bytes, active)
        } else {
            Ok((addr, active))
        }
    }

    fn va_entry(&mut self, entries: Word, index: Word) -> R<Word> {
        let u64t = self.t.u64;
        let index = self.op(Op::UConvert, u64t, &[index])?;
        let stride = self.c(u64t, abi::VA_MAP_ENTRY_BYTES as u64);
        let offset = self.op(Op::IMul, u64t, &[index, stride])?;
        self.op(Op::IAdd, u64t, &[entries, offset])
    }

    pub(super) fn emit_va_lookup(&mut self) -> R<()> {
        let Some(f) = self.va_fn else { return Ok(()) };
        let (u32t, u64t, boolt) = (self.t.u32, self.t.u64, self.t.bool_);
        let ty = self.b.type_function(u64t, [u64t, u32t, boolt]);
        self.b
            .begin_function(u64t, Some(f), FunctionControl::DONT_INLINE, ty)
            .map_err(berr)?;
        let addr = self.b.function_parameter(u64t).map_err(berr)?;
        let bytes = self.b.function_parameter(u32t).map_err(berr)?;
        let active = self.b.function_parameter(boolt).map_err(berr)?;
        let entry = self.label();
        self.block(entry)?;
        let p64 = self.b.type_pointer(None, StorageClass::Function, u64t);
        let found = self.b.variable(p64, None, StorageClass::Function, None);
        let low = self
            .b
            .variable(self.t.ptr_fn_u32, None, StorageClass::Function, None);
        let high = self
            .b
            .variable(self.t.ptr_fn_u32, None, StorageClass::Function, None);
        let zero64 = self.c(u64t, 0);
        self.st(found, zero64)?;
        let table = self
            .b
            .load(u64t, None, self.va_table, None, vec![])
            .map_err(berr)?;
        let present = self.op(Op::INotEqual, boolt, &[table, zero64])?;
        let end = self.add64(addr, bytes)?;
        let no_wrap = self.op(Op::ULessThan, boolt, &[addr, end])?;
        let search = self.bin(Op::LogicalAnd, present, active)?;
        let search = self.bin(Op::LogicalAnd, search, no_wrap)?;
        self.if_then(search, |e| {
            let count = e.psb_load_unchecked(table)?;
            let zero = e.u(0);
            e.st(low, zero)?;
            e.st(high, count)?;
            let headers = e.u(abi::VA_MAP_HEADER_BYTES);
            let entries = e.add64(table, headers)?;
            let (head, body, next, done) = (e.label(), e.label(), e.label(), e.label());
            e.b.branch(head).map_err(berr)?;
            e.block(head)?;
            let l = e.ld(low)?;
            let h = e.ld(high)?;
            let more = e.bin(Op::ULessThan, l, h)?;
            e.b.loop_merge(done, next, LoopControl::NONE, vec![])
                .map_err(berr)?;
            e.b.branch_conditional(more, body, done, vec![])
                .map_err(berr)?;
            e.block(body)?;
            let delta = e.bin(Op::ISub, h, l)?;
            let one = e.u(1);
            let half = e.bin(Op::ShiftRightLogical, delta, one)?;
            let mid = e.bin(Op::IAdd, l, half)?;
            let ent = e.va_entry(entries, mid)?;
            let eight = e.u(8);
            let p = e.add64(ent, eight)?;
            let hi = e.psb_load_u64(p)?;
            let after = e.op(Op::UGreaterThan, boolt, &[end, hi])?;
            let ml = e.bin(Op::IAdd, mid, one)?;
            let new_low = e.sel(u32t, after, ml, l)?;
            let new_high = e.sel(u32t, after, h, mid)?;
            e.st(low, new_low)?;
            e.st(high, new_high)?;
            e.b.branch(next).map_err(berr)?;
            e.block(next)?;
            e.b.branch(head).map_err(berr)?;
            e.block(done)?;

            // The first range with hi >= end has the lowest start among
            // all qualifying ends. If its start is too high, none can fit.
            let index = e.ld(low)?;
            let candidate = e.bin(Op::ULessThan, index, count)?;
            e.if_then(candidate, |e| {
                let ent = e.va_entry(entries, index)?;
                let lo = e.psb_load_u64(ent)?;
                let sixteen = e.u(16);
                let p = e.add64(ent, sixteen)?;
                let base = e.psb_load_u64(p)?;
                let at = e.op(Op::ISub, u64t, &[addr, lo])?;
                let bda = e.op(Op::IAdd, u64t, &[base, at])?;
                let mask = e.c(u64t, 3);
                let bits = e.op(Op::BitwiseAnd, u64t, &[bda, mask])?;
                let aligned = e.op(Op::IEqual, boolt, &[bits, zero64])?;
                let inside = e.op(Op::UGreaterThanEqual, boolt, &[addr, lo])?;
                let ok = e.bin(Op::LogicalAnd, aligned, inside)?;
                let result = e.sel(u64t, ok, bda, zero64)?;
                e.st(found, result)
            })
        })?;
        let result = self.b.load(u64t, None, found, None, vec![]).map_err(berr)?;
        let miss = self.op(Op::IEqual, boolt, &[result, zero64])?;
        let debug = self
            .b
            .load(u64t, None, self.va_debug, None, vec![])
            .map_err(berr)?;
        let has_debug = self.op(Op::INotEqual, boolt, &[debug, zero64])?;
        let log = self.bin(Op::LogicalAnd, active, miss)?;
        let log = self.bin(Op::LogicalAnd, log, has_debug)?;
        self.if_then(log, |e| {
            let ptr = e.op(Op::ConvertUToPtr, e.t.ptr_psb_u32, &[debug])?;
            let scope = e.u(spirv::Scope::Device as u32);
            let zero = e.u(0);
            let one = e.u(1);
            let prev = e.op(Op::AtomicIAdd, u32t, &[ptr, scope, zero, one])?;
            let first = e.bin(Op::IEqual, prev, zero)?;
            e.if_then(first, |e| {
                let lo = e.op(Op::UConvert, u32t, &[addr])?;
                let shift = e.c(u64t, 32);
                let hi = e.op(Op::ShiftRightLogical, u64t, &[addr, shift])?;
                let hi = e.op(Op::UConvert, u32t, &[hi])?;
                for (offset, value) in [(4, bytes), (8, lo), (12, hi)] {
                    let offset = e.u(offset);
                    let at = e.add64(debug, offset)?;
                    e.psb_store_unchecked(at, value)?;
                }
                Ok(())
            })
        })?;
        self.b.ret_value(result).map_err(berr)?;
        self.b.end_function().map_err(berr)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{accc::HwBinding, fssm::ComputeProgram, translator::title_compute_frontend};

    fn test_frontend(code: &[u8], kind: u32, dwords: u8) -> Frontend<'_> {
        title_compute_frontend(&ComputeProgram {
            record: 0,
            code,
            wave32: true,
            user_sgprs: 4,
            rsrc2: 4 << 1,
            threads: [32, 1, 1],
            bindings: vec![HwBinding {
                kind,
                table_dword_offset: 0,
                register: 0,
                dimension: 1,
                dwords,
                user_sgpr: 0,
                root_param: 0,
            }],
        })
        .unwrap()
    }

    // s_load_dwordx2 s[10:11], s[0:1], 0
    // s_waitcnt lgkmcnt(0)
    // s_load_dword s12, s[10:11], 0
    // image_bvh_intersect_ray v[16:19], v[20:30], s[16:19]
    // s_endpgm
    const WORDS: [u32; 8] = [
        0xf404_0280,
        0xfa00_0000,
        0xbf8c_c07f,
        0xf400_0305,
        0xfa00_0000,
        0xf198_9f01,
        0x0004_1014,
        0xbf81_0000,
    ];

    #[test]
    fn root_bda_and_pointer_loaded_from_it_have_different_address_spaces() {
        let code: Vec<u8> = WORDS.into_iter().flat_map(u32::to_le_bytes).collect();
        let fe = test_frontend(&code, 0x102, 2);
        assert!(uses_title_va_map(&fe));
        assert_eq!(title_accesses(&fe), HashSet::from([2]));
    }

    #[test]
    fn four_sgpr_root_addresses_stay_in_title_space() {
        let code: Vec<u8> = WORDS.into_iter().flat_map(u32::to_le_bytes).collect();
        let fe = test_frontend(&code, 0x2, 4);
        assert_eq!(title_accesses(&fe), HashSet::from([0, 2]));
    }
}
