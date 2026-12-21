//! R3 temporary diagnostic, never part of a candidate.
//! No calls into D3D, allocation, logging or locks in the callback.
use std::cell::Cell;
use std::sync::atomic::{AtomicU64, Ordering::Relaxed};
use windows::Win32::Graphics::Direct3D12::*;
use windows::core::Interface;

static NEXT: AtomicU64 = AtomicU64::new(0);
static SEEN: AtomicU64 = AtomicU64::new(0);
static LAST: AtomicU64 = AtomicU64::new(0);
thread_local! { static IN: Cell<u64> = const { Cell::new(0) }; }
pub(crate) fn enter(kind: u64) -> u64 {
    let v = (NEXT.fetch_add(1, Relaxed)+1)*16+kind;
    IN.set(v);
    v
}
pub(crate) fn leave(tag: u64, queue: usize, value: u64, r: usize) {
    IN.set(0);
    if LAST.load(Relaxed) == tag || tag%16 >= 7 {
        tracing::info!("R3Q tag={tag} q={queue} v={value} r={r:x} n={} last={}", SEEN.load(Relaxed), LAST.load(Relaxed));
    }
}
unsafe extern "system" fn observe(_: D3D12_MESSAGE_CATEGORY, _: D3D12_MESSAGE_SEVERITY, id: D3D12_MESSAGE_ID, _: windows::core::PCSTR, _: *mut core::ffi::c_void) {
    if id.0==1047 {
        LAST.store(IN.try_with(Cell::get).unwrap_or_default(), Relaxed);
        SEEN.fetch_add(1, Relaxed);
    }
}
pub(crate) fn enable(device: &ID3D12Device) {
    if let Ok(q) = device.cast::<ID3D12InfoQueue1>() {
        let mut cookie=0;
        // SAFETY: static function, no context. Lifetime is the debug device's.
        let result=unsafe{q.RegisterMessageCallback(Some(observe), D3D12_MESSAGE_CALLBACK_FLAG_NONE, std::ptr::null_mut(), &mut cookie)};
        tracing::info!("R3Q callback={result:?}");
    }
}
pub(crate) fn at_log() {
    tracing::info!("R3Q 1047 n={} last={}", SEEN.load(Relaxed), LAST.load(Relaxed));
}
