//! R3 temporary diagnostic, never part of a candidate.
//! Observe native recording and submission, without inserting GPU work.
use std::collections::HashMap;
use std::sync::{
    LazyLock, Mutex,
    atomic::{AtomicUsize, Ordering::Relaxed},
};
use windows::Win32::Graphics::Direct3D12::*;
use windows::core::Interface;

#[derive(Clone, Debug)]
enum Item {
    Depth(usize, [u32; 2], [u32; 6]),
    Input(usize),
    As(usize, u64, u64, bool),
}
#[derive(Default)]
struct Trace {
    lists: HashMap<usize, Vec<Item>>,
    last: HashMap<(usize, usize), (u64, Vec<(u64, u64)>)>,
    layout: HashMap<usize, u32>,
    depth_rows: usize,
    examples: usize,
    checked: usize,
    dlss: usize,
    collisions: usize,
    breaks: usize,
}
static STATE: LazyLock<Mutex<Trace>> = LazyLock::new(Default::default);
static DEPTH: [AtomicUsize; 16] = [const { AtomicUsize::new(0) }; 16];
pub(crate) fn watch(resource: &ID3D12Resource, layout: u32, flags: u32) {
    if !crate::host::names_on() {
        return;
    }
    let id = resource.as_raw() as usize;
    for slot in &DEPTH {
        if slot.load(Relaxed) == id || slot.compare_exchange(0, id, Relaxed, Relaxed).is_ok() {
            STATE.lock().unwrap().layout.insert(id, layout);
            tracing::info!("R3D init r={id:x} l={layout} flags={flags:x}");
            return;
        }
    }
}
fn key(list: &impl Interface) -> usize {
    list.cast::<ID3D12CommandList>()
        .expect("valid command list")
        .as_raw() as usize
}
fn add(list: &impl Interface, item: Item) {
    let k = key(list);
    STATE.lock().unwrap().lists.entry(k).or_default().push(item);
}
pub(crate) fn clear(list: &ID3D12GraphicsCommandList) {
    if crate::host::names_on() {
        let k = key(list);
        STATE.lock().unwrap().lists.remove(&k);
    }
}
pub(crate) fn barrier(list: &ID3D12GraphicsCommandList7, r: usize, pair: [u32; 2], sub: [u32; 6]) {
    if r != 0 && DEPTH.iter().any(|slot| slot.load(Relaxed) == r) {
        add(list, Item::Depth(r, pair, sub));
    }
}
pub(crate) fn ngx(list: &ID3D12GraphicsCommandList, r: usize) {
    if crate::host::names_on() {
        add(list, Item::Input(r));
    }
}
pub(crate) fn write(
    list: &ID3D12GraphicsCommandList,
    r: &ID3D12Resource,
    gpu: u64,
    size: u64,
    copy: bool,
) {
    if crate::host::names_on() {
        add(list, Item::As(r.as_raw() as usize, gpu, size, copy));
    }
}

pub(crate) fn submit(
    lists: &[Option<ID3D12CommandList>],
    q: usize,
    f: u64,
    waited: u64,
    done: u64,
    sent: u64,
) {
    let mut t = STATE.lock().unwrap();
    let mut wr = HashMap::<usize, Vec<(u64, u64)>>::new();
    let mut copies = 0;
    for list in lists.iter().flatten() {
        let k = list.as_raw() as usize;
        let Some(items) = t.lists.get(&k).cloned() else {
            continue;
        };
        for item in items {
            match item {
                Item::Depth(r, pair, sub) => {
                    let prev = t.layout.insert(r, pair[1]);
                    let mismatch = prev != Some(pair[0]) && pair[0] != u32::MAX;
                    if t.depth_rows < 180 || (mismatch && t.breaks < 50) {
                        tracing::info!(
                            "R3D q={q} f={f} cmd={k:x} r={r:x} prev={prev:?} pair={pair:?} sub={sub:?} gap={mismatch}"
                        );
                    }
                    t.depth_rows += 1;
                    t.breaks += usize::from(mismatch);
                }
                Item::Input(r) => {
                    t.dlss += 1;
                    if t.dlss <= 24 {
                        tracing::info!(
                            "R3D dlss q={q} f={f} cmd={k:x} r={r:x} prev={:?}",
                            t.layout.get(&r)
                        );
                    }
                }
                Item::As(r, lo, size, copy) => {
                    wr.entry(r).or_default().push((lo, lo.saturating_add(size)));
                    copies += usize::from(copy);
                }
            }
        }
    }
    for (r, spans) in wr {
        if let Some((old, prior)) = t.last.get(&(r, 1 - q)) {
            let hazard = *old > waited.max(done);
            if (hazard && t.collisions < 200) || t.examples < 24 {
                let overlap = prior
                    .iter()
                    .any(|(l, h)| spans.iter().any(|(a, b)| a < h && b > l));
                tracing::info!(
                    "R3W q={q} f={f} r={r:x} waits={waited} done={done} sent={sent} other={old} live={hazard} overlap={overlap} copies={copies} n={} prior={} eg={:?} was={:?}",
                    spans.len(),
                    prior.len(),
                    spans[0],
                    prior[0]
                );
                t.examples += 1;
            }
            t.checked += 1;
            t.collisions += usize::from(hazard);
        }
        t.last.insert((r, q), (f, spans));
    }
    if q == 0 && f.is_multiple_of(1500) {
        tracing::info!(
            "R3C f={f} lists={} resources={} checks={} hazards={} steps={} gaps={}",
            t.lists.len(),
            t.last.len(),
            t.checked,
            t.collisions,
            t.depth_rows,
            t.breaks
        );
    }
}

// Observe errors appearing during Execute. The normal log owns the actual drain.
pub(crate) fn mark(messages: &Option<ID3D12InfoQueue>) -> Option<u64> {
    let queue = messages.as_ref()?;
    // SAFETY: read-only query on the live device's debug queue.
    Some(unsafe { queue.GetNumStoredMessages() })
}
pub(crate) fn check(messages: &Option<ID3D12InfoQueue>, start: Option<u64>, q: usize, f: u64) {
    let (Some(queue), Some(first), Some(end)) = (messages.as_ref(), start, mark(messages)) else {
        return;
    };
    if first >= end {
        return;
    }
    let mut buffer = [0u64; 256];
    for i in first..end {
        let mut size = std::mem::size_of_val(&buffer);
        let message = buffer.as_mut_ptr().cast::<D3D12_MESSAGE>();
        // SAFETY: GetMessage checks the capacity. Ignore large or removed messages.
        unsafe {
            if queue.GetMessage(i, Some(message), &mut size).is_ok() {
                let id = (*message).ID.0;
                if id == 1047 || id == 1334 {
                    tracing::info!("R3E q={q} f={f} id={id} idx={i}");
                }
            }
        }
    }
}
