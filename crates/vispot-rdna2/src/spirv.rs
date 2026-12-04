//! RDNA2 compute -> SPIR-V 1.6 (Vulkan 1.3) emitter.
//!
//! Execution model (see `analysis/rdna2-translator.md`):
//! * Registers live in `Function` variables (SGPRs uniform by construction,
//!   VGPRs per invocation); drivers promote them to SSA.
//! * Control flow: the uniform machine CFG becomes a structured dispatch loop
//!   `loop { switch (pc) { case block: ...; pc = next } } while (pc != EXIT)`.
//!   All branch conditions are wave-uniform scalars.
//! * EXEC is the SGPR pair 126/127; every per-lane write is predicated on the
//!   lane's EXEC bit (`OpSelect` for VGPRs, structured `if` for memory).
//! * wave32 maps 1:1 onto a 32-wide subgroup. wave64 is emulated with two
//!   lanes per invocation (`lane` and `lane + 32`), so it also runs on
//!   32-wide subgroups (NVIDIA); DPP/permlane never cross 32-lane halves.

use crate::abi::{self, SamplerDesc};
use crate::accc::BindingClass;
use crate::isa::{Dpp, Encoding, Extra, Instruction, Operand, SpecialSrc, sreg};
use crate::resources::{Origin, ResourceUse, Role};
use crate::translator::Frontend;
use rspirv::dr::{Builder, InsertPoint, Instruction as SInst, Operand as SOp};
use rspirv::spirv::{
    self, AddressingModel, BuiltIn, Capability, Decoration, Dim, ExecutionMode, ExecutionModel,
    FunctionControl, GlslStd450Op as GLOp, ImageFormat, LoopControl, MemoryModel, Op,
    SelectionControl, StorageClass, Word,
};
use std::collections::{HashMap, HashSet};
use std::fmt;

#[path = "spirv_gfx.rs"]
mod gfx;
#[path = "spirv_img.rs"]
mod img;
#[path = "spirv_plan.rs"]
mod plan;
#[path = "spirv_va_map.rs"]
mod va_map;
pub use va_map::uses_title_va_map;
#[path = "spirv_vkd3d.rs"]
mod vkd3d;
pub use gfx::{Interp, IoKind, IoType, IoVar};
pub use vkd3d::Vkd3dLayout;

#[derive(Debug, Clone, Copy)]
pub struct EmitOptions {
    /// Emit `DenormFlushToZero` for fp32 (COMPUTE_PGM_RSRC1 FLOAT_MODE fp32
    /// denorm = flush). Disable on devices without `shaderDenormFlushToZeroFloat32`.
    pub ftz32: bool,
    /// Pixel shaders: MRTs (bit i = colour attachment i) with UINT / SINT
    /// formats get `uvec4` / `ivec4` outputs; all others are `vec4`.
    pub rt_uint: u8,
    pub rt_sint: u8,
    /// Diagnostic device-address detector (`VISPOT_ADDR_CHECK=1`, off by default):
    /// checks every `PhysicalStorageBuffer` load/store/atomic against the host's
    /// mapped-memory range table and records any out-of-range access before the
    /// memory operation executes (never masks the access).
    pub addr_check: bool,
}

/// Diagnostic A/B switch (`VISPOT_MAX_RECONVERGE=1`, off by default):
/// vertex and pixel modules declare `MaximallyReconvergesKHR`
/// (SPV_KHR_maximal_reconvergence), so invocations that diverged on a
/// per-lane branch are reconverged before the next subgroup operation, as
/// the emulated EXEC mask (ballot-based) assumes. Mesh and compute modules
/// are unchanged. Part of the graphics translation-cache key.
pub fn max_reconverge_gfx() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| std::env::var("VISPOT_MAX_RECONVERGE").as_deref() == Ok("1"))
}

impl Default for EmitOptions {
    fn default() -> Self {
        EmitOptions {
            ftz32: true,
            rt_uint: 0,
            rt_sint: 0,
            addr_check: false,
        }
    }
}

/// Pipeline stage of an emitted module.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum ModuleStage {
    #[default]
    Compute,
    Vertex,
    Fragment,
    /// `MeshEXT` (VK_EXT_mesh_shader), triangles.
    Mesh,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Emitted {
    pub words: Vec<u32>,
    /// `LocalSize` in invocations (wave64: half the hardware thread count).
    pub local_size: [u32; 3],
    /// Console threadgroup size (`COMPUTE_NUM_THREAD_X/Y/Z`, compute and
    /// mesh; `[0; 3]` for VS/PS): a thread-count dispatch (abi.rs ABI 10)
    /// launches `ceil(n / group_size)` groups.
    pub group_size: [u32; 3],
    /// Required subgroup size (always 32).
    pub subgroup_size: u32,
    pub wave_size: u32,
    pub lanes_per_invocation: u32,
    pub lds_bytes: u32,
    pub samplers: Vec<SamplerDesc>,
    pub stage: ModuleStage,
    /// Graphics interface variables (empty for compute).
    pub io: Vec<IoVar>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum EmitError {
    Unsupported { offset: u32, what: String },
    Builder(String),
}

impl fmt::Display for EmitError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            EmitError::Unsupported { offset, what } => {
                write!(f, "unsupported at +{offset:#x}: {what}")
            }
            EmitError::Builder(e) => write!(f, "spirv builder: {e}"),
        }
    }
}

impl std::error::Error for EmitError {}

type R<T> = Result<T, EmitError>;

fn berr<E: fmt::Debug>(e: E) -> EmitError {
    EmitError::Builder(format!("{e:?}"))
}

const EXIT: u32 = u32::MAX;
/// Mesh dispatch-loop bound: the whole dispatch shares a budget of
/// `MESH_TRIP_BUDGET` group iterations, so each invocation may run
/// `MESH_TRIP_BUDGET / groups` iterations, clamped to
/// [`MESH_TRIP_MIN`, `MESH_TRIP_MAX`]. One iteration runs one basic block:
/// a load/switch/store of the pc plus the block, at least ~8 instructions for
/// each of the group's two 32-lane subgroups. Even the largest GPUs retire
/// well under 2^37 such group iterations a second (RTX 5090: ~1.6e12 warp
/// instructions/s / 16 = 1e11), so a dispatch that reaches the budget runs
/// for more than 2 s and trips the GPU watchdog anyway: the bound changes no
/// result. A one-group dispatch is bounded at 2^30 iterations (> 3 s for one
/// subgroup at 2.4 GHz). Without any bound the NVIDIA driver ran a title
/// mesh program's loop without end (Xid 109), although the title data ends
/// it within ~70 iterations; a per-invocation bound alone let a large
/// dispatch run for minutes.
///
/// Compute and vertex/pixel programs use fixed per-invocation bounds
/// ([`CS_TRIP_MAX`], [`GFX_TRIP_MAX`]): title compute programs hit the same
/// endless loops on NVIDIA (Xid 109 at the first story cutscene, a different
/// program each run; analysis/story-loading.md). The dispatch-scaled form
/// (64-bit math) made NVVM fail on a large FidelityFX compute program.
const MESH_TRIP_BUDGET: u64 = 1 << 38;
/// Vertex/pixel dispatch-loop bound per invocation. A vertex or pixel shader
/// invocation that runs 2^22 basic blocks, times the invocations of even a
/// small draw, is far past any GPU watchdog: the bound changes no result.
/// Lowered from 2^22: a runaway loop per pixel across a full-screen draw
/// held one draw past the ~4.3 s context-switch limit (Xid 109, run all11,
/// draw b62ea1fb3b6cff9c). 2^16 blocks per invocation is far beyond any
/// vertex or pixel shader that ends by itself.
const GFX_TRIP_MAX: u64 = 1 << 16;

/// Optional stage-specific loop bound for diagnosing a GPU timeout.
pub(crate) fn gfx_trip_override(stage: crate::translator::Stage) -> Option<u64> {
    use crate::translator::Stage;
    static VS: std::sync::OnceLock<Option<u64>> = std::sync::OnceLock::new();
    static PS: std::sync::OnceLock<Option<u64>> = std::sync::OnceLock::new();
    let (slot, name) = match stage {
        Stage::Vertex => (&VS, "VISPOT_VS_TRIP_LIMIT"),
        Stage::Pixel => (&PS, "VISPOT_PS_TRIP_LIMIT"),
        _ => return None,
    };
    *slot.get_or_init(|| {
        std::env::var(name)
            .ok()
            .and_then(|value| value.parse().ok())
            .filter(|limit| (1..GFX_TRIP_MAX).contains(limit))
    })
}
/// Compute dispatch-loop bound per invocation. This driver switches GPU
/// contexts only between workgroups, and one workgroup running past ~4.3 s
/// while another context waits is exactly NVIDIA Xid 109 (CTX SWITCH TIMEOUT;
/// measured with a spin probe, analysis/rdna2-translator.md section 14). At
/// 2^26 a runaway FidelityFX workgroup fed zero constants ran 7.4 s (about
/// 110 ns per trip). 2^22 trips is about 0.5 s there: far beyond any
/// workgroup that ends by itself, so a runaway loop (garbage inputs) ends
/// before the driver kills the context.
const CS_TRIP_MAX: u64 = 1 << 22;
/// Compute loop diagnostics (`abi::PC_DIAG`): the first invocation of a
/// dispatch that reaches this many dispatch-loop trips writes a record.
const CS_DIAG_TRIPS: u32 = 1 << 16;
/// SGPRs a loop diagnostic record holds (s0..).
const CS_DIAG_SGPRS: usize = 104;
const MESH_TRIP_MIN: u64 = 1 << 16;
const MESH_TRIP_MAX: u64 = 1 << 30;

thread_local! {
    static MESH_TRIP_OVERRIDE: std::cell::Cell<Option<(u64, u64, u64)>> =
        const { std::cell::Cell::new(None) };
    static CS_TRIP_OVERRIDE: std::cell::Cell<Option<u64>> = const { std::cell::Cell::new(None) };
}

/// Diagnostic hook: runs `f` with the compute dispatch-loop bound set to
/// `max` iterations per invocation instead of [`CS_TRIP_MAX`], on this thread
/// only. Lets an offline timing run tell a loop that ends by itself (time
/// independent of the bound) from one that runs to the bound (time
/// proportional to it) without ever risking a watchdog-length dispatch.
#[doc(hidden)]
pub fn with_cs_trip_bound<T>(max: u64, f: impl FnOnce() -> T) -> T {
    let old = CS_TRIP_OVERRIDE.with(|c| c.replace(Some(max)));
    let r = f();
    CS_TRIP_OVERRIDE.with(|c| c.set(old));
    r
}

/// Test hook: runs `f` with the mesh dispatch-loop bound set to
/// (budget, min, max) instead of the defaults, on this thread only. Lets a
/// GPU test end a runaway loop after a few iterations, far from any watchdog.
#[doc(hidden)]
pub fn with_mesh_trip_bounds<T>(budget: u64, min: u64, max: u64, f: impl FnOnce() -> T) -> T {
    let old = MESH_TRIP_OVERRIDE.with(|c| c.replace(Some((budget, min, max))));
    let r = f();
    MESH_TRIP_OVERRIDE.with(|c| c.set(old));
    r
}
/// Dispatch pc of an invocation waiting at a phase barrier.
const PHASE: u32 = u32::MAX - 1;

struct Ty {
    bool_: Word,
    u32: Word,
    i32: Word,
    f32: Word,
    u64: Word,
    v2f32: Word,
    v2u32: Word,
    v4f32: Word,
    v4u32: Word,
    ptr_fn_u32: Word,
    ptr_psb_u32: Word,
    ptr_wg_u32: Word,
    ptr_pc_u32: Word,
    ptr_pc_u64: Word,
    ptr_in_u32: Word,
    ptr_in_v3u32: Word,
    v3u32: Word,
    img_sampled: Word,
    img_storage: Word,
    img_u32: Word,
    sampler: Word,
    sampled_img: Word,
    ptr_img_u32_texel: Word,
}

/// One typed or sub-dword MUBUF/MTBUF access (`abi::MubufShape`): `base`
/// already includes `index * stride`.
struct Mb {
    shape: abi::MubufShape,
    w3: Word,
    ifmt: Option<u8>,
    vd: u32,
    count: u32,
    base: Word,
    off: Word,
    index: Word,
    stride: Word,
    num: Word,
    oob: Word,
    act: Word,
    /// Active and inside the access's root-descriptor bound
    /// (`resources::RootBound`; `act` when unbounded): what the typed
    /// helpers test, so an access past the bound reads 0 / is dropped while
    /// the destination VGPRs of active lanes are still written.
    hact: Word,
}

#[derive(Clone, Copy)]
enum RegSlot {
    S(usize),
    Scc,
    V(usize, usize),
}

struct E<'a> {
    b: Builder,
    fe: &'a Frontend<'a>,
    wave64: bool,
    t: Ty,
    glsl: Word,
    consts: HashMap<(Word, u64), Word>,
    s: Vec<Word>,
    scc: Word,
    v: [Vec<Word>; 2],
    pc: Word,
    pc_block: Word,
    /// Dispatch-loop trip counter and bound (0 = none), shared by structured loops.
    trip_var: Word,
    trip_lim: Word,
    /// Loop-diagnostic record address (u64; 0 = off).
    diag_da: Word,
    lds: Word,
    /// Allocated LDS bytes (may be 0): accesses at or past it read 0 and
    /// drop writes, as on RDNA2.
    lds_limit: u32,
    imgs: [Word; 3],
    samplers_var: Word,
    sid: Word,
    lane: Word,
    h: usize,
    user: Vec<Word>,
    window: Word,
    uses: HashMap<usize, Vec<ResourceUse>>,
    window_fetch: HashSet<usize>,
    /// Compute (ABI 4): table fetches whose base is a sampler table / the
    /// bindless sampler heap; they read the sampler window.
    sampler_fetch: HashSet<usize>,
    samplers: Vec<SamplerDesc>,
    cur: u32,
    cur_label: Word,
    /// `active()` per half, for (block label, EXEC write generation): EXEC
    /// only changes through `wr_s`, so within one block each half's lane bit
    /// is computed once instead of per predicated write (wave64 alternates
    /// halves per instruction).
    active_cache: [Option<(Word, u32, Word)>; 2],
    exec_gen: u32,
    /// `sid + 32` (the high half's lane index), computed in the entry block.
    lane_hi: Word,
    /// Register-file halves materialised per invocation (wave64 compute: 2).
    halves: usize,
    /// wave64 code run one lane per invocation (graphics): the high half of
    /// every lane mask is zero, EXEC_HI/VCC_HI read as 0.
    narrow: bool,
    opts: EmitOptions,
    gfx: Option<gfx::Gfx>,
    img_vars: HashMap<(abi::ImageKind, Option<vkd3d::Descriptor>), (Word, Word)>,
    /// Non-2D compute image arrays (dim, arrayed, storage) -> (variable, image type).
    /// Non-2D compute image arrays aliasing set 0 bindings 0/1/2 (mode 0 sampled, 1 storage float, 2 storage r32ui).
    dim_imgs: HashMap<(u32, u32, u8), (Word, Word)>,
    vkd3d: Option<vkd3d::Lowering<'a>>,
    root_pc: Word,
    hybrid: bool,
    hybrid_samplers: Vec<Word>,
    sampler_window: Word,
    mirror_bytes: [Word; 2],
    /// Compute (ABI 6): byte size of the table window (`PC_TABLE_BYTES`),
    /// bounding table-window descriptor fetches (0 = no bound).
    table_bytes: Option<Word>,
    /// Compute (ABI 9): byte sizes of 2-dword root descriptors (`PC_ROOT_SIZES`),
    /// indexed by `user_sgpr / 2` (0 = not loaded / unknown).
    root_sizes: [Word; abi::ROOT_SIZE_SLOTS],
    relocations: Vec<(Word, vkd3d::Descriptor)>,
    vkd3d_buffers: HashMap<vkd3d::Descriptor, Word>,
    sampler_heap_var: Word,
    /// Mesh stage: SubgroupId (the console wave index), WorkgroupId, and the
    /// `s_barrier`s inside regions some waves skip (dropped; see emit_impl).
    mesh_sgid: Word,
    mesh_wg: Word,
    skip_barriers: HashSet<u32>,
    /// Dispatch phase being emitted: it resumes after the barrier at
    /// (block, instruction) `phase_start` and ends at `phase_end`.
    phase_start: Option<(usize, usize)>,
    phase_end: Option<(usize, usize)>,
    /// Byte offset of instruction offset 0 within the embedded code image.
    code_pc0: u32,
    /// Code image for code-relative loads (`s_getpc_b64` programs):
    /// (Private u32 array variables, pointer-to-element type, image bytes,
    /// first embedded byte, see [`code_table_floor`]).
    code_table: Option<(Vec<Word>, Word, u64, u64)>,
    /// `abi::buf_format_word` for every 7-bit V# `FORMAT` (Private u32[128],
    /// pointer-to-element type): run-time formats of `buffer_*_format_*`.
    fmt_table: Option<(Word, Word)>,
    /// Typed MUBUF helper functions (load, store), once used.
    mb_fn: [Option<(Word, Word)>; 2],
    va_table: Word,
    va_debug: Word,
    va_fn: Option<Word>,
    title_accesses: HashSet<usize>,
    /// Outlined guarded PSB load/store & V# range helpers (eliminates per-access
    /// CFG blocks and code-table check duplication inside `main`).
    psb_ld_fn: Option<Word>,
    psb_st_fn: Option<Word>,
    vs_range_fn: Option<Word>,
    in_vs_range_helper: bool,
    /// Per-basic-block register value cache + deferred EXEC-mask OpSelect +
    /// intra-block OpBitcast cancellation + constant reverse maps.
    reg_map: HashMap<Word, RegSlot>,
    reg_cache_on: bool,
    s_val: Vec<Option<Word>>,
    s_dirty: Vec<bool>,
    scc_val: Option<Word>,
    scc_dirty: bool,
    v_cur: [Vec<Option<Word>>; 2],
    v_orig: [Vec<Option<Word>>; 2],
    v_pred: [Vec<bool>; 2],
    v_dirty: [Vec<bool>; 2],
    v_pred_en: [Option<Word>; 2],
    bc_u2f: HashMap<Word, Word>,
    bc_f2u: HashMap<Word, Word>,
    u32_consts: HashMap<Word, u32>,
    f32_consts: HashMap<Word, u32>,
    /// Diagnostic address detector (`VISPOT_ADDR_CHECK=1`, off by default):
    /// `Private` `u64` control-block BDA, `Private` `u32` current-instruction
    /// byte offset (for typed MUBUF helpers), helper function id, and shader id.
    ac_tbl_var: Word,
    ac_off_var: Word,
    ac_fn: Option<Word>,
    in_mb_helper: bool,
    shader_id: u64,
}

/// Words per code-image constant array (SPIR-V instructions hold < 65,536 words).
const CODE_CHUNK_WORDS: usize = 60_000;

/// Byte offset in the code image from which a `s_getpc_b64` program can read
/// its embedded constants: the lowest `pc + literal` of the
/// `s_getpc_b64 s[n:n+1]` ... `s_add_u32 sn, sn, literal` pairs, when every
/// `s_getpc_b64` has one (no branch, and nothing reading or writing the pair
/// in between); 0 (the whole image) otherwise.
///
/// The image is per-invocation `Private` memory: NVIDIA backs it with local
/// memory sized for every resident thread, allocated at pipeline creation and
/// never returned. Embedding a title compute shader's whole 83,072-byte image
/// (its tables are the last 328 bytes) took 2.47 GiB of VRAM outside
/// `VK_EXT_memory_budget` heap usage (story-loading 12.24).
pub fn code_table_floor(fe: &Frontend<'_>) -> u64 {
    let len = 4 * (fe.accc.code_section.len() as u64 / 4);
    let touches = |o: &Operand, r: u8| match o.as_sgpr_range() {
        Some((i, n)) => i < r + 2 && r < i + n,
        None => false,
    };
    let mut floor = u64::MAX;
    for (k, i) in fe.insts.iter().enumerate() {
        if i.name != "s_getpc_b64" {
            continue;
        }
        let Some((r, 2)) = i.dst.first().and_then(|d| d.as_sgpr_range()) else {
            return 0;
        };
        let pc = fe.accc.program_start as u64 + i.offset as u64 + 4;
        let mut target = None;
        for n in fe.insts.iter().skip(k + 1).take(16) {
            if n.name == "s_add_u32"
                && n.dst == [Operand::sgpr(r)]
                && n.src.first() == Some(&Operand::sgpr(r))
            {
                target = match n.src.get(1) {
                    Some(&Operand::Literal(v)) => Some(pc + v as u64),
                    Some(&Operand::Int(v)) if v >= 0 => Some(pc + v as u64),
                    _ => None,
                };
                break;
            }
            let flow = n.name.starts_with("s_branch")
                || n.name.starts_with("s_cbranch")
                || n.name.starts_with("s_setpc")
                || n.name.starts_with("s_swappc")
                || n.name == "s_endpgm";
            if flow || n.src.iter().chain(&n.dst).any(|o| touches(o, r)) {
                return 0;
            }
        }
        match target {
            Some(t) if t + 4 <= len => floor = floor.min(t & !3),
            _ => return 0,
        }
    }
    if floor == u64::MAX { 0 } else { floor }
}

/// SPIR-V cache key suffix for programs that embed a code image (the
/// embedded range changed without an [`crate::cache::EMITTER_REVISION`] bump,
/// which would make every cached module and stored pipeline cold).
pub fn code_table_key_tag(fe: &Frontend<'_>) -> &'static str {
    if fe.insts.iter().any(|i| i.name == "s_getpc_b64") {
        "-ct1"
    } else {
        ""
    }
}

/// Workgroup barriers that become dispatch phase boundaries (see the
/// dispatch loops in `emit_impl`), in program order. From the current phase
/// start (initially the entry), the next boundary is the first kept
/// `s_barrier` (not in `skip`) of a block B that
/// - is on no cycle (every path runs it at most once), and
/// - is the only kept-barrier block reachable from the phase start without
///   passing through B.
///
/// So every path from the phase start either runs that barrier or never runs
/// another barrier (e.g. an early exit around it). An invocation on such a
/// path finishes (or exits) inside the phase loop and still reaches the
/// function-level barrier between the loops, like a hardware wave that has
/// ended and no longer counts. Several barriers in one block follow each
/// other. Barriers this leaves (in loops, or in branches that rejoin before
/// another barrier) are not in uniform control flow; see `mesh_plan`.
fn phase_barriers(
    cfg: &crate::cfg::Cfg,
    insts: &[Instruction],
    skip: &HashSet<u32>,
) -> Vec<(usize, usize)> {
    let n = cfg.blocks.len();
    if n == 0 {
        return vec![];
    }
    let kept = |b: usize| -> Vec<usize> {
        let blk = &cfg.blocks[b];
        (blk.first..=blk.last)
            .filter(|&k| insts[k].name == "s_barrier" && !skip.contains(&insts[k].offset))
            .collect()
    };
    let barrier_block: Vec<bool> = (0..n).map(|b| !kept(b).is_empty()).collect();
    // A block on a cycle reaches itself through its successors.
    let cyclic = |b: usize| {
        cfg.blocks[b]
            .succs
            .iter()
            .any(|&(sx, _)| phase_blocks(cfg, sx, None).contains(&b))
    };
    let mut out = vec![];
    let (mut s, mut after) = (0usize, None::<usize>);
    loop {
        if cyclic(s) {
            break;
        }
        // Barriers still ahead in the start block: straight-line code.
        if let Some(&k) = kept(s).iter().find(|&&k| after.is_none_or(|a| k > a)) {
            out.push((s, k));
            after = Some(k);
            continue;
        }
        let next = phase_blocks(cfg, s, None).into_iter().find(|&bb| {
            bb != s
                && barrier_block[bb]
                && !cyclic(bb)
                && phase_blocks(cfg, s, Some(bb))
                    .into_iter()
                    .all(|x| x == bb || x == s || !barrier_block[x])
        });
        let Some(bb) = next else { break };
        let k = kept(bb)[0];
        out.push((bb, k));
        (s, after) = (bb, Some(k));
    }
    out
}

/// Mesh barrier placement: (dropped, phase boundaries, residual offsets).
/// Residual barriers are reachable, kept, and not phase boundaries.
fn mesh_plan(
    cfg: &crate::cfg::Cfg,
    insts: &[Instruction],
) -> (HashSet<u32>, Vec<(usize, usize)>, Vec<u32>) {
    let skip = execz_skipped_barriers(insts);
    let phases = phase_barriers(cfg, insts, &skip);
    let reach = if cfg.blocks.is_empty() {
        vec![]
    } else {
        phase_blocks(cfg, 0, None)
    };
    let mut residual = vec![];
    for b in reach {
        let blk = &cfg.blocks[b];
        for (k, i) in insts.iter().enumerate().take(blk.last + 1).skip(blk.first) {
            if i.name == "s_barrier" && !skip.contains(&i.offset) && !phases.contains(&(b, k)) {
                residual.push(i.offset);
            }
        }
    }
    residual.sort_unstable();
    (skip, phases, residual)
}

/// `s_barrier`s between a forward `s_cbranch_execz` and its target: only the
/// waves with live lanes there run them (mesh: dropped, see `emit_impl`).
fn execz_skipped_barriers(insts: &[Instruction]) -> HashSet<u32> {
    let mut out = HashSet::new();
    for b in insts.iter().filter(|i| i.name == "s_cbranch_execz") {
        if let Some(t) = b.branch_target().filter(|&t| t > b.offset) {
            out.extend(
                insts
                    .iter()
                    .filter(|i| i.name == "s_barrier" && i.offset > b.offset && i.offset < t)
                    .map(|i| i.offset),
            );
        }
    }
    out
}

/// How the mesh emitter places each `s_barrier` of a program (byte offsets).
#[derive(Debug, Default, Clone, PartialEq, Eq)]
pub struct MeshBarrierPlan {
    /// Whole-group barriers run between dispatch phases (uniform control flow).
    pub phase: Vec<u32>,
    /// Barriers only waves with live lanes reach (dropped).
    pub dropped: Vec<u32>,
    /// Barriers left inside a dispatch loop (not in uniform control flow).
    pub residual: Vec<u32>,
}

/// The barrier placement `emit` uses for a mesh program.
pub fn mesh_barrier_plan(fe: &Frontend) -> MeshBarrierPlan {
    let (skip, phases, residual) = mesh_plan(&fe.cfg, &fe.insts);
    let mut dropped: Vec<u32> = skip.into_iter().collect();
    dropped.sort_unstable();
    MeshBarrierPlan {
        phase: phases.iter().map(|&(_, k)| fe.insts[k].offset).collect(),
        dropped,
        residual,
    }
}

/// Blocks a dispatch phase can run: reachable from `start` without leaving
/// through `end` (the block holding the closing barrier, included).
fn phase_blocks(cfg: &crate::cfg::Cfg, start: usize, end: Option<usize>) -> Vec<usize> {
    let mut seen = vec![false; cfg.blocks.len()];
    let mut stack = vec![start];
    seen[start] = true;
    while let Some(b) = stack.pop() {
        if Some(b) == end {
            continue;
        }
        for &(s, _) in &cfg.blocks[b].succs {
            if !seen[s] {
                seen[s] = true;
                stack.push(s);
            }
        }
    }
    (0..cfg.blocks.len()).filter(|&b| seen[b]).collect()
}

/// Keep the register cache live across the blocks of a planned chain.
const CHAIN_REGS: bool = true;
/// Plan natural loops as structured SPIR-V loops inside a case.
pub(crate) fn flat_vertex_loops(stage: crate::translator::Stage) -> bool {
    static ENABLED: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    stage == crate::translator::Stage::Vertex
        && *ENABLED.get_or_init(|| std::env::var("VISPOT_VS_FLAT_LOOPS").as_deref() == Ok("1"))
}

/// Branch targets of the constructs enclosing a planned sequence.
#[derive(Clone, Copy, Default)]
struct SeqLabels {
    stop: Option<Word>,
    brk: Option<Word>,
    cont: Option<Word>,
}

fn unsup<T>(i: &Instruction, what: &str) -> R<T> {
    Err(EmitError::Unsupported {
        offset: i.offset,
        what: format!("{what}: {}", i.to_llvm()),
    })
}

impl<'a> E<'a> {
    // ---------------------------------------------------------------- basics
    fn op(&mut self, op: Op, ty: Word, args: &[Word]) -> R<Word> {
        if op == Op::UConvert
            && ty == self.t.u64
            && args.len() == 1
            && let Some(&v) = self.u32_consts.get(&args[0])
        {
            return Ok(self.c(self.t.u64, v as u64));
        }
        let id = self.b.id();
        let inst = SInst::new(
            op,
            Some(ty),
            Some(id),
            args.iter().map(|&a| SOp::IdRef(a)).collect(),
        );
        self.b
            .insert_into_block(InsertPoint::End, inst)
            .map_err(berr)?;
        Ok(id)
    }

    fn c(&mut self, ty: Word, v: u64) -> Word {
        if let Some(&id) = self.consts.get(&(ty, v)) {
            return id;
        }
        let id = if ty == self.t.u64 {
            self.b.constant_bit64(ty, v)
        } else {
            self.b.constant_bit32(ty, v as u32)
        };
        self.consts.insert((ty, v), id);
        if ty == self.t.u32 {
            self.u32_consts.insert(id, v as u32);
        } else if ty == self.t.f32 {
            self.f32_consts.insert(id, v as u32);
        }
        id
    }

    fn u(&mut self, v: u32) -> Word {
        self.c(self.t.u32, v as u64)
    }

    fn fc(&mut self, v: f32) -> Word {
        self.c(self.t.f32, v.to_bits() as u64)
    }

    fn bool_c(&mut self, v: bool) -> Word {
        if let Some(&id) = self.consts.get(&(self.t.bool_, v as u64)) {
            return id;
        }
        let id = if v {
            self.b.constant_true(self.t.bool_)
        } else {
            self.b.constant_false(self.t.bool_)
        };
        self.consts.insert((self.t.bool_, v as u64), id);
        id
    }

    fn raw_ld(&mut self, var: Word) -> R<Word> {
        self.b
            .load(self.t.u32, None, var, None, vec![])
            .map_err(berr)
    }

    fn raw_st(&mut self, var: Word, val: Word) -> R<()> {
        self.b.store(var, val, None, vec![]).map_err(berr)
    }

    fn ld(&mut self, var: Word) -> R<Word> {
        if self.reg_cache_on
            && let Some(&slot) = self.reg_map.get(&var)
        {
            match slot {
                RegSlot::S(i) => {
                    if let Some(w) = self.s_val[i] {
                        return Ok(w);
                    }
                    let w = self.raw_ld(var)?;
                    self.s_val[i] = Some(w);
                    return Ok(w);
                }
                RegSlot::Scc => {
                    if let Some(w) = self.scc_val {
                        return Ok(w);
                    }
                    let w = self.raw_ld(var)?;
                    self.scc_val = Some(w);
                    return Ok(w);
                }
                RegSlot::V(h, i) => {
                    if let Some(w) = self.v_cur[h][i] {
                        return Ok(w);
                    }
                    let w = self.raw_ld(var)?;
                    self.v_cur[h][i] = Some(w);
                    return Ok(w);
                }
            }
        }
        self.raw_ld(var)
    }

    fn st(&mut self, var: Word, val: Word) -> R<()> {
        if self.reg_cache_on
            && let Some(&slot) = self.reg_map.get(&var)
        {
            match slot {
                RegSlot::S(i) => {
                    self.s_val[i] = Some(val);
                    self.s_dirty[i] = true;
                    return Ok(());
                }
                RegSlot::Scc => {
                    self.scc_val = Some(val);
                    self.scc_dirty = true;
                    return Ok(());
                }
                RegSlot::V(h, i) => {
                    self.v_cur[h][i] = Some(val);
                    self.v_orig[h][i] = None;
                    self.v_pred[h][i] = false;
                    self.v_dirty[h][i] = true;
                    return Ok(());
                }
            }
        }
        self.raw_st(var, val)
    }

    fn materialize_v(&mut self, h: usize, i: usize) -> R<()> {
        if !self.v_pred[h][i] {
            return Ok(());
        }
        let en = self.v_pred_en[h].expect("predicated VGPR without active mask");
        let orig = match self.v_orig[h][i] {
            Some(w) => w,
            None => self.raw_ld(self.v[h][i])?,
        };
        let cur = self.v_cur[h][i].expect("predicated VGPR without value");
        let sel = self.sel(self.t.u32, en, cur, orig)?;
        self.v_cur[h][i] = Some(sel);
        self.v_orig[h][i] = None;
        self.v_pred[h][i] = false;
        self.v_dirty[h][i] = true;
        Ok(())
    }

    fn materialize_half_v(&mut self, h: usize) -> R<()> {
        if self.v_pred_en[h].is_none() {
            return Ok(());
        }
        for i in 0..self.v_pred[h].len() {
            if self.v_pred[h][i] {
                self.materialize_v(h, i)?;
            }
        }
        self.v_pred_en[h] = None;
        Ok(())
    }

    fn materialize_all_v(&mut self) -> R<()> {
        if !self.reg_cache_on {
            return Ok(());
        }
        for h in 0..self.halves {
            self.materialize_half_v(h)?;
        }
        Ok(())
    }

    fn flush_regs(&mut self) -> R<()> {
        if !self.reg_cache_on {
            return Ok(());
        }
        self.materialize_all_v()?;
        for i in 0..self.s_dirty.len() {
            if self.s_dirty[i] {
                let v = self.s_val[i].unwrap();
                self.raw_st(self.s[i], v)?;
                self.s_dirty[i] = false;
            }
        }
        if self.scc_dirty {
            let v = self.scc_val.unwrap();
            self.raw_st(self.scc, v)?;
            self.scc_dirty = false;
        }
        for h in 0..self.halves {
            for i in 0..self.v_dirty[h].len() {
                if self.v_dirty[h][i] {
                    let v = self.v_cur[h][i].unwrap();
                    self.raw_st(self.v[h][i], v)?;
                    self.v_dirty[h][i] = false;
                }
            }
        }
        Ok(())
    }

    fn invalidate_regs(&mut self) {
        self.s_val.fill(None);
        self.s_dirty.fill(false);
        self.scc_val = None;
        self.scc_dirty = false;
        for h in 0..2 {
            self.v_cur[h].fill(None);
            self.v_orig[h].fill(None);
            self.v_pred[h].fill(false);
            self.v_dirty[h].fill(false);
            self.v_pred_en[h] = None;
        }
        self.bc_u2f.clear();
        self.bc_f2u.clear();
    }

    fn ext(&mut self, ty: Word, g: GLOp, args: &[Word]) -> R<Word> {
        self.b
            .ext_inst(
                ty,
                None,
                self.glsl,
                g as u32,
                args.iter().map(|&a| SOp::IdRef(a)),
            )
            .map_err(berr)
    }

    fn bc_f(&mut self, x: Word) -> R<Word> {
        if let Some(&bits) = self.u32_consts.get(&x) {
            return Ok(self.c(self.t.f32, bits as u64));
        }
        if self.reg_cache_on
            && let Some(&f) = self.bc_u2f.get(&x)
        {
            return Ok(f);
        }
        let f = self.op(Op::Bitcast, self.t.f32, &[x])?;
        if self.reg_cache_on {
            self.bc_u2f.insert(x, f);
            self.bc_f2u.insert(f, x);
        }
        Ok(f)
    }

    fn bc_u(&mut self, x: Word) -> R<Word> {
        if let Some(&bits) = self.f32_consts.get(&x) {
            return Ok(self.u(bits));
        }
        if self.reg_cache_on
            && let Some(&u) = self.bc_f2u.get(&x)
        {
            return Ok(u);
        }
        let u = self.op(Op::Bitcast, self.t.u32, &[x])?;
        if self.reg_cache_on {
            self.bc_f2u.insert(x, u);
            self.bc_u2f.insert(u, x);
        }
        Ok(u)
    }

    fn sel(&mut self, ty: Word, c: Word, a: Word, b: Word) -> R<Word> {
        if a == b {
            return Ok(a);
        }
        self.op(Op::Select, ty, &[c, a, b])
    }

    fn bin(&mut self, op: Op, a: Word, b: Word) -> R<Word> {
        // Exact integer constant folding and algebraic identities (never touch FP).
        let ca = self.u32_consts.get(&a).copied();
        let cb = self.u32_consts.get(&b).copied();
        match (op, ca, cb) {
            (Op::IAdd, Some(x), Some(y)) => return Ok(self.u(x.wrapping_add(y))),
            (Op::IAdd, Some(0), _) => return Ok(b),
            (Op::IAdd, _, Some(0)) => return Ok(a),
            (Op::ISub, Some(x), Some(y)) => return Ok(self.u(x.wrapping_sub(y))),
            (Op::ISub, _, Some(0)) => return Ok(a),
            (Op::IMul, Some(x), Some(y)) => return Ok(self.u(x.wrapping_mul(y))),
            (Op::IMul, Some(0), _) | (Op::IMul, _, Some(0)) => return Ok(self.u(0)),
            (Op::IMul, Some(1), _) => return Ok(b),
            (Op::IMul, _, Some(1)) => return Ok(a),
            (Op::BitwiseAnd, Some(x), Some(y)) => return Ok(self.u(x & y)),
            (Op::BitwiseAnd, Some(0), _) | (Op::BitwiseAnd, _, Some(0)) => return Ok(self.u(0)),
            (Op::BitwiseAnd, Some(u32::MAX), _) => return Ok(b),
            (Op::BitwiseAnd, _, Some(u32::MAX)) => return Ok(a),
            (Op::BitwiseOr, Some(x), Some(y)) => return Ok(self.u(x | y)),
            (Op::BitwiseOr, Some(0), _) => return Ok(b),
            (Op::BitwiseOr, _, Some(0)) => return Ok(a),
            (Op::BitwiseXor, Some(x), Some(y)) => return Ok(self.u(x ^ y)),
            (Op::BitwiseXor, Some(0), _) => return Ok(b),
            (Op::BitwiseXor, _, Some(0)) => return Ok(a),
            (Op::ShiftLeftLogical, Some(x), Some(y)) if y < 32 => return Ok(self.u(x << y)),
            (Op::ShiftLeftLogical, _, Some(0)) => return Ok(a),
            (Op::ShiftRightLogical, Some(x), Some(y)) if y < 32 => return Ok(self.u(x >> y)),
            (Op::ShiftRightLogical, _, Some(0)) => return Ok(a),
            (Op::IEqual, Some(x), Some(y)) => return Ok(self.bool_c(x == y)),
            (Op::INotEqual, Some(x), Some(y)) => return Ok(self.bool_c(x != y)),
            _ => {}
        }
        let ty = match op {
            Op::FAdd | Op::FSub | Op::FMul | Op::FDiv => self.t.f32,
            Op::IEqual
            | Op::INotEqual
            | Op::ULessThan
            | Op::ULessThanEqual
            | Op::UGreaterThan
            | Op::UGreaterThanEqual
            | Op::SLessThan
            | Op::SLessThanEqual
            | Op::SGreaterThan
            | Op::SGreaterThanEqual
            | Op::FOrdLessThan
            | Op::FOrdEqual
            | Op::FOrdGreaterThan
            | Op::FOrdLessThanEqual
            | Op::FOrdGreaterThanEqual
            | Op::FUnordNotEqual
            | Op::FUnordLessThan
            | Op::FUnordLessThanEqual
            | Op::FUnordGreaterThan
            | Op::FUnordGreaterThanEqual
            | Op::FUnordEqual
            | Op::FOrdNotEqual
            | Op::LogicalAnd
            | Op::LogicalOr
            | Op::LogicalNotEqual
            | Op::LogicalEqual => self.t.bool_,
            _ => self.t.u32,
        };
        let r = self.op(op, ty, &[a, b])?;
        if matches!(op, Op::FAdd | Op::FSub | Op::FMul) {
            self.b.decorate(r, Decoration::NoContraction, vec![]);
        }
        Ok(r)
    }

    fn not(&mut self, a: Word) -> R<Word> {
        self.op(Op::Not, self.t.u32, &[a])
    }

    fn lnot(&mut self, a: Word) -> R<Word> {
        self.op(Op::LogicalNot, self.t.bool_, &[a])
    }

    fn b2u(&mut self, c: Word) -> R<Word> {
        let (one, zero) = (self.u(1), self.u(0));
        self.sel(self.t.u32, c, one, zero)
    }

    fn nz(&mut self, x: Word) -> R<Word> {
        let z = self.u(0);
        self.bin(Op::INotEqual, x, z)
    }

    fn label(&mut self) -> Word {
        self.b.id()
    }

    fn block(&mut self, l: Word) -> R<()> {
        self.invalidate_regs();
        self.cur_label = l;
        self.b.begin_block(Some(l)).map(|_| ()).map_err(berr)
    }

    /// Structured `if (c) { body }` within the current block.
    fn if_then(&mut self, c: Word, body: impl FnOnce(&mut Self) -> R<()>) -> R<()> {
        self.flush_regs()?;
        let (t, m) = (self.label(), self.label());
        self.b
            .selection_merge(m, SelectionControl::NONE)
            .map_err(berr)?;
        self.b.branch_conditional(c, t, m, vec![]).map_err(berr)?;
        self.block(t)?;
        body(self)?;
        self.flush_regs()?;
        self.b.branch(m).map_err(berr)?;
        self.block(m)
    }

    /// `if (c) { value = body() } else { value = 0 }` returning u32 values.
    fn if_load(
        &mut self,
        c: Word,
        n: usize,
        body: impl FnOnce(&mut Self) -> R<Vec<Word>>,
    ) -> R<Vec<Word>> {
        let _ = n;
        self.flush_regs()?;
        let (t, m) = (self.label(), self.label());
        let start = self.cur_label();
        self.b
            .selection_merge(m, SelectionControl::NONE)
            .map_err(berr)?;
        self.b.branch_conditional(c, t, m, vec![]).map_err(berr)?;
        self.block(t)?;
        let vals = body(self)?;
        self.flush_regs()?;
        let end = self.cur_label();
        self.b.branch(m).map_err(berr)?;
        self.block(m)?;
        let zero = self.u(0);
        let mut out = vec![];
        for v in vals {
            let id = self.b.id();
            let inst = SInst::new(
                Op::Phi,
                Some(self.t.u32),
                Some(id),
                vec![
                    SOp::IdRef(v),
                    SOp::IdRef(end),
                    SOp::IdRef(zero),
                    SOp::IdRef(start),
                ],
            );
            self.b
                .insert_into_block(InsertPoint::End, inst)
                .map_err(berr)?;
            out.push(id);
        }
        Ok(out)
    }

    fn cur_label(&self) -> Word {
        self.cur_label
    }

    // ------------------------------------------------------------- registers
    fn rd_s(&mut self, idx: u8) -> R<Word> {
        if idx == sreg::NULL || self.narrow && (idx == sreg::EXEC_HI || idx == sreg::VCC_HI) {
            return Ok(self.u(0));
        }
        self.ld(self.s[idx as usize])
    }

    fn wr_s(&mut self, idx: u8, val: Word) -> R<()> {
        if idx == sreg::NULL || self.narrow && (idx == sreg::EXEC_HI || idx == sreg::VCC_HI) {
            return Ok(());
        }
        if idx == sreg::EXEC_LO || idx == sreg::EXEC_HI {
            self.materialize_all_v()?;
            self.exec_gen = self.exec_gen.wrapping_add(1);
        }
        self.st(self.s[idx as usize], val)
    }

    fn vvar(&self, idx: u32) -> Word {
        self.v[self.h][idx as usize]
    }

    fn rd_v(&mut self, idx: u32) -> R<Word> {
        self.ld(self.vvar(idx))
    }

    /// Lane's EXEC bit for the current half.
    fn active(&mut self) -> R<Word> {
        let key = (self.cur_label, self.exec_gen);
        if let Some((l, g, w)) = self.active_cache[self.h & 1]
            && (l, g) == key
        {
            return Ok(w);
        }
        let e = self.rd_s(sreg::EXEC_LO + self.h as u8)?;
        let w = self.lane_bit(e)?;
        self.active_cache[self.h & 1] = Some((key.0, key.1, w));
        Ok(w)
    }

    /// Bit `sid` of `mask` (the lane's bit within the current 32-lane half).
    fn lane_bit(&mut self, mask: Word) -> R<Word> {
        let sh = self.bin(Op::ShiftRightLogical, mask, self.sid)?;
        let one = self.u(1);
        let b = self.bin(Op::BitwiseAnd, sh, one)?;
        self.nz(b)
    }

    /// Reads a lane-mask operand (VCC, SGPR pair) as this lane's bool.
    fn rd_mask_bit(&mut self, o: &Operand) -> R<Word> {
        let Operand::Sreg { idx, .. } = *o else {
            let v = self.cval(o, 0, false)?;
            let mask = if self.h == 0 {
                v
            } else {
                self.cval(o, 1, false)?
            };
            return self.lane_bit(mask);
        };
        let m = self.rd_s(idx + self.h as u8)?;
        self.lane_bit(m)
    }

    fn wr_v_pred(&mut self, idx: u32, val: Word, en: Word) -> R<()> {
        if self.reg_cache_on {
            let h = self.h;
            let i = idx as usize;
            let is_cur_active = matches!(
                self.active_cache[h & 1],
                Some((l, g, aw)) if l == self.cur_label && g == self.exec_gen && aw == en
            );
            if is_cur_active {
                if self.v_pred_en[h].is_some_and(|prev| prev != en) {
                    self.materialize_half_v(h)?;
                }
                self.v_pred_en[h] = Some(en);
                if !self.v_pred[h][i] {
                    self.v_orig[h][i] = self.v_cur[h][i];
                    self.v_pred[h][i] = true;
                }
                self.v_cur[h][i] = Some(val);
                self.v_dirty[h][i] = true;
                return Ok(());
            }
            self.materialize_v(h, i)?;
        }
        let old = self.rd_v(idx)?;
        let v = self.sel(self.t.u32, en, val, old)?;
        self.st(self.vvar(idx), v)
    }

    /// Constant / register value of dword `k` of operand `o` (no modifiers).
    /// `f16` selects f16 bit patterns for inline float constants.
    fn cval(&mut self, o: &Operand, k: u8, f16: bool) -> R<Word> {
        Ok(match *o {
            Operand::Sreg { idx, .. } => self.rd_s(idx.wrapping_add(k))?,
            Operand::Vreg { idx, .. } => self.rd_v(idx as u32 + k as u32)?,
            Operand::Int(v) => {
                let x = v as i64 as u64;
                self.u(if k == 0 { x as u32 } else { (x >> 32) as u32 })
            }
            Operand::Float(f) => {
                if f16 {
                    self.u(if k == 0 {
                        f16_bits(f.value() as f32) as u32
                    } else {
                        0
                    })
                } else {
                    self.u(if k == 0 { f.f32_bits() } else { 0 })
                }
            }
            Operand::Literal(v) => self.u(if k == 0 { v } else { 0 }),
            Operand::Special(SpecialSrc::Scc) => self.ld(self.scc)?,
            Operand::Special(SpecialSrc::Execz) => {
                let e = self.exec_any()?;
                let z = self.lnot(e)?;
                self.b2u(z)?
            }
            Operand::Special(SpecialSrc::Vccz) => {
                let mut v = self.rd_s(sreg::VCC_LO)?;
                if self.wave64 {
                    let hi = self.rd_s(sreg::VCC_HI)?;
                    v = self.bin(Op::BitwiseOr, v, hi)?;
                }
                let z = self.u(0);
                let c = self.bin(Op::IEqual, v, z)?;
                self.b2u(c)?
            }
            Operand::Off => self.u(0),
            Operand::Special(s) => {
                return Err(EmitError::Unsupported {
                    offset: self.cur,
                    what: format!("special source {s:?}"),
                });
            }
        })
    }

    fn exec_any(&mut self) -> R<Word> {
        let mut e = self.rd_s(sreg::EXEC_LO)?;
        if self.wave64 {
            let hi = self.rd_s(sreg::EXEC_HI)?;
            e = self.bin(Op::BitwiseOr, e, hi)?;
        }
        self.nz(e)
    }

    // ------------------------------------------------------- source helpers
    /// Raw u32 of source `k`, applying DPP (src0) and SDWA source selection.
    fn src(&mut self, i: &Instruction, k: usize, dword: u8) -> R<Word> {
        let o = i.src[k];
        if let Extra::Valu { dpp: Some(d), .. } = i.extra
            && k == 0
        {
            return self.dpp_src(i, d);
        }
        let f16 = is_f16_op(i.name);
        let mut x = self.cval(&o, dword, f16)?;
        if let Extra::Valu { sdwa: Some(s), .. } = i.extra
            && k < 2
        {
            let sel = if k == 0 { s.src0_sel } else { s.src1_sel };
            x = self.sdwa_extract(x, sel, i.mods[k].sext)?;
        }
        Ok(x)
    }

    fn sdwa_extract(&mut self, x: Word, sel: u8, sext: bool) -> R<Word> {
        let (off, bits) = match sel {
            0..=3 => (8 * sel as u32, 8),
            4 | 5 => (16 * (sel as u32 - 4), 16),
            _ => return Ok(x),
        };
        let (o, w) = (self.u(off), self.u(bits));
        if sext {
            self.op(Op::BitFieldSExtract, self.t.u32, &[x, o, w])
        } else {
            self.op(Op::BitFieldUExtract, self.t.u32, &[x, o, w])
        }
    }

    /// f32 source with abs/neg.
    fn srcf(&mut self, i: &Instruction, k: usize) -> R<Word> {
        let x = self.src(i, k, 0)?;
        let f = self.bc_f(x)?;
        self.fmods(f, i.mods.get(k).copied().unwrap_or_default())
    }

    fn fmods(&mut self, mut f: Word, m: crate::isa::SrcMods) -> R<Word> {
        if m.abs {
            f = self.ext(self.t.f32, GLOp::FAbs, &[f])?;
        }
        if m.neg {
            f = self.op(Op::FNegate, self.t.f32, &[f])?;
        }
        Ok(f)
    }

    /// f16 (low or high half of `x`) as f32.
    fn h2f(&mut self, x: Word, hi: bool) -> R<Word> {
        let v = self.ext(self.t.v2f32, GLOp::UnpackHalf2x16, &[x])?;
        self.b
            .composite_extract(self.t.f32, None, v, [hi as u32])
            .map_err(berr)
    }

    /// f32 -> f16 bits (low 16 bits of the result).
    fn f2h(&mut self, f: Word) -> R<Word> {
        let z = self.fc(0.0);
        let v = self
            .b
            .composite_construct(self.t.v2f32, None, [f, z])
            .map_err(berr)?;
        self.ext(self.t.u32, GLOp::PackHalf2x16, &[v])
    }

    fn pack2h(&mut self, lo: Word, hi: Word) -> R<Word> {
        let v = self
            .b
            .composite_construct(self.t.v2f32, None, [lo, hi])
            .map_err(berr)?;
        self.ext(self.t.u32, GLOp::PackHalf2x16, &[v])
    }

    /// f32 -> f16 bits (low half) rounded toward zero, in integer
    /// arithmetic (a driver may fold an f16 round trip back to the f32
    /// value): truncate the mantissa; a finite value past the range gives
    /// 0x7bff; Inf/NaN keep their class; f16 denormals are kept.
    fn half_rtz(&mut self, x: Word) -> R<Word> {
        let u = self.t.u32;
        let bits = self.bc_u(x)?;
        let c16 = self.u(16);
        let sgn = self.bin(Op::ShiftRightLogical, bits, c16)?;
        let m8000 = self.u(0x8000);
        let sgn = self.bin(Op::BitwiseAnd, sgn, m8000)?;
        let (c23, cff, m7f) = (self.u(23), self.u(0xff), self.u(0x7f_ffff));
        let e = self.bin(Op::ShiftRightLogical, bits, c23)?;
        let e = self.bin(Op::BitwiseAnd, e, cff)?;
        let m = self.bin(Op::BitwiseAnd, bits, m7f)?;
        let c13 = self.u(13);
        let mh = self.bin(Op::ShiftRightLogical, m, c13)?;
        // Normal: (e - 112) << 10 | m >> 13, as a signed exponent.
        let ei = self.op(Op::Bitcast, self.t.i32, &[e])?;
        let c112 = {
            let c = self.u(112);
            self.op(Op::Bitcast, self.t.i32, &[c])?
        };
        let eh = self.op(Op::ISub, self.t.i32, &[ei, c112])?;
        let ehu = self.bc_u(eh)?;
        let c10 = self.u(10);
        let norm = self.bin(Op::ShiftLeftLogical, ehu, c10)?;
        let norm = self.bin(Op::BitwiseOr, norm, mh)?;
        // Denormal (eh in -10..=0): (m | 1 << 23) >> (14 - eh).
        let imp = self.u(0x80_0000);
        let full = self.bin(Op::BitwiseOr, m, imp)?;
        let c14 = {
            let c = self.u(14);
            self.op(Op::Bitcast, self.t.i32, &[c])?
        };
        let sh = self.op(Op::ISub, self.t.i32, &[c14, eh])?;
        let c31 = {
            let c = self.u(31);
            self.op(Op::Bitcast, self.t.i32, &[c])?
        };
        let sh = self.ext(self.t.i32, GLOp::SMin, &[sh, c31])?;
        let shu = self.bc_u(sh)?;
        let den = self.bin(Op::ShiftRightLogical, full, shu)?;
        let zero_i = {
            let c = self.u(0);
            self.op(Op::Bitcast, self.t.i32, &[c])?
        };
        let is_norm = self.op(Op::SGreaterThan, self.t.bool_, &[eh, zero_i])?;
        let c31i = {
            let c = self.u(31);
            self.op(Op::Bitcast, self.t.i32, &[c])?
        };
        let over = self.op(Op::SGreaterThanEqual, self.t.bool_, &[eh, c31i])?;
        let mut r = self.sel(u, is_norm, norm, den)?;
        let max = self.u(0x7bff);
        r = self.sel(u, over, max, r)?;
        // Inf / NaN (e == 255): 0x7c00, plus a quiet NaN payload.
        let special = self.bin(Op::IEqual, e, cff)?;
        let z = self.u(0);
        let is_nan = self.bin(Op::INotEqual, m, z)?;
        let q = self.u(0x7e00);
        let nanv = self.bin(Op::BitwiseOr, q, mh)?;
        let inf = self.u(0x7c00);
        let sp = self.sel(u, is_nan, nanv, inf)?;
        r = self.sel(u, special, sp, r)?;
        self.bin(Op::BitwiseOr, r, sgn)
    }

    /// Output modifier and clamp on an f32 value (before f16 rounding).
    fn f16_omod_clamp(&mut self, f: Word, omod: u8, clamp: bool) -> R<Word> {
        let mut f = f;
        if omod != 0 {
            let m = self.fc([1.0, 2.0, 4.0, 0.5][omod as usize]);
            f = self.bin(Op::FMul, f, m)?;
        }
        if clamp {
            let (z, o) = (self.fc(0.0), self.fc(1.0));
            f = self.ext(self.t.f32, GLOp::NClamp, &[f, z, o])?;
        }
        Ok(f)
    }

    fn fout(&mut self, i: &Instruction, f: Word) -> R<Word> {
        let (clamp, omod) = match i.extra {
            Extra::Valu { clamp, omod, .. } => (clamp, omod),
            _ => (false, 0),
        };
        let mut f = f;
        if omod != 0 {
            let m = self.fc([1.0, 2.0, 4.0, 0.5][omod as usize]);
            f = self.bin(Op::FMul, f, m)?;
        }
        if clamp {
            let (z, o) = (self.fc(0.0), self.fc(1.0));
            f = self.ext(self.t.f32, GLOp::NClamp, &[f, z, o])?;
        }
        self.bc_u(f)
    }

    // ------------------------------------------------------------ cross lane
    fn shuffle(&mut self, v: Word, lane: Word) -> R<Word> {
        let sc = self.u(spirv::Scope::Subgroup as u32);
        self.op(Op::GroupNonUniformShuffle, self.t.u32, &[sc, v, lane])
    }

    /// Thread-count dispatch (abi.rs ABI 10): clears from EXEC every lane
    /// whose global thread id (`group id * dims + thread id`) reaches
    /// `lim[d]` (`0` = unbounded) in any dimension `d`. `wbase` is the
    /// workgroup thread index of the wave's lane 0. Returns whether the
    /// whole wave is now inactive.
    fn mask_thread_limit(
        &mut self,
        lim: [Word; 3],
        wg: Word,
        wbase: Word,
        dims: [u32; 3],
    ) -> R<Word> {
        let u32t = self.t.u32;
        let zero = self.u(0);
        let mut execs = vec![];
        for h in 0..self.halves {
            let lane = if h == 0 { self.sid } else { self.lane_hi };
            let tid = self.bin(Op::IAdd, wbase, lane)?;
            let cx = self.u(dims[0]);
            let cy = self.u(dims[1]);
            let local = [
                self.bin(Op::UMod, tid, cx)?,
                {
                    let row = self.bin(Op::UDiv, tid, cx)?;
                    self.bin(Op::UMod, row, cy)?
                },
                {
                    let row = self.bin(Op::UDiv, tid, cx)?;
                    self.bin(Op::UDiv, row, cy)?
                },
            ];
            let mut inside = self.bool_c(true);
            for d in 0..3 {
                let g = self
                    .b
                    .composite_extract(u32t, None, wg, [d as u32])
                    .map_err(berr)?;
                let cd = self.u(dims[d]);
                let base = self.bin(Op::IMul, g, cd)?;
                let gid = self.bin(Op::IAdd, base, local[d])?;
                let below = self.bin(Op::ULessThan, gid, lim[d])?;
                let unbounded = self.bin(Op::IEqual, lim[d], zero)?;
                let ok = self.op(Op::LogicalOr, self.t.bool_, &[unbounded, below])?;
                inside = self.op(Op::LogicalAnd, self.t.bool_, &[inside, ok])?;
            }
            let mask = self.ballot(inside)?;
            let reg = if h == 0 { sreg::EXEC_LO } else { sreg::EXEC_HI };
            let old = self.ld(self.s[reg as usize])?;
            let new = self.bin(Op::BitwiseAnd, old, mask)?;
            self.st(self.s[reg as usize], new)?;
            execs.push(new);
        }
        let any = if execs.len() == 2 {
            self.bin(Op::BitwiseOr, execs[0], execs[1])?
        } else {
            execs[0]
        };
        self.bin(Op::IEqual, any, zero)
    }

    fn ballot(&mut self, c: Word) -> R<Word> {
        let sc = self.u(spirv::Scope::Subgroup as u32);
        let v = self.op(Op::GroupNonUniformBallot, self.t.v4u32, &[sc, c])?;
        self.b
            .composite_extract(self.t.u32, None, v, [0])
            .map_err(berr)
    }

    fn broadcast(&mut self, v: Word, lane: Word) -> R<Word> {
        let sc = self.u(spirv::Scope::Subgroup as u32);
        self.op(Op::GroupNonUniformBroadcast, self.t.u32, &[sc, v, lane])
    }

    /// Cross-lane read of VGPR `idx` from absolute wave lane `l` (uniform).
    fn read_lane(&mut self, idx: u32, l: Word) -> R<Word> {
        self.materialize_all_v()?;
        let m31 = self.u(31);
        let li = self.bin(Op::BitwiseAnd, l, m31)?;
        let lo = self.ld(self.v[0][idx as usize])?;
        let v = if self.halves == 2 {
            let hi = self.ld(self.v[1][idx as usize])?;
            let c32 = self.u(32);
            let up = self.bin(Op::UGreaterThanEqual, l, c32)?;
            self.sel(self.t.u32, up, hi, lo)?
        } else {
            lo
        };
        self.broadcast(v, li)
    }

    /// DPP16/DPP8 source fetch; returns the value (invalid sources yield 0
    /// with bound_ctrl, otherwise the write is suppressed in `dpp_write_en`).
    fn dpp_src(&mut self, i: &Instruction, d: Dpp) -> R<Word> {
        self.materialize_all_v()?;
        let Operand::Vreg { idx, .. } = i.src[0] else {
            return unsup(i, "DPP on non-VGPR");
        };
        let (src_lane, valid) = self.dpp_lane(d)?;
        let v = self.rd_v(idx as u32)?;
        let x = self.shuffle(v, src_lane)?;
        let zero = self.u(0);
        self.sel(self.t.u32, valid, x, zero)
    }

    /// (source lane within the 32-lane half, source valid?)
    fn dpp_lane(&mut self, d: Dpp) -> R<(Word, Word)> {
        let sid = self.sid;
        let t = self.bool_c(true);
        match d {
            Dpp::Dpp8 { sel, fi } => {
                let m7 = self.u(7);
                let inrow = self.bin(Op::BitwiseAnd, sid, m7)?;
                let mut s = self.u(0);
                for (k, &v) in sel.iter().enumerate() {
                    let kk = self.u(k as u32);
                    let is = self.bin(Op::IEqual, inrow, kk)?;
                    let vv = self.u(v as u32);
                    s = self.sel(self.t.u32, is, vv, s)?;
                }
                let not7 = self.u(!7);
                let base = self.bin(Op::BitwiseAnd, sid, not7)?;
                let lane = self.bin(Op::IAdd, base, s)?;
                let valid = if fi { t } else { self.src_lane_active(lane)? };
                Ok((lane, valid))
            }
            Dpp::Dpp16 { ctrl, fi, .. } => {
                let m15 = self.u(15);
                let r = self.bin(Op::BitwiseAnd, sid, m15)?;
                let not15 = self.u(!15);
                let base = self.bin(Op::BitwiseAnd, sid, not15)?;
                let (rl, inr) = match ctrl {
                    0x000..=0x0ff => {
                        let m3 = self.u(3);
                        let q = self.bin(Op::BitwiseAnd, r, m3)?;
                        let mut s = self.u(0);
                        for k in 0..4u32 {
                            let kk = self.u(k);
                            let is = self.bin(Op::IEqual, q, kk)?;
                            let vv = self.u((ctrl as u32 >> (2 * k)) & 3);
                            s = self.sel(self.t.u32, is, vv, s)?;
                        }
                        let not3 = self.u(!3);
                        let qb = self.bin(Op::BitwiseAnd, r, not3)?;
                        (self.bin(Op::IAdd, qb, s)?, t)
                    }
                    0x101..=0x10f | 0x111..=0x11f => {
                        let n = self.u(ctrl as u32 & 0xf);
                        let (src, ok) = if ctrl < 0x110 {
                            // row_shl: lane reads lane + n
                            let s = self.bin(Op::IAdd, r, n)?;
                            let c16 = self.u(16);
                            (s, self.bin(Op::ULessThan, s, c16)?)
                        } else {
                            let s = self.bin(Op::ISub, r, n)?;
                            (s, self.bin(Op::UGreaterThanEqual, r, n)?)
                        };
                        (self.bin(Op::BitwiseAnd, src, m15)?, ok)
                    }
                    0x121..=0x12f => {
                        let n = self.u(ctrl as u32 & 0xf);
                        let s = self.bin(Op::ISub, r, n)?;
                        (self.bin(Op::BitwiseAnd, s, m15)?, t)
                    }
                    0x140 => (self.bin(Op::ISub, m15, r)?, t),
                    0x141 => {
                        let m7 = self.u(7);
                        let x = self.bin(Op::BitwiseXor, r, m7)?;
                        (x, t)
                    }
                    0x150..=0x15f => (self.u(ctrl as u32 & 0xf), t),
                    0x160..=0x16f => {
                        let m = self.u(ctrl as u32 & 0xf);
                        (self.bin(Op::BitwiseXor, r, m)?, t)
                    }
                    _ => {
                        return Err(EmitError::Unsupported {
                            offset: self.cur,
                            what: format!("dpp_ctrl {ctrl:#x}"),
                        });
                    }
                };
                let lane = self.bin(Op::IAdd, base, rl)?;
                let valid = if fi {
                    inr
                } else {
                    let a = self.src_lane_active(lane)?;
                    self.bin(Op::LogicalAnd, inr, a)?
                };
                Ok((lane, valid))
            }
        }
    }

    fn src_lane_active(&mut self, lane: Word) -> R<Word> {
        let e = self.rd_s(sreg::EXEC_LO + self.h as u8)?;
        let sh = self.bin(Op::ShiftRightLogical, e, lane)?;
        let one = self.u(1);
        let b = self.bin(Op::BitwiseAnd, sh, one)?;
        self.nz(b)
    }

    /// Lane write enable: EXEC, DPP bound_ctrl/validity and row/bank masks.
    fn write_en(&mut self, i: &Instruction) -> R<Word> {
        let mut en = self.active()?;
        if let Extra::Valu { dpp: Some(d), .. } = i.extra {
            let (_, valid) = self.dpp_lane(d)?;
            if let Dpp::Dpp16 {
                row_mask,
                bank_mask,
                bound_ctrl,
                ..
            } = d
            {
                if !bound_ctrl {
                    en = self.bin(Op::LogicalAnd, en, valid)?;
                }
                let (c4, c3) = (self.u(4), self.u(3));
                let row = self.bin(Op::ShiftRightLogical, self.sid, c4)?;
                let row = if self.h == 1 {
                    let two = self.u(2);
                    self.bin(Op::IAdd, row, two)?
                } else {
                    row
                };
                let rm = self.u(row_mask as u32);
                let rb = self.bin(Op::ShiftRightLogical, rm, row)?;
                let one = self.u(1);
                let rb = self.bin(Op::BitwiseAnd, rb, one)?;
                let rb = self.nz(rb)?;
                // Bank k = lanes 4k..4k+3 of each row (ISA DPP_CTRL BANK_MASK).
                let two = self.u(2);
                let bank = self.bin(Op::ShiftRightLogical, self.sid, two)?;
                let bank = self.bin(Op::BitwiseAnd, bank, c3)?;
                let bm = self.u(bank_mask as u32);
                let bb = self.bin(Op::ShiftRightLogical, bm, bank)?;
                let bb = self.bin(Op::BitwiseAnd, bb, one)?;
                let bb = self.nz(bb)?;
                en = self.bin(Op::LogicalAnd, en, rb)?;
                en = self.bin(Op::LogicalAnd, en, bb)?;
            } else {
                // DPP8 with fi=0 and an inactive source lane disables the write.
                en = self.bin(Op::LogicalAnd, en, valid)?;
            }
        }
        Ok(en)
    }

    /// Writes VGPR result `val` to dword `k` of the destination, applying
    /// SDWA destination selection.
    fn wr_dst(&mut self, i: &Instruction, k: u32, val: Word, en: Word) -> R<()> {
        let Operand::Vreg { idx, .. } = i.dst[0] else {
            return unsup(i, "non-VGPR destination");
        };
        let idx = idx as u32 + k;
        let mut val = val;
        if let Extra::Valu { sdwa: Some(s), .. } = i.extra {
            let (off, bits) = match s.dst_sel {
                0..=3 => (8 * s.dst_sel as u32, 8),
                4 | 5 => (16 * (s.dst_sel as u32 - 4), 16),
                _ => (0, 32),
            };
            if bits < 32 {
                let old = self.rd_v(idx)?;
                let (o, w) = (self.u(off), self.u(bits));
                val = match s.dst_unused {
                    2 => self.op(Op::BitFieldInsert, self.t.u32, &[old, val, o, w])?,
                    1 => {
                        let z = self.u(0);
                        let x = self.op(Op::BitFieldSExtract, self.t.u32, &[val, z, w])?;
                        self.bin(Op::ShiftLeftLogical, x, o)?
                    }
                    _ => {
                        let z = self.u(0);
                        let x = self.op(Op::BitFieldUExtract, self.t.u32, &[val, z, w])?;
                        self.bin(Op::ShiftLeftLogical, x, o)?
                    }
                };
            }
        }
        self.wr_v_pred(idx, val, en)
    }

    // -------------------------------------------------------------- memory
    fn psb_load(&mut self, addr: Word) -> R<Word> {
        let Some((vars, elem, len, floor)) = self.code_table.clone() else {
            return self.psb_load_raw(addr);
        };
        // Code-relative address: read the embedded code image.
        let base = self.c(self.t.u64, crate::abi::CODE_VA_BASE);
        let rel = self.op(Op::ISub, self.t.u64, &[addr, base])?;
        // Anywhere in the 4 GiB code window: the image, or 0 past its end
        // (never memory: nothing is mapped there).
        let win = self.c(self.t.u64, 1 << 32);
        let near = self.op(Op::ULessThan, self.t.bool_, &[rel, win])?;
        self.if_else(
            near,
            |e| {
                let r = e.op(Op::UConvert, e.t.u32, &[rel])?;
                let lim = e.u(len.saturating_sub(3) as u32);
                let mut inside = e.bin(Op::ULessThan, r, lim)?;
                let last = e.u(len.saturating_sub(4) as u32);
                let mut r = e.ext(e.t.u32, GLOp::UMin, &[r, last])?;
                if floor > 0 {
                    // Only [floor, len) is embedded; below it reads 0.
                    let f = e.u(floor as u32);
                    let above = e.bin(Op::UGreaterThanEqual, r, f)?;
                    inside = e.bin(Op::LogicalAnd, inside, above)?;
                    let rf = e.ext(e.t.u32, GLOp::UMax, &[r, f])?;
                    r = e.bin(Op::ISub, rf, f)?;
                }
                let c2 = e.u(2);
                let k = e.bin(Op::ShiftRightLogical, r, c2)?;
                let w = e.code_word(&vars, elem, k)?;
                let z = e.u(0);
                e.sel(e.t.u32, inside, w, z)
            },
            |e| e.psb_load_raw(addr),
        )
    }

    /// Dword `k` of the chunked code image.
    fn code_word(&mut self, vars: &[Word], elem: Word, k: Word) -> R<Word> {
        if vars.len() == 1 {
            let p = self
                .b
                .access_chain(elem, None, vars[0], [k])
                .map_err(berr)?;
            return self.ld(p);
        }
        let ch = self.u(CODE_CHUNK_WORDS as u32);
        let lim = self.bin(Op::ULessThan, k, ch)?;
        let rest = self.bin(Op::ISub, k, ch)?;
        let v0 = vars[0];
        self.if_else(
            lim,
            |e| {
                let p = e.b.access_chain(elem, None, v0, [k]).map_err(berr)?;
                e.ld(p)
            },
            |e| e.code_word(&vars[1..], elem, rest),
        )
    }

    /// `if (c) { then() } else { els() }` -> u32 value.
    fn if_else(
        &mut self,
        c: Word,
        then: impl FnOnce(&mut Self) -> R<Word>,
        els: impl FnOnce(&mut Self) -> R<Word>,
    ) -> R<Word> {
        self.flush_regs()?;
        let (t, f, m) = (self.label(), self.label(), self.label());
        self.b
            .selection_merge(m, SelectionControl::NONE)
            .map_err(berr)?;
        self.b.branch_conditional(c, t, f, vec![]).map_err(berr)?;
        self.block(t)?;
        let a = then(self)?;
        self.flush_regs()?;
        let ta = self.cur_label();
        self.b.branch(m).map_err(berr)?;
        self.block(f)?;
        let b = els(self)?;
        self.flush_regs()?;
        let fb = self.cur_label();
        self.b.branch(m).map_err(berr)?;
        self.block(m)?;
        let id = self.b.id();
        let inst = SInst::new(
            Op::Phi,
            Some(self.t.u32),
            Some(id),
            vec![SOp::IdRef(a), SOp::IdRef(ta), SOp::IdRef(b), SOp::IdRef(fb)],
        );
        self.b
            .insert_into_block(InsertPoint::End, inst)
            .map_err(berr)?;
        Ok(id)
    }

    fn psb_load_unchecked(&mut self, addr: Word) -> R<Word> {
        let p = self.op(Op::ConvertUToPtr, self.t.ptr_psb_u32, &[addr])?;
        self.b
            .load(
                self.t.u32,
                None,
                p,
                Some(spirv::MemoryAccess::ALIGNED),
                vec![SOp::LiteralBit32(4)],
            )
            .map_err(berr)
    }

    fn psb_store_unchecked(&mut self, addr: Word, val: Word) -> R<()> {
        let p = self.op(Op::ConvertUToPtr, self.t.ptr_psb_u32, &[addr])?;
        self.b
            .store(
                p,
                val,
                Some(spirv::MemoryAccess::ALIGNED),
                vec![SOp::LiteralBit32(4)],
            )
            .map_err(berr)
    }

    fn emit_addr_check(&mut self, addr: Word, kind: u32) -> R<()> {
        if self.ac_tbl_var == 0 {
            return Ok(());
        }
        let fn_id = *self.ac_fn.get_or_insert_with(|| self.b.id());
        let inst_off = if self.in_mb_helper {
            self.ld(self.ac_off_var)?
        } else {
            self.u(self.cur)
        };
        let k = self.u(kind);
        let void = self.b.type_void();
        self.b
            .function_call(void, None, fn_id, [addr, inst_off, k])
            .map_err(berr)?;
        Ok(())
    }

    fn psb_load_raw(&mut self, addr: Word) -> R<Word> {
        self.emit_addr_check(addr, 0)?;
        self.psb_load_unchecked(addr)
    }

    fn psb_store(&mut self, addr: Word, val: Word) -> R<()> {
        self.emit_addr_check(addr, 1)?;
        self.psb_store_unchecked(addr, val)
    }

    fn psb_atomic_ptr(&mut self, addr: Word) -> R<Word> {
        self.emit_addr_check(addr, 2)?;
        self.op(Op::ConvertUToPtr, self.t.ptr_psb_u32, &[addr])
    }

    /// Emits the diagnostic address-check helper function (`VISPOT_ADDR_CHECK=1`),
    /// binary-searching the host's sorted `[lo, hi)` mapped-memory range table
    /// and recording out-of-range accesses before the memory op executes.
    fn emit_addr_check_function(&mut self) -> R<()> {
        let Some(fn_id) = self.ac_fn else {
            return Ok(());
        };
        let void = self.b.type_void();
        let u32t = self.t.u32;
        let u64t = self.t.u64;
        let boolt = self.t.bool_;
        let fty = self.b.type_function(void, [u64t, u32t, u32t]);
        self.b
            .begin_function(void, Some(fn_id), FunctionControl::DONT_INLINE, fty)
            .map_err(berr)?;
        let addr = self.b.function_parameter(u64t).map_err(berr)?;
        let inst_off = self.b.function_parameter(u32t).map_err(berr)?;
        let kind = self.b.function_parameter(u32t).map_err(berr)?;
        let entry = self.label();
        self.block(entry)?;

        // Function-scope locals MUST be declared at the start of the entry block.
        let p_fn_u32 = self.t.ptr_fn_u32;
        let p_fn_bool = self.b.type_pointer(None, StorageClass::Function, boolt);
        let lo_v = self
            .b
            .variable(p_fn_u32, None, StorageClass::Function, None);
        let hi_v = self
            .b
            .variable(p_fn_u32, None, StorageClass::Function, None);
        let found_v = self
            .b
            .variable(p_fn_bool, None, StorageClass::Function, None);

        let tbl = self
            .b
            .load(u64t, None, self.ac_tbl_var, None, vec![])
            .map_err(berr)?;
        let z64 = self.c(u64t, 0);
        let has_tbl = self.bin(Op::INotEqual, tbl, z64)?;
        self.if_then(has_tbl, |e| {
            let o8 = e.u(8);
            let a_off = e.add64(tbl, o8)?;
            let roff = e.psb_load_unchecked(a_off)?;
            let z = e.u(0);
            let has_off = e.bin(Op::INotEqual, roff, z)?;
            e.if_then(has_off, |e| {
                let slot_base = e.add64(tbl, roff)?;
                let n = e.psb_load_unchecked(slot_base)?;
                let z = e.u(0);
                let has_n = e.bin(Op::INotEqual, n, z)?;
                e.if_then(has_n, |e| {
                    let z0 = e.u(0);
                    let bf = e.bool_c(false);
                    e.st(lo_v, z0)?;
                    e.st(hi_v, n)?;
                    e.b.store(found_v, bf, None, vec![]).map_err(berr)?;
                    let hdr_sz = e.u(abi::ADDR_CHECK_TABLE_HDR_BYTES);
                    let base_r = e.add64(slot_base, hdr_sz)?;

                    let (hdr, body, cont, merge) = (e.label(), e.label(), e.label(), e.label());
                    e.b.branch(hdr).map_err(berr)?;
                    e.block(hdr)?;
                    let lo = e.ld(lo_v)?;
                    let hi = e.ld(hi_v)?;
                    let go = e.bin(Op::ULessThan, lo, hi)?;
                    e.b.loop_merge(merge, cont, LoopControl::NONE, vec![])
                        .map_err(berr)?;
                    e.b.branch_conditional(go, body, merge, vec![])
                        .map_err(berr)?;
                    e.block(body)?;
                    let sum = e.bin(Op::IAdd, lo, hi)?;
                    let one = e.u(1);
                    let mid = e.bin(Op::ShiftRightLogical, sum, one)?;
                    let mid64 = e.op(Op::UConvert, u64t, &[mid])?;
                    let c4 = e.c(u64t, 4);
                    let disp = e.op(Op::ShiftLeftLogical, u64t, &[mid64, c4])?;
                    let ent = e.op(Op::IAdd, u64t, &[base_r, disp])?;
                    let u4 = e.u(4);
                    let u8 = e.u(8);
                    let u12 = e.u(12);
                    let e4 = e.add64(ent, u4)?;
                    let e8 = e.add64(ent, u8)?;
                    let e12 = e.add64(ent, u12)?;
                    let lo0 = e.psb_load_unchecked(ent)?;
                    let lo1 = e.psb_load_unchecked(e4)?;
                    let hi0 = e.psb_load_unchecked(e8)?;
                    let hi1 = e.psb_load_unchecked(e12)?;
                    let r_lo = e.u64_of(lo0, lo1)?;
                    let r_hi = e.u64_of(hi0, hi1)?;
                    let below = e.bin(Op::ULessThan, addr, r_lo)?;
                    e.if_else(
                        below,
                        |e| {
                            e.st(hi_v, mid)?;
                            Ok(e.u(0))
                        },
                        |e| {
                            let four64 = e.c(u64t, 4);
                            let end = e.op(Op::IAdd, u64t, &[addr, four64])?;
                            let no_wrap = e.bin(Op::ULessThan, addr, end)?;
                            let in_hi = e.bin(Op::ULessThanEqual, end, r_hi)?;
                            let ok = e.bin(Op::LogicalAnd, no_wrap, in_hi)?;
                            e.if_else(
                                ok,
                                |e| {
                                    let bt = e.bool_c(true);
                                    e.b.store(found_v, bt, None, vec![]).map_err(berr)?;
                                    let h = e.ld(hi_v)?;
                                    e.st(lo_v, h)?;
                                    Ok(e.u(0))
                                },
                                |e| {
                                    let o1 = e.u(1);
                                    let next = e.bin(Op::IAdd, mid, o1)?;
                                    e.st(lo_v, next)?;
                                    Ok(e.u(0))
                                },
                            )
                        },
                    )?;
                    e.b.branch(cont).map_err(berr)?;
                    e.block(cont)?;
                    e.b.branch(hdr).map_err(berr)?;
                    e.block(merge)?;

                    let found = e.b.load(boolt, None, found_v, None, vec![]).map_err(berr)?;
                    let missed = e.op(Op::LogicalNot, boolt, &[found])?;
                    e.if_then(missed, |e| {
                        let o4 = e.u(4);
                        let a_cnt = e.add64(tbl, o4)?;
                        let p_cnt = e.op(Op::ConvertUToPtr, e.t.ptr_psb_u32, &[a_cnt])?;
                        let sc = e.u(spirv::Scope::Device as u32);
                        let sem = e.u(0);
                        let rel = e.u((spirv::MemorySemantics::RELEASE
                            | spirv::MemorySemantics::UNIFORM_MEMORY)
                            .bits());
                        let one = e.u(1);
                        let slot = e.op(Op::AtomicIAdd, u32t, &[p_cnt, sc, sem, one])?;
                        let maxh = e.u(abi::ADDR_CHECK_MAX_HITS);
                        let fits = e.bin(Op::ULessThan, slot, maxh)?;
                        e.if_then(fits, |e| {
                            let stride = e.u(abi::ADDR_CHECK_HIT_BYTES);
                            let hbase = e.u(abi::ADDR_CHECK_HITS_OFF);
                            let mul = e.bin(Op::IMul, slot, stride)?;
                            let hoff = e.bin(Op::IAdd, hbase, mul)?;
                            let haddr = e.add64(tbl, hoff)?;
                            let sh_lo = e.u(e.shader_id as u32);
                            let sh_hi = e.u((e.shader_id >> 32) as u32);
                            let a_lo = e.op(Op::UConvert, u32t, &[addr])?;
                            let c32 = e.c(u64t, 32);
                            let a_hi64 = e.op(Op::ShiftRightLogical, u64t, &[addr, c32])?;
                            let a_hi = e.op(Op::UConvert, u32t, &[a_hi64])?;
                            for (dw, val) in [
                                (0u32, sh_lo),
                                (1, sh_hi),
                                (2, inst_off),
                                (4, a_lo),
                                (5, a_hi),
                            ] {
                                let dwo = e.u(4 * dw);
                                let dst = e.add64(haddr, dwo)?;
                                e.psb_store_unchecked(dst, val)?;
                            }
                            let o1 = e.u(1);
                            let kp1 = e.bin(Op::IAdd, kind, o1)?;
                            let o12 = e.u(12);
                            let a_k = e.add64(haddr, o12)?;
                            let p_k = e.op(Op::ConvertUToPtr, e.t.ptr_psb_u32, &[a_k])?;
                            e.op(Op::AtomicExchange, u32t, &[p_k, sc, rel, kp1])?;
                            Ok(())
                        })?;
                        let p_flag = e.op(Op::ConvertUToPtr, e.t.ptr_psb_u32, &[tbl])?;
                        let one = e.u(1);
                        e.op(Op::AtomicExchange, u32t, &[p_flag, sc, rel, one])?;
                        Ok(())
                    })
                })
            })
        })?;
        self.b.ret().map_err(berr)?;
        self.b.end_function().map_err(berr)
    }

    fn u64_of(&mut self, lo: Word, hi: Word) -> R<Word> {
        let v = self
            .b
            .composite_construct(self.t.v2u32, None, [lo, hi])
            .map_err(berr)?;
        self.op(Op::Bitcast, self.t.u64, &[v])
    }

    fn psb_load_if(&mut self, cond: Word, addr: Word) -> R<Word> {
        if self.ac_tbl_var == 0 {
            let f = *self.psb_ld_fn.get_or_insert_with(|| self.b.id());
            return self
                .b
                .function_call(self.t.u32, None, f, [cond, addr])
                .map_err(berr);
        }
        Ok(self.if_load(cond, 1, |e| Ok(vec![e.psb_load(addr)?]))?[0])
    }

    fn psb_store_if(&mut self, cond: Word, addr: Word, val: Word) -> R<()> {
        if self.ac_tbl_var == 0 {
            let f = *self.psb_st_fn.get_or_insert_with(|| self.b.id());
            let void = self.b.type_void();
            self.b
                .function_call(void, None, f, [cond, addr, val])
                .map_err(berr)?;
            return Ok(());
        }
        self.if_then(cond, |e| e.psb_store(addr, val))
    }

    fn emit_mem_helpers(&mut self) -> R<()> {
        self.reg_cache_on = false;
        if let Some(f) = self.psb_ld_fn {
            let fty = self.b.type_function(self.t.u32, [self.t.bool_, self.t.u64]);
            self.b
                .begin_function(self.t.u32, Some(f), FunctionControl::NONE, fty)
                .map_err(berr)?;
            let cond = self.b.function_parameter(self.t.bool_).map_err(berr)?;
            let addr = self.b.function_parameter(self.t.u64).map_err(berr)?;
            let l = self.label();
            self.block(l)?;
            let v = self.if_load(cond, 1, |e| Ok(vec![e.psb_load(addr)?]))?[0];
            self.b.ret_value(v).map_err(berr)?;
            self.b.end_function().map_err(berr)?;
        }
        if let Some(f) = self.psb_st_fn {
            let void = self.b.type_void();
            let fty = self
                .b
                .type_function(void, [self.t.bool_, self.t.u64, self.t.u32]);
            self.b
                .begin_function(void, Some(f), FunctionControl::NONE, fty)
                .map_err(berr)?;
            let cond = self.b.function_parameter(self.t.bool_).map_err(berr)?;
            let addr = self.b.function_parameter(self.t.u64).map_err(berr)?;
            let val = self.b.function_parameter(self.t.u32).map_err(berr)?;
            let l = self.label();
            self.block(l)?;
            self.if_then(cond, |e| e.psb_store(addr, val))?;
            self.b.ret().map_err(berr)?;
            self.b.end_function().map_err(berr)?;
        }
        if let Some(f) = self.vs_range_fn {
            let fty = self.b.type_function(
                self.t.bool_,
                [self.t.u32, self.t.u32, self.t.u32, self.t.u32, self.t.u32],
            );
            self.b
                .begin_function(self.t.bool_, Some(f), FunctionControl::NONE, fty)
                .map_err(berr)?;
            let off = self.b.function_parameter(self.t.u32).map_err(berr)?;
            let index = self.b.function_parameter(self.t.u32).map_err(berr)?;
            let stride = self.b.function_parameter(self.t.u32).map_err(berr)?;
            let num = self.b.function_parameter(self.t.u32).map_err(berr)?;
            let oob = self.b.function_parameter(self.t.u32).map_err(berr)?;
            let l = self.label();
            self.block(l)?;
            self.in_vs_range_helper = true;
            let r = self.vs_in_range(off, index, stride, num, oob)?;
            self.in_vs_range_helper = false;
            self.b.ret_value(r).map_err(berr)?;
            self.b.end_function().map_err(berr)?;
        }
        Ok(())
    }

    fn add64(&mut self, a: Word, off32: Word) -> R<Word> {
        if self.u32_consts.get(&off32) == Some(&0) {
            return Ok(a);
        }
        let o = self.op(Op::UConvert, self.t.u64, &[off32])?;
        self.op(Op::IAdd, self.t.u64, &[a, o])
    }

    /// Root-descriptor bound of buffer access `k` (`resources::RootBound`,
    /// abi.rs ABI 8 / ABI 9): (byte size as u64, whether it is known, byte
    /// offset of the V# base from the root VA).
    fn root_limit(&mut self, k: usize) -> R<Option<(Word, Word, u32)>> {
        let Some(rb) = self.fe.resources.root_bound(k) else {
            return Ok(None);
        };
        match rb.source {
            crate::resources::RootSizeSource::UserWord => {
                let Some(&size) = self.user.get(rb.user_sgpr as usize + 2) else {
                    return Ok(None);
                };
                let all = self.u(u32::MAX);
                let known = self.bin(Op::INotEqual, size, all)?;
                let size64 = self.op(Op::UConvert, self.t.u64, &[size])?;
                Ok(Some((size64, known, rb.byte_offset)))
            }
            crate::resources::RootSizeSource::RootSizeSlot => {
                let size = self
                    .root_sizes
                    .get(rb.user_sgpr as usize / 2)
                    .copied()
                    .unwrap_or(0);
                if size == 0 {
                    return Ok(None);
                }
                let zero = self.u(0);
                let all = self.u(u32::MAX);
                let nz = self.bin(Op::INotEqual, size, zero)?;
                let not_all = self.bin(Op::INotEqual, size, all)?;
                let known = self.bin(Op::LogicalAnd, nz, not_all)?;
                let size64 = self.op(Op::UConvert, self.t.u64, &[size])?;
                Ok(Some((size64, known, rb.byte_offset)))
            }
        }
    }

    /// The `bytes` (u32) at `rel` (u64 bytes from the V# base) lie inside
    /// the root bound `lim` (always true when its size is unknown).
    fn root_ok(&mut self, lim: (Word, Word, u32), rel: Word, bytes: Word) -> R<Word> {
        let (size64, known, base) = lim;
        let u64t = self.t.u64;
        let b64 = self.op(Op::UConvert, u64t, &[bytes])?;
        let end = self.op(Op::IAdd, u64t, &[rel, b64])?;
        let c = self.c(u64t, base as u64);
        let end = self.op(Op::IAdd, u64t, &[end, c])?;
        let inside = self.bin(Op::ULessThanEqual, end, size64)?;
        let unknown = self.op(Op::LogicalNot, self.t.bool_, &[known])?;
        self.bin(Op::LogicalOr, unknown, inside)
    }

    /// V# fields from the 4 SGPRs at `base`: (base address, stride, num_records, oob_select).
    fn vsharp(&mut self, base: u8) -> R<(Word, Word, Word, Word)> {
        let w0 = self.rd_s(base)?;
        let w1 = self.rd_s(base + 1)?;
        let w2 = self.rd_s(base + 2)?;
        let w3 = self.rd_s(base + 3)?;
        let m16 = self.u(0xffff);
        let hi = self.bin(Op::BitwiseAnd, w1, m16)?;
        let a = self.u64_of(w0, hi)?;
        let (c16, c14) = (self.u(16), self.u(14));
        let stride = self.op(Op::BitFieldUExtract, self.t.u32, &[w1, c16, c14])?;
        let (c28, c2) = (self.u(28), self.u(2));
        let oob = self.op(Op::BitFieldUExtract, self.t.u32, &[w3, c28, c2])?;
        Ok((a, stride, w2, oob))
    }

    // ------------------------------------------------- typed / sub-dword MUBUF
    // GFX10: `buffer_*_format_*` convert per the V# word 3 FORMAT and
    // DST_SEL (run time), `tbuffer_*` per the instruction's format, and
    // `buffer_load_ubyte` ... `buffer_store_short_d16_hi` access one 8/16-bit
    // integer. The element sits at any byte address and is range-checked as
    // a whole (abi::MubufShape; the CPU interpreter is the reference).

    /// Element description: component widths and numeric format
    /// (`BUF_NUMS` index + 1; 0 = invalid format).
    /// The packed element word (`abi::buf_format_word`) of an access.
    fn mb_fword(&mut self, m: &Mb) -> R<Word> {
        Ok(match m.shape.format {
            abi::MubufFormat::Fixed(bits) => self.u(bits | 5 << 24), // Uint
            abi::MubufFormat::Instruction => {
                let w = m.ifmt.map_or(0, abi::buf_format_word);
                self.u(w)
            }
            abi::MubufFormat::Vsharp => {
                let Some((var, elem)) = self.fmt_table else {
                    return Err(EmitError::Builder("format table missing".into()));
                };
                let (c12, c7) = (self.u(12), self.u(7));
                let f = self.op(Op::BitFieldUExtract, self.t.u32, &[m.w3, c12, c7])?;
                let p = self.b.access_chain(elem, None, var, [f]).map_err(berr)?;
                self.ld(p)?
            }
        })
    }

    /// Component widths and numeric format (`BUF_NUMS` index + 1; 0 =
    /// invalid format) of a packed element word.
    fn mb_element(&mut self, word: Word) -> R<([Word; 4], Word)> {
        let mut wid = [0; 4];
        for (c, w) in wid.iter_mut().enumerate() {
            let (o, six) = (self.u(6 * c as u32), self.u(6));
            *w = self.op(Op::BitFieldUExtract, self.t.u32, &[word, o, six])?;
        }
        let (c24, c4) = (self.u(24), self.u(4));
        let kind = self.op(Op::BitFieldUExtract, self.t.u32, &[word, c24, c4])?;
        Ok((wid, kind))
    }

    /// Function ids of the typed load / store helpers (emitted after main
    /// by `emit_mb_functions`: one body per module, a call per access).
    fn mb_fns(&mut self, title: bool) -> (Word, Word) {
        if let Some(f) = self.mb_fn[title as usize] {
            return f;
        }
        let f = (self.b.id(), self.b.id());
        self.mb_fn[title as usize] = Some(f);
        f
    }

    /// Parameter types of the helpers: base u64, off, index, stride, num,
    /// oob, w3, element word, act (bool), then load: dst_sel flag; store:
    /// four 32-bit values and the component count.
    fn mb_fn_types(&mut self) -> (Word, Word, Vec<Word>, Vec<Word>) {
        let (u, b, u64t) = (self.t.u32, self.t.bool_, self.t.u64);
        let common = vec![u64t, u, u, u, u, u, u, u, b];
        let mut lp = common.clone();
        lp.push(u);
        let mut sp = common;
        sp.extend([u, u, u, u, u]);
        let void = self.b.type_void();
        let lt = self.b.type_function(self.t.v4u32, lp.clone());
        let st = self.b.type_function(void, sp.clone());
        (lt, st, lp, sp)
    }

    /// `kind == BUF_NUMS index + 1` of `n`.
    fn mb_is(&mut self, kind: Word, n: abi::BufNum) -> R<Word> {
        let k = [
            abi::BufNum::Unorm,
            abi::BufNum::Snorm,
            abi::BufNum::Uscaled,
            abi::BufNum::Sscaled,
            abi::BufNum::Uint,
            abi::BufNum::Sint,
            abi::BufNum::Float,
        ]
        .iter()
        .position(|&x| x == n)
        .unwrap() as u32
            + 1;
        let kc = self.u(k);
        self.bin(Op::IEqual, kind, kc)
    }

    /// Formats that read as floats (not Uint/Sint).
    fn mb_float(&mut self, kind: Word) -> R<Word> {
        let a = self.mb_is(kind, abi::BufNum::Uint)?;
        let b = self.mb_is(kind, abi::BufNum::Sint)?;
        let i = self.bin(Op::LogicalOr, a, b)?;
        self.op(Op::LogicalNot, self.t.bool_, &[i])
    }

    /// 1 / (2^w - 1) for the normalized widths (2, 8, 10, 11, 16; else 1).
    fn mb_rcp(&mut self, w: Word) -> R<Word> {
        let mut r = self.fc(1.0);
        for b in [2u32, 7, 8, 9, 10, 11, 15, 16] {
            let wc = self.u(b);
            let is = self.bin(Op::IEqual, w, wc)?;
            let v = self.fc(1.0 / ((1u64 << b) - 1) as f32);
            r = self.sel(self.t.f32, is, v, r)?;
        }
        Ok(r)
    }

    /// `abi::buf_load_convert` of the `w`-bit value `x`.
    fn mb_load_convert(&mut self, x: Word, w: Word, kind: Word) -> R<Word> {
        let (z, one) = (self.u(0), self.u(1));
        let xi = self.op(Op::Bitcast, self.t.i32, &[x])?;
        let sxi = self.op(Op::BitFieldSExtract, self.t.i32, &[xi, z, w])?;
        let sx = self.bc_u(sxi)?;
        let fu = self.op(Op::ConvertUToF, self.t.f32, &[x])?;
        let fs = self.op(Op::ConvertSToF, self.t.f32, &[sxi])?;
        let rcp = self.mb_rcp(w)?;
        let unorm = self.bin(Op::FMul, fu, rcp)?;
        let wm1 = self.bin(Op::ISub, w, one)?;
        let rcps = self.mb_rcp(wm1)?;
        let sn = self.bin(Op::FMul, fs, rcps)?;
        let m1 = self.fc(-1.0);
        let snorm = self.ext(self.t.f32, GLOp::NMax, &[sn, m1])?;
        // Small floats: f16 bit patterns (5-bit exponent, no sign).
        let (c16, c11, c4, c5) = (self.u(16), self.u(11), self.u(4), self.u(5));
        let is16 = self.bin(Op::IEqual, w, c16)?;
        let is11 = self.bin(Op::IEqual, w, c11)?;
        let s = self.sel(self.t.u32, is11, c4, c5)?;
        let s = self.sel(self.t.u32, is16, z, s)?;
        let h = self.bin(Op::ShiftLeftLogical, x, s)?;
        let hf = self.h2f(h, false)?;
        let hf = self.bc_u(hf)?;
        let c32 = self.u(32);
        let is32 = self.bin(Op::IEqual, w, c32)?;
        let float = self.sel(self.t.u32, is32, x, hf)?;
        let mut r = x;
        for (n, v) in [
            (abi::BufNum::Sint, sx),
            (abi::BufNum::Unorm, self.bc_u(unorm)?),
            (abi::BufNum::Snorm, self.bc_u(snorm)?),
            (abi::BufNum::Uscaled, self.bc_u(fu)?),
            (abi::BufNum::Sscaled, self.bc_u(fs)?),
            (abi::BufNum::Float, float),
        ] {
            let is = self.mb_is(kind, n)?;
            r = self.sel(self.t.u32, is, v, r)?;
        }
        Ok(r)
    }

    /// `abi::buf_store_convert` of the 32-bit value `v` to `w` bits.
    fn mb_store_convert(&mut self, v: Word, w: Word, kind: Word) -> R<Word> {
        let f = self.bc_f(v)?;
        let (z, one) = (self.u(0), self.u(1));
        let (f0, f1, fm1, half, mhalf) = (
            self.fc(0.0),
            self.fc(1.0),
            self.fc(-1.0),
            self.fc(0.5),
            self.fc(-0.5),
        );
        // 2^w - 1 and 2^(w-1) - 1 as floats (normalized widths < 32).
        let c31_ = self.u(31);
        let wm = self.ext(self.t.u32, GLOp::UMin, &[w, c31_])?;
        let p = self.bin(Op::ShiftLeftLogical, one, wm)?;
        let max = self.bin(Op::ISub, p, one)?;
        let maxf = self.op(Op::ConvertUToF, self.t.f32, &[max])?;
        let wm1 = self.bin(Op::ISub, wm, one)?;
        let ps = self.bin(Op::ShiftLeftLogical, one, wm1)?;
        let maxs = self.bin(Op::ISub, ps, one)?;
        let maxsf = self.op(Op::ConvertUToF, self.t.f32, &[maxs])?;
        let c = self.ext(self.t.f32, GLOp::NClamp, &[f, f0, f1])?;
        let x = self.bin(Op::FMul, c, maxf)?;
        let x = self.bin(Op::FAdd, x, half)?;
        let unorm = self.op(Op::ConvertFToU, self.t.u32, &[x])?;
        let c = self.ext(self.t.f32, GLOp::NClamp, &[f, fm1, f1])?;
        let x = self.bin(Op::FMul, c, maxsf)?;
        let neg = self.bin(Op::FOrdLessThan, x, f0)?;
        let r = self.sel(self.t.f32, neg, mhalf, half)?;
        let x = self.bin(Op::FAdd, x, r)?;
        let snorm = self.op(Op::ConvertFToS, self.t.i32, &[x])?;
        let snorm = self.bc_u(snorm)?;
        let uscaled = self.op(Op::ConvertFToU, self.t.u32, &[f])?;
        let sscaled = self.op(Op::ConvertFToS, self.t.i32, &[f])?;
        let sscaled = self.bc_u(sscaled)?;
        // Floats: 32 bits as is; 16 -> f16; 11/10 -> f16 >> 4/5 (negative -> 0).
        let h = self.f2h(f)?;
        let m16 = self.u(0xffff);
        let h = self.bin(Op::BitwiseAnd, h, m16)?;
        let pos = self.bin(Op::FUnordGreaterThan, f, f0)?;
        let hp = self.sel(self.t.u32, pos, h, z)?;
        let c15 = self.u(15);
        let sh = self.bin(Op::ISub, c15, wm)?;
        let sh = self.ext(self.t.u32, GLOp::UMin, &[sh, c15])?;
        let small = self.bin(Op::ShiftRightLogical, hp, sh)?;
        let (c32, c16b) = (self.u(32), self.u(16));
        let is32 = self.bin(Op::IEqual, w, c32)?;
        let is16 = self.bin(Op::IEqual, w, c16b)?;
        let fl = self.sel(self.t.u32, is16, h, small)?;
        let float = self.sel(self.t.u32, is32, v, fl)?;
        let mut r = v;
        for (n, x) in [
            (abi::BufNum::Unorm, unorm),
            (abi::BufNum::Snorm, snorm),
            (abi::BufNum::Uscaled, uscaled),
            (abi::BufNum::Sscaled, sscaled),
            (abi::BufNum::Float, float),
        ] {
            let is = self.mb_is(kind, n)?;
            r = self.sel(self.t.u32, is, x, r)?;
        }
        let mask = self.mb_mask(w)?;
        self.bin(Op::BitwiseAnd, r, mask)
    }

    /// Low `w` bits set (0..=32).
    fn mb_mask(&mut self, w: Word) -> R<Word> {
        let (z, c32, all) = (self.u(0), self.u(32), self.u(u32::MAX));
        let s = self.bin(Op::ISub, c32, w)?;
        let c31_ = self.u(31);
        let s31 = self.ext(self.t.u32, GLOp::UMin, &[s, c31_])?;
        let m = self.bin(Op::ShiftRightLogical, all, s31)?;
        let is0 = self.bin(Op::IEqual, w, z)?;
        self.sel(self.t.u32, is0, z, m)
    }

    /// Shared address part: (in range and active, aligned u64 address,
    /// bit shift within the first dword, component bit offsets, total bits).
    #[allow(clippy::too_many_arguments)]
    fn mb_place(
        &mut self,
        base: Word,
        off: Word,
        index: Word,
        stride: Word,
        num: Word,
        oob: Word,
        act: Word,
        wid: &[Word; 4],
        kind: Word,
    ) -> R<(Word, Word, Word, [Word; 4], Word)> {
        let z = self.u(0);
        let mut offs = [z; 4];
        let mut total = z;
        for c in 0..4 {
            offs[c] = total;
            total = self.bin(Op::IAdd, total, wid[c])?;
        }
        let (c7, c3) = (self.u(7), self.u(3));
        let b = self.bin(Op::IAdd, total, c7)?;
        let bytes = self.bin(Op::ShiftRightLogical, b, c3)?;
        let one = self.u(1);
        let bytes = self.ext(self.t.u32, GLOp::UMax, &[bytes, one])?;
        let last = self.bin(Op::ISub, bytes, one)?;
        let olast = self.bin(Op::IAdd, off, last)?;
        let ok0 = self.vs_in_range(off, index, stride, num, oob)?;
        let ok1 = self.vs_in_range(olast, index, stride, num, oob)?;
        let valid = self.bin(Op::INotEqual, kind, z)?;
        let ok = self.bin(Op::LogicalAnd, ok0, ok1)?;
        let ok = self.bin(Op::LogicalAnd, ok, valid)?;
        let ok = self.bin(Op::LogicalAnd, ok, act)?;
        let addr = self.add64(base, off)?;
        let lo = self.op(Op::UConvert, self.t.u32, &[addr])?;
        let c3m = self.u(3);
        let lo3 = self.bin(Op::BitwiseAnd, lo, c3m)?;
        let sh = self.bin(Op::ShiftLeftLogical, lo3, c3)?;
        let mask = self.c(self.t.u64, !3u64);
        let a0 = self.op(Op::BitwiseAnd, self.t.u64, &[addr, mask])?;
        Ok((ok, a0, sh, offs, total))
    }

    fn mubuf_load(&mut self, m: &Mb, title: bool) -> R<()> {
        let fword = self.mb_fword(m)?;
        let (lf, _) = self.mb_fns(title);
        if self.ac_off_var != 0 {
            let off = self.u(self.cur);
            self.st(self.ac_off_var, off)?;
        }
        let sel = self.u(!matches!(m.shape.format, abi::MubufFormat::Fixed(_)) as u32);
        let args = [
            m.base, m.off, m.index, m.stride, m.num, m.oob, m.w3, fword, m.hact, sel,
        ];
        let r = self
            .b
            .function_call(self.t.v4u32, None, lf, args)
            .map_err(berr)?;
        let mut comp = [0; 4];
        for (c, x) in comp.iter_mut().enumerate() {
            *x = self
                .b
                .composite_extract(self.t.u32, None, r, [c as u32])
                .map_err(berr)?;
        }
        let (_, kind) = self.mb_element(fword)?;
        let float = self.mb_float(kind)?;
        let z = self.u(0);
        let sh_ = m.shape;
        let vd = m.vd;
        if let abi::MubufFormat::Fixed(bits) = sh_.format {
            let x = if sh_.signed {
                let xi = self.op(Op::Bitcast, self.t.i32, &[comp[0]])?;
                let bc = self.u(bits);
                let r = self.op(Op::BitFieldSExtract, self.t.i32, &[xi, z, bc])?;
                self.bc_u(r)?
            } else {
                comp[0]
            };
            if !sh_.d16 {
                return self.wr_v_pred(vd, x, m.act);
            }
            let old = self.rd_v(vd)?;
            let v = self.mb_half_into(old, x, sh_.hi)?;
            return self.wr_v_pred(vd, v, m.act);
        }
        if !sh_.d16 {
            for (c, &v) in comp
                .iter()
                .enumerate()
                .take(sh_.comps.min(m.count as usize))
            {
                self.wr_v_pred(vd + c as u32, v, m.act)?;
            }
            return Ok(());
        }
        // d16: f16 (float formats) or the low 16 bits, two per VGPR.
        let mut half = [z; 4];
        let m16 = self.u(0xffff);
        for c in 0..4 {
            let f = self.bc_f(comp[c])?;
            let h = self.f2h(f)?;
            let h = self.bin(Op::BitwiseAnd, h, m16)?;
            let i = self.bin(Op::BitwiseAnd, comp[c], m16)?;
            half[c] = self.sel(self.t.u32, float, h, i)?;
        }
        if sh_.hi {
            let old = self.rd_v(vd)?;
            let v = self.mb_half_into(old, half[0], true)?;
            return self.wr_v_pred(vd, v, m.act);
        }
        for k in 0..sh_.comps.div_ceil(2) {
            if k as u32 >= m.count {
                break;
            }
            let lo = half[2 * k];
            let v = if 2 * k + 1 < sh_.comps {
                let c16 = self.u(16);
                let hi = self.bin(Op::ShiftLeftLogical, half[2 * k + 1], c16)?;
                self.bin(Op::BitwiseOr, lo, hi)?
            } else {
                let old = self.rd_v(vd + k as u32)?;
                self.mb_half_into(old, lo, false)?
            };
            self.wr_v_pred(vd + k as u32, v, m.act)?;
        }
        Ok(())
    }

    /// Body of the typed load helper: the converted components, after
    /// DST_SEL when `sel` != 0, zeros when out of range or inactive.
    #[allow(clippy::too_many_arguments)]
    fn mb_load_body(
        &mut self,
        base: Word,
        off: Word,
        index: Word,
        stride: Word,
        num: Word,
        oob: Word,
        w3: Word,
        fword: Word,
        act: Word,
        sel: Word,
        title: bool,
    ) -> R<Word> {
        let (wid, kind) = self.mb_element(fword)?;
        let (ok, a0, sh, offs, total) =
            self.mb_place(base, off, index, stride, num, oob, act, &wid, kind)?;
        let (a0, ok) = if title {
            let bits = self.bin(Op::IAdd, sh, total)?;
            let round = self.u(31);
            let bits = self.bin(Op::IAdd, bits, round)?;
            let mask = self.u(!31);
            let bits = self.bin(Op::BitwiseAnd, bits, mask)?;
            let shift = self.u(3);
            let bytes = self.bin(Op::ShiftRightLogical, bits, shift)?;
            self.translate_va(a0, bytes, ok)?
        } else {
            (a0, ok)
        };
        let z = self.u(0);
        let span = self.bin(Op::IAdd, sh, total)?;
        // Aligned dwords 0..5, each loaded only if the element reaches it.
        let mut words = vec![];
        for d in 0..5u32 {
            let start = self.u(32 * d);
            let need = self.bin(Op::ULessThan, start, span)?;
            let need = self.bin(Op::LogicalAnd, need, ok)?;
            let v = self.if_load(need, 1, |e| {
                let c = e.u(4 * d);
                let ad = e.add64(a0, c)?;
                Ok(vec![e.psb_load(ad)?])
            })?[0];
            words.push(v);
        }
        // Element dwords: shifted right by `sh` across the aligned words.
        let c32 = self.u(32);
        let inv = self.bin(Op::ISub, c32, sh)?;
        let c31_ = self.u(31);
        let inv31 = self.ext(self.t.u32, GLOp::UMin, &[inv, c31_])?;
        let sh0 = self.bin(Op::IEqual, sh, z)?;
        let mut el = [z; 4];
        for d in 0..4 {
            let a = self.bin(Op::ShiftRightLogical, words[d], sh)?;
            let b = self.bin(Op::ShiftLeftLogical, words[d + 1], inv31)?;
            let ab = self.bin(Op::BitwiseOr, a, b)?;
            el[d] = self.sel(self.t.u32, sh0, words[d], ab)?;
        }
        let float = self.mb_float(kind)?;
        let fone = self.u(1.0f32.to_bits());
        let one = self.u(1);
        let one_k = self.sel(self.t.u32, float, fone, one)?;
        let mut comp = [z; 4];
        for c in 0..4 {
            let (c5, c31) = (self.u(5), self.u(31));
            let wi = self.bin(Op::ShiftRightLogical, offs[c], c5)?;
            let mut word = el[0];
            for (j, &e) in el.iter().enumerate().skip(1) {
                let jc = self.u(j as u32);
                let is = self.bin(Op::IEqual, wi, jc)?;
                word = self.sel(self.t.u32, is, e, word)?;
            }
            let bo = self.bin(Op::BitwiseAnd, offs[c], c31)?;
            let x = self.op(Op::BitFieldUExtract, self.t.u32, &[word, bo, wid[c]])?;
            let v = self.mb_load_convert(x, wid[c], kind)?;
            let absent = self.bin(Op::IEqual, wid[c], z)?;
            let dflt = if c == 3 { one_k } else { z };
            let v = self.sel(self.t.u32, absent, dflt, v)?;
            comp[c] = self.sel(self.t.u32, ok, v, z)?;
        }
        // DST_SEL: 0 -> 0, 1 -> 1, 4..7 -> X..W (format ops only).
        let use_sel = self.bin(Op::INotEqual, sel, z)?;
        let mut out = [z; 4];
        for (c, o) in out.iter_mut().enumerate() {
            let (oc, c3) = (self.u(3 * c as u32), self.u(3));
            let s = self.op(Op::BitFieldUExtract, self.t.u32, &[w3, oc, c3])?;
            let mut r = z;
            let is1 = self.bin(Op::IEqual, s, one)?;
            r = self.sel(self.t.u32, is1, one_k, r)?;
            for (k, &v) in comp.iter().enumerate() {
                let kc = self.u(4 + k as u32);
                let is = self.bin(Op::IEqual, s, kc)?;
                r = self.sel(self.t.u32, is, v, r)?;
            }
            *o = self.sel(self.t.u32, use_sel, r, comp[c])?;
        }
        self.b
            .composite_construct(self.t.v4u32, None, out)
            .map_err(berr)
    }

    /// `old` with its low (`hi` false) or high 16 bits replaced by `h`.
    fn mb_half_into(&mut self, old: Word, h: Word, hi: bool) -> R<Word> {
        let (o, c16) = (self.u(if hi { 16 } else { 0 }), self.u(16));
        self.op(Op::BitFieldInsert, self.t.u32, &[old, h, o, c16])
    }

    fn mubuf_store(&mut self, m: &Mb, title: bool) -> R<()> {
        let fword = self.mb_fword(m)?;
        let (_, kind) = self.mb_element(fword)?;
        let z = self.u(0);
        let sh_ = m.shape;
        let float = self.mb_float(kind)?;
        let is_sint = self.mb_is(kind, abi::BufNum::Sint)?;
        // The 32-bit value each component converts (d16: from its half).
        let mut vals = [z; 4];
        for (c, val) in vals.iter_mut().enumerate().take(sh_.comps.min(4)) {
            *val = if !sh_.d16 {
                self.rd_v(m.vd + c as u32)?
            } else {
                let (src, shift) = if sh_.hi {
                    (m.vd, 16)
                } else {
                    (m.vd + c as u32 / 2, 16 * (c as u32 % 2))
                };
                let r = self.rd_v(src)?;
                let (o, c16) = (self.u(shift), self.u(16));
                let h = self.op(Op::BitFieldUExtract, self.t.u32, &[r, o, c16])?;
                if matches!(sh_.format, abi::MubufFormat::Fixed(_)) {
                    h
                } else {
                    let f = self.h2f(h, false)?;
                    let f = self.bc_u(f)?;
                    let hi_ = self.op(Op::Bitcast, self.t.i32, &[h])?;
                    let sx = self.op(Op::BitFieldSExtract, self.t.i32, &[hi_, z, c16])?;
                    let sx = self.bc_u(sx)?;
                    let iv = self.sel(self.t.u32, is_sint, sx, h)?;
                    self.sel(self.t.u32, float, f, iv)?
                }
            };
        }
        let (_, sf) = self.mb_fns(title);
        if self.ac_off_var != 0 {
            let off = self.u(self.cur);
            self.st(self.ac_off_var, off)?;
        }
        let void = self.b.type_void();
        let n = self.u(sh_.comps.min(4) as u32);
        let args = [
            m.base, m.off, m.index, m.stride, m.num, m.oob, m.w3, fword, m.hact, vals[0], vals[1],
            vals[2], vals[3], n,
        ];
        self.b.function_call(void, None, sf, args).map_err(berr)?;
        self.subgroup_barrier()
    }

    /// Body of the typed store helper: converts the first `n` values and
    /// writes them (masked partial dwords: other lanes may own the rest).
    #[allow(clippy::too_many_arguments)]
    fn mb_store_body(
        &mut self,
        base: Word,
        off: Word,
        index: Word,
        stride: Word,
        num: Word,
        oob: Word,
        fword: Word,
        act: Word,
        vals: [Word; 4],
        n: Word,
        title: bool,
    ) -> R<()> {
        let (wid, kind) = self.mb_element(fword)?;
        let (ok, a0, sh, offs, total) =
            self.mb_place(base, off, index, stride, num, oob, act, &wid, kind)?;
        let (a0, ok) = if title {
            let bits = self.bin(Op::IAdd, sh, total)?;
            let round = self.u(31);
            let bits = self.bin(Op::IAdd, bits, round)?;
            let mask = self.u(!31);
            let bits = self.bin(Op::BitwiseAnd, bits, mask)?;
            let shift = self.u(3);
            let bytes = self.bin(Op::ShiftRightLogical, bits, shift)?;
            self.translate_va(a0, bytes, ok)?
        } else {
            (a0, ok)
        };
        let z = self.u(0);
        let mut el = [z; 4];
        let mut mk = [z; 4];
        for c in 0..4 {
            let bits = self.mb_store_convert(vals[c], wid[c], kind)?;
            let mask = self.mb_mask(wid[c])?;
            let cc = self.u(c as u32);
            let given = self.bin(Op::ULessThan, cc, n)?;
            let mask = self.sel(self.t.u32, given, mask, z)?;
            let bits = self.bin(Op::BitwiseAnd, bits, mask)?;
            let (c5, c31) = (self.u(5), self.u(31));
            let wi = self.bin(Op::ShiftRightLogical, offs[c], c5)?;
            let bo = self.bin(Op::BitwiseAnd, offs[c], c31)?;
            let bits = self.bin(Op::ShiftLeftLogical, bits, bo)?;
            let mask = self.bin(Op::ShiftLeftLogical, mask, bo)?;
            for j in 0..4 {
                let jc = self.u(j as u32);
                let is = self.bin(Op::IEqual, wi, jc)?;
                let b = self.sel(self.t.u32, is, bits, z)?;
                let mm = self.sel(self.t.u32, is, mask, z)?;
                el[j] = self.bin(Op::BitwiseOr, el[j], b)?;
                mk[j] = self.bin(Op::BitwiseOr, mk[j], mm)?;
            }
        }
        // Aligned dwords: shifted left by `sh`.
        let c32 = self.u(32);
        let inv = self.bin(Op::ISub, c32, sh)?;
        let c31_ = self.u(31);
        let inv31 = self.ext(self.t.u32, GLOp::UMin, &[inv, c31_])?;
        let sh0 = self.bin(Op::IEqual, sh, z)?;
        let all = self.u(u32::MAX);
        for j in 0..5usize {
            let (d, dm) = {
                let cur = if j < 4 { (el[j], mk[j]) } else { (z, z) };
                let a = self.bin(Op::ShiftLeftLogical, cur.0, sh)?;
                let am = self.bin(Op::ShiftLeftLogical, cur.1, sh)?;
                if j == 0 {
                    (a, am)
                } else {
                    let b = self.bin(Op::ShiftRightLogical, el[j - 1], inv31)?;
                    let bm = self.bin(Op::ShiftRightLogical, mk[j - 1], inv31)?;
                    let b = self.sel(self.t.u32, sh0, z, b)?;
                    let bm = self.sel(self.t.u32, sh0, z, bm)?;
                    (
                        self.bin(Op::BitwiseOr, a, b)?,
                        self.bin(Op::BitwiseOr, am, bm)?,
                    )
                }
            };
            let full = self.bin(Op::IEqual, dm, all)?;
            let some = self.bin(Op::INotEqual, dm, z)?;
            let wr = self.bin(Op::LogicalAnd, some, ok)?;
            self.if_then(wr, |e| {
                let c = e.u(4 * j as u32);
                let ad = e.add64(a0, c)?;
                e.if_else(
                    full,
                    |e| {
                        e.psb_store(ad, d)?;
                        Ok(e.u(0))
                    },
                    |e| {
                        let p = e.psb_atomic_ptr(ad)?;
                        let sc = e.u(spirv::Scope::Device as u32);
                        let sem = e.u(0);
                        let keep = e.not(dm)?;
                        e.op(Op::AtomicAnd, e.t.u32, &[p, sc, sem, keep])?;
                        let v = e.bin(Op::BitwiseAnd, d, dm)?;
                        e.op(Op::AtomicOr, e.t.u32, &[p, sc, sem, v])
                    },
                )?;
                Ok(())
            })?;
        }
        Ok(())
    }

    /// Emits the bodies of the typed load / store helpers (after main).
    fn emit_mb_functions(&mut self) -> R<()> {
        self.emit_mb_variant(false)?;
        self.emit_mb_variant(true)
    }

    fn emit_mb_variant(&mut self, title: bool) -> R<()> {
        let Some((lf, sf)) = self.mb_fn[title as usize] else {
            return Ok(());
        };
        self.in_mb_helper = true;
        let (lt, st, lp, sp) = self.mb_fn_types();
        self.b
            .begin_function(self.t.v4u32, Some(lf), FunctionControl::NONE, lt)
            .map_err(berr)?;
        let p: Vec<Word> = lp
            .iter()
            .map(|&t| self.b.function_parameter(t).map_err(berr))
            .collect::<R<_>>()?;
        let l = self.label();
        self.block(l)?;
        let r = self.mb_load_body(
            p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8], p[9], title,
        )?;
        self.b.ret_value(r).map_err(berr)?;
        self.b.end_function().map_err(berr)?;
        let void = self.b.type_void();
        self.b
            .begin_function(void, Some(sf), FunctionControl::NONE, st)
            .map_err(berr)?;
        let p: Vec<Word> = sp
            .iter()
            .map(|&t| self.b.function_parameter(t).map_err(berr))
            .collect::<R<_>>()?;
        let l = self.label();
        self.block(l)?;
        self.mb_store_body(
            p[0],
            p[1],
            p[2],
            p[3],
            p[4],
            p[5],
            p[7],
            p[8],
            [p[9], p[10], p[11], p[12]],
            p[13],
            title,
        )?;
        self.in_mb_helper = false;
        self.b.ret().map_err(berr)?;
        self.b.end_function().map_err(berr)
    }

    /// In-range test for dword at byte `off` with structured `index` (raw: OOB_SELECT 3).
    fn vs_in_range(
        &mut self,
        off: Word,
        index: Word,
        stride: Word,
        num: Word,
        oob: Word,
    ) -> R<Word> {
        if !self.in_vs_range_helper {
            let f = *self.vs_range_fn.get_or_insert_with(|| self.b.id());
            return self
                .b
                .function_call(self.t.bool_, None, f, [off, index, stride, num, oob])
                .map_err(berr);
        }
        // oob 3 / 2-free: raw `off < num`; 1: index < num; 0: index < num && (stride==0 || off < stride); 2: always.
        let raw = self.bin(Op::ULessThan, off, num)?;
        let idx_ok = self.bin(Op::ULessThan, index, num)?;
        let z = self.u(0);
        let sz = self.bin(Op::IEqual, stride, z)?;
        let ol = self.bin(Op::ULessThan, off, stride)?;
        let so = self.bin(Op::LogicalOr, sz, ol)?;
        let structured = self.bin(Op::LogicalAnd, idx_ok, so)?;
        let t = self.bool_c(true);
        let (c0, c1, c2) = (self.u(0), self.u(1), self.u(2));
        let is0 = self.bin(Op::IEqual, oob, c0)?;
        let is1 = self.bin(Op::IEqual, oob, c1)?;
        let is2 = self.bin(Op::IEqual, oob, c2)?;
        let r = self.sel(self.t.bool_, is2, t, raw)?;
        let r = self.sel(self.t.bool_, is1, idx_ok, r)?;
        self.sel(self.t.bool_, is0, structured, r)
    }

    /// RDNA2 LDS range rule for the dword at byte `a + 4 * d` (`a` the 32-bit
    /// address sum): in range only when the whole dword lies below the
    /// allocation. Tested on `a` against a constant, so `a + 4 * d + 4`
    /// cannot wrap into range.
    fn lds_in_range(&mut self, a: Word, d: u32, act: Word) -> R<Word> {
        let ok = match self.lds_limit.checked_sub(4 * d + 3) {
            Some(lim) if lim > 0 => {
                let c = self.u(lim);
                self.bin(Op::ULessThan, a, c)?
            }
            _ => self.bool_c(false),
        };
        self.bin(Op::LogicalAnd, ok, act)
    }

    fn lds_ptr(&mut self, dword: Word) -> R<Word> {
        self.b
            .access_chain(self.t.ptr_wg_u32, None, self.lds, [dword])
            .map_err(berr)
    }

    /// Clamps a compute bindless image index into the host's arrays (see
    /// `abi::BINDLESS_IMAGE_CAP`).
    fn clamp_image_index(&mut self, index: Word) -> R<Word> {
        let last = self.u(abi::BINDLESS_IMAGE_CAP - 1);
        self.ext(self.t.u32, GLOp::UMin, &[index, last])
    }

    fn subgroup_barrier(&mut self) -> R<()> {
        self.flush_regs()?;
        let sc = self.u(spirv::Scope::Subgroup as u32);
        let sem = self.u((spirv::MemorySemantics::ACQUIRE_RELEASE
            | spirv::MemorySemantics::WORKGROUP_MEMORY
            | spirv::MemorySemantics::UNIFORM_MEMORY
            | spirv::MemorySemantics::IMAGE_MEMORY)
            .bits());
        self.b.control_barrier(sc, sc, sem).map_err(berr)
    }

    // ------------------------------------------------------------ dispatch
    fn emit_block(&mut self, b: usize) -> R<()> {
        self.invalidate_regs();
        self.reg_cache_on = true;
        let blk = self.fe.cfg.blocks[b].clone();
        let first = match self.phase_start {
            Some((sb, k)) if sb == b => k + 1,
            _ => blk.first,
        };
        let end = self.phase_end.filter(|e| e.0 == b).map(|e| e.1);
        for k in first..=end.map_or(blk.last, |e| e - 1) {
            let i = &self.fe.insts[k];
            self.cur = i.offset;
            self.inst(i, k)?;
        }
        if end.is_some() {
            self.flush_regs()?;
            self.invalidate_regs();
            self.reg_cache_on = false;
            let ph = self.u(PHASE);
            return self.st(self.pc, ph);
        }
        // Next pc.
        let li = &self.fe.insts[blk.last];
        let next_of = |s: Option<usize>| s.map_or(EXIT, |x| x as u32);
        let fall = blk
            .succs
            .iter()
            .find(|s| s.1 == crate::cfg::EdgeKind::Fallthrough)
            .map(|s| s.0);
        let taken = blk
            .succs
            .iter()
            .find(|s| s.1 != crate::cfg::EdgeKind::Fallthrough)
            .map(|s| s.0);
        let pcv = if let Some(cond) = blk.cond {
            let c = self.branch_cond(cond, li)?;
            let (t, f) = (self.u(next_of(taken)), self.u(next_of(fall)));
            self.sel(self.t.u32, c, t, f)?
        } else if blk.exits {
            self.u(EXIT)
        } else {
            self.u(next_of(taken.or(fall)))
        };
        self.flush_regs()?;
        self.invalidate_regs();
        self.reg_cache_on = false;
        self.st(self.pc, pcv)
    }

    /// One block of a planned case (`spirv_plan`): the body as in
    /// `emit_block`, then the branch condition (when the block branches
    /// conditionally) and the register flush, but no pc store.
    /// `fresh`: the block starts a SPIR-V block (else it continues the
    /// previous block of a chain with the register cache still live);
    /// `keep`: the next block of the chain follows, so registers are not
    /// flushed to their variables in between.
    fn emit_body(&mut self, b: usize, fresh: bool, keep: bool) -> R<Option<Word>> {
        if fresh {
            self.invalidate_regs();
            self.reg_cache_on = true;
        }
        let blk = self.fe.cfg.blocks[b].clone();
        for k in blk.first..=blk.last {
            let i = &self.fe.insts[k];
            self.cur = i.offset;
            self.inst(i, k)?;
        }
        let c = match blk.cond {
            Some(cond) => {
                let li = &self.fe.insts[blk.last];
                Some(self.branch_cond(cond, li)?)
            }
            None => None,
        };
        if !keep {
            self.flush_regs()?;
            self.invalidate_regs();
            self.reg_cache_on = false;
        }
        Ok(c)
    }

    /// Emits a planned sequence. `lbl`: the enclosing selection's merge and
    /// the innermost structured loop's merge (`break`) and continue target.
    fn emit_seq(&mut self, seq: &plan::Seq, lbl: SeqLabels) -> R<()> {
        let mut last_c = None;
        let mut fresh = true;
        for (i, st) in seq.steps.iter().enumerate() {
            match st {
                plan::Step::Block { block, then } => {
                    let next_is_block =
                        matches!(seq.steps.get(i + 1), Some(plan::Step::Block { .. }));
                    let chained = CHAIN_REGS && *then == plan::Then::Next && next_is_block;
                    let c = self.emit_body(*block, fresh, chained)?;
                    fresh = !chained;
                    last_c = c;
                    match then {
                        plan::Then::Next => {}
                        plan::Then::If { taken, fall } => {
                            let c = c.ok_or_else(|| {
                                EmitError::Builder("planned if without condition".into())
                            })?;
                            let m = self.label();
                            let tl = if taken.is_some() { self.label() } else { m };
                            let fl = if fall.is_some() { self.label() } else { m };
                            self.b
                                .selection_merge(m, SelectionControl::NONE)
                                .map_err(berr)?;
                            self.b.branch_conditional(c, tl, fl, vec![]).map_err(berr)?;
                            for (side, l) in [(taken, tl), (fall, fl)] {
                                if let Some(q) = side {
                                    self.block(l)?;
                                    self.emit_seq(
                                        q,
                                        SeqLabels {
                                            stop: Some(m),
                                            ..lbl
                                        },
                                    )?;
                                }
                            }
                            self.block(m)?;
                            last_c = None;
                        }
                        plan::Then::Escape { taken, to } => {
                            // `if (c == taken) break/continue;` as a selection
                            // whose merge is the rest of the sequence.
                            let c = c.ok_or_else(|| {
                                EmitError::Builder("planned escape without condition".into())
                            })?;
                            let target = match to {
                                plan::Esc::Break => lbl.brk,
                                plan::Esc::Continue => lbl.cont,
                            }
                            .ok_or_else(|| {
                                EmitError::Builder("planned escape outside a loop".into())
                            })?;
                            let (rest, esc) = (self.label(), self.label());
                            let (tl, fl) = if *taken { (esc, rest) } else { (rest, esc) };
                            self.b
                                .selection_merge(rest, SelectionControl::NONE)
                                .map_err(berr)?;
                            self.b.branch_conditional(c, tl, fl, vec![]).map_err(berr)?;
                            self.block(esc)?;
                            self.b.branch(target).map_err(berr)?;
                            self.block(rest)?;
                            last_c = None;
                        }
                    }
                }
                plan::Step::Loop { header, body } => {
                    // Structured loop; the continue block counts the
                    // iteration against the dispatch-loop trip bound and
                    // leaves the loop at the bound like the dispatch loop.
                    let (h, bl, cont, m) = (self.label(), self.label(), self.label(), self.label());
                    self.b.branch(h).map_err(berr)?;
                    self.block(h)?;
                    self.b
                        .loop_merge(m, cont, LoopControl::NONE, vec![])
                        .map_err(berr)?;
                    self.b.branch(bl).map_err(berr)?;
                    self.block(bl)?;
                    self.emit_seq(
                        body,
                        SeqLabels {
                            stop: None,
                            brk: Some(m),
                            cont: Some(cont),
                        },
                    )?;
                    self.block(cont)?;
                    if self.trip_var != 0 {
                        let n = self.ld(self.trip_var)?;
                        let one = self.u(1);
                        let n = self.bin(Op::IAdd, n, one)?;
                        self.st(self.trip_var, n)?;
                        let hb = self.u(*header as u32);
                        self.loop_diag(hb)?;
                        let under = self.bin(Op::ULessThan, n, self.trip_lim)?;
                        self.b
                            .branch_conditional(under, h, m, vec![])
                            .map_err(berr)?;
                    } else {
                        self.b.branch(h).map_err(berr)?;
                    }
                    self.block(m)?;
                    fresh = true;
                    last_c = None;
                }
            }
        }
        let next_of = |s: Option<usize>| s.map_or(EXIT, |x| x as u32);
        let to = |l: Option<Word>, what: &str| {
            l.ok_or_else(|| EmitError::Builder(format!("planned {what} outside its construct")))
        };
        match seq.tail {
            plan::Tail::Stop => {
                let m = to(lbl.stop, "stop")?;
                self.b.branch(m).map_err(berr)
            }
            plan::Tail::Break => {
                let m = to(lbl.brk, "break")?;
                self.b.branch(m).map_err(berr)
            }
            plan::Tail::Continue => {
                let c = to(lbl.cont, "continue")?;
                self.b.branch(c).map_err(berr)
            }
            plan::Tail::Exit => {
                let v = self.u(EXIT);
                self.st(self.pc, v)
            }
            plan::Tail::Goto(t) => {
                let v = self.u(t as u32);
                self.st(self.pc, v)
            }
            plan::Tail::PcSel { taken, fall } => {
                let c = last_c.ok_or_else(|| {
                    EmitError::Builder("planned pc select without condition".into())
                })?;
                let (t, f) = (self.u(next_of(taken)), self.u(next_of(fall)));
                let v = self.sel(self.t.u32, c, t, f)?;
                self.st(self.pc, v)
            }
        }
    }

    /// Loop diagnostics: the first invocation at CS_DIAG_TRIPS trips records
    /// `block`, the trip count and its SGPRs (results unchanged). Runs at the
    /// dispatch-loop header and in every structured loop's continue block;
    /// the shared counter rises by one at each, so one of them sees the
    /// threshold.
    fn loop_diag(&mut self, block: Word) -> R<()> {
        let (t, da) = (self.trip_var, self.diag_da);
        if t == 0 || da == 0 {
            return Ok(());
        }
        let n = self.ld(t)?;
        let th = self.u(CS_DIAG_TRIPS);
        let hit = self.bin(Op::IEqual, n, th)?;
        let z64 = self.c(self.t.u64, 0);
        let on = self.bin(Op::INotEqual, da, z64)?;
        let cond = self.bin(Op::LogicalAnd, hit, on)?;
        let svars: Vec<Word> = self.s[..CS_DIAG_SGPRS].to_vec();
        self.if_then(cond, |e| {
            let p = e.op(Op::ConvertUToPtr, e.t.ptr_psb_u32, &[da])?;
            let sc = e.u(spirv::Scope::Device as u32);
            let (sem, one, z) = (e.u(0), e.u(1), e.u(0));
            let old = e.op(Op::AtomicIAdd, e.t.u32, &[p, sc, sem, one])?;
            let first = e.bin(Op::IEqual, old, z)?;
            e.if_then(first, |e| {
                let magic = e.u(abi::DIAG_MAGIC);
                for (dw, v) in [(2u32, magic), (3, block), (4, n)] {
                    let o = e.u(4 * dw);
                    let a = e.add64(da, o)?;
                    e.psb_store_unchecked(a, v)?;
                }
                for (k, &sv) in svars.iter().enumerate() {
                    let v = e.ld(sv)?;
                    let o = e.u(4 * (abi::DIAG_SGPR_DWORD + k as u32));
                    let a = e.add64(da, o)?;
                    e.psb_store_unchecked(a, v)?;
                }
                Ok(())
            })
        })
    }

    fn branch_cond(&mut self, c: crate::cfg::BranchCond, i: &Instruction) -> R<Word> {
        use crate::cfg::BranchCond::*;
        Ok(match c {
            Scc0 | Scc1 => {
                let s = self.ld(self.scc)?;
                let nz = self.nz(s)?;
                if c == Scc1 { nz } else { self.lnot(nz)? }
            }
            Execz | Execnz => {
                let a = self.exec_any()?;
                if c == Execnz { a } else { self.lnot(a)? }
            }
            Vccz | Vccnz => {
                let o = Operand::Special(SpecialSrc::Vccz);
                let z = self.cval(&o, 0, false)?;
                let z = self.nz(z)?;
                if c == Vccz { z } else { self.lnot(z)? }
            }
            Debug => return unsup(i, "debug branch"),
        })
    }

    fn inst(&mut self, i: &Instruction, k: usize) -> R<()> {
        match i.enc {
            Encoding::Sopp => self.sopp(i),
            Encoding::Sop1 | Encoding::Sop2 | Encoding::Sopc | Encoding::Sopk => self.salu(i),
            Encoding::Smem => self.smem(i, k),
            Encoding::Ds if matches!(i.name, "ds_append" | "ds_consume") => self.ds_append(i),
            Encoding::Ds if i.name == "ds_bpermute_b32" => self.ds_bpermute(i),
            Encoding::Ds => self.halves(|e| e.ds(i)),
            Encoding::Mubuf | Encoding::Mtbuf => self.halves(|e| e.mubuf(i, k)),
            Encoding::Mimg
                if self
                    .gfx
                    .as_ref()
                    .is_some_and(|g| g.stage == crate::translator::Stage::Mesh) =>
            {
                self.materialize_all_v()?;
                self.halves(|e| e.mimg_gfx(i, k))
            }
            Encoding::Mimg if self.gfx.is_some() => {
                self.materialize_all_v()?;
                // Vertex samples have explicit LOD and no helper-lane derivative
                // requirements. Honor EXEC before fetching the image and sampler:
                // a masked waterfall lane must not touch its image descriptor.
                if self
                    .gfx
                    .as_ref()
                    .is_some_and(|g| g.stage == crate::translator::Stage::Vertex)
                    && i.name.starts_with("image_sample")
                {
                    let active = self.active()?;
                    self.if_then(active, |e| e.mimg_gfx(i, k))
                } else {
                    self.mimg_gfx(i, k)
                }
            }
            Encoding::Mimg => {
                self.materialize_all_v()?;
                self.halves(|e| e.mimg(i, k))
            }
            Encoding::Vop3 if i.name.starts_with("v_interp") => {
                self.materialize_all_v()?;
                self.vintrp(i)
            }
            Encoding::Vop1 | Encoding::Vop2 | Encoding::Vopc | Encoding::Vop3 | Encoding::Vop3p => {
                self.valu(i)
            }
            Encoding::Vintrp => {
                self.materialize_all_v()?;
                self.vintrp(i)
            }
            Encoding::Exp => {
                self.materialize_all_v()?;
                self.export(i)
            }
            Encoding::Flat => {
                self.halves(|e| e.flat(i, k))?;
                if i.name.contains("store") || i.name.contains("atomic") {
                    self.subgroup_barrier()?;
                }
                Ok(())
            }
        }
    }

    fn halves(&mut self, mut f: impl FnMut(&mut Self) -> R<()>) -> R<()> {
        let n = self.halves;
        for h in 0..n {
            self.set_half(h)?;
            f(self)?;
        }
        self.set_half(0)
    }

    fn set_half(&mut self, h: usize) -> R<()> {
        self.h = h;
        self.lane = if h == 0 {
            self.sid
        } else if self.lane_hi != 0 {
            self.lane_hi
        } else {
            let c = self.u(32);
            self.bin(Op::IAdd, self.sid, c)?
        };
        Ok(())
    }

    fn sopp(&mut self, i: &Instruction) -> R<()> {
        match i.name {
            "s_barrier" if self.skip_barriers.contains(&i.offset) => Ok(()),
            // GS_ALLOC_REQ (9): the mesh outputs are declared at their maxima
            // at entry; primitives no lane writes stay culled.
            "s_sendmsg"
                if matches!(i.extra, Extra::Simm16(m) if m & 0xf == 9)
                    && self
                        .gfx
                        .as_ref()
                        .is_some_and(|g| g.stage == crate::translator::Stage::Mesh) =>
            {
                Ok(())
            }
            "s_barrier" => {
                self.flush_regs()?;
                let wg = self.u(spirv::Scope::Workgroup as u32);
                let sem = self.u((spirv::MemorySemantics::ACQUIRE_RELEASE
                    | spirv::MemorySemantics::WORKGROUP_MEMORY
                    | spirv::MemorySemantics::UNIFORM_MEMORY
                    | spirv::MemorySemantics::IMAGE_MEMORY)
                    .bits());
                self.b.control_barrier(wg, wg, sem).map_err(berr)
            }
            n if n.starts_with("s_cbranch") || n == "s_branch" || n.starts_with("s_endpgm") => {
                Ok(())
            }
            "s_waitcnt" | "s_waitcnt_depctr" | "s_nop" | "s_clause" | "s_inst_prefetch"
            | "s_code_end" | "s_sleep" | "s_setprio" | "s_icache_inv" => Ok(()),
            _ => unsup(i, "SOPP"),
        }
    }

    // ---------------------------------------------------------------- SALU
    fn s_src(&mut self, i: &Instruction, k: usize, dword: u8) -> R<Word> {
        let o = i.src[k];
        self.cval(&o, dword, false)
    }

    fn set_scc(&mut self, c: Word) -> R<()> {
        let v = self.b2u(c)?;
        self.st(self.scc, v)
    }

    fn wr_sdst(&mut self, i: &Instruction, vals: &[Word]) -> R<()> {
        let Operand::Sreg { idx, .. } = i.dst[0] else {
            return unsup(i, "scalar destination");
        };
        for (k, &v) in vals.iter().enumerate() {
            self.wr_s(idx + k as u8, v)?;
        }
        Ok(())
    }

    fn salu(&mut self, i: &Instruction) -> R<()> {
        let n = i.name;
        if n == crate::translator::VERTEX_FETCH {
            return self.vertex_fetch();
        }
        if n == "s_wqm_b32" || n == "s_wqm_b64" {
            // Whole quad mode: every lane of a quad with any active lane.
            let mut out = vec![];
            for k in 0..if n == "s_wqm_b64" { 2 } else { 1 } {
                let x = self.s_src(i, 0, k)?;
                let (c1, c2) = (self.u(1), self.u(2));
                let a = self.bin(Op::ShiftRightLogical, x, c1)?;
                let t = self.bin(Op::BitwiseOr, x, a)?;
                let b = self.bin(Op::ShiftRightLogical, t, c2)?;
                let t = self.bin(Op::BitwiseOr, t, b)?;
                let m = self.u(0x1111_1111);
                let t = self.bin(Op::BitwiseAnd, t, m)?;
                let f = self.u(0xf);
                out.push(self.bin(Op::IMul, t, f)?);
            }
            let any = out
                .iter()
                .copied()
                .try_fold(self.u(0), |acc, w| self.bin(Op::BitwiseOr, acc, w))?;
            let nz = self.nz(any)?;
            self.wr_sdst(i, &out)?;
            return self.set_scc(nz);
        }
        let simm = if let Extra::Simm16(v) = i.extra { v } else { 0 };
        // Wide (b64) bitwise ops and moves.
        if n.ends_with("_b64")
            && matches!(
                n,
                "s_mov_b64"
                    | "s_and_b64"
                    | "s_or_b64"
                    | "s_xor_b64"
                    | "s_andn2_b64"
                    | "s_orn2_b64"
                    | "s_nor_b64"
                    | "s_nand_b64"
                    | "s_xnor_b64"
                    | "s_not_b64"
                    | "s_cselect_b64"
            )
        {
            let mut out = vec![];
            for d in 0..2u8 {
                let a = self.s_src(i, 0, d)?;
                let r = if n == "s_mov_b64" || n == "s_cselect_b64" {
                    a
                } else if n == "s_not_b64" {
                    self.not(a)?
                } else {
                    let b = self.s_src(i, 1, d)?;
                    self.bitop(n.trim_end_matches("_b64"), a, b)?
                };
                out.push(r);
            }
            if n == "s_cselect_b64" {
                let s = self.ld(self.scc)?;
                let c = self.nz(s)?;
                let (a0, a1, b0, b1) = (
                    self.s_src(i, 0, 0)?,
                    self.s_src(i, 0, 1)?,
                    self.s_src(i, 1, 0)?,
                    self.s_src(i, 1, 1)?,
                );
                out = vec![
                    self.sel(self.t.u32, c, a0, b0)?,
                    self.sel(self.t.u32, c, a1, b1)?,
                ];
            } else if n != "s_mov_b64" {
                let o = self.bin(Op::BitwiseOr, out[0], out[1])?;
                let c = self.nz(o)?;
                self.set_scc(c)?;
            }
            return self.wr_sdst(i, &out);
        }
        if n.contains("saveexec") || n.contains("wrexec") {
            return self.saveexec(i);
        }
        if i.enc == Encoding::Sopc && n.starts_with("s_bitcmp") {
            // SCC = bit src1 of src0 is 1 (bitcmp1) / 0 (bitcmp0).
            let b = self.s_src(i, 1, 0)?;
            let wide = n.ends_with("_b64");
            let a = if wide {
                let (lo, hi) = (self.s_src(i, 0, 0)?, self.s_src(i, 0, 1)?);
                let c5 = self.u(5);
                let w = self.bin(Op::ShiftRightLogical, b, c5)?;
                let one = self.u(1);
                let w = self.bin(Op::BitwiseAnd, w, one)?;
                let is_hi = self.nz(w)?;
                self.sel(self.t.u32, is_hi, hi, lo)?
            } else {
                self.s_src(i, 0, 0)?
            };
            let m = self.u(31);
            let sh = self.bin(Op::BitwiseAnd, b, m)?;
            let bit = self.bin(Op::ShiftRightLogical, a, sh)?;
            let one = self.u(1);
            let bit = self.bin(Op::BitwiseAnd, bit, one)?;
            let want = self.u(n.starts_with("s_bitcmp1") as u32);
            let c = self.bin(Op::IEqual, bit, want)?;
            return self.set_scc(c);
        }
        if n == "s_getpc_b64" {
            // PC of the next instruction in the code image the module embeds
            // (code-relative loads read it, see `code_word`); long branches
            // (`s_setpc_b64`) are resolved statically by the CFG.
            let pc = crate::abi::CODE_VA_BASE + self.code_pc0 as u64 + i.offset as u64 + 4;
            let (lo, hi) = (self.u(pc as u32), self.u((pc >> 32) as u32));
            return self.wr_sdst(i, &[lo, hi]);
        }
        if n == "s_setpc_b64" {
            if self
                .fe
                .cfg
                .resolved_indirect
                .iter()
                .any(|&(at, _)| at == i.offset)
            {
                return Ok(());
            }
            return unsup(i, "unresolved s_setpc_b64");
        }
        if n == "s_bfm_b64" {
            // D.u64 = ((1 << S0[5:0]) - 1) << S1[5:0]
            let (a, b) = (self.s_src(i, 0, 0)?, self.s_src(i, 1, 0)?);
            let m = self.u(63);
            let w = self.bin(Op::BitwiseAnd, a, m)?;
            let o = self.bin(Op::BitwiseAnd, b, m)?;
            let one = self.c(self.t.u64, 1);
            let x = self.op(Op::ShiftLeftLogical, self.t.u64, &[one, w])?;
            let x = self.op(Op::ISub, self.t.u64, &[x, one])?;
            let x = self.op(Op::ShiftLeftLogical, self.t.u64, &[x, o])?;
            let lo = self.op(Op::UConvert, self.t.u32, &[x])?;
            let c32 = self.c(self.t.u64, 32);
            let hi = self.op(Op::ShiftRightLogical, self.t.u64, &[x, c32])?;
            let hi = self.op(Op::UConvert, self.t.u32, &[hi])?;
            return self.wr_sdst(i, &[lo, hi]);
        }
        if n == "s_bitreplicate_b64_b32" {
            // D[2k] = D[2k+1] = S0[k]
            let a = self.s_src(i, 0, 0)?;
            let mut out = vec![];
            for half in 0..2u32 {
                let (o, w) = (self.u(16 * half), self.u(16));
                let mut x = self.op(Op::BitFieldUExtract, self.t.u32, &[a, o, w])?;
                for (sh, mask) in [
                    (8, 0x00ff_00ffu32),
                    (4, 0x0f0f_0f0f),
                    (2, 0x3333_3333),
                    (1, 0x5555_5555),
                ] {
                    let c = self.u(sh);
                    let t = self.bin(Op::ShiftLeftLogical, x, c)?;
                    let t = self.bin(Op::BitwiseOr, x, t)?;
                    let m = self.u(mask);
                    x = self.bin(Op::BitwiseAnd, t, m)?;
                }
                let one = self.u(1);
                let t = self.bin(Op::ShiftLeftLogical, x, one)?;
                out.push(self.bin(Op::BitwiseOr, x, t)?);
            }
            return self.wr_sdst(i, &out);
        }
        if matches!(n, "s_flbit_i32_b64" | "s_flbit_i32_i64") {
            // Leading zeros (b64) / leading sign copies (i64) from bit 63; -1 if none.
            let (lo, hi) = (self.s_src(i, 0, 0)?, self.s_src(i, 0, 1)?);
            let (lo, hi) = if n == "s_flbit_i32_i64" {
                let c31 = self.u(31);
                let sgn = self.bin(Op::ShiftRightArithmetic, hi, c31)?;
                (
                    self.bin(Op::BitwiseXor, lo, sgn)?,
                    self.bin(Op::BitwiseXor, hi, sgn)?,
                )
            } else {
                (lo, hi)
            };
            let mh = self.ext(self.t.u32, GLOp::FindUMsb, &[hi])?;
            let ml = self.ext(self.t.u32, GLOp::FindUMsb, &[lo])?;
            let neg = self.u(u32::MAX);
            let (c31, c63) = (self.u(31), self.u(63));
            let ph = self.bin(Op::ISub, c31, mh)?;
            let pl = self.bin(Op::ISub, c63, ml)?;
            let hn = self.bin(Op::IEqual, mh, neg)?;
            let ln = self.bin(Op::IEqual, ml, neg)?;
            let pl = self.sel(self.t.u32, ln, neg, pl)?;
            let r = self.sel(self.t.u32, hn, pl, ph)?;
            return self.wr_sdst(i, &[r]);
        }
        if matches!(n, "s_lshl_b64" | "s_lshr_b64" | "s_ashr_i64") {
            let (lo, hi) = (self.s_src(i, 0, 0)?, self.s_src(i, 0, 1)?);
            let lo64 = self.op(Op::UConvert, self.t.u64, &[lo])?;
            let hi64 = self.op(Op::UConvert, self.t.u64, &[hi])?;
            let c32 = self.c(self.t.u64, 32);
            let hi64 = self.op(Op::ShiftLeftLogical, self.t.u64, &[hi64, c32])?;
            let x = self.op(Op::BitwiseOr, self.t.u64, &[lo64, hi64])?;
            let b = self.s_src(i, 1, 0)?;
            let m = self.u(63);
            let sh = self.bin(Op::BitwiseAnd, b, m)?;
            let r = match n {
                "s_lshl_b64" => self.op(Op::ShiftLeftLogical, self.t.u64, &[x, sh])?,
                "s_lshr_b64" => self.op(Op::ShiftRightLogical, self.t.u64, &[x, sh])?,
                // OpShiftRightArithmetic sign-fills regardless of signedness.
                _ => self.op(Op::ShiftRightArithmetic, self.t.u64, &[x, sh])?,
            };
            let r_lo = self.op(Op::UConvert, self.t.u32, &[r])?;
            let r_hi = self.op(Op::ShiftRightLogical, self.t.u64, &[r, c32])?;
            let r_hi = self.op(Op::UConvert, self.t.u32, &[r_hi])?;
            let o = self.bin(Op::BitwiseOr, r_lo, r_hi)?;
            let c = self.nz(o)?;
            self.set_scc(c)?;
            return self.wr_sdst(i, &[r_lo, r_hi]);
        }
        if n == "s_brev_b64" {
            let (lo, hi) = (self.s_src(i, 0, 0)?, self.s_src(i, 0, 1)?);
            let r_lo = self.op(Op::BitReverse, self.t.u32, &[hi])?;
            let r_hi = self.op(Op::BitReverse, self.t.u32, &[lo])?;
            return self.wr_sdst(i, &[r_lo, r_hi]);
        }
        if i.enc == Encoding::Sopc && n.ends_with("_u64") {
            // s_cmp_eq_u64 / s_cmp_lg_u64 compare both dwords.
            let mut eq = self.bool_c(true);
            for d in 0..2u8 {
                let a = self.s_src(i, 0, d)?;
                let b = self.s_src(i, 1, d)?;
                let e = self.bin(Op::IEqual, a, b)?;
                eq = self.bin(Op::LogicalAnd, eq, e)?;
            }
            let c = match n {
                "s_cmp_eq_u64" => eq,
                "s_cmp_lg_u64" => self.lnot(eq)?,
                _ => return unsup(i, "SOPC"),
            };
            return self.set_scc(c);
        }
        if i.enc == Encoding::Sopc {
            let a = self.s_src(i, 0, 0)?;
            let b = self.s_src(i, 1, 0)?;
            let c = self.cmp_int(n.trim_start_matches("s_cmp_"), a, b)?;
            return self.set_scc(c);
        }
        if n == "s_setreg_imm32_b32" || n == "s_setreg_b32" {
            // Hardware state writes seen in title shaders: MODE rounding bits
            // (around f16 conversions; SPIR-V rounding stays round-to-nearest)
            // and the scratch-setup registers 20/21. Neither changes translated
            // semantics; anything else is rejected.
            // POPS_PACKER (25) selects the primitive-ordered pixel shading
            // packer; Vulkan has no such ordering control without
            // fragment-shader interlock, so the write is dropped (ordering of
            // overlapping fragments' memory writes is then not guaranteed).
            return match simm & 0x3f {
                1 | 20 | 21 | 25 => Ok(()),
                _ => unsup(i, "s_setreg hardware register"),
            };
        }
        if i.enc == Encoding::Sopk && (n.starts_with("s_waitcnt_") || n == "s_version") {
            // Counter waits (s_waitcnt_vscnt etc.): the translation is
            // sequentially consistent, so they are no-ops.
            return Ok(());
        }
        if i.enc == Encoding::Sopk {
            let Operand::Sreg { idx, .. } = i.dst.first().or(i.src.first()).copied().unwrap()
            else {
                return unsup(i, "SOPK operand");
            };
            let imm_s = self.u(simm as i16 as i32 as u32);
            let imm_u = self.u(simm as u32);
            return match n {
                "s_movk_i32" => self.wr_s(idx, imm_s),
                "s_cmovk_i32" => {
                    let sc = self.ld(self.scc)?;
                    let c = self.nz(sc)?;
                    let old = self.rd_s(idx)?;
                    let v = self.sel(self.t.u32, c, imm_s, old)?;
                    self.wr_s(idx, v)
                }
                "s_addk_i32" => {
                    let a = self.rd_s(idx)?;
                    let r = self.bin(Op::IAdd, a, imm_s)?;
                    let ov = self.s_add_overflow(a, imm_s, r)?;
                    self.set_scc(ov)?;
                    self.wr_s(idx, r)
                }
                "s_mulk_i32" => {
                    let a = self.rd_s(idx)?;
                    let r = self.bin(Op::IMul, a, imm_s)?;
                    self.wr_s(idx, r)
                }
                _ if n.starts_with("s_cmpk_") => {
                    let a = self.rd_s(idx)?;
                    let cc = n.trim_start_matches("s_cmpk_");
                    let b = if cc.ends_with("u32") { imm_u } else { imm_s };
                    let c = self.cmp_int(cc, a, b)?;
                    self.set_scc(c)
                }
                _ => unsup(i, "SOPK"),
            };
        }
        let a = if i.src.is_empty() {
            self.u(0)
        } else {
            self.s_src(i, 0, 0)?
        };
        let b = if i.src.len() > 1 {
            self.s_src(i, 1, 0)?
        } else {
            self.u(0)
        };
        let r = match n {
            "s_mov_b32" => a,
            "s_add_u32" | "s_add_i32" | "s_sub_u32" | "s_sub_i32" => {
                let sub = n.starts_with("s_sub");
                let r = self.bin(if sub { Op::ISub } else { Op::IAdd }, a, b)?;
                let c = if n.ends_with("u32") {
                    if sub {
                        self.bin(Op::ULessThan, a, b)?
                    } else {
                        self.bin(Op::ULessThan, r, a)?
                    }
                } else if sub {
                    // overflow: sign(a) != sign(b) && sign(r) != sign(a)
                    let x1 = self.bin(Op::BitwiseXor, a, b)?;
                    let x2 = self.bin(Op::BitwiseXor, a, r)?;
                    let x = self.bin(Op::BitwiseAnd, x1, x2)?;
                    let c31 = self.u(31);
                    let s = self.bin(Op::ShiftRightLogical, x, c31)?;
                    self.nz(s)?
                } else {
                    self.s_add_overflow(a, b, r)?
                };
                self.set_scc(c)?;
                r
            }
            "s_addc_u32" | "s_subb_u32" => {
                let ci = self.ld(self.scc)?;
                let sub = n == "s_subb_u32";
                let t = self.bin(if sub { Op::ISub } else { Op::IAdd }, a, b)?;
                let r = self.bin(if sub { Op::ISub } else { Op::IAdd }, t, ci)?;
                let a64 = self.op(Op::UConvert, self.t.u64, &[a])?;
                let b64 = self.op(Op::UConvert, self.t.u64, &[b])?;
                let c64 = self.op(Op::UConvert, self.t.u64, &[ci])?;
                let c = if sub {
                    let s = self.op(Op::IAdd, self.t.u64, &[b64, c64])?;
                    self.op(Op::ULessThan, self.t.bool_, &[a64, s])?
                } else {
                    let s = self.op(Op::IAdd, self.t.u64, &[a64, b64])?;
                    let s = self.op(Op::IAdd, self.t.u64, &[s, c64])?;
                    let lim = self.c(self.t.u64, 0xffff_ffff);
                    self.op(Op::UGreaterThan, self.t.bool_, &[s, lim])?
                };
                self.set_scc(c)?;
                r
            }
            "s_mul_i32" => self.bin(Op::IMul, a, b)?,
            "s_pack_ll_b32_b16" | "s_pack_lh_b32_b16" | "s_pack_hh_b32_b16" => {
                let (m, c16) = (self.u(0xffff), self.u(16));
                let lo = if n == "s_pack_hh_b32_b16" {
                    self.bin(Op::ShiftRightLogical, a, c16)?
                } else {
                    self.bin(Op::BitwiseAnd, a, m)?
                };
                let hi = if n == "s_pack_ll_b32_b16" {
                    self.bin(Op::ShiftLeftLogical, b, c16)?
                } else {
                    let hm = self.u(0xffff_0000);
                    self.bin(Op::BitwiseAnd, b, hm)?
                };
                self.bin(Op::BitwiseOr, lo, hi)?
            }
            "s_mul_hi_u32" => self.mul_hi(a, b)?,
            "s_lshl_b32" | "s_lshr_b32" | "s_ashr_i32" => {
                let m = self.u(31);
                let s = self.bin(Op::BitwiseAnd, b, m)?;
                let op = match n {
                    "s_lshl_b32" => Op::ShiftLeftLogical,
                    "s_lshr_b32" => Op::ShiftRightLogical,
                    _ => Op::ShiftRightArithmetic,
                };
                let r = self.bin(op, a, s)?;
                let c = self.nz(r)?;
                self.set_scc(c)?;
                r
            }
            "s_lshl1_add_u32" | "s_lshl2_add_u32" | "s_lshl3_add_u32" | "s_lshl4_add_u32" => {
                let sh = (n.as_bytes()[6] - b'0') as u32;
                let a64 = self.op(Op::UConvert, self.t.u64, &[a])?;
                let b64 = self.op(Op::UConvert, self.t.u64, &[b])?;
                let shc = self.c(self.t.u64, sh as u64);
                let s = self.op(Op::ShiftLeftLogical, self.t.u64, &[a64, shc])?;
                let s = self.op(Op::IAdd, self.t.u64, &[s, b64])?;
                let lim = self.c(self.t.u64, 0xffff_ffff);
                let c = self.op(Op::UGreaterThan, self.t.bool_, &[s, lim])?;
                self.set_scc(c)?;
                self.op(Op::UConvert, self.t.u32, &[s])?
            }
            "s_and_b32" | "s_or_b32" | "s_xor_b32" | "s_andn2_b32" | "s_orn2_b32" | "s_nor_b32"
            | "s_nand_b32" | "s_xnor_b32" => {
                let r = self.bitop(n.trim_end_matches("_b32"), a, b)?;
                let c = self.nz(r)?;
                self.set_scc(c)?;
                r
            }
            "s_not_b32" => {
                let r = self.not(a)?;
                let c = self.nz(r)?;
                self.set_scc(c)?;
                r
            }
            "s_brev_b32" => self.op(Op::BitReverse, self.t.u32, &[a])?,
            "s_sext_i32_i8" | "s_sext_i32_i16" => {
                let (z, w) = (self.u(0), self.u(if n == "s_sext_i32_i8" { 8 } else { 16 }));
                self.op(Op::BitFieldSExtract, self.t.u32, &[a, z, w])?
            }
            "s_absdiff_i32" => {
                // D = |S0 - S1| (32-bit wrap); SCC = D != 0.
                let d = self.bin(Op::ISub, a, b)?;
                let di = self.op(Op::Bitcast, self.t.i32, &[d])?;
                let r = self.ext(self.t.i32, GLOp::SAbs, &[di])?;
                let r = self.bc_u(r)?;
                let c = self.nz(r)?;
                self.set_scc(c)?;
                r
            }
            "s_flbit_i32" => {
                // Leading sign-bit copies from bit 31; -1 for 0 / -1.
                let c31 = self.u(31);
                let sgn = self.bin(Op::ShiftRightArithmetic, a, c31)?;
                let x = self.bin(Op::BitwiseXor, a, sgn)?;
                let m = self.ext(self.t.u32, GLOp::FindUMsb, &[x])?;
                let neg = self.u(u32::MAX);
                let none = self.bin(Op::IEqual, m, neg)?;
                let p = self.bin(Op::ISub, c31, m)?;
                self.sel(self.t.u32, none, neg, p)?
            }
            "s_ff1_i32_b32" => self.ext(self.t.u32, GLOp::FindILsb, &[a])?,
            "s_ff1_i32_b64" => {
                let hi = self.s_src(i, 0, 1)?;
                let l = self.ext(self.t.u32, GLOp::FindILsb, &[a])?;
                let h = self.ext(self.t.u32, GLOp::FindILsb, &[hi])?;
                let c32 = self.u(32);
                let h32 = self.bin(Op::IAdd, h, c32)?;
                let neg = self.u(u32::MAX);
                let hn = self.bin(Op::IEqual, h, neg)?;
                let h32 = self.sel(self.t.u32, hn, neg, h32)?;
                let ln = self.bin(Op::IEqual, l, neg)?;
                self.sel(self.t.u32, ln, h32, l)?
            }
            "s_flbit_i32_b32" => {
                let m = self.ext(self.t.u32, GLOp::FindUMsb, &[a])?;
                let neg = self.u(u32::MAX);
                let none = self.bin(Op::IEqual, m, neg)?;
                let c31 = self.u(31);
                let p = self.bin(Op::ISub, c31, m)?;
                self.sel(self.t.u32, none, neg, p)?
            }
            "s_bcnt1_i32_b64" => {
                let hi = self.s_src(i, 0, 1)?;
                let l = self.op(Op::BitCount, self.t.u32, &[a])?;
                let h = self.op(Op::BitCount, self.t.u32, &[hi])?;
                let r = self.bin(Op::IAdd, l, h)?;
                let c = self.nz(r)?;
                self.set_scc(c)?;
                r
            }
            "s_bcnt1_i32_b32" => {
                let r = self.op(Op::BitCount, self.t.u32, &[a])?;
                let c = self.nz(r)?;
                self.set_scc(c)?;
                r
            }
            "s_abs_i32" => {
                let ai = self.op(Op::Bitcast, self.t.i32, &[a])?;
                let r = self.ext(self.t.i32, GLOp::SAbs, &[ai])?;
                let r = self.bc_u(r)?;
                let c = self.nz(r)?;
                self.set_scc(c)?;
                r
            }
            "s_bitset1_b32" | "s_bitset0_b32" => {
                let Operand::Sreg { idx, .. } = i.dst[0] else {
                    return unsup(i, "bitset");
                };
                let old = self.rd_s(idx)?;
                let m = self.u(31);
                let s = self.bin(Op::BitwiseAnd, a, m)?;
                let one = self.u(1);
                let bit = self.bin(Op::ShiftLeftLogical, one, s)?;
                if n == "s_bitset1_b32" {
                    self.bin(Op::BitwiseOr, old, bit)?
                } else {
                    let nb = self.not(bit)?;
                    self.bin(Op::BitwiseAnd, old, nb)?
                }
            }
            "s_bfe_u32" | "s_bfe_i32" => {
                let m = self.u(31);
                let off = self.bin(Op::BitwiseAnd, b, m)?;
                let (c16, c127) = (self.u(16), self.u(0x7f));
                let w = self.bin(Op::ShiftRightLogical, b, c16)?;
                let w = self.bin(Op::BitwiseAnd, w, c127)?;
                let r = self.bfe(a, off, w, n == "s_bfe_i32")?;
                let c = self.nz(r)?;
                self.set_scc(c)?;
                r
            }
            "s_bfm_b32" => {
                let m = self.u(31);
                let w = self.bin(Op::BitwiseAnd, a, m)?;
                let o = self.bin(Op::BitwiseAnd, b, m)?;
                let one = self.u(1);
                let x = self.bin(Op::ShiftLeftLogical, one, w)?;
                let x = self.bin(Op::ISub, x, one)?;
                self.bin(Op::ShiftLeftLogical, x, o)?
            }
            "s_min_u32" | "s_max_u32" | "s_min_i32" | "s_max_i32" => {
                let cop = match n {
                    "s_min_u32" => Op::ULessThan,
                    "s_max_u32" => Op::UGreaterThan,
                    "s_min_i32" => Op::SLessThan,
                    _ => Op::SGreaterThan,
                };
                let c = self.bin(cop, a, b)?;
                self.set_scc(c)?;
                self.sel(self.t.u32, c, a, b)?
            }
            "s_cselect_b32" => {
                let s = self.ld(self.scc)?;
                let c = self.nz(s)?;
                self.sel(self.t.u32, c, a, b)?
            }
            _ => return unsup(i, "SALU"),
        };
        self.wr_sdst(i, &[r])
    }

    fn s_add_overflow(&mut self, a: Word, b: Word, r: Word) -> R<Word> {
        // signed overflow: sign(a) == sign(b) && sign(r) != sign(a)
        let x1 = self.bin(Op::BitwiseXor, a, b)?;
        let nx1 = self.not(x1)?;
        let x2 = self.bin(Op::BitwiseXor, a, r)?;
        let x = self.bin(Op::BitwiseAnd, nx1, x2)?;
        let c31 = self.u(31);
        let s = self.bin(Op::ShiftRightLogical, x, c31)?;
        self.nz(s)
    }

    fn bitop(&mut self, n: &str, a: Word, b: Word) -> R<Word> {
        Ok(match n {
            "s_and" => self.bin(Op::BitwiseAnd, a, b)?,
            "s_or" => self.bin(Op::BitwiseOr, a, b)?,
            "s_xor" => self.bin(Op::BitwiseXor, a, b)?,
            "s_andn2" => {
                let nb = self.not(b)?;
                self.bin(Op::BitwiseAnd, a, nb)?
            }
            "s_orn2" => {
                let nb = self.not(b)?;
                self.bin(Op::BitwiseOr, a, nb)?
            }
            "s_nor" => {
                let x = self.bin(Op::BitwiseOr, a, b)?;
                self.not(x)?
            }
            "s_nand" => {
                let x = self.bin(Op::BitwiseAnd, a, b)?;
                self.not(x)?
            }
            "s_xnor" => {
                let x = self.bin(Op::BitwiseXor, a, b)?;
                self.not(x)?
            }
            _ => {
                return Err(EmitError::Unsupported {
                    offset: self.cur,
                    what: format!("bitop {n}"),
                });
            }
        })
    }

    fn bfe(&mut self, a: Word, off: Word, w: Word, signed: bool) -> R<Word> {
        // (a >> off) & ((1 << w) - 1) computed in 64 bits so w >= 32 works; signed: sign-extend from w.
        let a64 = self.op(Op::UConvert, self.t.u64, &[a])?;
        let off64 = self.op(Op::UConvert, self.t.u64, &[off])?;
        let w64 = self.op(Op::UConvert, self.t.u64, &[w])?;
        let sh = self.op(Op::ShiftRightLogical, self.t.u64, &[a64, off64])?;
        let one = self.c(self.t.u64, 1);
        let m = self.op(Op::ShiftLeftLogical, self.t.u64, &[one, w64])?;
        let m = self.op(Op::ISub, self.t.u64, &[m, one])?;
        let x = self.op(Op::BitwiseAnd, self.t.u64, &[sh, m])?;
        let x = self.op(Op::UConvert, self.t.u32, &[x])?;
        if !signed {
            return Ok(x);
        }
        let (z, c32) = (self.u(0), self.u(32));
        let wz = self.bin(Op::IEqual, w, z)?;
        let wc = self.ext(self.t.u32, GLOp::UMin, &[w, c32])?;
        let s = self.bin(Op::ISub, c32, wc)?;
        let y = self.bin(Op::ShiftLeftLogical, x, s)?;
        let y = self.bin(Op::ShiftRightArithmetic, y, s)?;
        let zero = self.u(0);
        self.sel(self.t.u32, wz, zero, y)
    }

    fn mul_hi(&mut self, a: Word, b: Word) -> R<Word> {
        let st = self.b.type_struct([self.t.u32, self.t.u32]);
        let r = self.op(Op::UMulExtended, st, &[a, b])?;
        self.b
            .composite_extract(self.t.u32, None, r, [1])
            .map_err(berr)
    }

    fn cmp_int(&mut self, cc: &str, a: Word, b: Word) -> R<Word> {
        let (c, ty) = cc.split_once('_').unwrap_or((cc, "u32"));
        let s = ty.starts_with('i');
        let op = match (c, s) {
            ("eq", _) => Op::IEqual,
            ("lg" | "ne", _) => Op::INotEqual,
            ("gt", false) => Op::UGreaterThan,
            ("gt", true) => Op::SGreaterThan,
            ("ge", false) => Op::UGreaterThanEqual,
            ("ge", true) => Op::SGreaterThanEqual,
            ("lt", false) => Op::ULessThan,
            ("lt", true) => Op::SLessThan,
            ("le", false) => Op::ULessThanEqual,
            ("le", true) => Op::SLessThanEqual,
            ("f", _) => return Ok(self.bool_c(false)),
            ("t", _) => return Ok(self.bool_c(true)),
            _ => {
                return Err(EmitError::Unsupported {
                    offset: self.cur,
                    what: format!("compare {cc}"),
                });
            }
        };
        self.bin(op, a, b)
    }

    fn saveexec(&mut self, i: &Instruction) -> R<()> {
        let n = i.name;
        let w = if n.ends_with("b64") { 2u8 } else { 1 };
        let mut new = vec![];
        let mut saved = vec![];
        for d in 0..w {
            let s0 = self.s_src(i, 0, d)?;
            let e = self.rd_s(sreg::EXEC_LO + d)?;
            saved.push(e);
            let r = if n.starts_with("s_and_saveexec") {
                self.bin(Op::BitwiseAnd, s0, e)?
            } else if n.starts_with("s_or_saveexec") {
                self.bin(Op::BitwiseOr, s0, e)?
            } else if n.starts_with("s_andn2_wrexec") {
                // EXEC = S0 & ~EXEC ; SDST = EXEC (new)
                let ne = self.not(e)?;
                self.bin(Op::BitwiseAnd, s0, ne)?
            } else if n.starts_with("s_andn2_saveexec") {
                let ne = self.not(e)?;
                self.bin(Op::BitwiseAnd, s0, ne)?
            } else if n.starts_with("s_xor_saveexec") {
                self.bin(Op::BitwiseXor, s0, e)?
            } else {
                return unsup(i, "saveexec variant");
            };
            new.push(r);
        }
        let any = if w == 2 {
            self.bin(Op::BitwiseOr, new[0], new[1])?
        } else {
            new[0]
        };
        let c = self.nz(any)?;
        self.set_scc(c)?;
        for d in 0..w {
            self.wr_s(sreg::EXEC_LO + d, new[d as usize])?;
        }
        let out = if n.contains("wrexec") { new } else { saved };
        self.wr_sdst(i, &out)
    }

    // ---------------------------------------------------------------- SMEM
    fn smem(&mut self, i: &Instruction, k: usize) -> R<()> {
        let Extra::Smem { offset, .. } = i.extra else {
            return unsup(i, "SMEM");
        };
        // Cache controls and timers (s_dcache_inv, s_gl1_inv, s_memtime,
        // s_atc_probe) have no data destination or no base: unsupported.
        let Some(&Operand::Sreg { idx: dst, count }) = i.dst.first() else {
            return unsup(i, "SMEM op");
        };
        let Some(&Operand::Sreg { idx: base, .. }) = i.src.first() else {
            return unsup(i, "SMEM op");
        };
        let soff = if i.src.len() > 1 {
            self.cval(&i.src[1].clone(), 0, false)?
        } else {
            self.u(0)
        };
        let off = self.u(offset as u32);
        let off = self.bin(Op::IAdd, off, soff)?;
        let mut vals = vec![];
        if i.name.starts_with("s_load") {
            if self.vkd3d.is_some() && self.vkd3d_smem(i, k, base, dst, count, off)? {
                return Ok(());
            }
            let lo = self.rd_s(base)?;
            let fetch = self.vkd3d.is_none() && self.window_fetch.contains(&k);
            if self.sampler_fetch.contains(&k) {
                // Sampler window (ABI 4): byte offset in the 32-bit table
                // pointer, bounded by the window size in 64-bit arithmetic so
                // a 32-bit wrap cannot land back inside the window.
                let lo64 = self.op(Op::UConvert, self.t.u64, &[lo])?;
                let off = self.add64(lo64, off)?;
                let limit = self.op(Op::UConvert, self.t.u64, &[self.mirror_bytes[1]])?;
                let window = self.sampler_window;
                for d in 0..count {
                    let c = self.u(4 * d as u32);
                    let at = self.add64(off, c)?;
                    let four = self.u(4);
                    let end = self.add64(at, four)?;
                    let ok = self.bin(Op::ULessThanEqual, end, limit)?;
                    let addr = self.op(Op::IAdd, self.t.u64, &[window, at])?;
                    vals.push(self.psb_load_if(ok, addr)?);
                }
            } else if fetch && self.hybrid {
                let bit = self.u(0x8000_0000);
                let tag = self.bin(Op::BitwiseAnd, lo, bit)?;
                let sampler = self.nz(tag)?;
                let mask = self.u(0x7fff_ffff);
                let base = self.bin(Op::BitwiseAnd, lo, mask)?;
                let window = self.sel(self.t.u64, sampler, self.sampler_window, self.window)?;
                let limit = self.sel(
                    self.t.u32,
                    sampler,
                    self.mirror_bytes[1],
                    self.mirror_bytes[0],
                )?;
                let base = self.op(Op::UConvert, self.t.u64, &[base])?;
                let offset = self.add64(base, off)?;
                let limit = self.op(Op::UConvert, self.t.u64, &[limit])?;
                for d in 0..count {
                    let c = self.u(4 * d as u32);
                    let at = self.add64(offset, c)?;
                    let four = self.u(4);
                    let end = self.add64(at, four)?;
                    let ok = self.bin(Op::ULessThanEqual, end, limit)?;
                    let addr = self.op(Op::IAdd, self.t.u64, &[window, at])?;
                    vals.push(self.psb_load_if(ok, addr)?);
                }
            } else {
                let base = if fetch {
                    self.add64(self.window, lo)?
                } else {
                    let hi = self.rd_s(base + 1)?;
                    self.u64_of(lo, hi)?
                };
                let addr = self.add64(base, off)?;
                let (addr, mapped) = if !fetch && self.title_accesses.contains(&k) {
                    let bytes = self.u(4 * count as u32);
                    let active = self.bool_c(true);
                    let (addr, ok) = self.translate_va(addr, bytes, active)?;
                    (addr, Some(ok))
                } else {
                    (addr, None)
                };
                // Compute table window (ABI 6): the fetch must end inside the
                // window (`PC_TABLE_BYTES`, 0 = unbounded), else it reads 0.
                // A table pointer the host did not set as expected (a heap
                // SGPR covered by a root V#: 0xffffffff) or a bindless index
                // past the mirror must not read arbitrary device memory as
                // descriptors.
                let bound = match (fetch, self.table_bytes) {
                    (true, Some(tb)) => {
                        let lo64 = self.op(Op::UConvert, self.t.u64, &[lo])?;
                        let rel = self.add64(lo64, off)?;
                        let tb64 = self.op(Op::UConvert, self.t.u64, &[tb])?;
                        let z = self.u(0);
                        let unbounded = self.bin(Op::IEqual, tb, z)?;
                        Some((rel, tb64, unbounded))
                    }
                    _ => None,
                };
                for d in 0..count {
                    let c = self.u(4 * d as u32);
                    let a = self.add64(addr, c)?;
                    if let Some((rel, tb64, unbounded)) = bound {
                        let end = self.u(4 * d as u32 + 4);
                        let end = self.add64(rel, end)?;
                        let inside = self.bin(Op::ULessThanEqual, end, tb64)?;
                        let ok = self.bin(Op::LogicalOr, unbounded, inside)?;
                        vals.push(self.psb_load_if(ok, a)?);
                    } else if let Some(ok) = mapped {
                        vals.push(self.psb_load_if(ok, a)?);
                    } else if self.hybrid {
                        let zero = self.c(self.t.u64, 0);
                        let valid = self.bin(Op::INotEqual, base, zero)?;
                        vals.push(self.psb_load_if(valid, a)?);
                    } else if self.code_table.is_some() && self.ac_tbl_var == 0 {
                        let tr = self.bool_c(true);
                        vals.push(self.psb_load_if(tr, a)?);
                    } else {
                        vals.push(self.psb_load(a)?);
                    }
                }
            }
        } else if i.name.starts_with("s_buffer_load") {
            // Scalar buffer range: num_records bytes, or num_records * stride
            // bytes when the V# has a stride (title CBVs carry stride 16).
            // In 64 bits: a large num_records x stride must not wrap to a
            // small range.
            let (a, stride, num, _) = self.vsharp(base)?;
            let root = self.root_limit(k)?;
            let z = self.u(0);
            let strided = self.bin(Op::INotEqual, stride, z)?;
            let u64t = self.t.u64;
            let num64 = self.op(Op::UConvert, u64t, &[num])?;
            let stride64 = self.op(Op::UConvert, u64t, &[stride])?;
            let bytes = self.op(Op::IMul, u64t, &[num64, stride64])?;
            let num = self.sel(u64t, strided, bytes, num64)?;
            for d in 0..count {
                let c4 = self.u(4 * d as u32);
                let o = self.bin(Op::IAdd, off, c4)?;
                if self.vkd3d.is_some()
                    && let Some(v) = self.vkd3d_buffer_word(i, k, o, base)?
                {
                    vals.push(v);
                    continue;
                }
                // Range test on the unwrapped offset.
                let off64 = self.op(Op::UConvert, u64t, &[off])?;
                let c4_64 = self.op(Op::UConvert, u64t, &[c4])?;
                let o64 = self.op(Op::IAdd, u64t, &[off64, c4_64])?;
                let mut ok = self.bin(Op::ULessThan, o64, num)?;
                if let Some(lim) = root {
                    let four = self.u(4);
                    let inside = self.root_ok(lim, o64, four)?;
                    ok = self.bin(Op::LogicalAnd, ok, inside)?;
                }
                let ad = self.add64(a, o)?;
                let (ad, ok) = self.map_if_title(k, ad, 4, ok)?;
                vals.push(self.psb_load_if(ok, ad)?);
            }
        } else {
            return unsup(i, "SMEM op");
        }
        for (d, v) in vals.into_iter().enumerate() {
            self.wr_s(dst + d as u8, v)?;
        }
        Ok(())
    }

    // ------------------------------------------------------------------ DS
    /// `ds_swizzle_b32`: offset[15] set = quad permute (2 bits per lane of the
    /// quad); else bit-mask mode within 32 lanes: src = ((l & and) | or) ^ xor.
    fn ds_swizzle(&mut self, i: &Instruction, off: u32, act: Word) -> R<()> {
        self.materialize_all_v()?;
        let (Some(Operand::Vreg { idx: d, .. }), Some(Operand::Vreg { idx: a, .. })) =
            (i.dst.first().copied(), i.src.first().copied())
        else {
            return unsup(i, "ds_swizzle operands");
        };
        let l = self.sid;
        let src_lane = if off & 0x8000 != 0 {
            let q = self.u(3);
            let pos = self.bin(Op::BitwiseAnd, l, q)?;
            let c2 = self.u(2);
            let sh = self.bin(Op::IMul, pos, c2)?;
            let sel = self.u(off & 0xff);
            let x = self.bin(Op::ShiftRightLogical, sel, sh)?;
            let x = self.bin(Op::BitwiseAnd, x, q)?;
            let nq = self.u(!3);
            let base = self.bin(Op::BitwiseAnd, l, nq)?;
            self.bin(Op::BitwiseOr, base, x)?
        } else {
            let (and, or, xor) = (
                self.u(off & 0x1f),
                self.u(off >> 5 & 0x1f),
                self.u(off >> 10 & 0x1f),
            );
            let x = self.bin(Op::BitwiseAnd, l, and)?;
            let x = self.bin(Op::BitwiseOr, x, or)?;
            self.bin(Op::BitwiseXor, x, xor)?
        };
        let v = self.rd_v(a as u32)?;
        let r = self.shuffle(v, src_lane)?;
        self.wr_v_pred(d as u32, r, act)
    }

    /// `ds_append` / `ds_consume`: one LDS atomic per wave at
    /// `M0[15:0] + offset` adding (subtracting) the number of active lanes;
    /// every active lane receives the value before the operation.
    fn ds_append(&mut self, i: &Instruction) -> R<()> {
        let Extra::Ds {
            offset0,
            offset1,
            gds,
        } = i.extra
        else {
            return unsup(i, "DS");
        };
        if gds {
            return unsup(i, "GDS append/consume");
        }
        if self.lds == 0 {
            return unsup(i, "LDS access in a graphics stage");
        }
        let Some(&Operand::Vreg { idx: vd, .. }) = i.dst.first() else {
            return unsup(i, "append dst");
        };
        let mut cnt = {
            let e = self.rd_s(sreg::EXEC_LO)?;
            self.op(Op::BitCount, self.t.u32, &[e])?
        };
        if self.wave64 {
            let e = self.rd_s(sreg::EXEC_HI)?;
            let c = self.op(Op::BitCount, self.t.u32, &[e])?;
            cnt = self.bin(Op::IAdd, cnt, c)?;
        }
        let m0 = self.rd_s(sreg::M0)?;
        let m16 = self.u(0xffff);
        let base = self.bin(Op::BitwiseAnd, m0, m16)?;
        let off = self.u((offset1 as u32) << 8 | offset0 as u32);
        let a = self.bin(Op::IAdd, base, off)?;
        let z = self.u(0);
        let first = self.bin(Op::IEqual, self.sid, z)?;
        let ok = self.lds_in_range(a, 0, first)?;
        let old = self.if_load(ok, 1, |e| {
            let c2 = e.u(2);
            let dw = e.bin(Op::ShiftRightLogical, a, c2)?;
            let p = e.lds_ptr(dw)?;
            let sc = e.u(spirv::Scope::Workgroup as u32);
            let sem = e.u(0);
            let op = if i.name == "ds_append" {
                Op::AtomicIAdd
            } else {
                Op::AtomicISub
            };
            Ok(vec![e.op(op, e.t.u32, &[p, sc, sem, cnt])?])
        })?[0];
        let old = self.broadcast(old, z)?;
        let n = self.halves;
        for h in 0..n {
            self.set_half(h)?;
            let act = self.active()?;
            self.wr_v_pred(vd as u32, old, act)?;
        }
        self.set_half(0)?;
        self.subgroup_barrier()
    }

    /// `ds_bpermute_b32 vd, addr, data0 [offset]`: backward permute (pull).
    /// Each active lane reads `data0` from lane `((addr + offset) >> 2) & (W-1)`,
    /// returning 0 if that source lane is inactive in EXEC. Runs wave-wide so
    /// wave64 reads both halves of `data0` before writing `vd` (safe when
    /// `vd == data0` or `vd == addr`).
    fn ds_bpermute(&mut self, i: &Instruction) -> R<()> {
        self.materialize_all_v()?;
        let Extra::Ds {
            offset0, offset1, ..
        } = i.extra
        else {
            return unsup(i, "DS");
        };
        let (Some(Operand::Vreg { idx: vd, .. }), Some(&addr_op), Some(&data_op)) =
            (i.dst.first().copied(), i.src.first(), i.src.get(1))
        else {
            return unsup(i, "ds_bpermute operands");
        };
        let off = self.u((offset1 as u32) << 8 | offset0 as u32);
        let c2 = self.u(2);
        let c31 = self.u(31);
        let z = self.u(0);
        let one = self.u(1);
        let mask_lane = self.u(if self.wave64 { 63 } else { 31 });
        let exec_lo = self.rd_s(sreg::EXEC_LO)?;
        let exec_hi = if self.wave64 {
            self.rd_s(sreg::EXEC_HI)?
        } else {
            z
        };
        let n = self.halves;
        let mut addrs = [0u32; 2];
        let mut datas = [0u32; 2];
        for h in 0..n {
            self.set_half(h)?;
            addrs[h] = self.cval(&addr_op, 0, false)?;
            datas[h] = self.cval(&data_op, 0, false)?;
        }
        let mut results = [0u32; 2];
        for h in 0..n {
            let a = self.bin(Op::IAdd, addrs[h], off)?;
            let sl = self.bin(Op::ShiftRightLogical, a, c2)?;
            let sl = self.bin(Op::BitwiseAnd, sl, mask_lane)?;
            let idx32 = self.bin(Op::BitwiseAnd, sl, c31)?;
            let from_lo = self.shuffle(datas[0], idx32)?;
            let (val, src_exec) = if self.wave64 {
                let c32 = self.u(32);
                let is_hi = self.bin(Op::UGreaterThanEqual, sl, c32)?;
                let from_hi = if n == 2 {
                    self.shuffle(datas[1], idx32)?
                } else {
                    z
                };
                let v = self.sel(self.t.u32, is_hi, from_hi, from_lo)?;
                let ex = self.sel(self.t.u32, is_hi, exec_hi, exec_lo)?;
                (v, ex)
            } else {
                (from_lo, exec_lo)
            };
            let bit = self.bin(Op::ShiftRightLogical, src_exec, idx32)?;
            let bit = self.bin(Op::BitwiseAnd, bit, one)?;
            let src_act = self.nz(bit)?;
            results[h] = self.sel(self.t.u32, src_act, val, z)?;
        }
        for (h, &res) in results.iter().enumerate().take(n) {
            self.set_half(h)?;
            let act = self.active()?;
            self.wr_v_pred(vd as u32, res, act)?;
        }
        self.set_half(0)
    }

    fn ds(&mut self, i: &Instruction) -> R<()> {
        let Extra::Ds {
            offset0, offset1, ..
        } = i.extra
        else {
            return unsup(i, "DS");
        };
        let n = i.name;
        if n.contains("addtid") {
            // M0-based lane-addressed LDS ops: no address VGPR.
            return unsup(i, "DS addtid");
        }
        let act = self.active()?;
        if n == "ds_swizzle_b32" {
            return self.ds_swizzle(i, (offset1 as u32) << 8 | offset0 as u32, act);
        }
        if self.lds == 0 {
            return unsup(i, "LDS access in a graphics stage");
        }
        let Some(&addr_op) = i.src.first() else {
            return unsup(i, "DS op");
        };
        let addr = self.cval(&addr_op, 0, false)?;
        let two = n.contains("2_") || n.contains("2st64");
        let unit: u32 =
            if n.contains("b64") { 8 } else { 4 } * if n.contains("st64") { 64 } else { 1 };
        let offs: Vec<u32> = if two {
            vec![offset0 as u32 * unit, offset1 as u32 * unit]
        } else {
            vec![(offset1 as u32) << 8 | offset0 as u32]
        };
        let elem_dw: u32 = if n.contains("b128") {
            4
        } else if n.contains("b96") {
            3
        } else if n.contains("b64") {
            2
        } else {
            1
        };
        if n.starts_with("ds_read") {
            let Operand::Vreg { idx: vd, .. } = i.dst[0] else {
                return unsup(i, "DS dst");
            };
            let mut out = vec![];
            for &o in &offs {
                let oc = self.u(o);
                let a = self.bin(Op::IAdd, addr, oc)?;
                for d in 0..elem_dw {
                    let c = self.u(4 * d);
                    let ad = self.bin(Op::IAdd, a, c)?;
                    let ok = self.lds_in_range(a, d, act)?;
                    let v = self.if_load(ok, 1, |e| {
                        let two_ = e.u(2);
                        let dw = e.bin(Op::ShiftRightLogical, ad, two_)?;
                        let p = e.lds_ptr(dw)?;
                        Ok(vec![e.ld(p)?])
                    })?;
                    out.push(v[0]);
                }
            }
            for (k, v) in out.into_iter().enumerate() {
                self.wr_v_pred(vd as u32 + k as u32, v, act)?;
            }
            return Ok(());
        }
        if n.starts_with("ds_write") {
            let data: Vec<Operand> = i.src[1..].to_vec();
            for (j, &o) in offs.iter().enumerate() {
                let oc = self.u(o);
                let a = self.bin(Op::IAdd, addr, oc)?;
                for d in 0..elem_dw {
                    let v = self.cval(&data[j], d as u8, false)?;
                    let c = self.u(4 * d);
                    let ad = self.bin(Op::IAdd, a, c)?;
                    let ok = self.lds_in_range(a, d, act)?;
                    self.if_then(ok, |e| {
                        let two_ = e.u(2);
                        let dw = e.bin(Op::ShiftRightLogical, ad, two_)?;
                        let p = e.lds_ptr(dw)?;
                        e.st(p, v)
                    })?;
                }
            }
            return self.subgroup_barrier();
        }
        let base = n.strip_prefix("ds_").unwrap_or("").replace("_rtn", "");
        if !two
            && matches!(
                base.as_str(),
                "add_u32"
                    | "sub_u32"
                    | "min_u32"
                    | "max_u32"
                    | "min_i32"
                    | "max_i32"
                    | "and_b32"
                    | "or_b32"
                    | "xor_b32"
                    | "wrxchg_b32"
                    | "cmpst_b32"
            )
        {
            let rtn = n.contains("_rtn");
            let oc = self.u(offs[0]);
            let ad = self.bin(Op::IAdd, addr, oc)?;
            let ok = self.lds_in_range(ad, 0, act)?;
            let val = self.cval(&i.src[1], 0, false)?;
            // ds_cmpst: DATA0 = compare value, DATA1 = value stored on match.
            let cmpst = if base == "cmpst_b32" {
                let Some(d1) = i.src.get(2).copied() else {
                    return unsup(i, "ds_cmpst data");
                };
                Some(self.cval(&d1, 0, false)?)
            } else {
                None
            };
            let r = self.if_load(ok, 1, |e| {
                let two_ = e.u(2);
                let dw = e.bin(Op::ShiftRightLogical, ad, two_)?;
                let p = e.lds_ptr(dw)?;
                let sc = e.u(spirv::Scope::Workgroup as u32);
                let sem = e.u(0);
                let u = e.t.u32;
                let r = match base.as_str() {
                    "add_u32" => e.b.atomic_i_add(u, None, p, sc, sem, val),
                    "sub_u32" => e.b.atomic_i_sub(u, None, p, sc, sem, val),
                    "min_u32" => e.b.atomic_u_min(u, None, p, sc, sem, val),
                    "max_u32" => e.b.atomic_u_max(u, None, p, sc, sem, val),
                    "min_i32" => e.b.atomic_s_min(u, None, p, sc, sem, val),
                    "max_i32" => e.b.atomic_s_max(u, None, p, sc, sem, val),
                    "and_b32" => e.b.atomic_and(u, None, p, sc, sem, val),
                    "or_b32" => e.b.atomic_or(u, None, p, sc, sem, val),
                    "wrxchg_b32" => e.b.atomic_exchange(u, None, p, sc, sem, val),
                    "cmpst_b32" => {
                        let src = cmpst.unwrap();
                        e.b.atomic_compare_exchange(u, None, p, sc, sem, sem, src, val)
                    }
                    _ => e.b.atomic_xor(u, None, p, sc, sem, val),
                }
                .map_err(berr)?;
                Ok(vec![r])
            })?;
            if rtn {
                let Some(Operand::Vreg { idx: vd, .. }) = i.dst.first().copied() else {
                    return unsup(i, "DS atomic dst");
                };
                self.wr_v_pred(vd as u32, r[0], act)?;
            }
            return self.subgroup_barrier();
        }
        unsup(i, "DS op")
    }

    // --------------------------------------------------------------- MUBUF
    /// FLAT / GLOBAL memory (64-bit device addresses; the FLAT segment is
    /// treated as global: no LDS or scratch aperture is mapped). Address =
    /// saddr + zext(vaddr32) + offset, or vaddr64 + offset without saddr.
    fn flat(&mut self, i: &Instruction, k: usize) -> R<()> {
        let Extra::Flat {
            offset, seg, glc, ..
        } = i.extra
        else {
            return unsup(i, "FLAT");
        };
        if seg == crate::isa::FlatSeg::Scratch {
            return unsup(i, "scratch memory");
        }
        let n = i.name;
        let op = n.split_once('_').map_or(n, |x| x.1);
        if op.contains("addtid") {
            return unsup(i, "FLAT addtid");
        }
        let store = op.starts_with("store");
        let atomic = op.starts_with("atomic");
        let Some(&Operand::Vreg {
            idx: va,
            count: vac,
        }) = i.src.first()
        else {
            return unsup(i, "FLAT vaddr");
        };
        let saddr = match i.src.last() {
            Some(&Operand::Sreg { idx, .. }) if i.src.len() > 1 => Some(idx),
            _ => None,
        };
        let act = self.active()?;
        let lo = self.rd_v(va as u32)?;
        // A load from `{s_table + v, 0}` (resources.rs: a run-time table
        // fetch): the table window plus the 32-bit low half, bounded like an
        // `s_load` from the window, never the raw address (with the host's
        // window offset in the table SGPR that is unmapped: Xid 109,
        // story-loading.md §12.10).
        if self.vkd3d.is_none() && self.window_fetch.contains(&k) && !store && !atomic {
            return self.flat_table_load(i, op, lo, offset as i32, act);
        }
        let base = match saddr {
            Some(sa) => {
                let (b0, b1) = (self.rd_s(sa)?, self.rd_s(sa + 1)?);
                let b = self.u64_of(b0, b1)?;
                self.add64(b, lo)?
            }
            None if vac >= 2 => {
                let hi = self.rd_v(va as u32 + 1)?;
                self.u64_of(lo, hi)?
            }
            None => return unsup(i, "FLAT 32-bit vaddr"),
        };
        let o = self.c(self.t.u64, offset as i64 as u64);
        let addr = self.op(Op::IAdd, self.t.u64, &[base, o])?;
        let sub = |e: &mut Self, a: Word| -> R<(Word, Word)> {
            // (dword-aligned address, bit shift of byte a within it)
            let m = e.c(e.t.u64, !3u64);
            let al = e.op(Op::BitwiseAnd, e.t.u64, &[a, m])?;
            let lo = e.op(Op::UConvert, e.t.u32, &[a])?;
            let (c3, c8) = (e.u(3), e.u(8));
            let b = e.bin(Op::BitwiseAnd, lo, c3)?;
            Ok((al, e.bin(Op::IMul, b, c8)?))
        };
        if atomic {
            let Some(&Operand::Vreg { idx: vd, .. }) = i.src.get(1) else {
                return unsup(i, "FLAT atomic data");
            };
            let a = op.trim_start_matches("atomic_");
            if a.ends_with("x2") {
                return unsup(i, "64-bit FLAT atomic");
            }
            let val = self.rd_v(vd as u32)?;
            let cmp = if a == "cmpswap" {
                Some(self.rd_v(vd as u32 + 1)?)
            } else {
                None
            };
            let aop = match a {
                "add" => Op::AtomicIAdd,
                "sub" => Op::AtomicISub,
                "umax" => Op::AtomicUMax,
                "umin" => Op::AtomicUMin,
                "smax" => Op::AtomicSMax,
                "smin" => Op::AtomicSMin,
                "or" => Op::AtomicOr,
                "and" => Op::AtomicAnd,
                "xor" => Op::AtomicXor,
                "swap" => Op::AtomicExchange,
                "cmpswap" => Op::AtomicCompareExchange,
                _ => return unsup(i, "FLAT atomic"),
            };
            let (addr, mapped) = self.map_if_title(k, addr, 4, act)?;
            let r = self.if_load(mapped, 1, |e| {
                let p = e.psb_atomic_ptr(addr)?;
                let sc = e.u(spirv::Scope::Device as u32);
                let sem = e.u(0);
                let v = match cmp {
                    Some(c) => e.op(aop, e.t.u32, &[p, sc, sem, sem, val, c])?,
                    None => e.op(aop, e.t.u32, &[p, sc, sem, val])?,
                };
                Ok(vec![v])
            })?;
            if glc && let Some(&Operand::Vreg { idx: d, .. }) = i.dst.first() {
                self.wr_v_pred(d as u32, r[0], act)?;
            }
            return Ok(());
        }
        if store {
            let Some(&Operand::Vreg { idx: vd, .. }) = i.src.get(1) else {
                return unsup(i, "FLAT store data");
            };
            let bits = match op {
                "store_byte" => 8,
                "store_short" => 16,
                "store_byte_d16_hi" | "store_short_d16_hi" => {
                    return unsup(i, "FLAT d16_hi store");
                }
                _ => 32,
            };
            let nd = crate::isa::mem_dwords(n) as u32;
            let mut vals = vec![];
            for d in 0..nd {
                vals.push(self.rd_v(vd as u32 + d)?);
            }
            if bits == 32 {
                let (addr, mapped) = self.map_if_title(k, addr, 4 * nd, act)?;
                for (d, &v) in vals.iter().enumerate() {
                    let c = self.u(4 * d as u32);
                    let a = self.add64(addr, c)?;
                    self.psb_store_if(mapped, a, v)?;
                }
                return Ok(());
            }
            let (al, sh) = sub(self, addr)?;
            let (al, mapped) = self.map_if_title(k, al, 4, act)?;
            return self.if_then(mapped, |e| {
                let m = e.u(((1u64 << bits) - 1) as u32);
                let v = e.bin(Op::BitwiseAnd, vals[0], m)?;
                let v = e.bin(Op::ShiftLeftLogical, v, sh)?;
                let mk = e.bin(Op::ShiftLeftLogical, m, sh)?;
                let keep = e.not(mk)?;
                let p = e.psb_atomic_ptr(al)?;
                let sc = e.u(spirv::Scope::Device as u32);
                let sem = e.u(0);
                e.op(Op::AtomicAnd, e.t.u32, &[p, sc, sem, keep])?;
                e.op(Op::AtomicOr, e.t.u32, &[p, sc, sem, v])?;
                Ok(())
            });
        }
        let Some(&Operand::Vreg { idx: vd, count }) = i.dst.first() else {
            return unsup(i, "FLAT load dst");
        };
        let small = match op {
            "load_ubyte" => Some((8, false)),
            "load_sbyte" => Some((8, true)),
            "load_ushort" => Some((16, false)),
            "load_sshort" => Some((16, true)),
            _ if op.contains("d16") => return unsup(i, "FLAT d16 load"),
            _ => None,
        };
        if let Some((bits, signed)) = small {
            let (al, sh) = sub(self, addr)?;
            let (al, mapped) = self.map_if_title(k, al, 4, act)?;
            let w = self.psb_load_if(mapped, al)?;
            let wd = self.u(bits);
            let r = if signed {
                self.op(Op::BitFieldSExtract, self.t.u32, &[w, sh, wd])?
            } else {
                self.op(Op::BitFieldUExtract, self.t.u32, &[w, sh, wd])?
            };
            return self.wr_v_pred(vd as u32, r, act);
        }
        let nd = (crate::isa::mem_dwords(n) as u32).min(count as u32);
        let (addr, mapped) = self.map_if_title(k, addr, 4 * nd, act)?;
        let mut vals = Vec::with_capacity(nd as usize);
        for d in 0..nd {
            let c = self.u(4 * d);
            let a = self.add64(addr, c)?;
            vals.push(self.psb_load_if(mapped, a)?);
        }
        for (d, v) in vals.into_iter().enumerate() {
            self.wr_v_pred(vd as u32 + d as u32, v, act)?;
        }
        Ok(())
    }

    /// FLAT/GLOBAL load whose address is a table pointer plus a per-lane
    /// value (`lo`, high half 0): reads the table window at that offset.
    /// Compute: bounded by `PC_TABLE_BYTES` (0 = unbounded); hybrid graphics:
    /// bit 31 selects the sampler window, as in `smem`. Out-of-window lanes
    /// read 0.
    fn flat_table_load(
        &mut self,
        i: &Instruction,
        op: &str,
        lo: Word,
        offset: i32,
        act: Word,
    ) -> R<()> {
        let Some(&Operand::Vreg { idx: vd, count }) = i.dst.first() else {
            return unsup(i, "FLAT load dst");
        };
        let (bytes, small) = match op {
            "load_ubyte" => (1, Some((8, false))),
            "load_sbyte" => (1, Some((8, true))),
            "load_ushort" => (2, Some((16, false))),
            "load_sshort" => (2, Some((16, true))),
            _ if op.contains("d16") => return unsup(i, "FLAT d16 load"),
            _ => (4 * crate::isa::mem_dwords(i.name) as u32, None),
        };
        let u64t = self.t.u64;
        let (window, lo, limit) = if self.hybrid {
            let bit = self.u(0x8000_0000);
            let tag = self.bin(Op::BitwiseAnd, lo, bit)?;
            let sampler = self.nz(tag)?;
            let mask = self.u(0x7fff_ffff);
            let lo = self.bin(Op::BitwiseAnd, lo, mask)?;
            let window = self.sel(u64t, sampler, self.sampler_window, self.window)?;
            let limit = self.sel(
                self.t.u32,
                sampler,
                self.mirror_bytes[1],
                self.mirror_bytes[0],
            )?;
            (window, lo, Some(limit))
        } else {
            (self.window, lo, self.table_bytes)
        };
        let lo64 = self.op(Op::UConvert, u64t, &[lo])?;
        let o = self.c(u64t, offset as i64 as u64);
        let rel = self.op(Op::IAdd, u64t, &[lo64, o])?;
        let bound = match limit {
            Some(limit) => {
                let lim = self.op(Op::UConvert, u64t, &[limit])?;
                let unbounded = if self.hybrid {
                    None
                } else {
                    let z = self.u(0);
                    Some(self.bin(Op::IEqual, limit, z)?)
                };
                Some((lim, unbounded))
            }
            None => None,
        };
        let check = |e: &mut Self, at: Word, nbytes: u32| -> R<Word> {
            let Some((lim, unbounded)) = bound else {
                return Ok(act);
            };
            let n = e.c(u64t, nbytes as u64);
            let end = e.op(Op::IAdd, u64t, &[at, n])?;
            // `at < lim` rejects negative `offset` underflow (where `at` wraps
            // near u64::MAX and `at + n` would wrap back below `lim`).
            let no_underflow = e.bin(Op::ULessThan, at, lim)?;
            let end_ok = e.bin(Op::ULessThanEqual, end, lim)?;
            let inside = e.bin(Op::LogicalAnd, no_underflow, end_ok)?;
            let inside = match unbounded {
                Some(u) => e.bin(Op::LogicalOr, u, inside)?,
                None => inside,
            };
            e.bin(Op::LogicalAnd, act, inside)
        };
        if let Some((bits, signed)) = small {
            let ok = check(self, rel, bytes)?;
            let addr = self.op(Op::IAdd, u64t, &[window, rel])?;
            let m = self.c(self.t.u64, !3u64);
            let al = self.op(Op::BitwiseAnd, self.t.u64, &[addr, m])?;
            let a32 = self.op(Op::UConvert, self.t.u32, &[addr])?;
            let (c3, c8) = (self.u(3), self.u(8));
            let b = self.bin(Op::BitwiseAnd, a32, c3)?;
            let sh = self.bin(Op::IMul, b, c8)?;
            let w = self.psb_load_if(ok, al)?;
            let wd = self.u(bits);
            let r = if signed {
                self.op(Op::BitFieldSExtract, self.t.u32, &[w, sh, wd])?
            } else {
                self.op(Op::BitFieldUExtract, self.t.u32, &[w, sh, wd])?
            };
            return self.wr_v_pred(vd as u32, r, act);
        }
        let nd = (crate::isa::mem_dwords(i.name) as u32).min(count as u32);
        for d in 0..nd {
            let c = self.u(4 * d);
            let at = self.add64(rel, c)?;
            let ok = check(self, at, 4)?;
            let a = self.op(Op::IAdd, u64t, &[window, at])?;
            let v = self.psb_load_if(ok, a)?;
            self.wr_v_pred(vd as u32 + d, v, act)?;
        }
        Ok(())
    }

    fn mubuf(&mut self, i: &Instruction, k: usize) -> R<()> {
        let Extra::Mubuf {
            offset,
            offen,
            idxen,
            glc,
            ..
        } = i.extra
        else {
            return unsup(i, "MUBUF");
        };
        let n = i.name;
        let store = n.contains("store");
        let atomic = n.contains("atomic");
        // buffer_gl0_inv / buffer_gl1_inv carry no operands.
        if i.src.len() < 3 || (!store && !atomic && i.dst.is_empty()) {
            return unsup(i, "MUBUF op");
        }
        let (vdata, rest) = if store || atomic {
            (i.src[0], &i.src[1..])
        } else {
            (i.dst[0], &i.src[..])
        };
        if rest.len() < 3 {
            return unsup(i, "MUBUF op");
        }
        let (vaddr, srsrc, soffset) = (rest[0], rest[1], rest[2]);
        let Operand::Sreg { idx: rs, .. } = srsrc else {
            return unsup(i, "srsrc");
        };
        let Operand::Vreg { idx: vd, count } = vdata else {
            return unsup(i, "vdata");
        };
        let act = self.active()?;
        let soff = self.cval(&soffset, 0, false)?;
        let mut off = self.u(offset as u32);
        off = self.bin(Op::IAdd, off, soff)?;
        let index = if idxen {
            self.cval(&vaddr, 0, false)?
        } else {
            self.u(0)
        };
        if offen {
            let vo = self.cval(&vaddr, if idxen { 1 } else { 0 }, false)?;
            off = self.bin(Op::IAdd, off, vo)?;
        }
        if self.vkd3d.is_some() && !self.vkd3d_is_root_address(k) {
            if idxen || !n.starts_with("buffer_load_dword") {
                return Err(self.vkd3d_vector_buffer_error(i, k));
            }
            for d in 0..(crate::isa::mem_dwords(n) as u32).min(count as u32) {
                let delta = self.u(4 * d);
                let byte = self.bin(Op::IAdd, off, delta)?;
                let value = self.if_load(act, 1, |e| {
                    let Some(word) = e.vkd3d_buffer_word(i, k, byte, rs)? else {
                        return unsup(i, "vkd3d vector buffer has no descriptor");
                    };
                    Ok(vec![word])
                })?[0];
                self.wr_v_pred(vd as u32 + d, value, act)?;
            }
            return Ok(());
        }
        let (base, stride, num, oob) = self.vsharp(rs)?;
        let istr = self.bin(Op::IMul, index, stride)?;
        let istr64 = self.op(Op::UConvert, self.t.u64, &[istr])?;
        let base = self.op(Op::IAdd, self.t.u64, &[base, istr64])?;
        let dwords = crate::isa::mem_dwords(n) as u32;
        // V# built from a root descriptor's address: bounded by the size of
        // the memory behind it (abi.rs ABI 8), at `istr64 + offset` bytes.
        let root = self.root_limit(k)?;
        // `ok` and (when bounded) the `bytes` at offset `o` inside the bound.
        let root_ok = |e: &mut Self, ok: Word, o: Word, bytes: u32| -> R<Word> {
            let Some(lim) = root else {
                return Ok(ok);
            };
            let o64 = e.op(Op::UConvert, e.t.u64, &[o])?;
            let rel = e.op(Op::IAdd, e.t.u64, &[istr64, o64])?;
            let bytes = e.u(bytes);
            let inside = e.root_ok(lim, rel, bytes)?;
            e.bin(Op::LogicalAnd, ok, inside)
        };
        if let Some(shape) = abi::MubufShape::of(n) {
            let w3 = self.rd_s(rs + 3)?;
            let ifmt = match i.extra {
                Extra::Mubuf { format, .. } => format,
                _ => None,
            };
            let mut mb = Mb {
                shape,
                w3,
                ifmt,
                vd: vd as u32,
                count: count as u32,
                base,
                off,
                index,
                stride,
                num,
                oob,
                act,
                hact: act,
            };
            if let Some(lim) = root {
                // The whole element (its byte size per the format) must lie
                // inside the bound.
                let fword = self.mb_fword(&mb)?;
                let (wid, _) = self.mb_element(fword)?;
                let mut total = wid[0];
                for w in &wid[1..] {
                    total = self.bin(Op::IAdd, total, *w)?;
                }
                let (c7, c3, one) = (self.u(7), self.u(3), self.u(1));
                let b = self.bin(Op::IAdd, total, c7)?;
                let bytes = self.bin(Op::ShiftRightLogical, b, c3)?;
                let bytes = self.ext(self.t.u32, GLOp::UMax, &[bytes, one])?;
                let o64 = self.op(Op::UConvert, self.t.u64, &[off])?;
                let rel = self.op(Op::IAdd, self.t.u64, &[istr64, o64])?;
                let inside = self.root_ok(lim, rel, bytes)?;
                mb.hact = self.bin(Op::LogicalAnd, act, inside)?;
            }
            return if store {
                self.mubuf_store(&mb, self.title_accesses.contains(&k))
            } else {
                self.mubuf_load(&mb, self.title_accesses.contains(&k))
            };
        }
        if atomic {
            let aop = match n {
                "buffer_atomic_add" => Op::AtomicIAdd,
                "buffer_atomic_sub" => Op::AtomicISub,
                "buffer_atomic_umax" => Op::AtomicUMax,
                "buffer_atomic_umin" => Op::AtomicUMin,
                "buffer_atomic_smax" => Op::AtomicSMax,
                "buffer_atomic_smin" => Op::AtomicSMin,
                "buffer_atomic_or" => Op::AtomicOr,
                "buffer_atomic_and" => Op::AtomicAnd,
                "buffer_atomic_xor" => Op::AtomicXor,
                "buffer_atomic_swap" => Op::AtomicExchange,
                // DATA[0] = new value, DATA[1] = compare value.
                "buffer_atomic_cmpswap" => Op::AtomicCompareExchange,
                _ => return unsup(i, "buffer atomic"),
            };
            let ok = self.vs_in_range(off, index, stride, num, oob)?;
            let ok = self.bin(Op::LogicalAnd, ok, act)?;
            let ok = root_ok(self, ok, off, 4)?;
            let val = self.rd_v(vd as u32)?;
            let cmp = if aop == Op::AtomicCompareExchange {
                Some(self.rd_v(vd as u32 + 1)?)
            } else {
                None
            };
            let ad = self.add64(base, off)?;
            let (ad, ok) = self.map_if_title(k, ad, 4, ok)?;
            let r = self.if_load(ok, 1, |e| {
                let p = e.psb_atomic_ptr(ad)?;
                let sc = e.u(spirv::Scope::Device as u32);
                let sem = e.u(0);
                Ok(vec![match cmp {
                    Some(c) => e.op(aop, e.t.u32, &[p, sc, sem, sem, val, c])?,
                    None => e.op(aop, e.t.u32, &[p, sc, sem, val])?,
                }])
            })?;
            if glc {
                self.wr_v_pred(vd as u32, r[0], act)?;
            }
            return self.subgroup_barrier();
        }
        for d in 0..dwords.min(count as u32) {
            let c = self.u(4 * d);
            let o = self.bin(Op::IAdd, off, c)?;
            let ok = self.vs_in_range(o, index, stride, num, oob)?;
            let ok = self.bin(Op::LogicalAnd, ok, act)?;
            let ok = root_ok(self, ok, o, 4)?;
            let ad = self.add64(base, o)?;
            let (ad, ok) = self.map_if_title(k, ad, 4, ok)?;
            if store {
                let v = self.rd_v(vd as u32 + d)?;
                self.psb_store_if(ok, ad, v)?;
            } else {
                let v = self.psb_load_if(ok, ad)?;
                self.wr_v_pred(vd as u32 + d, v, act)?;
            }
        }
        if store {
            self.subgroup_barrier()?;
        }
        Ok(())
    }

    // ---------------------------------------------------------------- MIMG
    /// Compute image access of a non-2D dimension (ABI 3). The view's slot
    /// index is dword 0 of the T# the shader loaded (the host writes
    /// `{index, class}` into image slots of the table window); the arrays
    /// alias the 2D bindings (descriptor aliasing: the host writes each
    /// slot's view with its real type).
    fn mimg_dim(&mut self, i: &Instruction, k: usize) -> R<()> {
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
        let uses = self.uses.get(&k).cloned().unwrap_or_default();
        let res = uses.iter().find(|u| u.role == Role::Resource).cloned();
        let class = res.as_ref().and_then(|r| r.binding).map(|b| b.class());
        // Sampling, gathers and queries the compute paths below do not cover
        // (cube / 1D-array dims, depth compare, gradients, bias, gather4,
        // get_resinfo, image_load_mip on a sampled view) use the graphics
        // image path: compute slots hold the same `{slot index, class}`
        // words (ABI 3) and samplers come from `compute_sampler`.
        let sampling = n.starts_with("image_sample") || n.starts_with("image_gather4");
        let basic = matches!(dim, 0 | 1 | 2 | 5);
        if (sampling && !(basic && (n == "image_sample_lz" || n == "image_sample_l")))
            || n == "image_get_resinfo"
            || (n.starts_with("image_load_mip") && class != Some(BindingClass::UavInTable))
        {
            return self.mimg_gfx(i, k);
        }
        // (coordinate count, SPIR-V dim, arrayed)
        let (ncoord, sdim, arrayed) = match dim {
            0 => (1usize, Dim::Dim1D, 0u32),
            1 => (2, Dim::Dim2D, 0),
            2 => (3, Dim::Dim3D, 0),
            5 => (3, Dim::Dim2D, 1),
            _ => return unsup(i, &format!("image dim {dim} (compute)")),
        };
        let store = n.starts_with("image_store");
        let atomic = n.starts_with("image_atomic");
        let sample = n == "image_sample_lz" || n == "image_sample_l";
        if !(store || atomic || sample || n.starts_with("image_load"))
            || n.starts_with("image_load_mip")
        {
            return unsup(i, "image op (non-2D compute)");
        }
        let storage = store || atomic || (!sample && class != Some(BindingClass::SrvInTable));
        let regs: Vec<Operand> = if store || atomic {
            i.src.clone()
        } else {
            [i.dst.clone(), i.src.clone()].concat()
        };
        let Operand::Vreg { idx: vd, .. } = regs[0] else {
            return unsup(i, "image vdata");
        };
        let Some(&Operand::Sreg { idx: rsrc, .. }) = regs
            .iter()
            .skip(1)
            .find(|o| matches!(o, Operand::Sreg { count, .. } if *count >= 4))
        else {
            return unsup(i, "image resource operand");
        };
        let addr_regs: Vec<Operand> = regs[1..]
            .iter()
            .take_while(|o| matches!(o, Operand::Vreg { .. }))
            .copied()
            .collect();
        let coord = |e: &mut Self, c: usize| -> R<Word> {
            if a16 {
                let w = if nsa {
                    e.cval(&addr_regs[c / 2], 0, false)?
                } else {
                    e.cval(&addr_regs[0], (c / 2) as u8, false)?
                };
                let (o, s16) = (e.u(16 * (c as u32 % 2)), e.u(16));
                e.op(Op::BitFieldUExtract, e.t.u32, &[w, o, s16])
            } else if nsa {
                e.cval(&addr_regs[c], 0, false)
            } else {
                e.cval(&addr_regs[0], c as u8, false)
            }
        };
        let act = self.active()?;
        let index = self.rd_s(rsrc)?;
        let index = self.clamp_image_index(index)?;
        let mode = if atomic {
            2
        } else if storage {
            1
        } else {
            0
        };
        let (var, ty) = self.compute_image_array(sdim, arrayed, mode)?;
        let pimg = self.b.type_pointer(None, StorageClass::UniformConstant, ty);
        let ip = self
            .b
            .access_chain(pimg, None, var, [index])
            .map_err(berr)?;
        let img = self.b.load(ty, None, ip, None, vec![]).map_err(berr)?;
        let comps: Vec<u32> = (0..4).filter(|c| dmask >> c & 1 != 0).collect();
        let mut cs = vec![];
        for c in 0..ncoord {
            cs.push(coord(self, c)?);
        }
        let vec_of = |e: &mut Self, scalar: Word, v: Vec<Word>| -> R<Word> {
            if v.len() == 1 {
                return Ok(v[0]);
            }
            let vt = e.b.type_vector(scalar, v.len() as u32);
            e.b.composite_construct(vt, None, v).map_err(berr)
        };
        if sample {
            let smp = self.compute_sampler(i, k)?;
            let mut fs = vec![];
            for &c in &cs {
                fs.push(self.bc_f(c)?);
            }
            let lod = if n == "image_sample_l" {
                let c = coord(self, ncoord)?;
                self.bc_f(c)?
            } else {
                self.fc(0.0)
            };
            let f32t = self.t.f32;
            let uv = vec_of(self, f32t, fs)?;
            let sit = self.b.type_sampled_image(ty);
            let simg = self.b.sampled_image(sit, None, img, smp).map_err(berr)?;
            let texel = self
                .b
                .image_sample_explicit_lod(
                    self.t.v4f32,
                    None,
                    simg,
                    uv,
                    spirv::ImageOperands::LOD,
                    [SOp::IdRef(lod)],
                )
                .map_err(berr)?;
            return self.write_texel(vd as u32, texel, &comps, d16, act);
        }
        // Bounds: every coordinate below the view size (layers included).
        let u32t = self.t.u32;
        let st = if ncoord == 1 {
            u32t
        } else {
            self.b.type_vector(u32t, ncoord as u32)
        };
        let size = if storage {
            self.op(Op::ImageQuerySize, st, &[img])?
        } else {
            let z = self.u(0);
            self.op(Op::ImageQuerySizeLod, st, &[img, z])?
        };
        let mut ok = act;
        for (c, &x) in cs.iter().enumerate() {
            let lim = if ncoord == 1 {
                size
            } else {
                self.b
                    .composite_extract(u32t, None, size, [c as u32])
                    .map_err(berr)?
            };
            let inb = self.bin(Op::ULessThan, x, lim)?;
            ok = self.bin(Op::LogicalAnd, ok, inb)?;
        }
        let xyz = vec_of(self, u32t, cs)?;
        if atomic {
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
                // DATA[0] = new value, DATA[1] = compare value.
                "image_atomic_cmpswap" => Op::AtomicCompareExchange,
                _ => return unsup(i, "image atomic"),
            };
            let val = self.rd_v(vd as u32)?;
            let cmp = if op == Op::AtomicCompareExchange {
                Some(self.rd_v(vd as u32 + 1)?)
            } else {
                None
            };
            let r = self.if_load(ok, 1, |e| {
                let z = e.u(0);
                let p =
                    e.b.image_texel_pointer(e.t.ptr_img_u32_texel, None, ip, xyz, z)
                        .map_err(berr)?;
                let sc = e.u(spirv::Scope::Device as u32);
                let sem = e.u(0);
                let v = if let Some(cmp) = cmp {
                    e.op(op, e.t.u32, &[p, sc, sem, sem, val, cmp])?
                } else {
                    e.op(op, e.t.u32, &[p, sc, sem, val])?
                };
                Ok(vec![v])
            })?;
            if glc {
                self.wr_v_pred(vd as u32, r[0], act)?;
            }
            return self.subgroup_barrier();
        }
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
            self.if_then(ok, |e| {
                e.b.image_write(img, xyz, texel, None, vec![]).map_err(berr)
            })?;
            return self.subgroup_barrier();
        }
        let vals = self.if_load(ok, 4, |e| {
            let t = if storage {
                e.b.image_read(e.t.v4f32, None, img, xyz, None, vec![])
                    .map_err(berr)?
            } else {
                let z = e.u(0);
                e.b.image_fetch(
                    e.t.v4f32,
                    None,
                    img,
                    xyz,
                    Some(spirv::ImageOperands::LOD),
                    [SOp::IdRef(z)],
                )
                .map_err(berr)?
            };
            let mut out = vec![];
            for c in 0..4 {
                let f = e.b.composite_extract(e.t.f32, None, t, [c]).map_err(berr)?;
                out.push(e.bc_u(f)?);
            }
            Ok(out)
        })?;
        let mut fs = vec![];
        for v in vals {
            fs.push(self.bc_f(v)?);
        }
        let texel = self
            .b
            .composite_construct(self.t.v4f32, None, fs)
            .map_err(berr)?;
        self.write_texel(vd as u32, texel, &comps, d16, act)
    }

    /// Sampler of a compute sample/gather instruction. An immediate S# is a
    /// static sampler (set 1, [`Emitted::samplers`] order). An S# read from a
    /// sampler table or the bindless sampler heap (ABI 4: through the sampler
    /// window, see `smem`) carries its heap slot in dword 0, which indexes
    /// `sampler[]` of set [`abi::COMPUTE_SAMPLER_HEAP_SET`] (clamped).
    fn compute_sampler(&mut self, i: &Instruction, k: usize) -> R<Word> {
        let uses = self.uses.get(&k).cloned().unwrap_or_default();
        let Some(su) = uses.iter().find(|u| u.role == Role::Sampler) else {
            return unsup(i, "sampler");
        };
        let psamp = self
            .b
            .type_pointer(None, StorageClass::UniformConstant, self.t.sampler);
        if let Origin::Immediate(words) = &su.origin {
            let desc = SamplerDesc::decode([words[0], words[1], words[2], words[3]]);
            let si = match self.samplers.iter().position(|s| *s == desc) {
                Some(p) => p,
                None => {
                    self.samplers.push(desc);
                    self.samplers.len() - 1
                }
            } as u32;
            let sic = self.u(si);
            let sp = self
                .b
                .access_chain(psamp, None, self.samplers_var, [sic])
                .map_err(berr)?;
            return self
                .b
                .load(self.t.sampler, None, sp, None, vec![])
                .map_err(berr);
        }
        if !matches!(
            su.origin,
            Origin::Table { .. } | Origin::DynamicTable { .. }
        ) || self.sampler_fetch.is_empty()
        {
            return unsup(i, &format!("non-immediate sampler {:?}", su.origin));
        }
        let Some(Operand::Sreg { idx, .. }) = i.src.last().copied() else {
            return unsup(i, "sampler operand");
        };
        let w0 = self.rd_s(idx)?;
        let last = self.u(abi::SAMPLER_HEAP_SLOTS - 1);
        let index = self.ext(self.t.u32, GLOp::UMin, &[w0, last])?;
        let heap = self.compute_sampler_heap();
        let sp = self
            .b
            .access_chain(psamp, None, heap, [index])
            .map_err(berr)?;
        let smp = self
            .b
            .load(self.t.sampler, None, sp, None, vec![])
            .map_err(berr)?;
        // SGPR values are wave-uniform, not necessarily workgroup-uniform.
        self.vkd3d_nonuniform(smp, Capability::SampledImageArrayNonUniformIndexing);
        Ok(smp)
    }

    /// `sampler[SAMPLER_HEAP_SLOTS]` at set 2 binding 0 (compute, ABI 4).
    fn compute_sampler_heap(&mut self) -> Word {
        if self.sampler_heap_var != 0 {
            return self.sampler_heap_var;
        }
        let n = self.u(abi::SAMPLER_HEAP_SLOTS);
        let arr = self.b.type_array(self.t.sampler, n);
        let p = self
            .b
            .type_pointer(None, StorageClass::UniformConstant, arr);
        let id = self.b.id();
        let inst = SInst::new(
            Op::Variable,
            Some(p),
            Some(id),
            vec![SOp::StorageClass(StorageClass::UniformConstant)],
        );
        self.b.module_mut().types_global_values.push(inst);
        self.b.decorate(
            id,
            Decoration::DescriptorSet,
            [SOp::LiteralBit32(abi::COMPUTE_SAMPLER_HEAP_SET)],
        );
        self.b.decorate(
            id,
            Decoration::Binding,
            [SOp::LiteralBit32(abi::COMPUTE_SAMPLER_HEAP_BINDING)],
        );
        self.sampler_heap_var = id;
        id
    }

    /// Bindless array of a non-2D compute image type, aliasing the sampled
    /// (mode 0, binding 0), storage float (mode 1, binding 1), or storage
    /// R32ui (mode 2, binding 2) slot-indexed array of set 0.
    fn compute_image_array(&mut self, dim: Dim, arrayed: u32, mode: u8) -> R<(Word, Word)> {
        if dim == Dim::Dim2D && arrayed == 0 {
            let tys = [self.t.img_sampled, self.t.img_storage, self.t.img_u32];
            return Ok((self.imgs[mode as usize], tys[mode as usize]));
        }
        let key = (dim as u32, arrayed, mode);
        if let Some(&v) = self.dim_imgs.get(&key) {
            return Ok(v);
        }
        let storage = mode != 0;
        let st = if mode == 2 { self.t.u32 } else { self.t.f32 };
        let fmt = if mode == 2 {
            ImageFormat::R32ui
        } else {
            ImageFormat::Unknown
        };
        let it = self.b.type_image(
            st,
            dim,
            0,
            arrayed,
            0,
            if storage { 2 } else { 1 },
            fmt,
            None,
        );
        if dim == Dim::Dim1D {
            self.b.capability(if storage {
                Capability::Image1D
            } else {
                Capability::Sampled1D
            });
        }
        let ra = self.b.type_runtime_array(it);
        let p = self.b.type_pointer(None, StorageClass::UniformConstant, ra);
        let id = self.b.id();
        let inst = SInst::new(
            Op::Variable,
            Some(p),
            Some(id),
            vec![SOp::StorageClass(StorageClass::UniformConstant)],
        );
        self.b.module_mut().types_global_values.push(inst);
        self.b
            .decorate(id, Decoration::DescriptorSet, [SOp::LiteralBit32(abi::SET)]);
        let binding = match mode {
            0 => abi::BINDING_SAMPLED,
            1 => abi::BINDING_STORAGE,
            _ => abi::BINDING_STORAGE_U32,
        };
        self.b
            .decorate(id, Decoration::Binding, [SOp::LiteralBit32(binding)]);
        if storage {
            self.b.decorate(id, Decoration::Coherent, []);
        }
        self.dim_imgs.insert(key, (id, it));
        Ok((id, it))
    }

    /// `image_bvh(64)_intersect_ray`: the ray/node test of [`crate::bvh`],
    /// per lane, translating the entire node's title VA before reading it (the same
    /// operations in the same order, unfused, so it matches the reference
    /// bit for bit). Only active lanes whose node pointer is valid read
    /// memory; an fp32 box node's second half is read only for type 5.
    fn bvh(&mut self, i: &Instruction) -> R<()> {
        if matches!(i.extra, Extra::Mimg { a16: true, .. }) {
            return unsup(i, "BVH a16");
        }
        let wide = i.name == "image_bvh64_intersect_ray";
        let (Some(&Operand::Vreg { idx: vd, .. }), Some(&Operand::Sreg { idx: rs, .. })) =
            (i.dst.first(), i.src.last())
        else {
            return unsup(i, "BVH operands");
        };
        let mut regs = vec![];
        for o in &i.src[..i.src.len() - 1] {
            match *o {
                Operand::Vreg { idx, count } => {
                    regs.extend((0..count as u32).map(|c| idx as u32 + c))
                }
                _ => return unsup(i, "BVH address"),
            }
        }
        if regs.len() != if wide { 12 } else { 11 } {
            return unsup(i, "BVH address count");
        }
        let (f32t, u64t, boolt) = (self.t.f32, self.t.u64, self.t.bool_);
        let act = self.active()?;
        // Lane inputs (all read before the results are written: the result
        // VGPRs may overlap them).
        let mut v = vec![];
        for r in &regs {
            v.push(self.rd_v(*r)?);
        }
        let p = if wide { 2 } else { 1 };
        let mut f = vec![];
        for &x in &v[p..p + 10] {
            f.push(self.bc_f(x)?);
        }
        let extent = f[0];
        let (o, d, inv) = ([f[1], f[2], f[3]], [f[4], f[5], f[6]], [f[7], f[8], f[9]]);
        let mut w = vec![];
        for k in 0..4 {
            w.push(self.rd_s(rs + k)?);
        }
        // Descriptor fields.
        let (c8, c24, c0xff) = (self.u(8), self.u(24), self.u(0xff));
        let blo = self.bin(Op::ShiftLeftLogical, w[0], c8)?;
        let w1lo = self.bin(Op::BitwiseAnd, w[1], c0xff)?;
        let bhi0 = self.bin(Op::ShiftLeftLogical, w1lo, c8)?;
        let bhi1 = self.bin(Op::ShiftRightLogical, w[0], c24)?;
        let bhi = self.bin(Op::BitwiseOr, bhi0, bhi1)?;
        let base = self.u64_of(blo, bhi)?;
        let c23 = self.u(23);
        let g0 = self.bin(Op::ShiftRightLogical, w[1], c23)?;
        let grow = self.bin(Op::BitwiseAnd, g0, c0xff)?;
        let c31 = self.u(31);
        let s0 = self.bin(Op::ShiftRightLogical, w[1], c31)?;
        let sort = self.nz(s0)?;
        let c3ff = self.u(0x3ff);
        let lhi = self.bin(Op::BitwiseAnd, w[3], c3ff)?;
        let last = self.u64_of(w[2], lhi)?;
        let m0 = self.bin(Op::ShiftRightLogical, w[3], c24)?;
        let one = self.u(1);
        let m1 = self.bin(Op::BitwiseAnd, m0, one)?;
        let mode1 = self.nz(m1)?;
        // Node pointer: type, index, address.
        let zero = self.u(0);
        let hi = if wide { v[1] } else { zero };
        let ptr = self.u64_of(v[0], hi)?;
        let c7 = self.u(7);
        let ty = self.bin(Op::BitwiseAnd, v[0], c7)?;
        let s3 = self.c(u64t, 3);
        let idx = self.op(Op::ShiftRightLogical, u64t, &[ptr, s3])?;
        let s6 = self.c(u64t, 6);
        let off = self.op(Op::ShiftLeftLogical, u64t, &[idx, s6])?;
        let addr = self.op(Op::IAdd, u64t, &[base, off])?;
        let c5 = self.u(5);
        let ty_ok = self.bin(Op::ULessThanEqual, ty, c5)?;
        let in_range = self.op(Op::ULessThanEqual, boolt, &[idx, last])?;
        let valid = self.bin(Op::LogicalAnd, ty_ok, in_range)?;
        let read = self.bin(Op::LogicalAnd, act, valid)?;
        let is5 = self.bin(Op::IEqual, ty, c5)?;
        let (short, long) = (self.u(64), self.u(112));
        let bytes = self.sel(self.t.u32, is5, long, short)?;
        let no_wrap = self.op(Op::UGreaterThanEqual, boolt, &[addr, base])?;
        let read = self.bin(Op::LogicalAnd, read, no_wrap)?;
        let (addr, read) = self.translate_va(addr, bytes, read)?;
        let read_hi = self.bin(Op::LogicalAnd, read, is5)?;
        let load = |e: &mut Self, from: u64, n: u64| -> R<Vec<Word>> {
            let mut out = vec![];
            for k in from..from + n {
                let o = e.c(e.t.u64, 4 * k);
                let a = e.op(Op::IAdd, e.t.u64, &[addr, o])?;
                out.push(e.psb_load_raw(a)?);
            }
            Ok(out)
        };
        let mut node = self.if_load(read, 16, |e| load(e, 0, 16))?;
        node.extend(self.if_load(read_hi, 12, |e| load(e, 16, 12))?);

        // ---- box nodes (types 4, 5)
        let fzero = self.fc(0.0);
        let finf = self.fc(f32::INFINITY);
        let ulp = self.fc(1.0 / 8_388_608.0);
        let growf = self.op(Op::ConvertUToF, f32t, &[grow])?;
        let grow_step = self.bin(Op::FMul, growf, ulp)?;
        let grows = self.nz(grow)?;
        let nmin = |e: &mut Self, a: Word, b: Word| e.ext(e.t.f32, GLOp::NMin, &[a, b]);
        let nmax = |e: &mut Self, a: Word, b: Word| e.ext(e.t.f32, GLOp::NMax, &[a, b]);
        let umax = self.u(u32::MAX);
        let mut key = vec![];
        let mut kid = vec![];
        for c in 0..4usize {
            let mut lo = [0; 3];
            let mut hi = [0; 3];
            for k in 0..6usize {
                let x32 = self.bc_f(node[4 + 6 * c + k])?;
                let h = 6 * c + k;
                let x16 = self.h2f(node[4 + h / 2], h % 2 == 1)?;
                let x = self.sel(f32t, is5, x32, x16)?;
                if k < 3 { lo[k] = x } else { hi[k - 3] = x }
            }
            let mut near = [0; 3];
            let mut far = [0; 3];
            for a in 0..3 {
                let d1 = self.bin(Op::FSub, lo[a], o[a])?;
                let t1 = self.bin(Op::FMul, d1, inv[a])?;
                let d2 = self.bin(Op::FSub, hi[a], o[a])?;
                let t2 = self.bin(Op::FMul, d2, inv[a])?;
                near[a] = nmin(self, t1, t2)?;
                far[a] = nmax(self, t1, t2)?;
            }
            let n01 = nmax(self, near[0], near[1])?;
            let n012 = nmax(self, n01, near[2])?;
            let tmin = nmax(self, n012, fzero)?;
            let f01 = nmin(self, far[0], far[1])?;
            let tmax0 = nmin(self, f01, far[2])?;
            let abs = self.ext(f32t, GLOp::FAbs, &[tmax0])?;
            let gm = self.bin(Op::FMul, abs, grow_step)?;
            let grown = self.bin(Op::FAdd, tmax0, gm)?;
            let tmax1 = self.sel(f32t, grows, grown, tmax0)?;
            let tmax = nmin(self, tmax1, extent)?;
            let hit = self.bin(Op::FOrdLessThanEqual, tmin, tmax)?;
            key.push(self.sel(f32t, hit, tmin, finf)?);
            kid.push(self.sel(self.t.u32, hit, node[c], umax)?);
        }
        for (a, b) in crate::bvh::SORT_NET {
            let lt = self.bin(Op::FOrdLessThan, key[b], key[a])?;
            let sw = self.bin(Op::LogicalAnd, sort, lt)?;
            let (ka, kb) = (key[a], key[b]);
            key[a] = self.sel(f32t, sw, kb, ka)?;
            key[b] = self.sel(f32t, sw, ka, kb)?;
            let (pa, pb) = (kid[a], kid[b]);
            kid[a] = self.sel(self.t.u32, sw, pb, pa)?;
            kid[b] = self.sel(self.t.u32, sw, pa, pb)?;
        }

        // ---- triangle nodes (types 0-3)
        let c3 = self.u(3);
        let tri = self.bin(Op::BitwiseAnd, ty, c3)?;
        let mut tri_is = vec![];
        for t in 0..4u32 {
            let ct = self.u(t);
            tri_is.push(self.bin(Op::IEqual, tri, ct)?);
        }
        let mut vert = [[0; 3]; 3];
        for (j, vj) in vert.iter_mut().enumerate() {
            for (a, x) in vj.iter_mut().enumerate() {
                let pick = |t: usize| node[3 * crate::bvh::TRI_VERTS[t][j] + a];
                let mut w = pick(3);
                for t in (0..3).rev() {
                    w = self.sel(self.t.u32, tri_is[t], pick(t), w)?;
                }
                *x = self.bc_f(w)?;
            }
        }
        let vsub = |e: &mut Self, a: [Word; 3], b: [Word; 3]| -> R<[Word; 3]> {
            Ok([
                e.bin(Op::FSub, a[0], b[0])?,
                e.bin(Op::FSub, a[1], b[1])?,
                e.bin(Op::FSub, a[2], b[2])?,
            ])
        };
        let cross = |e: &mut Self, a: [Word; 3], b: [Word; 3]| -> R<[Word; 3]> {
            let mut r = [0; 3];
            for (k, (x, y)) in [(1, 2), (2, 0), (0, 1)].into_iter().enumerate() {
                let m1 = e.bin(Op::FMul, a[x], b[y])?;
                let m2 = e.bin(Op::FMul, a[y], b[x])?;
                r[k] = e.bin(Op::FSub, m1, m2)?;
            }
            Ok(r)
        };
        let dot = |e: &mut Self, a: [Word; 3], b: [Word; 3]| -> R<Word> {
            let m0 = e.bin(Op::FMul, a[0], b[0])?;
            let m1 = e.bin(Op::FMul, a[1], b[1])?;
            let m2 = e.bin(Op::FMul, a[2], b[2])?;
            let s = e.bin(Op::FAdd, m0, m1)?;
            e.bin(Op::FAdd, s, m2)
        };
        let e1 = vsub(self, vert[1], vert[0])?;
        let e2 = vsub(self, vert[2], vert[0])?;
        let pv = cross(self, d, e2)?;
        let det = dot(self, e1, pv)?;
        let sv = vsub(self, o, vert[0])?;
        let u_num = dot(self, sv, pv)?;
        let qv = cross(self, sv, e1)?;
        let v_num = dot(self, d, qv)?;
        let t_num = dot(self, e2, qv)?;
        let w0 = self.bin(Op::FSub, det, u_num)?;
        let w_num = self.bin(Op::FSub, w0, v_num)?;
        let neg = self.bin(Op::FOrdLessThan, det, fzero)?;
        let fix = |e: &mut Self, x: Word| -> R<Word> {
            let n = e.op(Op::FNegate, e.t.f32, &[x])?;
            e.sel(e.t.f32, neg, n, x)
        };
        let mut hit = self.bin(Op::FUnordNotEqual, det, fzero)?;
        for x in [u_num, v_num, w_num, t_num] {
            let fx = fix(self, x)?;
            let ge = self.bin(Op::FOrdGreaterThanEqual, fx, fzero)?;
            hit = self.bin(Op::LogicalAnd, hit, ge)?;
        }
        let ft = fix(self, t_num)?;
        let fd = fix(self, det)?;
        let lim = self.bin(Op::FMul, extent, fd)?;
        let within = self.bin(Op::FOrdLessThanEqual, ft, lim)?;
        let hit = self.bin(Op::LogicalAnd, hit, within)?;
        let id = node[15];
        let tn = self.bc_u(t_num)?;
        let td = self.bc_u(det)?;
        let inf_bits = self.u(crate::bvh::MISS_T);
        let one_bits = self.u(crate::bvh::ONE);
        let bary = [self.bc_u(w_num)?, self.bc_u(u_num)?, self.bc_u(v_num)?];
        let c8t = self.u(8);
        let sh_t = self.bin(Op::IMul, tri, c8t)?;
        let mut ij = vec![];
        for sh in [0u32, 2] {
            let csh = self.u(sh);
            let s = self.bin(Op::IAdd, sh_t, csh)?;
            let b = self.bin(Op::ShiftRightLogical, id, s)?;
            let k = self.bin(Op::BitwiseAnd, b, c3)?;
            let mut r = zero;
            for (n, val) in bary.iter().enumerate().rev() {
                let cn = self.u(n as u32);
                let is = self.bin(Op::IEqual, k, cn)?;
                r = self.sel(self.t.u32, is, *val, r)?;
            }
            ij.push(r);
        }
        let id_t = self.bin(Op::IAdd, id, tri)?;
        let hit_u = self.b2u(hit)?;
        let r0 = self.sel(self.t.u32, hit, tn, inf_bits)?;
        let r1 = self.sel(self.t.u32, hit, td, one_bits)?;
        let i1 = self.sel(self.t.u32, hit, ij[0], zero)?;
        let j1 = self.sel(self.t.u32, hit, ij[1], zero)?;
        let r2 = self.sel(self.t.u32, mode1, i1, id_t)?;
        let r3 = self.sel(self.t.u32, mode1, j1, hit_u)?;
        let tri_res = [r0, r1, r2, r3];

        // ---- result per type; unread nodes miss.
        let c4 = self.u(4);
        let is_box = self.bin(Op::UGreaterThanEqual, ty, c4)?;
        let is_box = self.bin(Op::LogicalAnd, is_box, ty_ok)?;
        let miss = [inf_bits, one_bits, zero, zero];
        for c in 0..4usize {
            let tv = self.sel(self.t.u32, read, tri_res[c], miss[c])?;
            let bv = self.sel(self.t.u32, read, kid[c], umax)?;
            let r = self.sel(self.t.u32, is_box, bv, tv)?;
            self.wr_v_pred(vd as u32 + c as u32, r, act)?;
        }
        Ok(())
    }

    fn mimg(&mut self, i: &Instruction, k: usize) -> R<()> {
        if i.name.starts_with("image_bvh") {
            return self.bvh(i);
        }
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
        if dim != 1 {
            return self.mimg_dim(i, k);
        }
        {
            // 2D through a dynamic table, or image_sample_l: the generic path
            // (index from T# dword 0).
            let uses = self.uses.get(&k).cloned().unwrap_or_default();
            let table = uses
                .iter()
                .find(|u| u.role == Role::Resource)
                .is_some_and(|u| matches!(u.origin, Origin::Table { .. }));
            if !table || i.name == "image_sample_l" {
                return self.mimg_dim(i, k);
            }
        }
        let n = i.name;
        let uses = self.uses.get(&k).cloned().unwrap_or_default();
        let res = uses.iter().find(|u| u.role == Role::Resource).cloned();
        let Some(res) = res else {
            return unsup(i, "image without resolved descriptor");
        };
        let Origin::Table {
            user_sgpr,
            byte_offset,
        } = res.origin
        else {
            return unsup(i, &format!("image origin {:?}", res.origin));
        };
        let class = res.binding.map(|b| b.class());
        let act = self.active()?;
        // Bindless index = (table_ptr + byte_offset) / 32.
        let tp = self.user[user_sgpr as usize];
        let bo = self.u(byte_offset as u32);
        let a = self.bin(Op::IAdd, tp, bo)?;
        let c5 = self.u(5);
        let index = self.bin(Op::ShiftRightLogical, a, c5)?;
        let index = self.clamp_image_index(index)?;
        let store = n.starts_with("image_store");
        let atomic = n.starts_with("image_atomic");
        let regs: Vec<Operand> = if store || atomic {
            i.src.clone()
        } else {
            [i.dst.clone(), i.src.clone()].concat()
        };
        let vdata = regs[0];
        let addr_regs: Vec<Operand> = if nsa {
            regs[1..regs.len() - if n.contains("sample") { 2 } else { 1 }].to_vec()
        } else {
            vec![regs[1]]
        };
        let coord = |e: &mut Self, c: usize| -> R<Word> {
            if a16 {
                let w = if nsa {
                    e.cval(&addr_regs[c / 2], 0, false)?
                } else {
                    e.cval(&addr_regs[0], (c / 2) as u8, false)?
                };
                let (o, s16) = (e.u(16 * (c as u32 % 2)), e.u(16));
                e.op(Op::BitFieldUExtract, e.t.u32, &[w, o, s16])
            } else if nsa {
                e.cval(&addr_regs[c], 0, false)
            } else {
                e.cval(&addr_regs[0], c as u8, false)
            }
        };
        let Operand::Vreg { idx: vd, .. } = vdata else {
            return unsup(i, "image vdata");
        };
        let comps: Vec<u32> = (0..4).filter(|c| dmask >> c & 1 != 0).collect();
        if n == "image_sample_lz" {
            let smp = self.compute_sampler(i, k)?;
            let x = coord(self, 0)?;
            let y = coord(self, 1)?;
            let xf = self.bc_f(x)?;
            let yf = self.bc_f(y)?;
            let uv = self
                .b
                .composite_construct(self.t.v2f32, None, [xf, yf])
                .map_err(berr)?;
            let pimg = self
                .b
                .type_pointer(None, StorageClass::UniformConstant, self.t.img_sampled);
            let ip = self
                .b
                .access_chain(pimg, None, self.imgs[0], [index])
                .map_err(berr)?;
            let img = self
                .b
                .load(self.t.img_sampled, None, ip, None, vec![])
                .map_err(berr)?;
            let simg = self
                .b
                .sampled_image(self.t.sampled_img, None, img, smp)
                .map_err(berr)?;
            let lod = self.fc(0.0);
            let texel = self
                .b
                .image_sample_explicit_lod(
                    self.t.v4f32,
                    None,
                    simg,
                    uv,
                    spirv::ImageOperands::LOD,
                    [SOp::IdRef(lod)],
                )
                .map_err(berr)?;
            return self.write_texel(vd as u32, texel, &comps, d16, act);
        }
        let x = coord(self, 0)?;
        let y = coord(self, 1)?;
        let xy = self
            .b
            .composite_construct(self.t.v2u32, None, [x, y])
            .map_err(berr)?;
        let (bind, ty) = if atomic {
            (2, self.t.img_u32)
        } else if class == Some(BindingClass::SrvInTable) {
            (0, self.t.img_sampled)
        } else {
            (1, self.t.img_storage)
        };
        let pimg = self.b.type_pointer(None, StorageClass::UniformConstant, ty);
        let ip = self
            .b
            .access_chain(pimg, None, self.imgs[bind], [index])
            .map_err(berr)?;
        let img = self.b.load(ty, None, ip, None, vec![]).map_err(berr)?;
        let size = if bind == 0 {
            let z = self.u(0);
            self.op(Op::ImageQuerySizeLod, self.t.v2u32, &[img, z])?
        } else {
            self.op(Op::ImageQuerySize, self.t.v2u32, &[img])?
        };
        let w = self
            .b
            .composite_extract(self.t.u32, None, size, [0])
            .map_err(berr)?;
        let hgt = self
            .b
            .composite_extract(self.t.u32, None, size, [1])
            .map_err(berr)?;
        let inx = self.bin(Op::ULessThan, x, w)?;
        let iny = self.bin(Op::ULessThan, y, hgt)?;
        let inb = self.bin(Op::LogicalAnd, inx, iny)?;
        let ok = self.bin(Op::LogicalAnd, inb, act)?;
        if atomic {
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
            let val = self.rd_v(vd as u32)?;
            let cmp = if op == Op::AtomicCompareExchange {
                Some(self.rd_v(vd as u32 + 1)?)
            } else {
                None
            };
            let r = self.if_load(ok, 1, |e| {
                let z = e.u(0);
                let p =
                    e.b.image_texel_pointer(e.t.ptr_img_u32_texel, None, ip, xy, z)
                        .map_err(berr)?;
                let sc = e.u(spirv::Scope::Device as u32);
                let sem = e.u(0);
                let v = if let Some(cmp) = cmp {
                    e.op(op, e.t.u32, &[p, sc, sem, sem, val, cmp])?
                } else {
                    e.op(op, e.t.u32, &[p, sc, sem, val])?
                };
                Ok(vec![v])
            })?;
            if glc {
                self.wr_v_pred(vd as u32, r[0], act)?;
            }
            return self.subgroup_barrier();
        }
        if store {
            // `dmask` bits [0..3] map to RGBA; packed `vdata` supplies only
            // the enabled channels, and disabled channels are 0.0.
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
            self.if_then(ok, |e| {
                e.b.image_write(img, xy, texel, None, vec![]).map_err(berr)
            })?;
            return self.subgroup_barrier();
        }
        // image_load
        let vals = self.if_load(ok, 4, |e| {
            let t = if bind == 0 {
                let z = e.u(0);
                e.b.image_fetch(
                    e.t.v4f32,
                    None,
                    img,
                    xy,
                    Some(spirv::ImageOperands::LOD),
                    [SOp::IdRef(z)],
                )
                .map_err(berr)?
            } else {
                e.b.image_read(e.t.v4f32, None, img, xy, None, vec![])
                    .map_err(berr)?
            };
            let mut out = vec![];
            for c in 0..4 {
                let f = e.b.composite_extract(e.t.f32, None, t, [c]).map_err(berr)?;
                out.push(e.bc_u(f)?);
            }
            Ok(out)
        })?;
        let mut fs = vec![];
        for v in vals {
            fs.push(self.bc_f(v)?);
        }
        let texel = self
            .b
            .composite_construct(self.t.v4f32, None, fs)
            .map_err(berr)?;
        self.write_texel(vd as u32, texel, &comps, d16, act)
    }

    fn write_texel(&mut self, vd: u32, texel: Word, comps: &[u32], d16: bool, act: Word) -> R<()> {
        let mut vals = vec![];
        for &c in comps {
            let f = self
                .b
                .composite_extract(self.t.f32, None, texel, [c])
                .map_err(berr)?;
            vals.push(f);
        }
        if d16 {
            for (k, ch) in vals.chunks(2).enumerate() {
                let z = self.fc(0.0);
                let packed = if ch.len() == 2 {
                    self.pack2h(ch[0], ch[1])?
                } else {
                    let h = self.pack2h(ch[0], z)?;
                    let m = self.u(0xffff);
                    self.bin(Op::BitwiseAnd, h, m)?
                };
                self.wr_v_pred(vd + k as u32, packed, act)?;
            }
        } else {
            for (k, f) in vals.into_iter().enumerate() {
                let u = self.bc_u(f)?;
                self.wr_v_pred(vd + k as u32, u, act)?;
            }
        }
        Ok(())
    }

    // ---------------------------------------------------------------- VALU
    fn valu(&mut self, i: &Instruction) -> R<()> {
        let n = i.name;
        match n {
            "v_readlane_b32" => {
                let Operand::Vreg { idx, .. } = i.src[0] else {
                    return unsup(i, "readlane src");
                };
                let l = self.cval(&i.src[1].clone(), 0, false)?;
                let m = self.u(if self.wave64 { 63 } else { 31 });
                let l = self.bin(Op::BitwiseAnd, l, m)?;
                let v = self.read_lane(idx as u32, l)?;
                return self.wr_sdst(i, &[v]);
            }
            "v_readfirstlane_b32" => {
                let Operand::Vreg { idx, .. } = i.src[0] else {
                    return unsup(i, "readfirstlane src");
                };
                let lo = self.rd_s(sreg::EXEC_LO)?;
                let mut first = self.ext(self.t.u32, GLOp::FindILsb, &[lo])?;
                if self.wave64 {
                    let hi = self.rd_s(sreg::EXEC_HI)?;
                    let fh = self.ext(self.t.u32, GLOp::FindILsb, &[hi])?;
                    let c32 = self.u(32);
                    let fh = self.bin(Op::IAdd, fh, c32)?;
                    let z = self.u(0);
                    let lz = self.bin(Op::IEqual, lo, z)?;
                    first = self.sel(self.t.u32, lz, fh, first)?;
                }
                // FindILsb(0) == -1 -> lane 0.
                let m = self.u(if self.wave64 { 63 } else { 31 });
                let neg = self.u(u32::MAX);
                let none = self.bin(Op::IEqual, first, neg)?;
                let z = self.u(0);
                first = self.sel(self.t.u32, none, z, first)?;
                let first = self.bin(Op::BitwiseAnd, first, m)?;
                let v = self.read_lane(idx as u32, first)?;
                return self.wr_sdst(i, &[v]);
            }
            _ => {}
        }
        let cmp = n.starts_with("v_cmp");
        let carry_out = matches!(
            n,
            "v_add_co_ci_u32"
                | "v_add_co_u32"
                | "v_sub_co_ci_u32"
                | "v_subrev_co_ci_u32"
                | "v_sub_co_u32"
                | "v_subrev_co_u32"
        );
        let mut conds = vec![];
        let n_halves = self.halves;
        for h in 0..n_halves {
            self.set_half(h)?;
            if cmp {
                let c = self.vcmp(i)?;
                let a = self.active()?;
                conds.push(self.bin(Op::LogicalAnd, c, a)?);
            } else {
                let c = self.valu_lane(i)?;
                if carry_out {
                    let a = self.active()?;
                    conds.push(self.bin(Op::LogicalAnd, c.unwrap(), a)?);
                }
            }
        }
        self.set_half(0)?;
        if conds.is_empty() {
            return Ok(());
        }
        let mut masks = vec![];
        for c in conds {
            masks.push(self.ballot(c)?);
        }
        if self.narrow {
            masks.push(self.u(0));
        }
        if n.starts_with("v_cmpx") {
            for (h, m) in masks.into_iter().enumerate() {
                self.wr_s(sreg::EXEC_LO + h as u8, m)?;
            }
            return Ok(());
        }
        let d = if cmp { i.dst[0] } else { i.dst[1] };
        let Operand::Sreg { idx, .. } = d else {
            return unsup(i, "mask destination");
        };
        for (h, m) in masks.into_iter().enumerate() {
            self.wr_s(idx + h as u8, m)?;
        }
        Ok(())
    }

    fn vcmp(&mut self, i: &Instruction) -> R<Word> {
        let n = i.name;
        let body = n.trim_start_matches("v_cmpx_").trim_start_matches("v_cmp_");
        let (cc, ty) = body.split_once('_').unwrap_or((body, ""));
        if cc == "class" && (ty == "f32" || ty == "f16") {
            // src1 bit mask: 0 sNaN 1 qNaN 2 -inf 3 -norm 4 -denorm 5 -0 6 +0 7 +denorm 8 +norm 9 +inf.
            let x = self.src(i, 0, 0)?;
            let m = self.src(i, 1, 0)?;
            let (eb, mb, qb) = if ty == "f32" {
                (23u32, 0xffu32, 1u32 << 22)
            } else {
                (10, 0x1f, 1 << 9)
            };
            let x = if ty == "f16" {
                let k = self.u(0xffff);
                self.bin(Op::BitwiseAnd, x, k)?
            } else {
                x
            };
            let sbit = self.u(if ty == "f32" { 31 } else { 15 });
            let sgn = self.bin(Op::ShiftRightLogical, x, sbit)?;
            let neg = self.nz(sgn)?;
            let ce = self.u(eb);
            let e = self.bin(Op::ShiftRightLogical, x, ce)?;
            let mbv = self.u(mb);
            let e = self.bin(Op::BitwiseAnd, e, mbv)?;
            let mm = self.u((1 << eb) - 1);
            let mant = self.bin(Op::BitwiseAnd, x, mm)?;
            let z = self.u(0);
            let e0 = self.bin(Op::IEqual, e, z)?;
            let emax = self.bin(Op::IEqual, e, mbv)?;
            let m0 = self.bin(Op::IEqual, mant, z)?;
            let mn0 = self.lnot(m0)?;
            let qv = self.u(qb);
            let qbit = self.bin(Op::BitwiseAnd, mant, qv)?;
            let quiet = self.nz(qbit)?;
            let nan = self.bin(Op::LogicalAnd, emax, mn0)?;
            let snan = {
                let nq = self.lnot(quiet)?;
                self.bin(Op::LogicalAnd, nan, nq)?
            };
            let qnan = self.bin(Op::LogicalAnd, nan, quiet)?;
            let inf = self.bin(Op::LogicalAnd, emax, m0)?;
            let zero = self.bin(Op::LogicalAnd, e0, m0)?;
            let den = self.bin(Op::LogicalAnd, e0, mn0)?;
            let not_e0 = self.lnot(e0)?;
            let not_emax = self.lnot(emax)?;
            let norm = self.bin(Op::LogicalAnd, not_e0, not_emax)?;
            let pos = self.lnot(neg)?;
            let classes = [
                snan,
                qnan,
                self.bin(Op::LogicalAnd, inf, neg)?,
                self.bin(Op::LogicalAnd, norm, neg)?,
                self.bin(Op::LogicalAnd, den, neg)?,
                self.bin(Op::LogicalAnd, zero, neg)?,
                self.bin(Op::LogicalAnd, zero, pos)?,
                self.bin(Op::LogicalAnd, den, pos)?,
                self.bin(Op::LogicalAnd, norm, pos)?,
                self.bin(Op::LogicalAnd, inf, pos)?,
            ];
            let mut r = self.bool_c(false);
            for (k, c) in classes.into_iter().enumerate() {
                let bit = self.u(1 << k);
                let mk = self.bin(Op::BitwiseAnd, m, bit)?;
                let on = self.nz(mk)?;
                let t = self.bin(Op::LogicalAnd, on, c)?;
                r = self.bin(Op::LogicalOr, r, t)?;
            }
            return Ok(r);
        }
        if ty == "f32" {
            let a = self.srcf(i, 0)?;
            let b = self.srcf(i, 1)?;
            let op = match cc {
                "lt" => Op::FOrdLessThan,
                "le" => Op::FOrdLessThanEqual,
                "gt" => Op::FOrdGreaterThan,
                "ge" => Op::FOrdGreaterThanEqual,
                "eq" => Op::FOrdEqual,
                "lg" => Op::FOrdNotEqual,
                "neq" => Op::FUnordNotEqual,
                "nge" => Op::FUnordLessThan,
                "ngt" => Op::FUnordLessThanEqual,
                "nle" => Op::FUnordGreaterThan,
                "nlt" => Op::FUnordGreaterThanEqual,
                "nlg" => Op::FUnordEqual,
                "f" => return Ok(self.bool_c(false)),
                "tru" => return Ok(self.bool_c(true)),
                "u" => {
                    let na = self.op(Op::IsNan, self.t.bool_, &[a])?;
                    let nb = self.op(Op::IsNan, self.t.bool_, &[b])?;
                    return self.bin(Op::LogicalOr, na, nb);
                }
                "o" => {
                    let na = self.op(Op::IsNan, self.t.bool_, &[a])?;
                    let nb = self.op(Op::IsNan, self.t.bool_, &[b])?;
                    let x = self.bin(Op::LogicalOr, na, nb)?;
                    return self.lnot(x);
                }
                _ => return unsup(i, "float compare"),
            };
            return self.bin(op, a, b);
        }
        if ty == "i32" || ty == "u32" {
            let a = self.src(i, 0, 0)?;
            let b = self.src(i, 1, 0)?;
            return self.cmp_int(body, a, b);
        }
        if ty == "u64" || ty == "i64" {
            let (a0, a1) = (self.src(i, 0, 0)?, self.src(i, 0, 1)?);
            let (b0, b1) = (self.src(i, 1, 0)?, self.src(i, 1, 1)?);
            let a = self.u64_of(a0, a1)?;
            let b = self.u64_of(b0, b1)?;
            let signed = ty == "i64";
            let op = match (cc, signed) {
                ("eq", _) => Op::IEqual,
                ("ne" | "lg", _) => Op::INotEqual,
                ("lt", false) => Op::ULessThan,
                ("lt", true) => Op::SLessThan,
                ("le", false) => Op::ULessThanEqual,
                ("le", true) => Op::SLessThanEqual,
                ("gt", false) => Op::UGreaterThan,
                ("gt", true) => Op::SGreaterThan,
                ("ge", false) => Op::UGreaterThanEqual,
                ("ge", true) => Op::SGreaterThanEqual,
                _ => return unsup(i, "64-bit compare"),
            };
            return self.bin(op, a, b);
        }
        if ty == "f16" {
            let a = self.src(i, 0, 0)?;
            let b = self.src(i, 1, 0)?;
            let (fa, fb) = (self.h2f(a, false)?, self.h2f(b, false)?);
            let mods = (i.mods[0], i.mods[1]);
            let fix = |e: &mut Self, mut v: Word, m: crate::isa::SrcMods| -> R<Word> {
                if m.abs {
                    v = e.ext(e.t.f32, GLOp::FAbs, &[v])?;
                }
                if m.neg {
                    v = e.op(Op::FNegate, e.t.f32, &[v])?;
                }
                Ok(v)
            };
            let fa = fix(self, fa, mods.0)?;
            let fb = fix(self, fb, mods.1)?;
            let op = match cc {
                "lt" => Op::FOrdLessThan,
                "le" => Op::FOrdLessThanEqual,
                "gt" => Op::FOrdGreaterThan,
                "ge" => Op::FOrdGreaterThanEqual,
                "eq" => Op::FOrdEqual,
                "lg" => Op::FOrdNotEqual,
                "neq" => Op::FUnordNotEqual,
                "nge" => Op::FUnordLessThan,
                "ngt" => Op::FUnordLessThanEqual,
                "nle" => Op::FUnordGreaterThan,
                "nlt" => Op::FUnordGreaterThanEqual,
                "nlg" => Op::FUnordEqual,
                "f" => return Ok(self.bool_c(false)),
                "tru" => return Ok(self.bool_c(true)),
                "u" | "o" => {
                    let na = self.op(Op::IsNan, self.t.bool_, &[fa])?;
                    let nb = self.op(Op::IsNan, self.t.bool_, &[fb])?;
                    let x = self.bin(Op::LogicalOr, na, nb)?;
                    return if cc == "u" { Ok(x) } else { self.lnot(x) };
                }
                _ => return unsup(i, "f16 compare"),
            };
            return self.bin(op, fa, fb);
        }
        if ty == "i16" || ty == "u16" {
            // 16-bit integer compares: low halves (VOP3 op_sel picks a high
            // half), sign/zero extended, compared as 32-bit.
            let opsel = match i.extra {
                Extra::Valu { op_sel, .. } => op_sel,
                _ => 0,
            };
            let mut v = [0; 2];
            for (k, slot) in v.iter_mut().enumerate() {
                let x = self.src(i, k, 0)?;
                let (o, w) = (self.u(if opsel >> k & 1 != 0 { 16 } else { 0 }), self.u(16));
                *slot = if ty == "i16" {
                    self.op(Op::BitFieldSExtract, self.t.u32, &[x, o, w])?
                } else {
                    self.op(Op::BitFieldUExtract, self.t.u32, &[x, o, w])?
                };
            }
            let body32 = body.replace("16", "32");
            return self.cmp_int(&body32, v[0], v[1]);
        }
        unsup(i, "compare type")
    }

    /// Per-lane VALU for the current half; returns the carry-out bool for carry ops.
    fn valu_lane(&mut self, i: &Instruction) -> R<Option<Word>> {
        let n = i.name;
        let en = self.write_en(i)?;
        // VOP3 clamp on an unsigned integer add/sub saturates the result.
        let iclamp = matches!(i.extra, Extra::Valu { clamp: true, .. });
        let s = |e: &mut Self, k: usize| e.src(i, k, 0);
        let f = |e: &mut Self, k: usize| e.srcf(i, k);
        macro_rules! wr {
            ($v:expr) => {{
                let v = $v;
                self.wr_dst(i, 0, v, en)?;
                return Ok(None);
            }};
        }
        macro_rules! fbin {
            ($op:expr) => {{
                let a = f(self, 0)?;
                let b = f(self, 1)?;
                let r = self.bin($op, a, b)?;
                let r = self.fout(i, r)?;
                wr!(r)
            }};
        }
        macro_rules! ibin {
            ($op:expr) => {{
                let a = s(self, 0)?;
                let b = s(self, 1)?;
                let r = self.bin($op, a, b)?;
                wr!(r)
            }};
        }
        match n {
            "v_mov_b32" => wr!(s(self, 0)?),
            "v_add_f32" => fbin!(Op::FAdd),
            "v_sub_f32" => fbin!(Op::FSub),
            "v_subrev_f32" => {
                let a = f(self, 0)?;
                let b = f(self, 1)?;
                let r = self.bin(Op::FSub, b, a)?;
                let r = self.fout(i, r)?;
                wr!(r)
            }
            "v_mul_f32" => fbin!(Op::FMul),
            "v_min_f32" | "v_max_f32" => {
                let a = f(self, 0)?;
                let b = f(self, 1)?;
                let r = self.ext(
                    self.t.f32,
                    if n == "v_min_f32" {
                        GLOp::NMin
                    } else {
                        GLOp::NMax
                    },
                    &[a, b],
                )?;
                let r = self.fout(i, r)?;
                wr!(r)
            }
            "v_fma_f32" | "v_fmac_f32" | "v_fmamk_f32" | "v_fmaak_f32" => {
                let (a, b, c) = match n {
                    "v_fmac_f32" => {
                        let a = f(self, 0)?;
                        let b = f(self, 1)?;
                        let Operand::Vreg { idx, .. } = i.dst[0] else {
                            return unsup(i, "fmac dst");
                        };
                        let d = self.rd_v(idx as u32)?;
                        (a, b, self.bc_f(d)?)
                    }
                    "v_fmamk_f32" => (f(self, 0)?, f(self, 1)?, f(self, 2)?),
                    _ => (f(self, 0)?, f(self, 1)?, f(self, 2)?),
                };
                let r = self.ext(self.t.f32, GLOp::Fma, &[a, b, c])?;
                let r = self.fout(i, r)?;
                wr!(r)
            }
            "v_mad_f32" | "v_mac_f32" | "v_madmk_f32" | "v_madak_f32" => {
                let (a, b) = (f(self, 0)?, f(self, 1)?);
                let c = if n == "v_mac_f32" {
                    let Operand::Vreg { idx, .. } = i.dst[0] else {
                        return unsup(i, "mac dst");
                    };
                    let d = self.rd_v(idx as u32)?;
                    self.bc_f(d)?
                } else {
                    f(self, 2)?
                };
                // Unfused multiply-add: `bin` decorates NoContraction.
                let m = self.bin(Op::FMul, a, b)?;
                let r = self.bin(Op::FAdd, m, c)?;
                let r = self.fout(i, r)?;
                wr!(r)
            }
            "v_nop" => Ok(None),
            "v_bfm_b32" => {
                let (a, b) = (s(self, 0)?, s(self, 1)?);
                let m = self.u(31);
                let w = self.bin(Op::BitwiseAnd, a, m)?;
                let o = self.bin(Op::BitwiseAnd, b, m)?;
                let one = self.u(1);
                let x = self.bin(Op::ShiftLeftLogical, one, w)?;
                let x = self.bin(Op::ISub, x, one)?;
                wr!(self.bin(Op::ShiftLeftLogical, x, o)?)
            }
            // SDWA forms: `src` applies the source selects and `wr_dst` the
            // destination select / unused-bits rule to the 16-bit result.
            "v_mul_f16" | "v_sub_f16" | "v_subrev_f16" | "v_add_f16" | "v_min_f16"
            | "v_max_f16" => {
                let (x, y) = (s(self, 0)?, s(self, 1)?);
                let opsel = if let Extra::Valu { op_sel, .. } = i.extra {
                    op_sel
                } else {
                    0
                };
                let a = self.h2f(x, opsel & 1 != 0)?;
                let b = self.h2f(y, opsel & 2 != 0)?;
                let a = self.fmods(a, i.mods[0])?;
                let b = self.fmods(b, i.mods[1])?;
                let r = match n {
                    "v_mul_f16" => self.bin(Op::FMul, a, b)?,
                    "v_sub_f16" => self.bin(Op::FSub, a, b)?,
                    "v_subrev_f16" => self.bin(Op::FSub, b, a)?,
                    "v_add_f16" => self.bin(Op::FAdd, a, b)?,
                    "v_min_f16" => self.ext(self.t.f32, GLOp::NMin, &[a, b])?,
                    _ => self.ext(self.t.f32, GLOp::NMax, &[a, b])?,
                };
                let r = match i.extra {
                    Extra::Valu { omod, .. } if omod != 0 => {
                        let m = self.fc([1.0, 2.0, 4.0, 0.5][omod as usize]);
                        self.bin(Op::FMul, r, m)?
                    }
                    _ => r,
                };
                let r = if matches!(i.extra, Extra::Valu { clamp: true, .. }) {
                    let (z, o) = (self.fc(0.0), self.fc(1.0));
                    self.ext(self.t.f32, GLOp::NClamp, &[r, z, o])?
                } else {
                    r
                };
                let h = self.f2h(r)?;
                // 16-bit result in the low half (high half with op_sel[3]), other half kept.
                let Operand::Vreg { idx, .. } = i.dst[0] else {
                    return unsup(i, "f16 dst");
                };
                let old = self.rd_v(idx as u32)?;
                let hi = opsel & 8 != 0;
                let (o, w) = (self.u(if hi { 16 } else { 0 }), self.u(16));
                let r = if i.enc == Encoding::Vop3 {
                    self.op(Op::BitFieldInsert, self.t.u32, &[old, h, o, w])?
                } else {
                    let m = self.u(0xffff);
                    let _ = old;
                    self.bin(Op::BitwiseAnd, h, m)?
                };
                wr!(r)
            }
            // f16 unary maths and 16-bit conversions: the f16 source is the low
            // half (VOP3 op_sel[0]: high half; SDWA: the selected word), the
            // 16-bit result goes to the low half with the high half cleared
            // (VOP3 op_sel[3]: into the high half, low half kept).
            "v_exp_f16" | "v_log_f16" | "v_sin_f16" | "v_cos_f16" | "v_floor_f16"
            | "v_ceil_f16" | "v_trunc_f16" | "v_rndne_f16" | "v_fract_f16" | "v_cvt_u16_f16"
            | "v_cvt_i16_f16" | "v_cvt_f16_u16" | "v_cvt_f16_i16" => {
                let (opsel, clamp, omod) = match i.extra {
                    Extra::Valu {
                        op_sel,
                        clamp,
                        omod,
                        ..
                    } => (op_sel, clamp, omod),
                    _ => (0, false, 0),
                };
                let a = s(self, 0)?;
                let m16 = self.u(0xffff);
                let bits = if matches!(n, "v_cvt_f16_u16" | "v_cvt_f16_i16") {
                    let (o, w) = (self.u(if opsel & 1 != 0 { 16 } else { 0 }), self.u(16));
                    let f = if n == "v_cvt_f16_u16" {
                        let x = self.op(Op::BitFieldUExtract, self.t.u32, &[a, o, w])?;
                        self.op(Op::ConvertUToF, self.t.f32, &[x])?
                    } else {
                        let x = self.op(Op::BitFieldSExtract, self.t.u32, &[a, o, w])?;
                        let xi = self.op(Op::Bitcast, self.t.i32, &[x])?;
                        self.op(Op::ConvertSToF, self.t.f32, &[xi])?
                    };
                    let f = self.f16_omod_clamp(f, omod, clamp)?;
                    let h = self.f2h(f)?;
                    self.bin(Op::BitwiseAnd, h, m16)?
                } else {
                    let x = self.h2f(a, opsel & 1 != 0)?;
                    let x = self.fmods(x, i.mods[0])?;
                    if matches!(n, "v_cvt_u16_f16" | "v_cvt_i16_f16") {
                        // Truncate toward zero, saturate; NaN -> 0.
                        let (lo, hi) = if n == "v_cvt_u16_f16" {
                            (0.0, 65535.0)
                        } else {
                            (-32768.0, 32767.0)
                        };
                        let t = self.ext(self.t.f32, GLOp::Trunc, &[x])?;
                        let (l, h) = (self.fc(lo), self.fc(hi));
                        let c = self.ext(self.t.f32, GLOp::NClamp, &[t, l, h])?;
                        let nan = self.op(Op::IsNan, self.t.bool_, &[x])?;
                        let z = self.fc(0.0);
                        let c = self.sel(self.t.f32, nan, z, c)?;
                        let v = self.op(Op::ConvertFToS, self.t.i32, &[c])?;
                        let v = self.bc_u(v)?;
                        self.bin(Op::BitwiseAnd, v, m16)?
                    } else {
                        let r = match n {
                            "v_exp_f16" => self.ext(self.t.f32, GLOp::Exp2, &[x])?,
                            "v_log_f16" => self.ext(self.t.f32, GLOp::Log2, &[x])?,
                            "v_sin_f16" | "v_cos_f16" => {
                                // Input in revolutions.
                                let tp = self.fc(std::f32::consts::TAU);
                                let y = self.bin(Op::FMul, x, tp)?;
                                let g = if n == "v_sin_f16" {
                                    GLOp::Sin
                                } else {
                                    GLOp::Cos
                                };
                                self.ext(self.t.f32, g, &[y])?
                            }
                            "v_floor_f16" => self.ext(self.t.f32, GLOp::Floor, &[x])?,
                            "v_ceil_f16" => self.ext(self.t.f32, GLOp::Ceil, &[x])?,
                            "v_trunc_f16" => self.ext(self.t.f32, GLOp::Trunc, &[x])?,
                            "v_rndne_f16" => self.ext(self.t.f32, GLOp::RoundEven, &[x])?,
                            _ => {
                                // fract: x - floor(x), below 1.0 (largest f16 < 1).
                                let fl = self.ext(self.t.f32, GLOp::Floor, &[x])?;
                                let d = self.bin(Op::FSub, x, fl)?;
                                let mx = self.fc(f32::from_bits(0x3f7f_e000));
                                self.ext(self.t.f32, GLOp::NMin, &[d, mx])?
                            }
                        };
                        let r = self.f16_omod_clamp(r, omod, clamp)?;
                        let h = self.f2h(r)?;
                        self.bin(Op::BitwiseAnd, h, m16)?
                    }
                };
                let r = if i.enc == Encoding::Vop3 && opsel & 8 != 0 {
                    let Operand::Vreg { idx, .. } = i.dst[0] else {
                        return unsup(i, "f16 dst");
                    };
                    let old = self.rd_v(idx as u32)?;
                    let (c16, w) = (self.u(16), self.u(16));
                    self.op(Op::BitFieldInsert, self.t.u32, &[old, bits, c16, w])?
                } else {
                    bits
                };
                wr!(r)
            }
            "v_pk_lshrrev_b16" | "v_pk_lshlrev_b16" | "v_pk_ashrrev_i16" => {
                // Per half: D.h = S1.h shifted by S0.h[3:0].
                let a = self.p_src(i, 0)?;
                let b = self.p_src(i, 1)?;
                let mut parts = vec![];
                for hh in 0..2u32 {
                    let (o, w, m4) = (self.u(16 * hh), self.u(16), self.u(15));
                    let sh = self.op(Op::BitFieldUExtract, self.t.u32, &[a, o, w])?;
                    let sh = self.bin(Op::BitwiseAnd, sh, m4)?;
                    let r = match n {
                        "v_pk_lshrrev_b16" => {
                            let x = self.op(Op::BitFieldUExtract, self.t.u32, &[b, o, w])?;
                            self.bin(Op::ShiftRightLogical, x, sh)?
                        }
                        "v_pk_lshlrev_b16" => {
                            let x = self.op(Op::BitFieldUExtract, self.t.u32, &[b, o, w])?;
                            self.bin(Op::ShiftLeftLogical, x, sh)?
                        }
                        _ => {
                            let x = self.op(Op::BitFieldSExtract, self.t.u32, &[b, o, w])?;
                            self.bin(Op::ShiftRightArithmetic, x, sh)?
                        }
                    };
                    let m16 = self.u(0xffff);
                    parts.push(self.bin(Op::BitwiseAnd, r, m16)?);
                }
                let c16 = self.u(16);
                let r = self.op(
                    Op::BitFieldInsert,
                    self.t.u32,
                    &[parts[0], parts[1], c16, c16],
                )?;
                wr!(r)
            }
            // Relative VGPR moves (index M0, uniform): movrels reads
            // v[src + M0], movreld writes v[dst + M0], movrelsd does both.
            // Indices past the register file read 0 / drop the write.
            "v_movrels_b32" | "v_movreld_b32" | "v_movrelsd_b32" => {
                self.materialize_all_v()?;
                let (Operand::Vreg { idx: d, .. }, Some(&src0)) = (i.dst[0], i.src.first()) else {
                    return unsup(i, "movrel operands");
                };
                let m0 = self.rd_s(sreg::M0)?;
                let nv = self.v[self.h].len() as u32;
                let val = match src0 {
                    Operand::Vreg { idx: sv, .. } if n != "v_movreld_b32" => {
                        let at = self.u(sv as u32);
                        let at = self.bin(Op::IAdd, at, m0)?;
                        let mut v = self.u(0);
                        for r in sv as u32..nv {
                            let x = self.rd_v(r)?;
                            let k = self.u(r);
                            let is = self.bin(Op::IEqual, at, k)?;
                            v = self.sel(self.t.u32, is, x, v)?;
                        }
                        v
                    }
                    _ if n == "v_movreld_b32" => s(self, 0)?,
                    _ => return unsup(i, "movrels source"),
                };
                if n == "v_movrels_b32" {
                    wr!(val)
                }
                let at = self.u(d as u32);
                let at = self.bin(Op::IAdd, at, m0)?;
                for r in d as u32..nv {
                    let k = self.u(r);
                    let is = self.bin(Op::IEqual, at, k)?;
                    let w = self.bin(Op::LogicalAnd, is, en)?;
                    self.wr_v_pred(r, val, w)?;
                }
                Ok(None)
            }
            "v_perm_b32" => {
                // D.byte[k] = byte S2.byte[k] of {S0, S1} (S1 = bytes 0..3).
                let (a, b, c) = (s(self, 0)?, s(self, 1)?, s(self, 2)?);
                let x = self.u64_of(b, a)?;
                let mut r = self.u(0);
                for k in 0..4u32 {
                    let (o, w8) = (self.u(8 * k), self.u(8));
                    let sel = self.op(Op::BitFieldUExtract, self.t.u32, &[c, o, w8])?;
                    let m63 = self.u(63);
                    let sh = self.bin(Op::IMul, sel, w8)?;
                    let sh = self.bin(Op::BitwiseAnd, sh, m63)?;
                    let sh64 = self.op(Op::UConvert, self.t.u64, &[sh])?;
                    let v = self.op(Op::ShiftRightLogical, self.t.u64, &[x, sh64])?;
                    let v = self.op(Op::UConvert, self.t.u32, &[v])?;
                    let ff = self.u(0xff);
                    let byte = self.bin(Op::BitwiseAnd, v, ff)?;
                    // Selectors 8..11: replicated sign bit 15/31/47/63.
                    let c8 = self.u(8);
                    let c16 = self.u(16);
                    let t = self.bin(Op::IMul, sel, c16)?;
                    let c113 = self.u(113);
                    let t = self.bin(Op::ISub, t, c113)?;
                    let t = self.bin(Op::BitwiseAnd, t, m63)?;
                    let sbv = self.op(Op::UConvert, self.t.u64, &[t])?;
                    let sv = self.op(Op::ShiftRightLogical, self.t.u64, &[x, sbv])?;
                    let sv = self.op(Op::UConvert, self.t.u32, &[sv])?;
                    let one = self.u(1);
                    let sbit = self.bin(Op::BitwiseAnd, sv, one)?;
                    let sgn = self.bin(Op::IMul, sbit, ff)?;
                    let (lt8, lt12, eq12) = (
                        self.bin(Op::ULessThan, sel, c8)?,
                        {
                            let c12 = self.u(12);
                            self.bin(Op::ULessThan, sel, c12)?
                        },
                        {
                            let c12 = self.u(12);
                            self.bin(Op::IEqual, sel, c12)?
                        },
                    );
                    let z = self.u(0);
                    let other = self.sel(self.t.u32, eq12, z, ff)?;
                    let other = self.sel(self.t.u32, lt12, sgn, other)?;
                    let byte = self.sel(self.t.u32, lt8, byte, other)?;
                    let o2 = self.u(8 * k);
                    r = self.op(Op::BitFieldInsert, self.t.u32, &[r, byte, o2, w8])?;
                }
                wr!(r)
            }
            // DX9 legacy multiply: 0 * anything (incl. inf/nan) = 0.
            "v_mul_legacy_f32" | "v_fma_legacy_f32" | "v_fmac_legacy_f32" => {
                let a = f(self, 0)?;
                let b = f(self, 1)?;
                let z = self.fc(0.0);
                let az = self.op(Op::FOrdEqual, self.t.bool_, &[a, z])?;
                let bz = self.op(Op::FOrdEqual, self.t.bool_, &[b, z])?;
                let zero = self.bin(Op::LogicalOr, az, bz)?;
                let r = if n == "v_mul_legacy_f32" {
                    let p = self.bin(Op::FMul, a, b)?;
                    self.sel(self.t.f32, zero, z, p)?
                } else {
                    let c = if n == "v_fmac_legacy_f32" {
                        let Operand::Vreg { idx, .. } = i.dst[0] else {
                            return unsup(i, "fmac dst");
                        };
                        let d = self.rd_v(idx as u32)?;
                        self.bc_f(d)?
                    } else {
                        f(self, 2)?
                    };
                    let p = self.ext(self.t.f32, GLOp::Fma, &[a, b, c])?;
                    self.sel(self.t.f32, zero, c, p)?
                };
                let r = self.fout(i, r)?;
                wr!(r)
            }
            "v_min3_f32" => {
                let (a, b, c) = (f(self, 0)?, f(self, 1)?, f(self, 2)?);
                let m = self.ext(self.t.f32, GLOp::NMin, &[a, b])?;
                let r = self.ext(self.t.f32, GLOp::NMin, &[m, c])?;
                let r = self.fout(i, r)?;
                wr!(r)
            }
            "v_min3_i32" | "v_max3_i32" | "v_min3_u32" | "v_max3_u32" | "v_med3_u32" => {
                let (a, b, c) = (s(self, 0)?, s(self, 1)?, s(self, 2)?);
                let signed = n.ends_with("i32");
                let (mn, mx) = if signed {
                    (GLOp::SMin, GLOp::SMax)
                } else {
                    (GLOp::UMin, GLOp::UMax)
                };
                let ty = if signed { self.t.i32 } else { self.t.u32 };
                let cv = |e: &mut Self, x| {
                    if signed {
                        e.op(Op::Bitcast, e.t.i32, &[x])
                    } else {
                        Ok(x)
                    }
                };
                let (a, b, c) = (cv(self, a)?, cv(self, b)?, cv(self, c)?);
                let r = match &n[2..6] {
                    "min3" => {
                        let m = self.ext(ty, mn, &[a, b])?;
                        self.ext(ty, mn, &[m, c])?
                    }
                    "max3" => {
                        let m = self.ext(ty, mx, &[a, b])?;
                        self.ext(ty, mx, &[m, c])?
                    }
                    _ => {
                        let lo = self.ext(ty, mn, &[a, b])?;
                        let hi = self.ext(ty, mx, &[a, b])?;
                        let m = self.ext(ty, mn, &[hi, c])?;
                        self.ext(ty, mx, &[lo, m])?
                    }
                };
                let r = if signed { self.bc_u(r)? } else { r };
                wr!(r)
            }
            "v_trunc_f32" | "v_ceil_f32" | "v_fract_f32" | "v_rsq_f32" | "v_rcp_iflag_f32"
            | "v_sin_f32" | "v_cos_f32" | "v_exp_legacy_f32" | "v_log_legacy_f32" => {
                let a = f(self, 0)?;
                let r = match n {
                    "v_trunc_f32" => self.ext(self.t.f32, GLOp::Trunc, &[a])?,
                    "v_ceil_f32" => self.ext(self.t.f32, GLOp::Ceil, &[a])?,
                    "v_fract_f32" => self.ext(self.t.f32, GLOp::Fract, &[a])?,
                    "v_rsq_f32" => self.ext(self.t.f32, GLOp::InverseSqrt, &[a])?,
                    "v_rcp_iflag_f32" => {
                        let one = self.fc(1.0);
                        self.op(Op::FDiv, self.t.f32, &[one, a])?
                    }
                    "v_exp_legacy_f32" => self.ext(self.t.f32, GLOp::Exp2, &[a])?,
                    "v_log_legacy_f32" => self.ext(self.t.f32, GLOp::Log2, &[a])?,
                    _ => {
                        // Hardware sin/cos take the angle in revolutions.
                        let tau = self.fc(std::f32::consts::TAU);
                        let x = self.bin(Op::FMul, a, tau)?;
                        self.ext(
                            self.t.f32,
                            if n == "v_sin_f32" {
                                GLOp::Sin
                            } else {
                                GLOp::Cos
                            },
                            &[x],
                        )?
                    }
                };
                let r = self.fout(i, r)?;
                wr!(r)
            }
            "v_cvt_f32_ubyte0" | "v_cvt_f32_ubyte1" | "v_cvt_f32_ubyte2" | "v_cvt_f32_ubyte3" => {
                let a = s(self, 0)?;
                let k = (n.as_bytes()[n.len() - 1] - b'0') as u32;
                let (o, w) = (self.u(8 * k), self.u(8));
                let b = self.op(Op::BitFieldUExtract, self.t.u32, &[a, o, w])?;
                let r = self.op(Op::ConvertUToF, self.t.f32, &[b])?;
                let r = self.fout(i, r)?;
                wr!(r)
            }
            "v_cvt_f32_f16" => {
                let a = s(self, 0)?;
                let hi = matches!(i.extra, Extra::Valu { op_sel, .. } if op_sel & 1 != 0);
                let mut r = self.h2f(a, hi)?;
                let m = i.mods[0];
                if m.abs {
                    r = self.ext(self.t.f32, GLOp::FAbs, &[r])?;
                }
                if m.neg {
                    r = self.op(Op::FNegate, self.t.f32, &[r])?;
                }
                let r = self.fout(i, r)?;
                wr!(r)
            }
            "v_cvt_rpi_i32_f32" | "v_cvt_flr_i32_f32" => {
                let a = f(self, 0)?;
                let a = if n == "v_cvt_rpi_i32_f32" {
                    let h = self.fc(0.5);
                    self.bin(Op::FAdd, a, h)?
                } else {
                    a
                };
                let fl = self.ext(self.t.f32, GLOp::Floor, &[a])?;
                let r = self.cvt_f2i(fl, true)?;
                wr!(r)
            }
            "v_cvt_pkrtz_f16_f32" => {
                let a = f(self, 0)?;
                let b = f(self, 1)?;
                // Round toward zero: PackHalf2x16 rounds to nearest, so step
                // a result that rounded away from zero back by one ulp (a
                // finite value past the f16 range gives 0x7bff, not Inf).
                let lo = self.half_rtz(a)?;
                let hi = self.half_rtz(b)?;
                let c16 = self.u(16);
                let hi = self.bin(Op::ShiftLeftLogical, hi, c16)?;
                let r = self.bin(Op::BitwiseOr, lo, hi)?;
                wr!(r)
            }
            "v_cvt_pknorm_i16_f32" | "v_cvt_pknorm_u16_f32" => {
                let a = f(self, 0)?;
                let b = f(self, 1)?;
                let unorm = n == "v_cvt_pknorm_u16_f32";
                let mut out = [0; 2];
                for (k, x) in [a, b].into_iter().enumerate() {
                    let (lo, hi, sc) = if unorm {
                        (0.0, 1.0, 65535.0)
                    } else {
                        (-1.0, 1.0, 32767.0)
                    };
                    let (l, h, scc) = (self.fc(lo), self.fc(hi), self.fc(sc));
                    // NaN converts to 0 (NClamp would give -1 for snorm).
                    let nan = self.op(Op::IsNan, self.t.bool_, &[x])?;
                    let zf = self.fc(0.0);
                    let x = self.sel(self.t.f32, nan, zf, x)?;
                    let c = self.ext(self.t.f32, GLOp::NClamp, &[x, l, h])?;
                    let m = self.bin(Op::FMul, c, scc)?;
                    let rr = self.ext(self.t.f32, GLOp::RoundEven, &[m])?;
                    let v = if unorm {
                        self.op(Op::ConvertFToU, self.t.u32, &[rr])?
                    } else {
                        let iv = self.op(Op::ConvertFToS, self.t.i32, &[rr])?;
                        self.bc_u(iv)?
                    };
                    let mask = self.u(0xffff);
                    out[k] = self.bin(Op::BitwiseAnd, v, mask)?;
                }
                let c16 = self.u(16);
                let hi = self.bin(Op::ShiftLeftLogical, out[1], c16)?;
                wr!(self.bin(Op::BitwiseOr, out[0], hi)?)
            }
            "v_cvt_pk_u16_u32" | "v_cvt_pk_i16_i32" => {
                let (a, b) = (s(self, 0)?, s(self, 1)?);
                let mut out = [0; 2];
                for (k, x) in [a, b].into_iter().enumerate() {
                    let v = if n == "v_cvt_pk_u16_u32" {
                        let m = self.u(0xffff);
                        self.ext(self.t.u32, GLOp::UMin, &[x, m])?
                    } else {
                        let xi = self.op(Op::Bitcast, self.t.i32, &[x])?;
                        let (lo, hi) = (
                            self.c(self.t.i32, (-32768i32) as u32 as u64),
                            self.c(self.t.i32, 32767),
                        );
                        let c = self.ext(self.t.i32, GLOp::SClamp, &[xi, lo, hi])?;
                        self.bc_u(c)?
                    };
                    let mask = self.u(0xffff);
                    out[k] = self.bin(Op::BitwiseAnd, v, mask)?;
                }
                let c16 = self.u(16);
                let hi = self.bin(Op::ShiftLeftLogical, out[1], c16)?;
                wr!(self.bin(Op::BitwiseOr, out[0], hi)?)
            }
            "v_ldexp_f32" => {
                let a = f(self, 0)?;
                let b = s(self, 1)?;
                let bi = self.op(Op::Bitcast, self.t.i32, &[b])?;
                let r = self.ext(self.t.f32, GLOp::Ldexp, &[a, bi])?;
                let r = self.fout(i, r)?;
                wr!(r)
            }
            "v_bfi_b32" => {
                let (a, b, c) = (s(self, 0)?, s(self, 1)?, s(self, 2)?);
                let x = self.bin(Op::BitwiseAnd, a, b)?;
                let na = self.not(a)?;
                let y = self.bin(Op::BitwiseAnd, na, c)?;
                wr!(self.bin(Op::BitwiseOr, x, y)?)
            }
            "v_bfrev_b32" => {
                let a = s(self, 0)?;
                wr!(self.op(Op::BitReverse, self.t.u32, &[a])?)
            }
            "v_ffbl_b32" => {
                let a = s(self, 0)?;
                wr!(self.ext(self.t.u32, GLOp::FindILsb, &[a])?)
            }
            "v_ffbh_u32" | "v_ffbh_i32" => {
                let a = s(self, 0)?;
                let m = if n == "v_ffbh_u32" {
                    self.ext(self.t.u32, GLOp::FindUMsb, &[a])?
                } else {
                    let ai = self.op(Op::Bitcast, self.t.i32, &[a])?;
                    let r = self.ext(self.t.i32, GLOp::FindSMsb, &[ai])?;
                    self.bc_u(r)?
                };
                // Bit position counted from the MSB; -1 when none.
                let neg = self.u(u32::MAX);
                let none = self.bin(Op::IEqual, m, neg)?;
                let c31 = self.u(31);
                let p = self.bin(Op::ISub, c31, m)?;
                wr!(self.sel(self.t.u32, none, neg, p)?)
            }
            "v_bcnt_u32_b32" => {
                let (a, b) = (s(self, 0)?, s(self, 1)?);
                let c = self.op(Op::BitCount, self.t.u32, &[a])?;
                wr!(self.bin(Op::IAdd, c, b)?)
            }
            "v_alignbit_b32" | "v_alignbyte_b32" => {
                let (a, b, c) = (s(self, 0)?, s(self, 1)?, s(self, 2)?);
                let sh = if n == "v_alignbit_b32" {
                    let m = self.u(31);
                    self.bin(Op::BitwiseAnd, c, m)?
                } else {
                    let (m, c3) = (self.u(3), self.u(3));
                    let x = self.bin(Op::BitwiseAnd, c, m)?;
                    self.bin(Op::ShiftLeftLogical, x, c3)?
                };
                let lo = self.bin(Op::ShiftRightLogical, b, sh)?;
                let c32 = self.u(32);
                let inv = self.bin(Op::ISub, c32, sh)?;
                let hi = self.bin(Op::ShiftLeftLogical, a, inv)?;
                let z = self.u(0);
                let is0 = self.bin(Op::IEqual, sh, z)?;
                let hi = self.sel(self.t.u32, is0, z, hi)?;
                wr!(self.bin(Op::BitwiseOr, lo, hi)?)
            }
            "v_mul_i32_i24" | "v_mad_i32_i24" | "v_mul_hi_i32_i24" | "v_mul_hi_u32_u24"
            | "v_mul_hi_i32" => {
                let (a, b) = (s(self, 0)?, s(self, 1)?);
                let ext24 = |e: &mut Self, x: Word, signed: bool| -> R<Word> {
                    let (o, w) = (e.u(0), e.u(24));
                    if signed {
                        let xi = e.op(Op::Bitcast, e.t.i32, &[x])?;
                        let r = e.op(Op::BitFieldSExtract, e.t.i32, &[xi, o, w])?;
                        e.bc_u(r)
                    } else {
                        e.op(Op::BitFieldUExtract, e.t.u32, &[x, o, w])
                    }
                };
                let signed = n.contains("i32");
                let (a, b) = if n == "v_mul_hi_i32" {
                    (a, b)
                } else {
                    (ext24(self, a, signed)?, ext24(self, b, signed)?)
                };
                let r = if n.contains("_hi_") {
                    let st = self.b.type_struct([self.t.u32, self.t.u32]);
                    let (x, y, mty) = if signed {
                        let st_i = self.b.type_struct([self.t.i32, self.t.i32]);
                        let xi = self.op(Op::Bitcast, self.t.i32, &[a])?;
                        let yi = self.op(Op::Bitcast, self.t.i32, &[b])?;
                        (xi, yi, st_i)
                    } else {
                        (a, b, st)
                    };
                    let m = self.op(
                        if signed {
                            Op::SMulExtended
                        } else {
                            Op::UMulExtended
                        },
                        mty,
                        &[x, y],
                    )?;
                    let et = if signed { self.t.i32 } else { self.t.u32 };
                    let h = self.b.composite_extract(et, None, m, [1]).map_err(berr)?;
                    if signed { self.bc_u(h)? } else { h }
                } else {
                    let p = self.bin(Op::IMul, a, b)?;
                    if n == "v_mad_i32_i24" {
                        let c = s(self, 2)?;
                        self.bin(Op::IAdd, p, c)?
                    } else {
                        p
                    }
                };
                wr!(r)
            }
            "v_xad_u32" | "v_xor3_b32" | "v_sad_u32" => {
                let (a, b, c) = (s(self, 0)?, s(self, 1)?, s(self, 2)?);
                let r = match n {
                    "v_xad_u32" => {
                        let x = self.bin(Op::BitwiseXor, a, b)?;
                        self.bin(Op::IAdd, x, c)?
                    }
                    "v_xor3_b32" => {
                        let x = self.bin(Op::BitwiseXor, a, b)?;
                        self.bin(Op::BitwiseXor, x, c)?
                    }
                    _ => {
                        let mx = self.ext(self.t.u32, GLOp::UMax, &[a, b])?;
                        let mn = self.ext(self.t.u32, GLOp::UMin, &[a, b])?;
                        let d = self.bin(Op::ISub, mx, mn)?;
                        self.bin(Op::IAdd, d, c)?
                    }
                };
                wr!(r)
            }
            "v_cubeid_f32" | "v_cubesc_f32" | "v_cubetc_f32" | "v_cubema_f32" => {
                let (x, y, z) = (f(self, 0)?, f(self, 1)?, f(self, 2)?);
                let r = self.cube(n, x, y, z)?;
                let r = self.fout(i, r)?;
                wr!(r)
            }
            #[allow(clippy::needless_range_loop)]
            "v_med3_f16" | "v_max3_f16" | "v_min3_f16" => {
                let (opsel, clamp, omod) = match i.extra {
                    Extra::Valu {
                        op_sel,
                        clamp,
                        omod,
                        ..
                    } => (op_sel, clamp, omod),
                    _ => (0, false, 0),
                };
                let mut v = vec![];
                for k in 0..3 {
                    let x = s(self, k)?;
                    let h = self.h2f(x, opsel >> k & 1 != 0)?;
                    v.push(self.fmods(h, i.mods[k])?);
                }
                let (a, b, c) = (v[0], v[1], v[2]);
                let r = match n {
                    "v_max3_f16" => {
                        let m = self.ext(self.t.f32, GLOp::NMax, &[a, b])?;
                        self.ext(self.t.f32, GLOp::NMax, &[m, c])?
                    }
                    "v_min3_f16" => {
                        let m = self.ext(self.t.f32, GLOp::NMin, &[a, b])?;
                        self.ext(self.t.f32, GLOp::NMin, &[m, c])?
                    }
                    _ => {
                        let lo = self.ext(self.t.f32, GLOp::NMin, &[a, b])?;
                        let hi = self.ext(self.t.f32, GLOp::NMax, &[a, b])?;
                        let m = self.ext(self.t.f32, GLOp::NMin, &[hi, c])?;
                        self.ext(self.t.f32, GLOp::NMax, &[lo, m])?
                    }
                };
                let r = self.f16_omod_clamp(r, omod, clamp)?;
                let h = self.f2h(r)?;
                let m16 = self.u(0xffff);
                let h = self.bin(Op::BitwiseAnd, h, m16)?;
                let r = if opsel & 8 != 0 {
                    let Operand::Vreg { idx, .. } = i.dst[0] else {
                        return unsup(i, "f16 dst");
                    };
                    let old = self.rd_v(idx as u32)?;
                    let (c16, w) = (self.u(16), self.u(16));
                    self.op(Op::BitFieldInsert, self.t.u32, &[old, h, c16, w])?
                } else {
                    h
                };
                wr!(r)
            }
            "v_med3_f32" | "v_max3_f32" => {
                let a = f(self, 0)?;
                let b = f(self, 1)?;
                let c = f(self, 2)?;
                let r = if n == "v_max3_f32" {
                    let m = self.ext(self.t.f32, GLOp::NMax, &[a, b])?;
                    self.ext(self.t.f32, GLOp::NMax, &[m, c])?
                } else {
                    let lo = self.ext(self.t.f32, GLOp::NMin, &[a, b])?;
                    let hi = self.ext(self.t.f32, GLOp::NMax, &[a, b])?;
                    let m = self.ext(self.t.f32, GLOp::NMin, &[hi, c])?;
                    self.ext(self.t.f32, GLOp::NMax, &[lo, m])?
                };
                let r = self.fout(i, r)?;
                wr!(r)
            }
            "v_rcp_f32" | "v_exp_f32" | "v_log_f32" | "v_sqrt_f32" | "v_floor_f32"
            | "v_rndne_f32" => {
                let a = f(self, 0)?;
                let r = match n {
                    "v_rcp_f32" => {
                        let one = self.fc(1.0);
                        self.op(Op::FDiv, self.t.f32, &[one, a])?
                    }
                    "v_exp_f32" => self.ext(self.t.f32, GLOp::Exp2, &[a])?,
                    "v_log_f32" => self.ext(self.t.f32, GLOp::Log2, &[a])?,
                    "v_sqrt_f32" => self.ext(self.t.f32, GLOp::Sqrt, &[a])?,
                    "v_floor_f32" => self.ext(self.t.f32, GLOp::Floor, &[a])?,
                    _ => self.ext(self.t.f32, GLOp::RoundEven, &[a])?,
                };
                let r = self.fout(i, r)?;
                wr!(r)
            }
            "v_cvt_f32_i32" | "v_cvt_f32_u32" => {
                let a = s(self, 0)?;
                let r = if n.ends_with("i32") {
                    let ai = self.op(Op::Bitcast, self.t.i32, &[a])?;
                    self.op(Op::ConvertSToF, self.t.f32, &[ai])?
                } else {
                    self.op(Op::ConvertUToF, self.t.f32, &[a])?
                };
                let r = self.fout(i, r)?;
                wr!(r)
            }
            "v_cvt_u32_f32" | "v_cvt_i32_f32" => {
                let a = f(self, 0)?;
                let r = self.cvt_f2i(a, n == "v_cvt_i32_f32")?;
                wr!(r)
            }
            "v_cvt_pk_u8_f32" => {
                let a = f(self, 0)?;
                let byte = s(self, 1)?;
                let base = s(self, 2)?;
                let rn = self.ext(self.t.f32, GLOp::RoundEven, &[a])?;
                let (z, m) = (self.fc(0.0), self.fc(255.0));
                let cl = self.ext(self.t.f32, GLOp::NClamp, &[rn, z, m])?;
                let u = self.op(Op::ConvertFToU, self.t.u32, &[cl])?;
                let (c3, c8) = (self.u(3), self.u(8));
                let bsel = self.bin(Op::BitwiseAnd, byte, c3)?;
                let off = self.bin(Op::IMul, bsel, c8)?;
                let r = self.op(Op::BitFieldInsert, self.t.u32, &[base, u, off, c8])?;
                wr!(r)
            }
            "v_cvt_f16_f32" => {
                let a = f(self, 0)?;
                let h = self.f2h(a)?;
                let m = self.u(0xffff);
                let r = self.bin(Op::BitwiseAnd, h, m)?;
                wr!(r)
            }
            "v_rsq_f16" | "v_sqrt_f16" => {
                let a = s(self, 0)?;
                let x = self.h2f(a, false)?;
                let x = self.fmods(x, i.mods[0])?;
                let r = if n == "v_rsq_f16" {
                    self.ext(self.t.f32, GLOp::InverseSqrt, &[x])?
                } else {
                    self.ext(self.t.f32, GLOp::Sqrt, &[x])?
                };
                let h = self.f2h(r)?;
                let m = self.u(0xffff);
                let r = self.bin(Op::BitwiseAnd, h, m)?;
                wr!(r)
            }
            // 16-bit shifts: D.u16 = S1.u16 shifted by S0[3:0]; the high half
            // of the result is cleared (as for the other 16-bit results here).
            "v_lshrrev_b16" | "v_lshlrev_b16" | "v_ashrrev_i16" => {
                let sh = s(self, 0)?;
                let x = s(self, 1)?;
                let (m4, m16, z, c16) = (self.u(15), self.u(0xffff), self.u(0), self.u(16));
                let sh = self.bin(Op::BitwiseAnd, sh, m4)?;
                let r = match n {
                    "v_lshrrev_b16" => {
                        let lo = self.bin(Op::BitwiseAnd, x, m16)?;
                        self.bin(Op::ShiftRightLogical, lo, sh)?
                    }
                    "v_lshlrev_b16" => self.bin(Op::ShiftLeftLogical, x, sh)?,
                    _ => {
                        let se = self.op(Op::BitFieldSExtract, self.t.u32, &[x, z, c16])?;
                        self.op(Op::ShiftRightArithmetic, self.t.u32, &[se, sh])?
                    }
                };
                let r = self.bin(Op::BitwiseAnd, r, m16)?;
                wr!(r)
            }
            "v_add_nc_u16" | "v_sub_nc_u16" | "v_mul_lo_u16" => {
                let (opsel, clamp) = match i.extra {
                    Extra::Valu { op_sel, clamp, .. } => (op_sel, clamp),
                    _ => (0, false),
                };
                let (x, y) = (s(self, 0)?, s(self, 1)?);
                let c16 = self.u(16);
                let oa = self.u(if opsel & 1 != 0 { 16 } else { 0 });
                let ob = self.u(if opsel & 2 != 0 { 16 } else { 0 });
                let a = self.op(Op::BitFieldUExtract, self.t.u32, &[x, oa, c16])?;
                let b = self.op(Op::BitFieldUExtract, self.t.u32, &[y, ob, c16])?;
                let m16 = self.u(0xffff);
                let z = self.u(0);
                let r = match n {
                    "v_add_nc_u16" => {
                        let sum = self.bin(Op::IAdd, a, b)?;
                        if clamp {
                            self.ext(self.t.u32, GLOp::UMin, &[sum, m16])?
                        } else {
                            self.bin(Op::BitwiseAnd, sum, m16)?
                        }
                    }
                    "v_sub_nc_u16" => {
                        let diff = self.bin(Op::ISub, a, b)?;
                        if clamp {
                            let under = self.bin(Op::ULessThan, a, b)?;
                            self.sel(self.t.u32, under, z, diff)?
                        } else {
                            self.bin(Op::BitwiseAnd, diff, m16)?
                        }
                    }
                    _ => {
                        let prod = self.bin(Op::IMul, a, b)?;
                        self.bin(Op::BitwiseAnd, prod, m16)?
                    }
                };
                let Operand::Vreg { idx, .. } = i.dst[0] else {
                    return unsup(i, "u16 dst");
                };
                let old = self.rd_v(idx as u32)?;
                let od = self.u(if opsel & 8 != 0 { 16 } else { 0 });
                let r = self.op(Op::BitFieldInsert, self.t.u32, &[old, r, od, c16])?;
                wr!(r)
            }
            "v_rcp_f16" => {
                let a = s(self, 0)?;
                let x = self.h2f(a, false)?;
                let x = self.fmods(x, i.mods[0])?;
                let one = self.fc(1.0);
                let r = self.op(Op::FDiv, self.t.f32, &[one, x])?;
                let h = self.f2h(r)?;
                let m = self.u(0xffff);
                let r = self.bin(Op::BitwiseAnd, h, m)?;
                wr!(r)
            }
            #[allow(clippy::needless_range_loop)]
            "v_fma_f16" => {
                let Extra::Valu { op_sel, .. } = i.extra else {
                    return unsup(i, "fma_f16");
                };
                let mut fs = vec![];
                for k in 0..3 {
                    let x = s(self, k)?;
                    let v = self.h2f(x, op_sel >> k & 1 != 0)?;
                    fs.push(self.fmods(v, i.mods[k])?);
                }
                let r = self.ext(self.t.f32, GLOp::Fma, &[fs[0], fs[1], fs[2]])?;
                let h = self.f2h(r)?;
                let m = self.u(0xffff);
                let h = self.bin(Op::BitwiseAnd, h, m)?;
                let r = if op_sel & 8 != 0 {
                    let Operand::Vreg { idx, .. } = i.dst[0] else {
                        return unsup(i, "fma_f16 dst");
                    };
                    let old = self.rd_v(idx as u32)?;
                    let (c16, c16b) = (self.u(16), self.u(16));
                    self.op(Op::BitFieldInsert, self.t.u32, &[old, h, c16, c16b])?
                } else {
                    h
                };
                wr!(r)
            }
            // D.f16 = S0.f16 * S1.f16 + D.f16 (low halves; the result's high
            // half is cleared, as for the other 16-bit VOP2 results here).
            #[allow(clippy::needless_range_loop)]
            "v_fmac_f16" => {
                let Operand::Vreg { idx, .. } = i.dst[0] else {
                    return unsup(i, "fmac_f16 dst");
                };
                let mut fs = vec![];
                for k in 0..2 {
                    let x = s(self, k)?;
                    let v = self.h2f(x, false)?;
                    fs.push(self.fmods(v, i.mods[k])?);
                }
                let d = self.rd_v(idx as u32)?;
                let dv = self.h2f(d, false)?;
                let r = self.ext(self.t.f32, GLOp::Fma, &[fs[0], fs[1], dv])?;
                let h = self.f2h(r)?;
                let m = self.u(0xffff);
                let r = self.bin(Op::BitwiseAnd, h, m)?;
                wr!(r)
            }
            "v_pack_b32_f16" => {
                let Extra::Valu { op_sel, .. } = i.extra else {
                    return unsup(i, "pack");
                };
                let a = s(self, 0)?;
                let b = s(self, 1)?;
                let (c16, z) = (self.u(16), self.u(0));
                let a_off = if op_sel & 1 != 0 { c16 } else { z };
                let b_off = if op_sel & 2 != 0 { c16 } else { z };
                let lo = self.op(Op::BitFieldUExtract, self.t.u32, &[a, a_off, c16])?;
                let hi = self.op(Op::BitFieldUExtract, self.t.u32, &[b, b_off, c16])?;
                let r = self.op(Op::BitFieldInsert, self.t.u32, &[lo, hi, c16, c16])?;
                wr!(r)
            }
            "v_add_nc_u32" | "v_sub_nc_u32" | "v_subrev_nc_u32" if iclamp => {
                let (mut a, mut b) = (s(self, 0)?, s(self, 1)?);
                if n == "v_subrev_nc_u32" {
                    std::mem::swap(&mut a, &mut b);
                }
                let r = if n == "v_add_nc_u32" {
                    let r = self.bin(Op::IAdd, a, b)?;
                    let ov = self.bin(Op::ULessThan, r, a)?;
                    let max = self.u(u32::MAX);
                    self.sel(self.t.u32, ov, max, r)?
                } else {
                    let r = self.bin(Op::ISub, a, b)?;
                    let un = self.bin(Op::ULessThan, a, b)?;
                    let z = self.u(0);
                    self.sel(self.t.u32, un, z, r)?
                };
                wr!(r)
            }
            "v_add_nc_u32" => ibin!(Op::IAdd),
            "v_sub_nc_u32" => ibin!(Op::ISub),
            "v_subrev_nc_u32" => {
                let a = s(self, 0)?;
                let b = s(self, 1)?;
                wr!(self.bin(Op::ISub, b, a)?)
            }
            "v_and_b32" => ibin!(Op::BitwiseAnd),
            "v_or_b32" => ibin!(Op::BitwiseOr),
            "v_xor_b32" => ibin!(Op::BitwiseXor),
            "v_xnor_b32" => {
                let a = s(self, 0)?;
                let b = s(self, 1)?;
                let x = self.bin(Op::BitwiseXor, a, b)?;
                wr!(self.not(x)?)
            }
            "v_not_b32" => {
                let a = s(self, 0)?;
                wr!(self.not(a)?)
            }
            "v_mul_lo_u32" => ibin!(Op::IMul),
            "v_mul_hi_u32" => {
                let a = s(self, 0)?;
                let b = s(self, 1)?;
                wr!(self.mul_hi(a, b)?)
            }
            "v_mad_u32_u16" | "v_mad_i32_i16" => {
                // 16-bit sources (op_sel[k] selects the high half), 32-bit addend.
                let op_sel = if let Extra::Valu { op_sel, .. } = i.extra {
                    op_sel
                } else {
                    0
                };
                let signed = n == "v_mad_i32_i16";
                let mut h = [0; 2];
                for (k, hk) in h.iter_mut().enumerate() {
                    let x = s(self, k)?;
                    let (o, w) = (
                        self.u(if op_sel >> k & 1 != 0 { 16 } else { 0 }),
                        self.u(16),
                    );
                    *hk = if signed {
                        let xi = self.op(Op::Bitcast, self.t.i32, &[x])?;
                        let r = self.op(Op::BitFieldSExtract, self.t.i32, &[xi, o, w])?;
                        self.bc_u(r)?
                    } else {
                        self.op(Op::BitFieldUExtract, self.t.u32, &[x, o, w])?
                    };
                }
                let p = self.bin(Op::IMul, h[0], h[1])?;
                let c = s(self, 2)?;
                wr!(self.bin(Op::IAdd, p, c)?)
            }
            "v_mul_u32_u24" | "v_mad_u32_u24" => {
                let m = self.u(0xff_ffff);
                let a = s(self, 0)?;
                let b = s(self, 1)?;
                let a = self.bin(Op::BitwiseAnd, a, m)?;
                let b = self.bin(Op::BitwiseAnd, b, m)?;
                let mut r = self.bin(Op::IMul, a, b)?;
                if n == "v_mad_u32_u24" {
                    let c = s(self, 2)?;
                    r = self.bin(Op::IAdd, r, c)?;
                }
                wr!(r)
            }
            "v_lshlrev_b32" | "v_lshrrev_b32" | "v_ashrrev_i32" => {
                let a = s(self, 0)?;
                let b = s(self, 1)?;
                let m = self.u(31);
                let sh = self.bin(Op::BitwiseAnd, a, m)?;
                let op = match n {
                    "v_lshlrev_b32" => Op::ShiftLeftLogical,
                    "v_lshrrev_b32" => Op::ShiftRightLogical,
                    _ => Op::ShiftRightArithmetic,
                };
                wr!(self.bin(op, b, sh)?)
            }
            "v_lshrrev_b64" | "v_lshlrev_b64" | "v_ashrrev_i64" => {
                let a = s(self, 0)?;
                let lo = self.src(i, 1, 0)?;
                let hi = self.src(i, 1, 1)?;
                let x = self.u64_of(lo, hi)?;
                let m = self.u(63);
                let sh = self.bin(Op::BitwiseAnd, a, m)?;
                let sh64 = self.op(Op::UConvert, self.t.u64, &[sh])?;
                let r = match n {
                    "v_lshlrev_b64" => self.op(Op::ShiftLeftLogical, self.t.u64, &[x, sh64])?,
                    "v_ashrrev_i64" => self.op(Op::ShiftRightArithmetic, self.t.u64, &[x, sh64])?,
                    _ => self.op(Op::ShiftRightLogical, self.t.u64, &[x, sh64])?,
                };
                let v = self.op(Op::Bitcast, self.t.v2u32, &[r])?;
                let r0 = self
                    .b
                    .composite_extract(self.t.u32, None, v, [0])
                    .map_err(berr)?;
                let r1 = self
                    .b
                    .composite_extract(self.t.u32, None, v, [1])
                    .map_err(berr)?;
                self.wr_dst(i, 0, r0, en)?;
                self.wr_dst(i, 1, r1, en)?;
                Ok(None)
            }
            "v_lshl_add_u32" | "v_add_lshl_u32" | "v_lshl_or_b32" | "v_and_or_b32"
            | "v_or3_b32" | "v_add3_u32" => {
                let a = s(self, 0)?;
                let b = s(self, 1)?;
                let c = s(self, 2)?;
                let m = self.u(31);
                let r = match n {
                    "v_lshl_add_u32" => {
                        let sh = self.bin(Op::BitwiseAnd, b, m)?;
                        let x = self.bin(Op::ShiftLeftLogical, a, sh)?;
                        self.bin(Op::IAdd, x, c)?
                    }
                    "v_add_lshl_u32" => {
                        let x = self.bin(Op::IAdd, a, b)?;
                        let sh = self.bin(Op::BitwiseAnd, c, m)?;
                        self.bin(Op::ShiftLeftLogical, x, sh)?
                    }
                    "v_lshl_or_b32" => {
                        let sh = self.bin(Op::BitwiseAnd, b, m)?;
                        let x = self.bin(Op::ShiftLeftLogical, a, sh)?;
                        self.bin(Op::BitwiseOr, x, c)?
                    }
                    "v_and_or_b32" => {
                        let x = self.bin(Op::BitwiseAnd, a, b)?;
                        self.bin(Op::BitwiseOr, x, c)?
                    }
                    "v_or3_b32" => {
                        let x = self.bin(Op::BitwiseOr, a, b)?;
                        self.bin(Op::BitwiseOr, x, c)?
                    }
                    _ => {
                        let x = self.bin(Op::IAdd, a, b)?;
                        self.bin(Op::IAdd, x, c)?
                    }
                };
                wr!(r)
            }
            "v_min_u32" | "v_max_i32" | "v_max_u32" | "v_min_i32" => {
                let a = s(self, 0)?;
                let b = s(self, 1)?;
                let g = match n {
                    "v_min_u32" => GLOp::UMin,
                    "v_max_u32" => GLOp::UMax,
                    "v_min_i32" => GLOp::SMin,
                    _ => GLOp::SMax,
                };
                let ai = self.op(Op::Bitcast, self.t.i32, &[a])?;
                let bi = self.op(Op::Bitcast, self.t.i32, &[b])?;
                let r = if matches!(g, GLOp::SMin | GLOp::SMax) {
                    let r = self.ext(self.t.i32, g, &[ai, bi])?;
                    self.bc_u(r)?
                } else {
                    self.ext(self.t.u32, g, &[a, b])?
                };
                wr!(r)
            }
            "v_med3_i32" => {
                let mut v = vec![];
                for k in 0..3 {
                    let x = s(self, k)?;
                    v.push(self.op(Op::Bitcast, self.t.i32, &[x])?);
                }
                let lo = self.ext(self.t.i32, GLOp::SMin, &[v[0], v[1]])?;
                let hi = self.ext(self.t.i32, GLOp::SMax, &[v[0], v[1]])?;
                let m = self.ext(self.t.i32, GLOp::SMin, &[hi, v[2]])?;
                let r = self.ext(self.t.i32, GLOp::SMax, &[lo, m])?;
                wr!(self.bc_u(r)?)
            }
            "v_bfe_u32" | "v_bfe_i32" => {
                let a = s(self, 0)?;
                let b = s(self, 1)?;
                let c = s(self, 2)?;
                let m = self.u(31);
                let off = self.bin(Op::BitwiseAnd, b, m)?;
                let w = self.bin(Op::BitwiseAnd, c, m)?;
                wr!(self.bfe(a, off, w, n == "v_bfe_i32")?)
            }
            "v_cndmask_b32" => {
                let a = s(self, 0)?;
                let b = s(self, 1)?;
                let a = if i.mods[0].abs || i.mods[0].neg {
                    let fa = self.bc_f(a)?;
                    let fa = self.fmods(fa, i.mods[0])?;
                    self.bc_u(fa)?
                } else {
                    a
                };
                let b = if i.mods[1].abs || i.mods[1].neg {
                    let fb = self.bc_f(b)?;
                    let fb = self.fmods(fb, i.mods[1])?;
                    self.bc_u(fb)?
                } else {
                    b
                };
                let c = self.rd_mask_bit(&i.src[2])?;
                wr!(self.sel(self.t.u32, c, b, a)?)
            }
            "v_add_co_ci_u32" | "v_add_co_u32" | "v_sub_co_ci_u32" | "v_subrev_co_ci_u32"
            | "v_sub_co_u32" | "v_subrev_co_u32" => {
                let mut a = s(self, 0)?;
                let mut b = s(self, 1)?;
                if n.starts_with("v_subrev") {
                    std::mem::swap(&mut a, &mut b);
                }
                let ci = if matches!(n, "v_add_co_u32" | "v_sub_co_u32" | "v_subrev_co_u32") {
                    self.u(0)
                } else {
                    let bit = self.rd_mask_bit(&i.src[2])?;
                    self.b2u(bit)?
                };
                let a64 = self.op(Op::UConvert, self.t.u64, &[a])?;
                let b64 = self.op(Op::UConvert, self.t.u64, &[b])?;
                let c64 = self.op(Op::UConvert, self.t.u64, &[ci])?;
                let (r, co) = if n.starts_with("v_add") {
                    let s1 = self.op(Op::IAdd, self.t.u64, &[a64, b64])?;
                    let s2 = self.op(Op::IAdd, self.t.u64, &[s1, c64])?;
                    let lim = self.c(self.t.u64, 0xffff_ffff);
                    let co = self.op(Op::UGreaterThan, self.t.bool_, &[s2, lim])?;
                    (self.op(Op::UConvert, self.t.u32, &[s2])?, co)
                } else {
                    let bc = self.op(Op::IAdd, self.t.u64, &[b64, c64])?;
                    let co = self.op(Op::ULessThan, self.t.bool_, &[a64, bc])?;
                    let d = self.op(Op::ISub, self.t.u64, &[a64, bc])?;
                    (self.op(Op::UConvert, self.t.u32, &[d])?, co)
                };
                // VOP3 clamp saturates the result (the carry is unchanged).
                let r = if iclamp {
                    let sat = self.u(if n.starts_with("v_add") { u32::MAX } else { 0 });
                    self.sel(self.t.u32, co, sat, r)?
                } else {
                    r
                };
                self.wr_dst(i, 0, r, en)?;
                Ok(Some(co))
            }
            "v_mbcnt_lo_u32_b32" | "v_mbcnt_hi_u32_b32" => {
                let mask = s(self, 0)?;
                let acc = s(self, 1)?;
                let one = self.u(1);
                let below = self.bin(Op::ShiftLeftLogical, one, self.sid)?;
                let below = self.bin(Op::ISub, below, one)?;
                let all = self.u(u32::MAX);
                let zero = self.u(0);
                let m = match (n == "v_mbcnt_lo_u32_b32", self.h) {
                    (true, 0) => below,
                    (true, _) => all,
                    (false, 0) => zero,
                    (false, _) => below,
                };
                let x = self.bin(Op::BitwiseAnd, mask, m)?;
                let c = self.op(Op::BitCount, self.t.u32, &[x])?;
                wr!(self.bin(Op::IAdd, c, acc)?)
            }
            "v_writelane_b32" => {
                let v = s(self, 0)?;
                let l = s(self, 1)?;
                let m = self.u(if self.wave64 { 63 } else { 31 });
                let l = self.bin(Op::BitwiseAnd, l, m)?;
                let me = self.bin(Op::IEqual, self.lane, l)?;
                self.wr_dst(i, 0, v, me)?;
                Ok(None)
            }
            // Lane j of each 16-lane row reads lane sel[j] of the same row
            // (permlane16) or of the other row of its 32-lane half
            // (permlanex16); sel = nibble j of {S2, S1}. op_sel[0] = FI
            // (read inactive lanes), op_sel[1] = BOUND_CTRL (an inactive
            // source reads 0 instead of disabling the write).
            "v_permlanex16_b32" | "v_permlane16_b32" => {
                self.materialize_all_v()?;
                let Extra::Valu { op_sel, .. } = i.extra else {
                    return unsup(i, "permlane");
                };
                let Operand::Vreg { idx, .. } = i.src[0] else {
                    return unsup(i, "permlane src");
                };
                let s1 = s(self, 1)?;
                let s2 = s(self, 2)?;
                let (m7, m15, c4, c8, c16) =
                    (self.u(7), self.u(15), self.u(4), self.u(8), self.u(16));
                let r = self.bin(Op::BitwiseAnd, self.sid, m15)?;
                let lo8 = self.bin(Op::ULessThan, r, c8)?;
                let sel = self.sel(self.t.u32, lo8, s1, s2)?;
                let k = self.bin(Op::BitwiseAnd, r, m7)?;
                let sh = self.bin(Op::IMul, k, c4)?;
                let nib = self.bin(Op::ShiftRightLogical, sel, sh)?;
                let nib = self.bin(Op::BitwiseAnd, nib, m15)?;
                let row = self.bin(Op::BitwiseAnd, self.sid, c16)?;
                let other = if n == "v_permlanex16_b32" {
                    self.bin(Op::BitwiseXor, row, c16)?
                } else {
                    row
                };
                let src_lane = self.bin(Op::IAdd, other, nib)?;
                let v = self.rd_v(idx as u32)?;
                let x = self.shuffle(v, src_lane)?;
                let fi = op_sel & 1 != 0;
                let bc = op_sel & 2 != 0;
                let mut en2 = en;
                let mut x = x;
                if !fi {
                    let valid = self.src_lane_active(src_lane)?;
                    if bc {
                        let z = self.u(0);
                        x = self.sel(self.t.u32, valid, x, z)?;
                    } else {
                        en2 = self.bin(Op::LogicalAnd, en, valid)?;
                    }
                }
                self.wr_dst(i, 0, x, en2)?;
                Ok(None)
            }
            "v_swap_b32" => {
                let Operand::Vreg { idx: a, .. } = i.dst[0] else {
                    return unsup(i, "swap");
                };
                let Operand::Vreg { idx: b, .. } = i.src[0] else {
                    return unsup(i, "swap");
                };
                let va = self.rd_v(a as u32)?;
                let vb = self.rd_v(b as u32)?;
                self.wr_v_pred(a as u32, vb, en)?;
                self.wr_v_pred(b as u32, va, en)?;
                Ok(None)
            }
            "v_dot4c_i32_i8" | "v_dot4_i32_i8" => {
                let (a, b, c) = if n == "v_dot4c_i32_i8" {
                    let Operand::Vreg { idx, .. } = i.dst[0] else {
                        return unsup(i, "dot4c dst");
                    };
                    (s(self, 0)?, s(self, 1)?, self.rd_v(idx as u32)?)
                } else {
                    // Accumulator is a full 32-bit operand.
                    (self.p_src(i, 0)?, self.p_src(i, 1)?, s(self, 2)?)
                };
                let clamp = matches!(i.extra, Extra::Vop3p { clamp: true, .. });
                let mut sum = c;
                let mut sum64 = {
                    let ci = self.op(Op::Bitcast, self.t.i32, &[c])?;
                    let i64t = self.b.type_int(64, 1);
                    self.op(Op::SConvert, i64t, &[ci])?
                };
                let i64t = self.b.type_int(64, 1);
                for k in 0..4u32 {
                    let (o, w) = (self.u(8 * k), self.u(8));
                    let x = self.op(Op::BitFieldSExtract, self.t.u32, &[a, o, w])?;
                    let y = self.op(Op::BitFieldSExtract, self.t.u32, &[b, o, w])?;
                    let p = self.bin(Op::IMul, x, y)?;
                    sum = self.bin(Op::IAdd, sum, p)?;
                    let pi = self.op(Op::Bitcast, self.t.i32, &[p])?;
                    let p64 = self.op(Op::SConvert, i64t, &[pi])?;
                    sum64 = self.op(Op::IAdd, i64t, &[sum64, p64])?;
                }
                let r = if clamp {
                    let lo = self.b.constant_bit64(i64t, i32::MIN as i64 as u64);
                    let hi = self.b.constant_bit64(i64t, i32::MAX as u64);
                    let cl = self.ext(i64t, GLOp::SClamp, &[sum64, lo, hi])?;
                    let r = self.op(Op::SConvert, self.t.i32, &[cl])?;
                    self.bc_u(r)?
                } else {
                    sum
                };
                wr!(r)
            }
            "v_pk_mul_f16" | "v_pk_add_f16" | "v_pk_min_f16" | "v_pk_max_f16" | "v_pk_fma_f16"
            | "v_pk_fmac_f16" => {
                let nsrc = if n == "v_pk_fma_f16" { 3 } else { 2 };
                let mut halves = [vec![], vec![]];
                for k in 0..nsrc {
                    let x = if n == "v_pk_fmac_f16" {
                        s(self, k)?
                    } else {
                        self.p_src(i, k)?
                    };
                    for (hh, hv) in halves.iter_mut().enumerate() {
                        let mut v = self.h2f(x, hh == 1)?;
                        if let Extra::Vop3p { neg_lo, neg_hi, .. } = i.extra {
                            let neg = if hh == 0 { neg_lo } else { neg_hi } >> k & 1 != 0;
                            if neg {
                                v = self.op(Op::FNegate, self.t.f32, &[v])?;
                            }
                        }
                        hv.push(v);
                    }
                }
                if n == "v_pk_fmac_f16" {
                    let Operand::Vreg { idx, .. } = i.dst[0] else {
                        return unsup(i, "pk_fmac dst");
                    };
                    let d = self.rd_v(idx as u32)?;
                    for (hh, hv) in halves.iter_mut().enumerate() {
                        let v = self.h2f(d, hh == 1)?;
                        hv.push(v);
                    }
                }
                let clamp = matches!(i.extra, Extra::Vop3p { clamp: true, .. });
                let mut res = vec![];
                for hv in &halves {
                    let r = match n {
                        "v_pk_mul_f16" => self.bin(Op::FMul, hv[0], hv[1])?,
                        "v_pk_add_f16" => self.bin(Op::FAdd, hv[0], hv[1])?,
                        "v_pk_min_f16" => self.ext(self.t.f32, GLOp::NMin, &[hv[0], hv[1]])?,
                        "v_pk_max_f16" => self.ext(self.t.f32, GLOp::NMax, &[hv[0], hv[1]])?,
                        _ => self.ext(self.t.f32, GLOp::Fma, &[hv[0], hv[1], hv[2]])?,
                    };
                    // Round the f32 result to f16 (results are representable after PackHalf).
                    let r = if clamp {
                        let (z, o) = (self.fc(0.0), self.fc(1.0));
                        self.ext(self.t.f32, GLOp::NClamp, &[r, z, o])?
                    } else {
                        r
                    };
                    res.push(r);
                }
                let r = self.pack2h(res[0], res[1])?;
                wr!(r)
            }
            "v_pk_add_u16" | "v_pk_sub_u16" => {
                let a = self.p_src(i, 0)?;
                let b = self.p_src(i, 1)?;
                let clamp = matches!(i.extra, Extra::Vop3p { clamp: true, .. });
                let mut parts = vec![];
                for hh in 0..2u32 {
                    let (o, w) = (self.u(16 * hh), self.u(16));
                    let x = self.op(Op::BitFieldUExtract, self.t.u32, &[a, o, w])?;
                    let y = self.op(Op::BitFieldUExtract, self.t.u32, &[b, o, w])?;
                    let r = if n == "v_pk_add_u16" {
                        self.bin(Op::IAdd, x, y)?
                    } else {
                        self.bin(Op::ISub, x, y)?
                    };
                    let r = if clamp {
                        if n == "v_pk_add_u16" {
                            let m = self.u(0xffff);
                            self.ext(self.t.u32, GLOp::UMin, &[r, m])?
                        } else {
                            let lt = self.bin(Op::ULessThan, x, y)?;
                            let z = self.u(0);
                            self.sel(self.t.u32, lt, z, r)?
                        }
                    } else {
                        r
                    };
                    parts.push(r);
                }
                let c16 = self.u(16);
                let r = self.op(
                    Op::BitFieldInsert,
                    self.t.u32,
                    &[parts[0], parts[1], c16, c16],
                )?;
                wr!(r)
            }
            "v_fma_mix_f32" | "v_fma_mixlo_f16" | "v_fma_mixhi_f16" => {
                let Extra::Vop3p {
                    op_sel, op_sel_hi, ..
                } = i.extra
                else {
                    return unsup(i, "fma_mix");
                };
                let mut fs = vec![];
                for k in 0..3 {
                    let is16 = op_sel_hi >> k & 1 != 0;
                    let x = self.cval(&i.src[k].clone(), 0, is16)?;
                    let v = if is16 {
                        self.h2f(x, op_sel >> k & 1 != 0)?
                    } else {
                        self.bc_f(x)?
                    };
                    fs.push(self.fmods(v, i.mods[k])?);
                }
                let r = self.ext(self.t.f32, GLOp::Fma, &[fs[0], fs[1], fs[2]])?;
                let r = if matches!(i.extra, Extra::Vop3p { clamp: true, .. }) {
                    let (z, o) = (self.fc(0.0), self.fc(1.0));
                    self.ext(self.t.f32, GLOp::NClamp, &[r, z, o])?
                } else {
                    r
                };
                if n == "v_fma_mix_f32" {
                    wr!(self.bc_u(r)?)
                }
                let Operand::Vreg { idx, .. } = i.dst[0] else {
                    return unsup(i, "fma_mix dst");
                };
                let h = self.f2h(r)?;
                let old = self.rd_v(idx as u32)?;
                let (o, w) = (
                    self.u(if n == "v_fma_mixhi_f16" { 16 } else { 0 }),
                    self.u(16),
                );
                wr!(self.op(Op::BitFieldInsert, self.t.u32, &[old, h, o, w])?)
            }
            _ => unsup(i, "VALU"),
        }
    }

    /// VOP3P source `k` with op_sel/op_sel_hi half selection (inline
    /// constants are 16-bit values in the low half).
    fn p_src(&mut self, i: &Instruction, k: usize) -> R<Word> {
        let Extra::Vop3p {
            op_sel, op_sel_hi, ..
        } = i.extra
        else {
            return self.src(i, k, 0);
        };
        let f16 = i.name.ends_with("f16");
        let o = i.src[k];
        let x = match o {
            Operand::Int(v) => self.u(v as i32 as u32 & 0xffff),
            Operand::Float(_) if !f16 => {
                // Integer packed op with a float inline constant: f16 pattern.
                self.cval(&o, 0, true)?
            }
            _ => self.cval(&o, 0, f16)?,
        };
        let (c16, z) = (self.u(16), self.u(0));
        let lo_off = if op_sel >> k & 1 != 0 { c16 } else { z };
        let hi_off = if op_sel_hi >> k & 1 != 0 { c16 } else { z };
        let lo = self.op(Op::BitFieldUExtract, self.t.u32, &[x, lo_off, c16])?;
        let hi = self.op(Op::BitFieldUExtract, self.t.u32, &[x, hi_off, c16])?;
        self.op(Op::BitFieldInsert, self.t.u32, &[lo, hi, c16, c16])
    }

    /// AMD cube-map helpers (face id / s / t / 2*major axis).
    fn cube(&mut self, n: &str, x: Word, y: Word, z: Word) -> R<Word> {
        let f = self.t.f32;
        let (ax, ay, az) = (
            self.ext(f, GLOp::FAbs, &[x])?,
            self.ext(f, GLOp::FAbs, &[y])?,
            self.ext(f, GLOp::FAbs, &[z])?,
        );
        let b = self.t.bool_;
        let zge_x = self.op(Op::FOrdGreaterThanEqual, b, &[az, ax])?;
        let zge_y = self.op(Op::FOrdGreaterThanEqual, b, &[az, ay])?;
        let zmaj = self.bin(Op::LogicalAnd, zge_x, zge_y)?;
        let ymaj0 = self.op(Op::FOrdGreaterThanEqual, b, &[ay, ax])?;
        let nz = self.lnot(zmaj)?;
        let ymaj = self.bin(Op::LogicalAnd, nz, ymaj0)?;
        let zero = self.fc(0.0);
        let neg = |e: &mut Self, v: Word| e.op(Op::FNegate, f, &[v]);
        let lt0 = |e: &mut Self, v: Word| e.op(Op::FOrdLessThan, b, &[v, zero]);
        Ok(match n {
            "v_cubema_f32" => {
                let m = self.sel(f, ymaj, ay, ax)?;
                let m = self.sel(f, zmaj, az, m)?;
                let two = self.fc(2.0);
                self.bin(Op::FMul, m, two)?
            }
            "v_cubeid_f32" => {
                let (zn, yn, xn) = (lt0(self, z)?, lt0(self, y)?, lt0(self, x)?);
                let (c0, c1, c2, c3, c4, c5) = (
                    self.fc(0.0),
                    self.fc(1.0),
                    self.fc(2.0),
                    self.fc(3.0),
                    self.fc(4.0),
                    self.fc(5.0),
                );
                let fz = self.sel(f, zn, c5, c4)?;
                let fy = self.sel(f, yn, c3, c2)?;
                let fx = self.sel(f, xn, c1, c0)?;
                let r = self.sel(f, ymaj, fy, fx)?;
                self.sel(f, zmaj, fz, r)?
            }
            "v_cubesc_f32" => {
                let (zn, xn) = (lt0(self, z)?, lt0(self, x)?);
                let nzv = neg(self, z)?;
                let nxv = neg(self, x)?;
                let sz = self.sel(f, zn, nxv, x)?;
                let sx = self.sel(f, xn, z, nzv)?;
                let r = self.sel(f, ymaj, x, sx)?;
                self.sel(f, zmaj, sz, r)?
            }
            _ => {
                let yn = lt0(self, y)?;
                let nyv = neg(self, y)?;
                let nzv = neg(self, z)?;
                let ty = self.sel(f, yn, nzv, z)?;
                let r = self.sel(f, ymaj, ty, nyv)?;
                self.sel(f, zmaj, nyv, r)?
            }
        })
    }

    fn cvt_f2i(&mut self, a: Word, signed: bool) -> R<Word> {
        let nan = self.op(Op::IsNan, self.t.bool_, &[a])?;
        let t = self.ext(self.t.f32, GLOp::Trunc, &[a])?;
        let z = self.u(0);
        if signed {
            let (lo, hi) = (self.fc(-2147483648.0), self.fc(2147483520.0));
            let c = self.ext(self.t.f32, GLOp::NClamp, &[t, lo, hi])?;
            let i = self.op(Op::ConvertFToS, self.t.i32, &[c])?;
            let mut r = self.bc_u(i)?;
            let big = self.fc(2147483648.0);
            let ge = self.bin(Op::FOrdGreaterThanEqual, t, big)?;
            let max = self.u(i32::MAX as u32);
            r = self.sel(self.t.u32, ge, max, r)?;
            self.sel(self.t.u32, nan, z, r)
        } else {
            let (lo, hi) = (self.fc(0.0), self.fc(4294967040.0));
            let c = self.ext(self.t.f32, GLOp::NClamp, &[t, lo, hi])?;
            let mut r = self.op(Op::ConvertFToU, self.t.u32, &[c])?;
            let big = self.fc(4294967296.0);
            let ge = self.bin(Op::FOrdGreaterThanEqual, t, big)?;
            let max = self.u(u32::MAX);
            r = self.sel(self.t.u32, ge, max, r)?;
            self.sel(self.t.u32, nan, z, r)
        }
    }
}

fn is_f16_op(n: &str) -> bool {
    n.ends_with("_f16") && !n.starts_with("v_pk_")
}

/// f32 -> f16 bit pattern, round to nearest even (constants only).
pub(crate) fn f16_bits(x: f32) -> u16 {
    crate::interp::f32_to_f16(x)
}

/// Translates a front-end result to a SPIR-V compute module.
pub fn emit(fe: &Frontend, opts: EmitOptions) -> Result<Emitted, EmitError> {
    Ok(emit_impl(fe, opts, None, false)?.0)
}

/// Emits a VS/PS and the VSPV descriptor relocation records for its live root signature.
pub fn emit_vkd3d(
    fe: &Frontend,
    opts: EmitOptions,
    root: &crate::rts0::RootSignature,
    layout: Vkd3dLayout,
) -> Result<(Emitted, Vec<[u32; 6]>), EmitError> {
    emit_vkd3d_reflected(fe, opts, root, layout, &[])
}

pub(crate) fn emit_vkd3d_reflected(
    fe: &Frontend,
    opts: EmitOptions,
    root: &crate::rts0::RootSignature,
    layout: Vkd3dLayout,
    resources: &[crate::psv0::PsvResource],
) -> Result<(Emitted, Vec<[u32; 6]>), EmitError> {
    let lowering = vkd3d::Lowering::new(root, fe, layout)?.with_resources(resources);
    emit_impl(fe, opts, Some(lowering), false)
}

/// Uses the graphics ABI v1 push data and relocates only Vulkan descriptors.
pub(crate) fn emit_hybrid(
    fe: &Frontend,
    opts: EmitOptions,
) -> Result<(Emitted, Vec<[u32; 6]>), EmitError> {
    emit_impl(fe, opts, None, true)
}

fn emit_impl<'a>(
    fe: &'a Frontend,
    opts: EmitOptions,
    vkd3d: Option<vkd3d::Lowering<'a>>,
    hybrid: bool,
) -> Result<(Emitted, Vec<[u32; 6]>), EmitError> {
    let hw = &fe.accc.hw;
    let wave64 = !hw.wave32();
    let gfx_if = fe.graphics.clone();
    let graphics = gfx_if.is_some();
    let uses_va_map = uses_title_va_map(fe);
    let mesh = gfx_if
        .as_ref()
        .is_some_and(|g| g.stage == crate::translator::Stage::Mesh);
    // Multi-dimensional workgroups run as a 1-D Vulkan workgroup of the same
    // size: the hardware forms waves from the x-fastest linear thread index,
    // and v0/v1/v2 are recomputed from it (TIDIG_COMP_CNT).
    let dims = [
        hw.threads[0] as u32,
        hw.threads[1].max(1) as u32,
        hw.threads[2].max(1) as u32,
    ];
    let group_threads = dims[0] * dims[1] * dims[2];
    // Mesh: the hardware launches whole waves and a wave64 mesh program
    // enables all 64 lanes, so lanes past the declared group (e.g. 32-63 of
    // a 32-thread wave64 group) run and may export. The host group spans
    // whole console waves; exports stay bounded by the output counts.
    let group_threads = if mesh {
        group_threads.next_multiple_of(hw.wave_size())
    } else {
        group_threads
    };
    if !graphics && (hw.rsrc2.tidig_comp_cnt > 2 || group_threads > 1024) {
        return Err(EmitError::Unsupported {
            offset: 0,
            what: format!(
                "thread ids (TIDIG_COMP_CNT {}, group {dims:?})",
                hw.rsrc2.tidig_comp_cnt
            ),
        });
    }
    let wave = hw.wave_size();
    // A workgroup smaller than one wave is a single partial wave (one subgroup
    // with constant EXEC). A multi-wave workgroup whose thread count is not a
    // multiple of the wave size pads to whole waves and masks the final wave's
    // tail lanes out of EXEC at entry (`tid < group_threads`).
    let single_partial = !graphics && group_threads < wave;
    let multi_partial = !graphics && group_threads > wave && !group_threads.is_multiple_of(wave);
    let padded_threads = if multi_partial {
        group_threads.next_multiple_of(wave)
    } else {
        group_threads
    };
    if multi_partial && padded_threads / if wave64 { 2 } else { 1 } > 1024 {
        return Err(EmitError::Unsupported {
            offset: 0,
            what: format!("partial waves ({group_threads} threads)"),
        });
    }
    let mut b = Builder::new();
    b.set_version(1, 6);
    for c in [
        Capability::Shader,
        Capability::Int64,
        Capability::PhysicalStorageBufferAddresses,
        Capability::GroupNonUniform,
        Capability::GroupNonUniformBallot,
        Capability::GroupNonUniformShuffle,
        Capability::RuntimeDescriptorArray,
        Capability::StorageImageReadWithoutFormat,
        Capability::StorageImageWriteWithoutFormat,
        Capability::ImageQuery,
    ] {
        b.capability(c);
    }
    if opts.ftz32 {
        b.capability(Capability::DenormFlushToZero);
    }
    let glsl = b.ext_inst_import("GLSL.std.450");
    b.memory_model(
        AddressingModel::PhysicalStorageBuffer64,
        MemoryModel::GLSL450,
    );

    let void = b.type_void();
    let bool_ = b.type_bool();
    let u32t = b.type_int(32, 0);
    let i32t = b.type_int(32, 1);
    let f32t = b.type_float(32, None);
    let u64t = b.type_int(64, 0);
    let v2f32 = b.type_vector(f32t, 2);
    let v2u32 = b.type_vector(u32t, 2);
    let v3u32 = b.type_vector(u32t, 3);
    let v4f32 = b.type_vector(f32t, 4);
    let v4u32 = b.type_vector(u32t, 4);
    let img_sampled = b.type_image(f32t, Dim::Dim2D, 0, 0, 0, 1, ImageFormat::Unknown, None);
    let img_storage = b.type_image(f32t, Dim::Dim2D, 0, 0, 0, 2, ImageFormat::Unknown, None);
    let img_u32 = b.type_image(u32t, Dim::Dim2D, 0, 0, 0, 2, ImageFormat::R32ui, None);
    let sampler = b.type_sampler();
    let sampled_img = b.type_sampled_image(img_sampled);
    let t = Ty {
        bool_,
        u32: u32t,
        i32: i32t,
        f32: f32t,
        u64: u64t,
        v2f32,
        v2u32,
        v4f32,
        v4u32,
        ptr_fn_u32: b.type_pointer(None, StorageClass::Function, u32t),
        ptr_psb_u32: b.type_pointer(None, StorageClass::PhysicalStorageBuffer, u32t),
        ptr_wg_u32: b.type_pointer(None, StorageClass::Workgroup, u32t),
        ptr_pc_u32: b.type_pointer(None, StorageClass::PushConstant, u32t),
        ptr_pc_u64: b.type_pointer(None, StorageClass::PushConstant, u64t),
        ptr_in_u32: b.type_pointer(None, StorageClass::Input, u32t),
        ptr_in_v3u32: b.type_pointer(None, StorageClass::Input, v3u32),
        v3u32,
        img_sampled,
        img_storage,
        img_u32,
        sampler,
        sampled_img,
        ptr_img_u32_texel: b.type_pointer(None, StorageClass::Image, u32t),
    };

    // Compute and graphics use their respective push-constant layouts in abi.rs.
    let (pc_struct, m_user, m_window) = if let Some(layout) = &vkd3d {
        vkd3d::push_block(&mut b, u32t, layout)
    } else if graphics {
        let cn = b.constant_bit32(u32t, 2 * abi::GFX_MAX_USER_SGPRS as u32);
        let arr = b.type_array(u32t, cn);
        b.decorate(arr, Decoration::ArrayStride, [SOp::LiteralBit32(4)]);
        let st = if hybrid {
            let st = if opts.addr_check {
                let st = b.type_struct([u64t, u64t, arr, u32t, u32t, u64t]);
                b.member_decorate(
                    st,
                    5,
                    Decoration::Offset,
                    [SOp::LiteralBit32(abi::GFX_PC_ADDR_CHECK)],
                );
                st
            } else {
                b.type_struct([u64t, u64t, arr, u32t, u32t])
            };
            for (member, offset) in [(3, abi::GFX_PC_SIZE), (4, abi::GFX_PC_SIZE + 4)] {
                b.member_decorate(st, member, Decoration::Offset, [SOp::LiteralBit32(offset)]);
            }
            st
        } else {
            b.type_struct([u64t, u64t, arr])
        };
        for (m, off) in [
            (0, abi::GFX_PC_TABLE_WINDOW),
            (1, abi::GFX_PC_VA_MAP),
            (2, abi::GFX_PC_USER),
        ] {
            b.member_decorate(st, m, Decoration::Offset, [SOp::LiteralBit32(off)]);
        }
        (st, 2u32, 0u32)
    } else {
        let c16 = b.constant_bit32(u32t, abi::MAX_USER_SGPRS as u32);
        let arr16 = b.type_array(u32t, c16);
        b.decorate(arr16, Decoration::ArrayStride, [SOp::LiteralBit32(4)]);
        let c8 = b.constant_bit32(u32t, abi::ROOT_SIZE_SLOTS as u32);
        let arr8 = b.type_array(u32t, c8);
        b.decorate(arr8, Decoration::ArrayStride, [SOp::LiteralBit32(4)]);
        let c3 = b.constant_bit32(u32t, 3);
        let arr3 = b.type_array(u32t, c3);
        b.decorate(arr3, Decoration::ArrayStride, [SOp::LiteralBit32(4)]);
        let st = b.type_struct([arr16, u64t, u64t, u64t, u32t, u32t, arr8, arr3, u64t]);
        for (m, off) in [
            (0, abi::PC_USER_SGPRS),
            (1, abi::PC_TABLE_WINDOW),
            (2, abi::PC_DIAG),
            (3, abi::PC_SAMPLER_WINDOW),
            (4, abi::PC_SAMPLER_BYTES),
            (5, abi::PC_TABLE_BYTES),
            (6, abi::PC_ROOT_SIZES),
            (7, abi::PC_THREAD_LIMIT),
            (8, abi::PC_VA_MAP),
        ] {
            b.member_decorate(st, m, Decoration::Offset, [SOp::LiteralBit32(off)]);
        }
        (st, 0u32, 1u32)
    };
    b.decorate(pc_struct, Decoration::Block, []);
    let _ = (t.ptr_in_v3u32, t.v3u32);
    let pc_ptr = b.type_pointer(None, StorageClass::PushConstant, pc_struct);
    let pcv = b.variable(pc_ptr, None, StorageClass::PushConstant, None);

    // LDS (compute only; graphics stages have no workgroup memory).
    let lds_bytes = hw.rsrc2.lds_bytes();
    let lds_dwords = (lds_bytes / 4).max(1);
    let lds = if graphics && !mesh {
        0
    } else {
        let cl = b.constant_bit32(u32t, lds_dwords);
        let lds_arr = b.type_array(u32t, cl);
        let lds_ptr = b.type_pointer(None, StorageClass::Workgroup, lds_arr);
        b.variable(lds_ptr, None, StorageClass::Workgroup, None)
    };

    // Bindless arrays.
    let mut imgs = [0; 3];
    let mut samplers_var = 0;
    if vkd3d.is_none() && !hybrid {
        for (k, (ty, binding)) in [
            (img_sampled, abi::BINDING_SAMPLED),
            (img_storage, abi::BINDING_STORAGE),
            (img_u32, abi::BINDING_STORAGE_U32),
        ]
        .into_iter()
        .enumerate()
        {
            let ra = b.type_runtime_array(ty);
            let p = b.type_pointer(None, StorageClass::UniformConstant, ra);
            let v = b.variable(p, None, StorageClass::UniformConstant, None);
            b.decorate(v, Decoration::DescriptorSet, [SOp::LiteralBit32(abi::SET)]);
            b.decorate(v, Decoration::Binding, [SOp::LiteralBit32(binding)]);
            if ty != img_sampled {
                b.decorate(v, Decoration::Coherent, []);
            }
            imgs[k] = v;
        }
        let ra = b.type_runtime_array(sampler);
        let p = b.type_pointer(None, StorageClass::UniformConstant, ra);
        samplers_var = b.variable(p, None, StorageClass::UniformConstant, None);
        let (sset, sbind) = if graphics {
            let ps = gfx_if
                .as_ref()
                .is_some_and(|g| g.stage == crate::translator::Stage::Pixel);
            (
                abi::GFX_SAMPLER_SET,
                if ps {
                    abi::GFX_SAMPLER_BINDING_PS
                } else {
                    abi::GFX_SAMPLER_BINDING
                },
            )
        } else {
            (abi::SAMPLER_SET, abi::COMPUTE_SAMPLER_BINDING)
        };
        b.decorate(
            samplers_var,
            Decoration::DescriptorSet,
            [SOp::LiteralBit32(sset)],
        );
        b.decorate(
            samplers_var,
            Decoration::Binding,
            [SOp::LiteralBit32(sbind)],
        );
    }

    // Built-ins.
    let mk_in = |b: &mut Builder, ty: Word, bi: BuiltIn| {
        let v = b.variable(ty, None, StorageClass::Input, None);
        b.decorate(v, Decoration::BuiltIn, [SOp::BuiltIn(bi)]);
        v
    };
    let bi_sid = mk_in(&mut b, t.ptr_in_u32, BuiltIn::SubgroupLocalInvocationId);
    if gfx_if
        .as_ref()
        .is_some_and(|g| g.stage == crate::translator::Stage::Pixel)
    {
        // Integer fragment inputs (built-ins included) must be Flat.
        b.decorate(bi_sid, Decoration::Flat, []);
    }
    let (bi_sgid, bi_wg) = if graphics && !mesh {
        (0, 0)
    } else {
        (
            mk_in(&mut b, t.ptr_in_u32, BuiltIn::SubgroupId),
            mk_in(&mut b, t.ptr_in_v3u32, BuiltIn::WorkgroupId),
        )
    };
    // Mesh: the dispatch size scales the dispatch-loop bound.
    let bi_nwg = if mesh {
        mk_in(&mut b, t.ptr_in_v3u32, BuiltIn::NumWorkgroups)
    } else {
        0
    };

    let fnty = b.type_function(void, []);
    let (va_table, va_debug) = if uses_va_map {
        let p = b.type_pointer(None, StorageClass::Private, u64t);
        (
            b.variable(p, None, StorageClass::Private, None),
            b.variable(p, None, StorageClass::Private, None),
        )
    } else {
        (0, 0)
    };
    let fid = b
        .begin_function(void, None, FunctionControl::NONE, fnty)
        .map_err(berr)?;
    b.begin_block(None).map_err(berr)?;

    // Register variables.
    let mut max_v = max_vgpr(&fe.insts).max(1);
    if !graphics {
        max_v = max_v.max(hw.rsrc2.tidig_comp_cnt as usize + 1);
    }
    if let Some(g) = &gfx_if {
        if let Some(vs) = &g.vs {
            max_v = max_v.max(4);
            for f in &vs.fetch {
                max_v = max_v.max(f.vgpr as usize + f.ncomp as usize);
            }
        }
        if let Some(ps) = &g.ps {
            max_v = max_v.max(gfx::ps_vgpr_count(ps.input_ena) as usize);
        }
        if mesh {
            max_v = max_v.max(6); // v5 = group id * lanes
        }
    }
    let s: Vec<Word> = (0..128)
        .map(|_| b.variable(t.ptr_fn_u32, None, StorageClass::Function, None))
        .collect();
    let scc = b.variable(t.ptr_fn_u32, None, StorageClass::Function, None);
    let halves = if wave64 && (!graphics || mesh) { 2 } else { 1 };
    let mut v: [Vec<Word>; 2] = [vec![], vec![]];
    for hv in v.iter_mut().take(halves) {
        *hv = (0..max_v)
            .map(|_| b.variable(t.ptr_fn_u32, None, StorageClass::Function, None))
            .collect();
    }
    let pcvar = b.variable(t.ptr_fn_u32, None, StorageClass::Function, None);
    // Dispatch loops count their iterations; see the loop exit.
    let trips = Some(b.variable(t.ptr_fn_u32, None, StorageClass::Function, None));

    let mut uses: HashMap<usize, Vec<ResourceUse>> = HashMap::new();
    for u in &fe.resources.uses {
        uses.entry(u.inst).or_default().push(u.clone());
    }
    let window_fetch: HashSet<usize> = fe.resources.fetches.iter().map(|f| f.inst).collect();
    // Compute (ABI 4): S# fetched from sampler tables / the bindless sampler
    // heap come from the sampler window, not the resource table window.
    let sampler_fetch: HashSet<usize> = if graphics || vkd3d.is_some() || hybrid {
        HashSet::new()
    } else {
        let tables = fe
            .resources
            .sampler_tables()
            .map_err(|sgpr| EmitError::Unsupported {
                offset: 0,
                what: format!("descriptor table s{sgpr} holds both samplers and resources"),
            })?;
        // The host fills a sampler-table SGPR with a sampler-window offset:
        // no resource binding may share it.
        if let Some(b) = fe
            .accc
            .bindings
            .hw()
            .find(|b| tables.contains(&b.user_sgpr) && !matches!(b.kind, 0x301 | 0x401))
        {
            return Err(EmitError::Unsupported {
                offset: 0,
                what: format!(
                    "sampler table s{} also bound as kind {:#x}",
                    b.user_sgpr, b.kind
                ),
            });
        }
        fe.resources
            .fetches
            .iter()
            .filter(|f| tables.contains(&f.user_sgpr))
            .map(|f| f.inst)
            .collect()
    };
    // Mesh: an `s_barrier` between `s_cbranch_execz` and its target runs only
    // in the waves with live lanes there (e.g. wave 0 around GS_ALLOC_REQ).
    // A Vulkan workgroup barrier must be reached by every invocation, so
    // those are dropped; whole-group barriers stay.
    // Mesh: every other `s_barrier` must be a phase boundary (uniform control
    // flow). A residual one would run inside a dispatch loop, where a wave
    // that skips it (e.g. one with no vertices or primitives) leaves the
    // others waiting: a GPU hang on NVIDIA. Such a program fails translation
    // (reported as unsupported) rather than risk the device. No title mesh
    // program has one (`examples/mesh_audit.rs`).
    let (skip_barriers, mesh_phases) = if mesh {
        let (skip, phases, residual) = mesh_plan(&fe.cfg, &fe.insts);
        if let Some(&offset) = residual.first() {
            return Err(EmitError::Unsupported {
                offset,
                what: format!(
                    "mesh s_barrier outside workgroup-uniform control flow ({} of them)",
                    residual.len()
                ),
            });
        }
        (skip, phases)
    } else {
        (HashSet::new(), vec![])
    };

    // Programs that take their PC read constant tables embedded in their
    // code (`s_getpc_b64; s_add_u32; s_addc_u32` -> s_load / buffer loads):
    // the module carries the code image as a Private array that loads in
    // [CODE_VA_BASE, +len) read instead of memory.
    let code_table = if fe.insts.iter().any(|i| i.name == "s_getpc_b64") {
        let floor = code_table_floor(fe);
        let bytes = &fe.accc.code_section[floor as usize..];
        let mut cache: HashMap<u32, Word> = HashMap::new();
        let words: Vec<Word> = bytes
            .as_chunks::<4>()
            .0
            .iter()
            .map(|c| {
                let w = u32::from_le_bytes(*c);
                *cache.entry(w).or_insert_with(|| b.constant_bit32(t.u32, w))
            })
            .collect();
        let words = if words.is_empty() {
            vec![b.constant_bit32(t.u32, 0)]
        } else {
            words
        };
        // One OpConstantComposite holds at most 65,535 words: chunk the image.
        let elem = b.type_pointer(None, StorageClass::Private, t.u32);
        let mut vars = vec![];
        for chunk in words.chunks(CODE_CHUNK_WORDS) {
            let len = b.constant_bit32(t.u32, chunk.len() as u32);
            let arr = b.type_array(t.u32, len);
            let init = b.constant_composite(arr, chunk.iter().copied());
            let ptr = b.type_pointer(None, StorageClass::Private, arr);
            // Module scope (the builder is inside the function here).
            let var = b.id();
            b.module_mut().types_global_values.push(SInst::new(
                Op::Variable,
                Some(ptr),
                Some(var),
                vec![SOp::StorageClass(StorageClass::Private), SOp::IdRef(init)],
            ));
            vars.push(var);
        }
        let len = 4 * (fe.accc.code_section.len() as u64 / 4);
        Some((vars, elem, len, floor))
    } else {
        None
    };
    let fmt_table =
        if fe.insts.iter().any(|i| {
            abi::MubufShape::of(i.name).is_some_and(|s| s.format == abi::MubufFormat::Vsharp)
        }) {
            let words: Vec<Word> = (0..128u8)
                .map(|f| b.constant_bit32(t.u32, abi::buf_format_word(f)))
                .collect();
            let len = b.constant_bit32(t.u32, 128);
            let arr = b.type_array(t.u32, len);
            let init = b.constant_composite(arr, words);
            let ptr = b.type_pointer(None, StorageClass::Private, arr);
            let elem = b.type_pointer(None, StorageClass::Private, t.u32);
            let var = b.id();
            b.module_mut().types_global_values.push(SInst::new(
                Op::Variable,
                Some(ptr),
                Some(var),
                vec![SOp::StorageClass(StorageClass::Private), SOp::IdRef(init)],
            ));
            Some((var, elem))
        } else {
            None
        };
    let (ac_tbl_var, ac_off_var) = if opts.addr_check && vkd3d.is_none() {
        let p_u64 = b.type_pointer(None, StorageClass::Private, u64t);
        let p_u32 = b.type_pointer(None, StorageClass::Private, u32t);
        let v_tbl = b.id();
        let v_off = b.id();
        b.module_mut().types_global_values.push(SInst::new(
            Op::Variable,
            Some(p_u64),
            Some(v_tbl),
            vec![SOp::StorageClass(StorageClass::Private)],
        ));
        b.module_mut().types_global_values.push(SInst::new(
            Op::Variable,
            Some(p_u32),
            Some(v_off),
            vec![SOp::StorageClass(StorageClass::Private)],
        ));
        (v_tbl, v_off)
    } else {
        (0, 0)
    };
    let mut reg_map = HashMap::with_capacity(s.len() + 1 + v[0].len() + v[1].len());
    for (i, &w) in s.iter().enumerate() {
        reg_map.insert(w, RegSlot::S(i));
    }
    reg_map.insert(scc, RegSlot::Scc);
    for (h, vh) in v.iter().enumerate() {
        for (i, &w) in vh.iter().enumerate() {
            reg_map.insert(w, RegSlot::V(h, i));
        }
    }
    let s_len = s.len();
    let v0_len = v[0].len();
    let v1_len = v[1].len();
    let mut e = E {
        b,
        fe,
        wave64,
        t,
        glsl,
        consts: HashMap::new(),
        s,
        scc,
        v,
        pc: pcvar,
        pc_block: 0,
        trip_var: 0,
        trip_lim: 0,
        diag_da: 0,
        lds,
        lds_limit: lds_bytes,
        imgs,
        samplers_var,
        sid: 0,
        lane: 0,
        h: 0,
        user: vec![],
        window: 0,
        uses,
        window_fetch,
        sampler_fetch,
        samplers: vec![],
        cur: 0,
        cur_label: 0,
        active_cache: [None, None],
        exec_gen: 0,
        lane_hi: 0,
        halves,
        narrow: wave64 && graphics && !mesh,
        opts,
        gfx: None,
        img_vars: HashMap::new(),
        dim_imgs: HashMap::new(),
        sampler_heap_var: 0,
        vkd3d,
        root_pc: pcv,
        hybrid,
        hybrid_samplers: vec![],
        sampler_window: 0,
        mirror_bytes: [0; 2],
        table_bytes: None,
        root_sizes: [0; abi::ROOT_SIZE_SLOTS],
        relocations: vec![],
        vkd3d_buffers: HashMap::new(),
        mesh_sgid: 0,
        mesh_wg: 0,
        skip_barriers,
        phase_start: None,
        phase_end: None,
        code_pc0: fe.accc.program_start as u32,
        code_table,
        fmt_table,
        mb_fn: [None; 2],
        va_table,
        va_debug,
        va_fn: None,
        title_accesses: if uses_va_map {
            va_map::title_accesses(fe)
        } else {
            HashSet::new()
        },
        psb_ld_fn: None,
        psb_st_fn: None,
        vs_range_fn: None,
        in_vs_range_helper: false,
        reg_map,
        reg_cache_on: false,
        s_val: vec![None; s_len],
        s_dirty: vec![false; s_len],
        scc_val: None,
        scc_dirty: false,
        v_cur: [vec![None; v0_len], vec![None; v1_len]],
        v_orig: [vec![None; v0_len], vec![None; v1_len]],
        v_pred: [vec![false; v0_len], vec![false; v1_len]],
        v_dirty: [vec![false; v0_len], vec![false; v1_len]],
        v_pred_en: [None, None],
        bc_u2f: HashMap::new(),
        bc_f2u: HashMap::new(),
        u32_consts: HashMap::new(),
        f32_consts: HashMap::new(),
        ac_tbl_var,
        ac_off_var,
        ac_fn: None,
        in_mb_helper: false,
        shader_id: abi::code_id(fe.accc.code_section),
    };

    // Entry: load built-ins / push constants, initialise registers.
    let sid = e.b.load(u32t, None, bi_sid, None, vec![]).map_err(berr)?;
    let (sgid, wg) = if graphics && !mesh {
        (0, 0)
    } else {
        (
            e.b.load(u32t, None, bi_sgid, None, vec![]).map_err(berr)?,
            e.b.load(v3u32, None, bi_wg, None, vec![]).map_err(berr)?,
        )
    };
    e.sid = sid;
    e.lane = sid;
    if e.wave64 {
        let c = e.u(32);
        e.lane_hi = e.bin(Op::IAdd, sid, c)?;
    }
    let zero = e.u(0);
    for k in 0..128 {
        e.st(e.s[k], zero)?;
    }
    e.st(e.scc, zero)?;
    for h in 0..halves {
        for k in 0..max_v {
            e.st(e.v[h][k], zero)?;
        }
    }
    let pc_u32 = e.t.ptr_pc_u32;
    let cu = e.u(m_user);
    let (nuser, ubase) = match &gfx_if {
        None => (abi::MAX_USER_SGPRS, 0),
        Some(g) => (
            abi::GFX_MAX_USER_SGPRS,
            if g.stage == crate::translator::Stage::Pixel {
                abi::GFX_PS_USER_BASE
            } else {
                0
            },
        ),
    };
    // Mesh user data starts at s8 (merged-shader layout): push-constant user
    // word k is s(8 + k); `e.user` stays indexed by register.
    let reg_base = if mesh {
        crate::translator::MESH_USER_SGPR_BASE as usize
    } else {
        0
    };
    if hw.rsrc2.user_sgpr as usize > nuser + reg_base {
        return Err(EmitError::Unsupported {
            offset: 0,
            what: format!(
                "{} user SGPRs (ABI maximum {nuser})",
                hw.rsrc2.user_sgpr as usize - reg_base
            ),
        });
    }
    for _ in 0..reg_base {
        e.user.push(zero);
    }
    for k in 0..nuser {
        let val = if e.vkd3d.is_some() {
            e.vkd3d_user_word(k)?
        } else {
            let ck = e.u((ubase + k) as u32);
            let p =
                e.b.access_chain(pc_u32, None, pcv, [cu, ck])
                    .map_err(berr)?;
            e.b.load(u32t, None, p, None, vec![]).map_err(berr)?
        };
        e.user.push(val);
        if k + reg_base < hw.rsrc2.user_sgpr as usize {
            e.st(e.s[k + reg_base], val)?;
        }
    }
    if uses_va_map {
        e.va_map_init(pcv)?;
    }
    let mut diag_addr: Option<Word> = None;
    let mut thread_limit: Option<[Word; 3]> = None;
    if e.vkd3d.is_none() {
        let c1 = e.u(m_window);
        let pw =
            e.b.access_chain(e.t.ptr_pc_u64, None, pcv, [c1])
                .map_err(berr)?;
        e.window = e.b.load(u64t, None, pw, None, vec![]).map_err(berr)?;
        if !graphics && !hybrid {
            // abi::PC_DIAG: loop diagnostic record address (0 = off).
            let m2 = e.u(2);
            let pd =
                e.b.access_chain(e.t.ptr_pc_u64, None, pcv, [m2])
                    .map_err(berr)?;
            diag_addr = Some(e.b.load(u64t, None, pd, None, vec![]).map_err(berr)?);
        }
        if !graphics && !hybrid && !e.window_fetch.is_empty() {
            let m5 = e.u(5);
            let pb = e.b.access_chain(pc_u32, None, pcv, [m5]).map_err(berr)?;
            e.table_bytes = Some(e.b.load(u32t, None, pb, None, vec![]).map_err(berr)?);
        }
        if !graphics && !hybrid {
            let need_root_sizes = fe
                .resources
                .root_bounds
                .values()
                .any(|rb| rb.source == crate::resources::RootSizeSource::RootSizeSlot);
            if need_root_sizes {
                let m6 = e.u(6);
                for slot in 0..abi::ROOT_SIZE_SLOTS {
                    let cs = e.u(slot as u32);
                    let p =
                        e.b.access_chain(pc_u32, None, pcv, [m6, cs])
                            .map_err(berr)?;
                    e.root_sizes[slot] = e.b.load(u32t, None, p, None, vec![]).map_err(berr)?;
                }
            }
            // abi::PC_THREAD_LIMIT (ABI 10): thread-count dispatch bounds.
            let m7 = e.u(7);
            let mut lim = [0; 3];
            for (d, l) in lim.iter_mut().enumerate() {
                let cd = e.u(d as u32);
                let p =
                    e.b.access_chain(pc_u32, None, pcv, [m7, cd])
                        .map_err(berr)?;
                *l = e.b.load(u32t, None, p, None, vec![]).map_err(berr)?;
            }
            thread_limit = Some(lim);
        }
    }
    if !e.sampler_fetch.is_empty() {
        let (m3, m4) = (e.u(3), e.u(4));
        let pw =
            e.b.access_chain(e.t.ptr_pc_u64, None, pcv, [m3])
                .map_err(berr)?;
        e.sampler_window = e.b.load(u64t, None, pw, None, vec![]).map_err(berr)?;
        let pb = e.b.access_chain(pc_u32, None, pcv, [m4]).map_err(berr)?;
        e.mirror_bytes[1] = e.b.load(u32t, None, pb, None, vec![]).map_err(berr)?;
    }
    if hybrid {
        let member = e.u(1);
        let pw =
            e.b.access_chain(e.t.ptr_pc_u64, None, pcv, [member])
                .map_err(berr)?;
        e.sampler_window = e.b.load(u64t, None, pw, None, vec![]).map_err(berr)?;
        for i in 0..2 {
            let member = e.u(3 + i as u32);
            let ptr =
                e.b.access_chain(pc_u32, None, pcv, [member])
                    .map_err(berr)?;
            e.mirror_bytes[i] = e.b.load(u32t, None, ptr, None, vec![]).map_err(berr)?;
        }
    }
    if e.ac_tbl_var != 0 {
        let z64 = e.c(u64t, 0);
        let z32 = e.u(0);
        e.b.store(e.ac_tbl_var, z64, None, vec![]).map_err(berr)?;
        e.st(e.ac_off_var, z32)?;
        if hybrid && graphics {
            let m5 = e.u(5);
            let p =
                e.b.access_chain(e.t.ptr_pc_u64, None, pcv, [m5])
                    .map_err(berr)?;
            let v = e.b.load(u64t, None, p, None, vec![]).map_err(berr)?;
            e.b.store(e.ac_tbl_var, v, None, vec![]).map_err(berr)?;
        } else if let Some(da) = diag_addr {
            let on = e.bin(Op::INotEqual, da, z64)?;
            e.if_then(on, |e| {
                let off0 = e.u(4 * abi::DIAG_ADDR_CHECK_DWORD);
                let off1 = e.u(4 * (abi::DIAG_ADDR_CHECK_DWORD + 1));
                let a0 = e.add64(da, off0)?;
                let a1 = e.add64(da, off1)?;
                let lo = e.psb_load_unchecked(a0)?;
                let hi = e.psb_load_unchecked(a1)?;
                let v = e.u64_of(lo, hi)?;
                e.b.store(e.ac_tbl_var, v, None, vec![]).map_err(berr)
            })?;
        }
    }
    for (axis, sg) in hw.rsrc2.system_sgprs().tgid.iter().enumerate() {
        if graphics {
            break;
        }
        if let Some(sg) = sg {
            let x =
                e.b.composite_extract(u32t, None, wg, [axis as u32])
                    .map_err(berr)?;
            e.st(e.s[*sg as usize], x)?;
        }
    }
    let mut dead_wave: Option<Word> = None;
    if let Some(g) = &gfx_if
        && mesh
    {
        // Whole waves: every lane of both halves is present.
        let all = e.u(u32::MAX);
        e.st(e.s[sreg::EXEC_LO as usize], all)?;
        if wave64 {
            e.st(e.s[sreg::EXEC_HI as usize], all)?;
        }
        e.mesh_sgid = sgid;
        e.mesh_wg = wg;
        e.gfx_setup(g)?;
    } else if let Some(g) = &gfx_if {
        // EXEC = the invocations present in the subgroup.
        let t_ = e.bool_c(true);
        let all = e.ballot(t_)?;
        e.st(e.s[sreg::EXEC_LO as usize], all)?;
        e.gfx_setup(g)?;
    } else {
        // EXEC = all lanes (a partial wave: the present ones); v0 = thread
        // id within the workgroup.
        let wsz = e.u(wave);
        let wbase = e.bin(Op::IMul, sgid, wsz)?;
        if multi_partial {
            let gt = e.u(group_threads);
            let tid0 = e.bin(Op::IAdd, wbase, sid)?;
            let in0 = e.bin(Op::ULessThan, tid0, gt)?;
            let lo = e.ballot(in0)?;
            e.st(e.s[sreg::EXEC_LO as usize], lo)?;
            if wave64 {
                let tid1 = e.bin(Op::IAdd, wbase, e.lane_hi)?;
                let in1 = e.bin(Op::ULessThan, tid1, gt)?;
                let hi = e.ballot(in1)?;
                e.st(e.s[sreg::EXEC_HI as usize], hi)?;
            }
        } else {
            let lanes = |n: u32| if n >= 32 { u32::MAX } else { (1u32 << n) - 1 };
            let (lo, hi) = if single_partial {
                (
                    lanes(group_threads),
                    lanes(group_threads.saturating_sub(32)),
                )
            } else {
                (u32::MAX, u32::MAX)
            };
            let lo = e.u(lo);
            e.st(e.s[sreg::EXEC_LO as usize], lo)?;
            if wave64 {
                let hi = e.u(hi);
                e.st(e.s[sreg::EXEC_HI as usize], hi)?;
            }
        }
        for h in 0..halves {
            let off = e.u(32 * h as u32);
            let l = e.bin(Op::IAdd, sid, off)?;
            let tid = e.bin(Op::IAdd, wbase, l)?;
            if hw.rsrc2.tidig_comp_cnt == 0 && dims[1] * dims[2] == 1 {
                e.st(e.v[h][0], tid)?;
                continue;
            }
            let (cx, cy) = (e.u(dims[0]), e.u(dims[1]));
            let x = e.bin(Op::UMod, tid, cx)?;
            e.st(e.v[h][0], x)?;
            let row = e.bin(Op::UDiv, tid, cx)?;
            if hw.rsrc2.tidig_comp_cnt >= 1 {
                let y = e.bin(Op::UMod, row, cy)?;
                e.st(e.v[h][1], y)?;
            }
            if hw.rsrc2.tidig_comp_cnt >= 2 {
                let z = e.bin(Op::UDiv, row, cy)?;
                e.st(e.v[h][2], z)?;
            }
        }
        if let Some(lim) = thread_limit {
            dead_wave = Some(e.mask_thread_limit(lim, wg, wbase, dims)?);
        }
    }
    let c0u = e.u(0);
    e.st(e.pc, c0u)?;
    if let Some(dead) = dead_wave {
        // A wave whose lanes are all past the limit is never launched by
        // the console: it starts exited (barriers see it as exited).
        let ex = e.u(EXIT);
        let start = e.sel(e.t.u32, dead, ex, c0u)?;
        e.st(e.pc, start)?;
    }
    let mut trip_limit = 0;
    if let Some(t) = trips.filter(|_| bi_nwg == 0) {
        e.st(t, c0u)?;
        trip_limit = e.u(if let Some(interface) = &gfx_if {
            gfx_trip_override(interface.stage).unwrap_or(GFX_TRIP_MAX)
        } else {
            CS_TRIP_OVERRIDE.with(|c| c.get()).unwrap_or(CS_TRIP_MAX)
        } as u32);
    } else if let Some(t) = trips {
        e.st(t, c0u)?;
        // MESH_TRIP_BUDGET / (groups in the dispatch), clamped (u64: the
        // group count can exceed 32 bits).
        let n = e.b.load(v3u32, None, bi_nwg, None, vec![]).map_err(berr)?;
        let u64t = e.t.u64;
        let mut groups = e.c(u64t, 1);
        for axis in 0..3 {
            let x = e.b.composite_extract(u32t, None, n, [axis]).map_err(berr)?;
            let x = e.op(Op::UConvert, u64t, &[x])?;
            groups = e.op(Op::IMul, u64t, &[groups, x])?;
        }
        let one = e.c(u64t, 1);
        let groups = e.ext(u64t, GLOp::UMax, &[groups, one])?;
        let (budget, lo, hi) = MESH_TRIP_OVERRIDE.with(|c| c.get()).unwrap_or((
            MESH_TRIP_BUDGET,
            MESH_TRIP_MIN,
            MESH_TRIP_MAX,
        ));
        let budget = e.c(u64t, budget);
        let share = e.op(Op::UDiv, u64t, &[budget, groups])?;
        let (lo, hi) = (e.c(u64t, lo), e.c(u64t, hi));
        let share = e.ext(u64t, GLOp::UClamp, &[share, lo, hi])?;
        trip_limit = e.op(Op::UConvert, u32t, &[share])?;
    }

    // Dispatch loops. A workgroup barrier that every path reaches exactly
    // once (`phase_barriers`) ends a phase: each invocation leaves the phase's
    // dispatch loop there, and the barrier runs between the loops, in
    // workgroup-uniform control flow as SPIR-V requires. Inside a loop the
    // console waves would reach it on different iterations (e.g. only wave 0
    // runs the GS_ALLOC_REQ blocks before it), which hangs NVIDIA GPUs.
    // Mesh only: compute barriers inside the dispatch loop are verified on
    // GPUs (tests/gpu.rs), and splitting one large FidelityFX compute program
    // there (pass5) changed its GPU results; that is still unexplained.
    if let Some(t) = trips {
        e.trip_var = t;
        e.trip_lim = trip_limit;
    }
    if let Some(da) = diag_addr {
        e.diag_da = da;
    }
    let phases = mesh_phases;
    for p in 0..=phases.len() {
        e.phase_start = p.checked_sub(1).map(|q| phases[q]);
        e.phase_end = phases.get(p).copied();
        let reach = phase_blocks(
            &e.fe.cfg,
            e.phase_start.map_or(0, |s| s.0),
            e.phase_end.map(|s| s.0),
        );
        let (header, body, cont, merge, sw_merge) =
            (e.label(), e.label(), e.label(), e.label(), e.label());
        e.b.branch(header).map_err(berr)?;
        e.block(header)?;
        e.b.loop_merge(merge, cont, LoopControl::NONE, vec![])
            .map_err(berr)?;
        e.b.branch(body).map_err(berr)?;
        e.block(body)?;
        if trips.is_some() && diag_addr.is_some() {
            let pcv_ = e.ld(e.pc)?;
            e.loop_diag(pcv_)?;
        }
        let pcv_now = e.ld(e.pc)?;
        // Cases cover planned regions (spirv_plan) unless the program has
        // mesh barrier phases (then, or if planning fails: one case per block).
        let planned = if phases.is_empty() {
            let pixel = e
                .gfx
                .as_ref()
                .is_some_and(|g| g.stage == crate::translator::Stage::Pixel);
            let structured_loops = !gfx_if.as_ref().is_some_and(|g| flat_vertex_loops(g.stage));
            plan::Planner::new(&e.fe.cfg, 0, &reach, structured_loops)
                .top_level_joins(!pixel)
                .cases()
        } else {
            None
        };
        let labels: Vec<(usize, Word)> = match &planned {
            Some(cases) => cases.iter().map(|(k, _)| (*k, e.label())).collect(),
            None => reach.iter().map(|&k| (k, e.label())).collect(),
        };
        e.b.selection_merge(sw_merge, SelectionControl::NONE)
            .map_err(berr)?;
        e.b.switch(
            pcv_now,
            sw_merge,
            labels
                .iter()
                .map(|&(k, l)| (SOp::LiteralBit32(k as u32), l)),
        )
        .map_err(berr)?;
        for (i, &(k, l)) in labels.iter().enumerate() {
            e.block(l)?;
            e.pc_block = l;
            match &planned {
                Some(cases) => e.emit_seq(&cases[i].1, SeqLabels::default())?,
                None => e.emit_block(k)?,
            }
            e.b.branch(sw_merge).map_err(berr)?;
        }
        e.block(sw_merge)?;
        e.b.branch(cont).map_err(berr)?;
        e.block(cont)?;
        let p_now = e.ld(e.pc)?;
        let ex = e.u(EXIT);
        let go = e.bin(Op::INotEqual, p_now, ex)?;
        // The loop also ends at the dispatch-loop bound (see
        // MESH_TRIP_BUDGET; never reached by a program that completes
        // inside the GPU watchdog). It is part of the back-edge test, not a
        // separate return out of the loop.
        let go = if let Some(t) = trips {
            let n = e.ld(t)?;
            let one = e.u(1);
            let n = e.bin(Op::IAdd, n, one)?;
            e.st(t, n)?;
            let lim = trip_limit;
            let under = e.bin(Op::ULessThan, n, lim)?;
            e.bin(Op::LogicalAnd, go, under)?
        } else {
            go
        };
        let go = if e.phase_end.is_some() {
            let ph = e.u(PHASE);
            let not_phase = e.bin(Op::INotEqual, p_now, ph)?;
            e.bin(Op::LogicalAnd, go, not_phase)?
        } else {
            go
        };
        e.b.branch_conditional(go, header, merge, vec![])
            .map_err(berr)?;
        e.block(merge)?;
        if let Some((blk, k)) = e.phase_end {
            // Every invocation is here exactly once: the barrier is uniform.
            let i = e.fe.insts[k].clone();
            e.cur = i.offset;
            e.sopp(&i)?;
            // Resume after the barrier (an exited invocation stays exited).
            let p_now = e.ld(e.pc)?;
            let ph = e.u(PHASE);
            let at = e.bin(Op::IEqual, p_now, ph)?;
            let resume = e.u(blk as u32);
            let ex = e.u(EXIT);
            let next = e.sel(e.t.u32, at, resume, ex)?;
            e.st(e.pc, next)?;
        }
    }
    e.b.ret().map_err(berr)?;
    e.b.end_function().map_err(berr)?;
    e.emit_mb_functions()?;
    e.emit_mem_helpers()?;
    e.emit_addr_check_function()?;
    e.emit_va_lookup()?;

    let local = if graphics && !mesh {
        hw.threads[0] as u32
    } else if single_partial {
        group_threads.min(32)
    } else {
        padded_threads / if wave64 { 2 } else { 1 }
    };
    let mut iface = vec![pcv, bi_sid];
    if let Some((vars, _, _, _)) = &e.code_table {
        iface.extend(vars.iter().copied());
    }
    if let Some((var, _)) = e.fmt_table {
        iface.push(var);
    }
    if e.ac_tbl_var != 0 {
        iface.push(e.ac_tbl_var);
        iface.push(e.ac_off_var);
    }
    if e.vkd3d.is_none() && !hybrid {
        iface.push(samplers_var);
        iface.extend(imgs);
        iface.extend(e.dim_imgs.values().map(|v| v.0));
        if e.gfx.is_none() {
            // Graphics-path image arrays used by compute (see `mimg_dim`).
            iface.extend(e.img_vars.values().map(|v| v.0));
            if e.sampler_heap_var != 0 {
                iface.push(e.sampler_heap_var);
            }
        }
    } else {
        iface.extend(e.relocations.iter().map(|&(var, _)| var));
    }
    let (stage, io) = match e.gfx.take() {
        None => {
            iface.extend([lds, bi_sgid, bi_wg]);
            if va_table != 0 {
                iface.extend([va_table, va_debug]);
            }
            e.b.entry_point(ExecutionModel::GLCompute, fid, "main", iface);
            e.b.execution_mode(fid, ExecutionMode::LocalSize, [local, 1, 1]);
            (ModuleStage::Compute, vec![])
        }
        Some(g) => {
            iface.extend(g.iface.iter().copied());
            if e.vkd3d.is_none() && !hybrid {
                iface.extend(e.img_vars.values().map(|v| v.0));
            }
            if e.sampler_heap_var != 0 && !hybrid {
                iface.push(e.sampler_heap_var);
            }
            if g.stage == crate::translator::Stage::Mesh {
                iface.extend([lds, bi_sgid, bi_wg, bi_nwg]);
                e.b.extension("SPV_EXT_mesh_shader");
                e.b.capability(Capability::MeshShadingEXT);
                if g.clip.is_some() {
                    e.b.capability(Capability::ClipDistance);
                }
                if g.cull.is_some() {
                    e.b.capability(Capability::CullDistance);
                }
                let (mv, mp) = g.mesh_max;
                e.b.entry_point(ExecutionModel::MeshEXT, fid, "main", iface);
                e.b.execution_mode(fid, ExecutionMode::LocalSize, [local, 1, 1]);
                e.b.execution_mode(fid, ExecutionMode::OutputVertices, [mv]);
                e.b.execution_mode(fid, ExecutionMode::OutputPrimitivesEXT, [mp]);
                e.b.execution_mode(fid, ExecutionMode::OutputTrianglesEXT, []);
                (ModuleStage::Mesh, g.io)
            } else if g.stage == crate::translator::Stage::Vertex {
                e.b.capability(Capability::DrawParameters);
                if g.clip.is_some() {
                    e.b.capability(Capability::ClipDistance);
                }
                if g.cull.is_some() {
                    e.b.capability(Capability::CullDistance);
                }
                e.b.entry_point(ExecutionModel::Vertex, fid, "main", iface);
                if max_reconverge_gfx() {
                    e.b.extension("SPV_KHR_maximal_reconvergence");
                    e.b.execution_mode(fid, ExecutionMode::MaximallyReconvergesKHR, []);
                }
                (ModuleStage::Vertex, g.io)
            } else {
                if g.uses_demote {
                    e.b.capability(Capability::DemoteToHelperInvocation);
                }
                e.b.entry_point(ExecutionModel::Fragment, fid, "main", iface);
                e.b.execution_mode(fid, ExecutionMode::OriginUpperLeft, []);
                if max_reconverge_gfx() {
                    e.b.extension("SPV_KHR_maximal_reconvergence");
                    e.b.execution_mode(fid, ExecutionMode::MaximallyReconvergesKHR, []);
                }
                if g.depth.is_some() {
                    e.b.execution_mode(fid, ExecutionMode::DepthReplacing, []);
                }
                (ModuleStage::Fragment, g.io)
            }
        }
    };
    if opts.ftz32 {
        e.b.execution_mode(fid, ExecutionMode::DenormFlushToZero, [32]);
    }
    let samplers = e.samplers.clone();
    let mut module = e.b.module();
    dce_pure(&mut module);
    use rspirv::binary::Assemble;
    let words = module.assemble();
    let relocations = vkd3d::relocation_words(&words, &e.relocations);
    Ok((
        Emitted {
            words,
            local_size: [local, 1, 1],
            group_size: if graphics && !mesh { [0; 3] } else { dims },
            subgroup_size: 32,
            wave_size: wave,
            lanes_per_invocation: halves as u32,
            lds_bytes: if graphics && !mesh { 0 } else { lds_bytes },
            samplers,
            stage,
            io,
        },
        relocations,
    ))
}

/// Drops strictly pure, undecorated SSA instructions whose `result_id` has zero
/// uses (e.g. `OpBitcast` bypassed by intra-block bitcast cancellation, and
/// overwritten intra-block `SCC` flag computations). Sound by construction.
fn dce_pure(m: &mut rspirv::dr::Module) {
    let bound = m.header.as_ref().map_or(0, |h| h.bound as usize).max(1);
    let mut pinned = vec![false; bound];
    for inst in m.annotations.iter().chain(m.debug_names.iter()) {
        for op in &inst.operands {
            if let SOp::IdRef(id) = *op
                && (id as usize) < pinned.len()
            {
                pinned[id as usize] = true;
            }
        }
    }
    let is_pure = |op: Op| {
        matches!(
            op,
            Op::Bitcast
                | Op::Select
                | Op::IAdd
                | Op::ISub
                | Op::IMul
                | Op::BitwiseAnd
                | Op::BitwiseOr
                | Op::BitwiseXor
                | Op::ShiftLeftLogical
                | Op::ShiftRightLogical
                | Op::ShiftRightArithmetic
                | Op::Not
                | Op::IEqual
                | Op::INotEqual
                | Op::ULessThan
                | Op::UGreaterThan
                | Op::ULessThanEqual
                | Op::UGreaterThanEqual
                | Op::SLessThan
                | Op::SGreaterThan
                | Op::SLessThanEqual
                | Op::SGreaterThanEqual
                | Op::LogicalAnd
                | Op::LogicalOr
                | Op::LogicalNot
                | Op::UConvert
                | Op::SConvert
                | Op::BitFieldUExtract
                | Op::BitFieldSExtract
                | Op::BitFieldInsert
                | Op::CompositeConstruct
                | Op::CompositeExtract
        )
    };
    let mut used = vec![0u32; bound];
    let mut stamp = 0u32;
    for func in &mut m.functions {
        loop {
            stamp = stamp.wrapping_add(1);
            if stamp == 0 {
                used.fill(0);
                stamp = 1;
            }
            for blk in &func.blocks {
                for inst in &blk.instructions {
                    for op in &inst.operands {
                        if let SOp::IdRef(id) = *op
                            && (id as usize) < used.len()
                        {
                            used[id as usize] = stamp;
                        }
                    }
                }
            }
            let mut removed = false;
            for blk in &mut func.blocks {
                blk.instructions.retain(|inst| {
                    if let Some(id) = inst.result_id
                        && (id as usize) < used.len()
                        && is_pure(inst.class.opcode)
                        && used[id as usize] != stamp
                        && !pinned[id as usize]
                    {
                        removed = true;
                        false
                    } else {
                        true
                    }
                });
            }
            if !removed {
                break;
            }
        }
    }
}

fn max_vgpr(insts: &[Instruction]) -> usize {
    let mut m = 1;
    for i in insts {
        for o in i.dst.iter().chain(i.src.iter()) {
            if let Operand::Vreg { idx, count } = *o {
                m = m.max(idx as usize + count as usize);
            }
        }
    }
    m
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::accc::tests::build_fspx;
    use crate::dxbc::Container;
    use crate::dxbc::tests::build;

    fn module(wave32: bool) -> Emitted {
        // v_mov_b32 v1, 5 ; v_cmp_gt_u32 vcc, s14, v0 ; v_cndmask_b32 v2, v1, v0, vcc
        // s_cbranch_execz +0 ; v_readlane_b32 s0, v2, 3 ; s_endpgm
        let prog = [
            0x7e02_0285,
            0x7d88_000e,
            0x0204_0101,
            0xbf88_0000,
            0xd760_0000,
            0x0001_0702,
            0xbf81_0000,
        ];
        let fspx = build_fspx(&[9; 16], &prog, wave32);
        let blob = build(&[(b"ACCC", &fspx)]);
        let c = Container::parse(&blob).unwrap();
        let fe = crate::translator::frontend(&c).unwrap();
        emit(&fe, EmitOptions::default()).unwrap()
    }

    #[test]
    fn emits_wave32_and_wave64_modules() {
        let a = module(true);
        let b = module(false);
        assert_eq!(a.words[0], 0x0723_0203);
        assert_eq!(
            (a.local_size, a.lanes_per_invocation, a.wave_size),
            ([64, 1, 1], 1, 32)
        );
        assert_eq!(
            (b.local_size, b.lanes_per_invocation, b.wave_size),
            ([32, 1, 1], 2, 64)
        );
        if std::process::Command::new("spirv-val")
            .arg("--version")
            .output()
            .is_err()
        {
            return;
        }
        let dir = crate::test_tmp("rdna2-spv");
        std::fs::create_dir_all(&dir).unwrap();
        for (k, m) in [a, b].iter().enumerate() {
            let p = dir.join(format!("{k}.spv"));
            std::fs::write(
                &p,
                m.words
                    .iter()
                    .flat_map(|w| w.to_le_bytes())
                    .collect::<Vec<u8>>(),
            )
            .unwrap();
            let o = std::process::Command::new("spirv-val")
                .args(["--target-env", "vulkan1.3"])
                .arg(&p)
                .output()
                .unwrap();
            assert!(o.status.success(), "{}", String::from_utf8_lossy(&o.stderr));
        }
        std::fs::remove_dir_all(&dir).unwrap();
    }

    /// `spirv-val --target-env vulkan1.3` (skipped when the tool is absent).
    fn spirv_val(m: &Emitted, tag: &str) {
        if std::process::Command::new("spirv-val")
            .arg("--version")
            .output()
            .is_err()
        {
            return;
        }
        let dir = crate::test_tmp(tag);
        std::fs::create_dir_all(&dir).unwrap();
        let p = dir.join("m.spv");
        let bytes: Vec<u8> = m.words.iter().flat_map(|w| w.to_le_bytes()).collect();
        std::fs::write(&p, bytes).unwrap();
        let o = std::process::Command::new("spirv-val")
            .args(["--target-env", "vulkan1.3"])
            .arg(&p)
            .output()
            .unwrap();
        std::fs::remove_dir_all(&dir).unwrap();
        assert!(o.status.success(), "{}", String::from_utf8_lossy(&o.stderr));
    }

    #[test]
    fn compute_sampler_heap_and_graphics_image_path() {
        // (llvm-mc -mcpu=gfx1030; title CS layout: 12 user SGPRs, s11 = the
        // bindless sampler heap, S# 16 bytes apart)
        //   s_movk_i32 s40, 0x92 ; s_mov_b32 s41, 0xc00000 ; s_brev_b32 s42, 40
        //   s_mov_b32 s43, 0 ; s_mov_b32 s22, s4 ; s_mov_b32 s23, 0
        //   s_load_dwordx8 s[12:19], s[22:23], 0x0
        //   s_mov_b32 s20, s11 ; s_mov_b32 s21, 0 ; s_cmp_eq_u32 s0, 0
        //   s_cbranch_scc1 3 ; s_load_dwordx4 s[24:27], s[20:21], 0x410
        //   s_branch 2 ; s_load_dwordx4 s[24:27], s[20:21], 0x430
        //   s_waitcnt lgkmcnt(0)
        //   image_sample_lz v[0:3], v[0:1], s[12:19], s[24:27] dmask:0xf dim:2D
        //   image_sample_lz v[4:7], v[0:1], s[12:19], s[40:43] dmask:0xf dim:2D
        //   image_sample_lz v[8:11], v[0:2], s[12:19], s[24:27] dmask:0xf dim:CUBE
        //   image_sample_c_lz v12, v[0:2], s[12:19], s[24:27] dmask:0x1 dim:2D
        //   image_get_resinfo v[13:16], v0, s[12:19] dmask:0xf dim:2D ; s_endpgm
        let prog: [u32; 30] = [
            0xb028_0092,
            0xbea9_03ff,
            0x00c0_0000,
            0xbeaa_0ba8,
            0xbeab_0380,
            0xbe96_0304,
            0xbe97_0380,
            0xf40c_030b,
            0xfa00_0000,
            0xbe94_030b,
            0xbe95_0380,
            0xbf06_8000,
            0xbf85_0003,
            0xf408_060a,
            0xfa00_0410,
            0xbf82_0002,
            0xf408_060a,
            0xfa00_0430,
            0xbf8c_c07f,
            0xf09c_0f08,
            0x00c3_0000,
            0xf09c_0f08,
            0x0143_0400,
            0xf09c_0f18,
            0x00c3_0800,
            0xf0bc_0108,
            0x00c3_0c00,
            0xf038_0f08,
            0x0003_0d00,
            0xbf81_0000,
        ];
        let code: Vec<u8> = prog.iter().flat_map(|w| w.to_le_bytes()).collect();
        for wave32 in [true, false] {
            let cs = crate::fssm::ComputeProgram {
                record: 0,
                code: &code,
                wave32,
                user_sgprs: 12,
                rsrc2: 0x998,
                threads: [64, 1, 1],
                bindings: vec![],
            };
            let fe = crate::translator::title_compute_frontend(&cs).unwrap();
            let origins: Vec<Origin> = fe
                .resources
                .uses
                .iter()
                .filter(|u| u.role == Role::Sampler)
                .map(|u| u.origin.clone())
                .collect();
            // Two constant slots of the same table joined by the branch.
            assert_eq!(origins[0], Origin::DynamicTable { user_sgpr: 11 });
            // s_brev_b32 40 = 0x1400_0000 folds into the immediate S#.
            assert_eq!(
                origins[1],
                Origin::Immediate(vec![0x92, 0x00c0_0000, 0x1400_0000, 0])
            );
            assert_eq!(
                fe.resources.sampler_tables(),
                Ok(std::collections::BTreeSet::from([11]))
            );
            let m = emit(&fe, EmitOptions::default()).unwrap();
            assert_eq!(m.samplers.len(), 1, "one static sampler");
            // The sampler heap is declared at set 2 binding 0.
            let set2 = m.words.windows(4).any(|w| {
                w[0] == (4 << 16 | Op::Decorate as u32)
                    && w[2] == Decoration::DescriptorSet as u32
                    && w[3] == abi::COMPUTE_SAMPLER_HEAP_SET
            });
            assert!(set2, "no set-2 sampler heap");
            spirv_val(&m, if wave32 { "rdna2-sh32" } else { "rdna2-sh64" });
        }
    }

    #[test]
    fn sampler_table_shared_with_resources_is_rejected() {
        // s_mov_b32 s21, 0 ; s_mov_b32 s20, s4 ; s_load_dwordx8 s[12:19], s[20:21], 0x0
        // s_load_dwordx4 s[24:27], s[20:21], 0x400 ; s_waitcnt lgkmcnt(0)
        // image_sample_lz v[0:3], v[0:1], s[12:19], s[24:27] dmask:0xf dim:2D ; s_endpgm
        let prog: [u32; 10] = [
            0xbe95_0380,
            0xbe94_0304,
            0xf40c_030a,
            0xfa00_0000,
            0xf408_060a,
            0xfa00_0400,
            0xbf8c_c07f,
            0xf09c_0f08,
            0x00c3_0000,
            0xbf81_0000,
        ];
        let code: Vec<u8> = prog.iter().flat_map(|w| w.to_le_bytes()).collect();
        let cs = crate::fssm::ComputeProgram {
            record: 0,
            code: &code,
            wave32: true,
            user_sgprs: 12,
            rsrc2: 0x998,
            threads: [32, 1, 1],
            bindings: vec![],
        };
        let fe = crate::translator::title_compute_frontend(&cs).unwrap();
        assert_eq!(fe.resources.sampler_tables(), Err(4));
        let e = emit(&fe, EmitOptions::default()).unwrap_err();
        assert!(e.to_string().contains("both samplers and resources"), "{e}");
    }

    #[test]
    fn hybrid_table_fetch_address_is_64_bit() {
        // s_mov_b32 s15, 0 ; s_mov_b32 s14, s0 ; s_load_dwordx4 s[16:19], s[14:15], 0x20
        // s_waitcnt lgkmcnt(0) ; s_buffer_load_dword s20, s[16:19], 0x0
        // s_waitcnt lgkmcnt(0) ; s_endpgm
        // The descriptor fetch reads table_window + table pointer + offset:
        // that address add was typed u32 with u64 operands (invalid SPIR-V).
        let prog = [
            0xbe8f_0380,
            0xbe8e_0300,
            0xf408_0407,
            0xfa00_0020,
            0xbf8c_c07f,
            0xf420_0508,
            0xfa00_0000,
            0xbf8c_c07f,
            0xbf81_0000,
        ];
        let fspx = build_fspx(&[3; 16], &prog, true);
        let blob = build(&[(b"ACCC", &fspx)]);
        let c = Container::parse(&blob).unwrap();
        let fe = crate::translator::frontend(&c).unwrap();
        assert_eq!(fe.resources.fetches.len(), 1, "one table fetch");
        let (m, _) = emit_hybrid(&fe, EmitOptions::default()).unwrap();
        let module = rspirv::dr::load_words(&m.words).unwrap();
        let types: HashMap<Word, u32> = module
            .types_global_values
            .iter()
            .filter(|i| i.class.opcode == Op::TypeInt)
            .map(|i| (i.result_id.unwrap(), i.operands[0].unwrap_literal_bit32()))
            .collect();
        let mut width: HashMap<Word, u32> = HashMap::new();
        let mut checked = 0;
        for i in module
            .functions
            .iter()
            .flat_map(|f| f.blocks.iter())
            .flat_map(|b| &b.instructions)
        {
            if let (Some(r), Some(t)) = (i.result_id, i.result_type)
                && let Some(&w) = types.get(&t)
            {
                width.insert(r, w);
            }
            if i.class.opcode == Op::IAdd {
                let w = types[&i.result_type.unwrap()];
                for o in &i.operands {
                    if let Some(x) = width.get(&o.unwrap_id_ref()) {
                        assert_eq!(*x, w, "IAdd %{} mixes widths", i.result_id.unwrap());
                        checked += 1;
                    }
                }
            }
        }
        assert!(checked > 0);
    }

    #[test]
    fn hybrid_graphics_addr_check_validates() {
        use crate::translator::{GraphicsProgram, GraphicsStage, Stage, graphics_frontend};
        let binding = crate::accc::HwBinding {
            kind: 0x300,
            table_dword_offset: 0,
            register: 0,
            dimension: 0,
            dwords: 1,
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
                wave32: true,
                inputs: vec![],
                outputs: vec![],
                vs: None,
                ps: None,
                mesh: None,
                link: None,
            },
        };
        let fe = graphics_frontend(&program).unwrap();
        let (ac_m, _) = emit_hybrid(
            &fe,
            EmitOptions {
                addr_check: true,
                ..Default::default()
            },
        )
        .unwrap();
        assert!(rspirv::dr::load_words(&ac_m.words).is_ok());
        if std::process::Command::new("spirv-val")
            .arg("--version")
            .output()
            .is_ok_and(|o| o.status.success())
        {
            let tmp = crate::test_tmp("hybrid-ac").join("m.spv");
            std::fs::create_dir_all(tmp.parent().unwrap()).unwrap();
            let bytes: Vec<u8> = ac_m.words.iter().flat_map(|w| w.to_le_bytes()).collect();
            std::fs::write(&tmp, &bytes).unwrap();
            let out = std::process::Command::new("spirv-val")
                .args(["--target-env", "vulkan1.3"])
                .arg(&tmp)
                .output()
                .unwrap();
            let _ = std::fs::remove_dir_all(tmp.parent().unwrap());
            assert!(
                out.status.success(),
                "spirv-val hybrid addr_check failed:\n{}",
                String::from_utf8_lossy(&out.stderr)
            );
        }
    }

    #[test]
    fn vertex_image_sample_is_control_dependent_on_exec() {
        use crate::translator::{GraphicsProgram, GraphicsStage, Stage, graphics_frontend};

        // Build an immediate sampler and load the texture descriptor from s4,
        // then sample a 2D texture at LOD zero.
        let program = GraphicsProgram {
            code: [
                0xb028_0092u32,
                0xbea9_03ff,
                0x00c0_0000,
                0xbeaa_0ba8,
                0xbeab_0380,
                0xbe96_0304,
                0xbe97_0380,
                0xf40c_030b,
                0xfa00_0000,
                0xbf8c_c07f,
                0xf09c_0f08,
                0x0143_0400,
                0xbf81_0000,
            ]
            .into_iter()
            .flat_map(u32::to_le_bytes)
            .collect(),
            user_sgprs: 12,
            bindings: vec![],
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
        let (emitted, _) = emit_hybrid(&fe, EmitOptions::default()).unwrap();
        let module = rspirv::dr::load_words(&emitted.words).unwrap();
        let blocks = &module.functions[0].blocks;
        let sample = blocks
            .iter()
            .find(|block| {
                block
                    .instructions
                    .iter()
                    .any(|inst| inst.class.opcode == Op::ImageSampleExplicitLod)
            })
            .unwrap();
        let sample_label = sample.label.as_ref().unwrap().result_id.unwrap();
        assert!(
            blocks
                .iter()
                .any(|block| block.instructions.last().is_some_and(|branch| {
                    branch.class.opcode == Op::BranchConditional
                        && branch.operands[1] == SOp::IdRef(sample_label)
                        && block
                            .instructions
                            .iter()
                            .any(|inst| inst.class.opcode == Op::SelectionMerge)
                }))
        );
        spirv_val(&emitted, "vertex-sample-exec");
    }

    #[test]
    fn image_sample_d_cl_cube_and_2d_layouts() {
        // Assembled with `llvm-mc -arch=amdgcn -mcpu=gfx1030`:
        //   immediate S# in s[40:43], T# loaded from s4 into s[12:19], then:
        //   - image_sample_d_cl Cube NSA (8 address dwords: ds/dh,dt/dh,ds/dv,dt/dv,s,t,face,clamp)
        //   - image_sample_d_cl Cube non-NSA v[0:7]
        //   - image_sample_d_cl 2D NSA (7 address dwords)
        //   - image_sample_d_cl 2D a16 NSA (6 address dwords)
        //   - image_sample_d_cl Cube g16 NSA (6 address dwords)
        //   - image_sample_d_cl 3D g16 NSA (7 address dwords)
        let prog: [u32; 33] = [
            0xb028_0092,
            0xbea9_03ff,
            0x00c0_0000,
            0xbeaa_0ba8,
            0xbeab_0380,
            0xbe96_0304,
            0xbe97_0380,
            0xf40c_030b,
            0xfa00_0000,
            0xbf8c_c07f,
            0xf08c_071c,
            0x0143_0000,
            0x0403_0201,
            0x0007_0605,
            0xf08c_0718,
            0x0143_0300,
            0xf08c_0f0c,
            0x0143_0600,
            0x0403_0201,
            0x0000_0605,
            0xf08c_0f0c,
            0x4143_0a00,
            0x0403_0201,
            0x0000_0005,
            0xf08c_071d,
            0x0143_0e00,
            0x0403_0201,
            0x0000_0005,
            0xf088_0715,
            0x0143_1100,
            0x0403_0201,
            0x0000_0605,
            0xbf81_0000,
        ];
        let code: Vec<u8> = prog.iter().flat_map(|w| w.to_le_bytes()).collect();
        for wave32 in [true, false] {
            let cs = crate::fssm::ComputeProgram {
                record: 0,
                code: &code,
                wave32,
                user_sgprs: 6,
                rsrc2: 6 << 1,
                threads: [64, 1, 1],
                bindings: vec![],
            };
            let fe = crate::translator::title_compute_frontend(&cs).unwrap();
            let m = emit(&fe, EmitOptions::default()).unwrap();
            spirv_val(
                &m,
                if wave32 {
                    "rdna2-sample-d-cl-32"
                } else {
                    "rdna2-sample-d-cl-64"
                },
            );
        }
    }

    #[test]
    fn compute_non_prefix_store_3d_atomics_and_partial_waves() {
        // Assembled with `llvm-mc -arch=amdgcn -mcpu=gfx1030`:
        //   T# loaded from s4 into s[12:19], then:
        //   - image_store 2D dmask:0x9 (non-prefix R+A)
        //   - image_store 2D dmask:0x4 d16 (non-prefix B f16)
        //   - image_store 2D_ARRAY NSA dmask:0xd (non-prefix R+B+A)
        //   - image_store 3D dmask:0x9
        //   - image_atomic_add 3D
        //   - image_atomic_cmpswap 3D glc
        let prog: [u32; 19] = [
            0xbe96_0304,
            0xbe97_0380,
            0xf40c_030b,
            0xfa00_0000,
            0xbf8c_c07f,
            0xf020_1908,
            0x0003_0002,
            0xf020_1408,
            0x8003_0102,
            0xf020_1d2a,
            0x0003_0402,
            0x0000_0703,
            0xf020_1910,
            0x0003_0004,
            0xf044_1110,
            0x0003_0210,
            0xf040_3310,
            0x0003_0a0d,
            0xbf81_0000,
        ];
        let code: Vec<u8> = prog.iter().flat_map(|w| w.to_le_bytes()).collect();
        for (threads, wave32, want_local, rsrc2, tag) in [
            ([64, 1, 1], true, 64, 6 << 1, "rdna2-img-3d-32"),
            ([64, 1, 1], false, 32, 6 << 1, "rdna2-img-3d-64"),
            ([9, 9, 1], true, 96, (6 << 1) | (1 << 11), "rdna2-pw-9x9-32"),
            (
                [9, 9, 1],
                false,
                64,
                (6 << 1) | (1 << 11),
                "rdna2-pw-9x9-64",
            ),
            (
                [28, 36, 1],
                true,
                1024,
                (6 << 1) | (1 << 11),
                "rdna2-pw-28x36-32",
            ),
        ] {
            let cs = crate::fssm::ComputeProgram {
                record: 0,
                code: &code,
                wave32,
                user_sgprs: 6,
                rsrc2,
                threads,
                bindings: vec![],
            };
            let fe = crate::translator::title_compute_frontend(&cs).unwrap();
            let m = emit(&fe, EmitOptions::default()).unwrap();
            assert_eq!(m.local_size, [want_local, 1, 1], "{tag}");
            spirv_val(&m, tag);
        }
    }

    #[test]
    fn local_reg_cache_and_outlined_helpers_trim_words() {
        // 16 consecutive `v_add_f32 v0, v0, 1.0` (0x0600_01f2? Let's encode
        // VOP2 v_add_f32_e32 v0, 1.0 (src0=0xf2), v0 (vsrc1=0):
        // op=3 -> (3 << 25) | (0 << 17) | (0 << 9) | 0xf2 = 0x0600_00f2),
        // followed by `s_mov_b32 exec_lo, 1` (0xbefe_0381), another `v_add_f32`,
        // and `s_endpgm` (0xbf81_0000).
        let mut prog = vec![0x0600_00f2u32; 16];
        prog.push(0xbefe_0381); // s_mov_b32 exec_lo, 1
        prog.push(0x0600_00f2); // v_add_f32 v0, 1.0, v0
        prog.push(0xbf81_0000); // s_endpgm
        let fspx = build_fspx(&[1; 16], &prog, true);
        let blob = build(&[(b"ACCC", &fspx)]);
        let c = Container::parse(&blob).unwrap();
        let fe = crate::translator::frontend(&c).unwrap();
        let m = emit(&fe, EmitOptions::default()).unwrap();
        spirv_val(&m, "rdna2-reg-cache");
        // Count OpSelect (169) and OpBitcast (124) in the emitted SPIR-V.
        let (mut selects, mut bitcasts) = (0usize, 0usize);
        let mut i = 5;
        while i < m.words.len() {
            let w = m.words[i];
            let wc = (w >> 16) as usize;
            match w & 0xffff {
                169 => selects += 1,
                124 => bitcasts += 1,
                _ => {}
            }
            i += wc;
        }
        // Without deferred EXEC materialization: 17+ OpSelects and 34+ OpBitcasts.
        // With reg cache + deferred OpSelect + bitcast cache: <= 4 selects, <= 4 bitcasts.
        assert!(
            selects <= 4 && bitcasts <= 4,
            "expected compact SPIR-V, got selects={selects} bitcasts={bitcasts}"
        );
    }

    #[test]
    fn unsupported_is_reported_not_skipped() {
        // scratch_load_dword v0, v1, off (no scratch memory in the
        // translation) ; s_endpgm
        let fspx = build_fspx(&[1; 16], &[0xdc30_4000, 0x007d_0001, 0xbf81_0000], true);
        let blob = build(&[(b"ACCC", &fspx)]);
        let c = Container::parse(&blob).unwrap();
        let fe = crate::translator::frontend(&c).unwrap();
        assert!(matches!(
            emit(&fe, EmitOptions::default()),
            Err(EmitError::Unsupported { .. })
        ));
    }
}
