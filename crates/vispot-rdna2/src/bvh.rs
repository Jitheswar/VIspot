//! RDNA2 ray/node intersection: `image_bvh_intersect_ray` and
//! `image_bvh64_intersect_ray`, written from the GDKX hardware description
//! (`docs/features/graphics/newfeatures/raytracing/rt-hardware-design.md`).
//!
//! The instruction tests one ray against one BVH node in memory; the
//! traversal (stack, loop, instance transforms) is ordinary shader code. So
//! the instruction is emulated per lane (`spirv.rs` `bvh`, the CPU interpreter
//! via [`intersect`]) with the node read from its device address; no
//! `VkAccelerationStructure` is involved, and the title's own node layout
//! (built by `XboxBvhBuilder`) is read exactly as the hardware reads it.
//!
//! This module is the reference: `spirv.rs` emits the same operations in the
//! same order (fp32, unfused: `NoContraction`), so CPU and GPU agree bit for
//! bit. The hardware's tests are watertight; these are the usual slab and
//! Möller–Trumbore forms, which can differ from it on exact edge hits only.
//!
//! Inputs (VGPRs): node pointer (32-bit, or 64-bit for `bvh64`), ray extent,
//! origin xyz, direction xyz, inverse direction xyz. Node pointer bits 2:0
//! select the test (0-3 triangle 0-3 of a triangle node, 4 four fp16 boxes,
//! 5 four fp32 boxes, 6-7 reserved); the rest is the node's address in
//! 64-byte units relative to the descriptor base.
//!
//! Results (4 VGPRs):
//! - box nodes: the four child pointers, `u32::MAX` for a miss; with box
//!   sorting the hit children come first, nearest entry distance first;
//! - triangle, return mode 0: `t_num`, `t_denom`, triangle id (node dword 15
//!   plus the triangle index), hit (0/1);
//! - triangle, return mode 1: `t_num`, `t_denom`, `i_num`, `j_num` (the
//!   barycentrics the node's remap bits select, over `t_denom`); the shader
//!   infers a hit from `t_num / t_denom < extent`.
//!
//! A miss returns `t_num = +inf, t_denom = 1` (never below any extent).

/// The 128-bit BVH resource descriptor.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Desc {
    /// Byte address of the BVH (bits 39:0, in 256-byte units).
    pub base: u64,
    /// ULPs added to the far distance of a ray/box test (bits 62:55).
    pub grow_ulps: u32,
    /// Box results sorted nearest first (bit 63).
    pub sort: bool,
    /// Node count minus one (bits 105:64): nodes past it are not read.
    pub last_node: u64,
    /// Triangle return mode 1 (bit 120).
    pub tri_mode1: bool,
}

