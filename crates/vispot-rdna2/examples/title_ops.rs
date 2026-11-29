//! Local aid: instruction-name histogram over title VS/PS (counts only).
//! `cargo run --release -p vispot-rdna2 --example title_ops -- [prefix]`
use std::collections::BTreeMap;
use vispot_rdna2::dxbc::Container;
use vispot_rdna2::isa::Extra;
use vispot_rdna2::title;
use vispot_rdna2::translator::GraphicsProgram;
fn main() {
    let prefix = std::env::args().nth(1).unwrap_or_default();
    let Some(file) = title::read_archive() else {
        return;
    };
    let mut h: BTreeMap<String, (usize, usize)> = BTreeMap::new();
    for rec in title::scan(&file) {
        let Some(dxbc) = rec.inflate() else { continue };
        let Ok(c) = Container::parse(&dxbc) else {
            continue;
        };
        let Ok(p) = GraphicsProgram::from_container(&c) else {
            continue;
        };
        let Ok(insts) = vispot_rdna2::fssm::reachable_insts(&p.code, 0, !p.interface.wave32) else {
            continue;
        };
        let mut seen = std::collections::BTreeSet::new();
        for i in &insts {
            if !i.name.starts_with(&prefix) {
                continue;
            }
            let k = match i.extra {
                Extra::Mimg { dim, .. } => format!("{} dim{dim}", i.name),
                Extra::Mubuf {
                    format: Some(f), ..
                } => format!("{} fmt{f}", i.name),
                _ => i.name.to_string(),
            };
            h.entry(k.clone()).or_default().0 += 1;
            if seen.insert(k.clone()) {
                h.get_mut(&k).unwrap().1 += 1;
            }
        }
    }
    let mut v: Vec<_> = h.into_iter().collect();
    v.sort_by_key(|x| std::cmp::Reverse(x.1.1));
    for (k, (n, s)) in v.iter().take(60) {
        println!("{s:6} shaders {n:8} uses  {k}");
    }
}
