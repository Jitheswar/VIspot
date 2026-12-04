//! `vispot-rdna2`: clean-room front-end for translating native AMD RDNA2
//! (`gfx1030`, Xbox Series X|S "Scarlett") shader binaries to SPIR-V.
//!
//! Tranche 1 (this crate today) covers everything *before* SPIR-V emission:
//!
//! * [`dxbc`]: DXBC container parsing + in-memory scanning of PE images.
//! * [`accc`]: the Xbox `ACCC` chunk (`FSPX` v1 package: hardware state,
//!   hash-marker prologue, gfx10.3 machine code, resource binding table).
//! * [`psv0`], [`rts0`], [`dxil`]: pipeline-state-validation, root signature
//!   and stripped-DXIL (`NOBC`/`XDAT`/`PRIV`) chunk parsers.
//! * [`isa`]: complete gfx10.3 instruction decoder with an LLVM-compatible
//!   textual rendering used for differential testing.
//! * [`cfg`]: basic blocks, branch graph and EXEC-mask structured-region
//!   recovery.
//! * [`ir`] and [`resources`]: translation IR design (register/lane model)
//!   and the user-SGPR -> descriptor -> memory-instruction resource analysis.
//!
//! Licensing: MIT OR Apache-2.0. Specification source is AMD's public
//! "RDNA 2 Instruction Set Architecture Reference Guide" plus empirical
//! inspection of the shipped binaries. No GPL code (e.g. shadPS4) is used.
//! LLVM's `llvm-mc` is used *only* as an offline differential-test oracle and
//! is never linked or invoked by library code.

pub mod abi;
pub mod accc;
pub mod access;
pub mod bvh;
pub mod cache;
pub mod cfg;
pub mod corpus;
pub mod dxbc;
pub mod dxil;
pub mod fssm;
pub mod interp;
pub mod ir;
pub mod isa;
pub mod native;
pub mod psv0;
pub mod resources;
pub mod rts0;
pub mod sig;
pub mod spirv;
pub mod title;
pub mod translator;

mod bytes;

pub use bytes::ParseError;

/// Scratch directory for unit tests (inside the workspace `target/`).
#[cfg(test)]
pub(crate) fn test_tmp(name: &str) -> std::path::PathBuf {
    std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("../../target/tmp")
        .join(format!("{name}-{}", std::process::id()))
}