impl Desc {
    pub fn decode(w: [u32; 4]) -> Desc {
        Desc {
            base: ((w[0] as u64) | ((w[1] as u64 & 0xff) << 32)) << 8,
            grow_ulps: (w[1] >> 23) & 0xff,
            sort: w[1] >> 31 != 0,
            last_node: (w[2] as u64) | ((w[3] as u64 & 0x3ff) << 32),
            tri_mode1: (w[3] >> 24) & 1 != 0,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Ray {
    pub extent: f32,
    pub origin: [f32; 3],
    pub dir: [f32; 3],
    pub inv_dir: [f32; 3],
}

/// Node index (in 64-byte units) of a node pointer.
pub fn node_index(ptr: u64) -> u64 {
    ptr >> 3
}

/// Byte address of the node a pointer names.
pub fn node_address(d: &Desc, ptr: u64) -> u64 {
    d.base.wrapping_add(node_index(ptr) << 6)
}

/// Dwords of the node read for a pointer: 32 for fp32 boxes (bytes 0..111
/// used), 16 otherwise.
pub fn node_dwords(ptr: u64) -> usize {
    if ptr & 7 == 5 { 28 } else { 16 }
}

pub const MISS_T: u32 = 0x7f80_0000; // +inf
pub const ONE: u32 = 0x3f80_0000;

/// The result for a pointer whose node is not read (reserved type, or past
/// the descriptor's node count).
pub fn miss(d: &Desc, ptr: u64) -> [u32; 4] {
    match ptr & 7 {
        4 | 5 => [u32::MAX; 4],
        _ if d.tri_mode1 => [MISS_T, ONE, 0, 0],
        _ => [MISS_T, ONE, 0, 0],
    }
}

fn mul(a: f32, b: f32) -> f32 {
    a * b
}

fn cross(a: [f32; 3], b: [f32; 3]) -> [f32; 3] {
    [
        mul(a[1], b[2]) - mul(a[2], b[1]),
        mul(a[2], b[0]) - mul(a[0], b[2]),
        mul(a[0], b[1]) - mul(a[1], b[0]),
    ]
}

fn dot(a: [f32; 3], b: [f32; 3]) -> f32 {
    mul(a[0], b[0]) + mul(a[1], b[1]) + mul(a[2], b[2])
}

fn sub(a: [f32; 3], b: [f32; 3]) -> [f32; 3] {
    [a[0] - b[0], a[1] - b[1], a[2] - b[2]]
}

/// `f32::min`/`max` ignore a NaN operand, like GLSL `NMin`/`NMax`.
fn nmin(a: f32, b: f32) -> f32 {
    a.min(b)
}
fn nmax(a: f32, b: f32) -> f32 {
    a.max(b)
}

/// Entry distance of a ray/box hit, `None` for a miss.
pub fn box_hit(d: &Desc, r: &Ray, lo: [f32; 3], hi: [f32; 3]) -> Option<f32> {
    let mut near = [0f32; 3];
    let mut far = [0f32; 3];
    for a in 0..3 {
        let t1 = mul(lo[a] - r.origin[a], r.inv_dir[a]);
        let t2 = mul(hi[a] - r.origin[a], r.inv_dir[a]);
        near[a] = nmin(t1, t2);
        far[a] = nmax(t1, t2);
    }
    let tmin = nmax(nmax(nmax(near[0], near[1]), near[2]), 0.0);
    let mut tmax = nmin(nmin(far[0], far[1]), far[2]);
    if d.grow_ulps != 0 {
        // ULPs of the far distance (2^-23 relative each).
        tmax = tmax + mul(tmax.abs(), mul(d.grow_ulps as f32, 1.0 / 8_388_608.0));
    }
    let tmax = nmin(tmax, r.extent);
    (tmin <= tmax).then_some(tmin)
}

/// Child `c`'s bounds from the node's dwords (box type 4 or 5).
pub fn box_bounds(node: &[u32], fp32: bool, c: usize) -> ([f32; 3], [f32; 3]) {
    if fp32 {
        let f = |k: usize| f32::from_bits(node[4 + 6 * c + k]);
        ([f(0), f(1), f(2)], [f(3), f(4), f(5)])
    } else {
        let h = |k: usize| {
            let i = 6 * c + k;
            let w = node[4 + i / 2];
            crate::interp::f16_to_f32(if i.is_multiple_of(2) {
                w as u16
            } else {
                (w >> 16) as u16
            })
        };
        ([h(0), h(1), h(2)], [h(3), h(4), h(5)])
    }
}

/// Sorting network over (key, pointer): (0,1) (2,3) (0,2) (1,3) (1,2); a pair
/// is swapped only when the second key is strictly smaller.
pub const SORT_NET: [(usize, usize); 5] = [(0, 1), (2, 3), (0, 2), (1, 3), (1, 2)];

pub fn box_node(d: &Desc, r: &Ray, node: &[u32], fp32: bool) -> [u32; 4] {
    let mut key = [f32::INFINITY; 4];
    let mut out = [u32::MAX; 4];
    for c in 0..4 {
        let (lo, hi) = box_bounds(node, fp32, c);
        if let Some(t) = box_hit(d, r, lo, hi) {
            key[c] = t;
            out[c] = node[c];
        }
    }
    if d.sort {
        for (a, b) in SORT_NET {
            if key[b] < key[a] {
                key.swap(a, b);
                out.swap(a, b);
            }
        }
    }
    out
}

/// Vertex indices (into V0..V4) of triangle `t` of a triangle node.
pub const TRI_VERTS: [[usize; 3]; 4] = [[0, 1, 2], [1, 3, 2], [2, 3, 4], [2, 4, 0]];

pub fn triangle_node(d: &Desc, r: &Ray, node: &[u32], t: usize) -> [u32; 4] {
    let v = |k: usize| {
        [
            f32::from_bits(node[3 * k]),
            f32::from_bits(node[3 * k + 1]),
            f32::from_bits(node[3 * k + 2]),
        ]
    };
    let [ia, ib, ic] = TRI_VERTS[t];
    let (a, b, c) = (v(ia), v(ib), v(ic));
    let e1 = sub(b, a);
    let e2 = sub(c, a);
    let p = cross(r.dir, e2);
    let det = dot(e1, p);
    let s = sub(r.origin, a);
    let u_num = dot(s, p);
    let q = cross(s, e1);
    let v_num = dot(r.dir, q);
    let t_num = dot(e2, q);
    let w_num = det - u_num - v_num;
    // Signs normalised by the determinant's: all barycentric numerators and
    // t_num on its side, and t_num / det within the extent.
    let neg = det < 0.0;
    let fix = |x: f32| if neg { -x } else { x };
    let hit = det != 0.0
        && fix(u_num) >= 0.0
        && fix(v_num) >= 0.0
        && fix(w_num) >= 0.0
        && fix(t_num) >= 0.0
        && fix(t_num) <= mul(r.extent, fix(det));
    let id = node[15];
    if d.tri_mode1 {
        if !hit {
            return [MISS_T, ONE, 0, 0];
        }
        // Barycentric numerators of the triangle's vertices (a, b, c).
        let bary = [w_num, u_num, v_num];
        let pick = |sh: u32| match (id >> (8 * t as u32 + sh)) & 3 {
            k @ 0..=2 => bary[k as usize].to_bits(),
            _ => 0,
        };
        [t_num.to_bits(), det.to_bits(), pick(0), pick(2)]
    } else if hit {
        [t_num.to_bits(), det.to_bits(), id.wrapping_add(t as u32), 1]
    } else {
        [MISS_T, ONE, id.wrapping_add(t as u32), 0]
    }
}

/// One lane's instruction. `read` returns the dword at a byte address
/// (`None`: unmapped; the result is then a miss).
pub fn intersect(d: &Desc, ptr: u64, r: &Ray, read: impl Fn(u64) -> Option<u32>) -> [u32; 4] {
    let ty = ptr & 7;
    if ty > 5 || node_index(ptr) > d.last_node {
        return miss(d, ptr);
    }
    let at = node_address(d, ptr);
    let mut node = [0u32; 28];
    for (k, w) in node.iter_mut().enumerate().take(node_dwords(ptr)) {
        match read(at.wrapping_add(4 * k as u64)) {
            Some(x) => *w = x,
            None => return miss(d, ptr),
        }
    }
    match ty {
        4 => box_node(d, r, &node, false),
        5 => box_node(d, r, &node, true),
        t => triangle_node(d, r, &node, t as usize),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn ray(o: [f32; 3], dir: [f32; 3], extent: f32) -> Ray {
        Ray {
            extent,
            origin: o,
            dir,
            inv_dir: dir.map(|x| 1.0 / x),
        }
    }

    #[test]
    fn descriptor_fields() {
        // The title's descriptor (7d5f72971c898c6e): base 0, sorting, every
        // node, triangle return mode 1.
        let d = Desc::decode([0, 0x8000_0000, 0xffff_ffff, 0x8900_03ff]);
        assert_eq!(d.base, 0);
        assert!(d.sort && d.tri_mode1);
        assert_eq!(d.grow_ulps, 0);
        assert_eq!(d.last_node, (1 << 42) - 1);
        let d = Desc::decode([0x12, 0x0180_0034, 7, 0x0800_0000]);
        assert_eq!(d.base, 0x34_0000_0012 << 8);
        assert_eq!(d.grow_ulps, 3);
        assert!(!d.sort && !d.tri_mode1);
        assert_eq!(node_address(&d, (9 << 3) | 5), d.base + 9 * 64);
    }

    #[test]
    fn boxes_sorted_nearest_first() {
        let d = Desc::decode([0, 0x8000_0000, u32::MAX, 0x8900_03ff]);
        let mut node = [0u32; 28];
        node[..4].copy_from_slice(&[10, 11, 12, 13]);
        // Along +x from the origin: child 0 at x 5..6, child 1 missed (y
        // 3..4), child 2 at x 1..2, child 3 at x 9..10 (past extent 8).
        let boxes: [([f32; 3], [f32; 3]); 4] = [
            ([5.0, -1.0, -1.0], [6.0, 1.0, 1.0]),
            ([5.0, 3.0, -1.0], [6.0, 4.0, 1.0]),
            ([1.0, -1.0, -1.0], [2.0, 1.0, 1.0]),
            ([9.0, -1.0, -1.0], [10.0, 1.0, 1.0]),
        ];
        for (c, (lo, hi)) in boxes.iter().enumerate() {
            for k in 0..3 {
                node[4 + 6 * c + k] = lo[k].to_bits();
                node[7 + 6 * c + k] = hi[k].to_bits();
            }
        }
        let r = ray([0.0; 3], [1.0, 0.0, 0.0], 8.0);
        assert_eq!(box_node(&d, &r, &node, true), [12, 10, u32::MAX, u32::MAX]);
        let unsorted = Desc { sort: false, ..d };
        assert_eq!(
            box_node(&unsorted, &r, &node, true),
            [10, u32::MAX, 12, u32::MAX]
        );
        // Inside a box: entry distance 0.
        let r = ray([1.5, 0.0, 0.0], [1.0, 0.0, 0.0], 8.0);
        assert_eq!(box_node(&d, &r, &node, true)[0], 12);
    }

    #[test]
    fn fp16_boxes() {
        let d = Desc::decode([0, 0x8000_0000, u32::MAX, 0x8900_03ff]);
        let mut node = [0u32; 28];
        node[..4].copy_from_slice(&[1, 2, 3, 4]);
        let h = |x: f32| crate::interp::f32_to_f16(x) as u32;
        let mut halves = vec![];
        for c in 0..4 {
            let x0 = 2.0 * c as f32 + 1.0;
            halves.extend([x0, -1.0, -1.0, x0 + 0.5, 1.0, 1.0]);
        }
        for (i, x) in halves.iter().enumerate() {
            node[4 + i / 2] |= h(*x) << (16 * (i % 2));
        }
        let r = ray([10.0, 0.0, 0.0], [-1.0, 0.0, 0.0], 100.0);
        assert_eq!(box_node(&d, &r, &node, false), [4, 3, 2, 1]);
    }

    #[test]
    fn triangles_mode0_and_mode1() {
        let mut node = [0u32; 28];
        // V0..V4 in the z = 5 plane.
        let verts: [[f32; 3]; 5] = [
            [0.0, 0.0, 5.0],
            [4.0, 0.0, 5.0],
            [0.0, 4.0, 5.0],
            [4.0, 4.0, 5.0],
            [2.0, 8.0, 5.0],
        ];
        for (k, v) in verts.iter().enumerate() {
            for a in 0..3 {
                node[3 * k + a] = v[a].to_bits();
            }
        }
        // Triangle 0 {V0,V1,V2}: I = weight of V1, J = weight of V2.
        node[15] = 1 | 2 << 2;
        let r = ray([1.0, 2.0, 0.0], [0.0, 0.0, 1.0], 100.0);
        let m1 = Desc::decode([0, 0x8000_0000, u32::MAX, 0x8900_03ff]);
        let out = triangle_node(&m1, &r, &node, 0);
        let (tn, td) = (f32::from_bits(out[0]), f32::from_bits(out[1]));
        assert_eq!(tn / td, 5.0);
        assert_eq!(f32::from_bits(out[2]) / td, 0.25);
        assert_eq!(f32::from_bits(out[3]) / td, 0.5);
        // Beyond the extent, and outside the triangle: misses.
        let short = Ray { extent: 4.0, ..r };
        assert_eq!(triangle_node(&m1, &short, &node, 0), [MISS_T, ONE, 0, 0]);
        let outside = ray([3.5, 3.5, 0.0], [0.0, 0.0, 1.0], 100.0);
        assert_eq!(triangle_node(&m1, &outside, &node, 0), [MISS_T, ONE, 0, 0]);
        // Same point through triangle 1 {V1,V3,V2} hits it.
        assert_ne!(triangle_node(&m1, &outside, &node, 1)[0], MISS_T);
        // Mode 0: id + index, hit flag.
        let m0 = Desc::decode([0, 0x8000_0000, u32::MAX, 0x8800_03ff]);
        let out = triangle_node(&m0, &outside, &node, 1);
        assert_eq!((out[2], out[3]), (node[15] + 1, 1));
        assert_eq!(triangle_node(&m0, &outside, &node, 0)[2..], [node[15], 0]);
        // The other face: the determinant's sign flips, same distance.
        let front = triangle_node(&m1, &r, &node, 0);
        let back = ray([1.0, 2.0, 10.0], [0.0, 0.0, -1.0], 100.0);
        let out = triangle_node(&m1, &back, &node, 0);
        assert!(f32::from_bits(out[1]) * f32::from_bits(front[1]) < 0.0);
        assert_eq!(f32::from_bits(out[0]) / f32::from_bits(out[1]), 5.0);
    }

    #[test]
    fn unread_nodes_miss() {
        let d = Desc::decode([0, 0x8000_0000, 3, 0x8900_0000]);
        let r = ray([0.0; 3], [1.0, 0.0, 0.0], 1.0);
        assert_eq!(intersect(&d, (4 << 3) | 5, &r, |_| Some(0)), [u32::MAX; 4]);
        assert_eq!(
            intersect(&d, (1 << 3) | 6, &r, |_| Some(0)),
            [MISS_T, ONE, 0, 0]
        );
        assert_eq!(intersect(&d, 1 << 3, &r, |_| None), [MISS_T, ONE, 0, 0]);
    }
}
