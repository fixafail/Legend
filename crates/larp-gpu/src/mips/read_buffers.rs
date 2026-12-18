// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! CPU destinations of large mip reads. Only the last Memory reference
//! returns storage. The worker clears the entire allocation before publishing
//! it. A miss always takes the ordinary zeroed allocation path.

use std::sync::{Arc, Mutex, mpsc};
use std::time::Duration;

type Bytes = Box<[u8]>;
const MIN: usize = 512 << 10;
const MAX: usize = 8 << 20;
const LIMIT: usize = 96 << 20;
// Several 2–4 MiB reads can arrive together before the first large
// allocation retires. Count the worker's reserve against the same limit.
const BURST_SIZE: usize = 4 << 20;
const BURST_COUNT: usize = 4;

#[derive(Default)]
struct Stock {
    // Includes dirty buffers on the channel and the one being cleared.
    bytes: usize,
    ready: Vec<Bytes>,
}

impl Stock {
    fn take(&mut self, len: usize) -> Option<Bytes> {
        let i = self.ready.partition_point(|b| b.len() < len);
        if self.ready.get(i)?.len() > 2 * len {
            return None;
        }
        let bytes = self.ready.remove(i);
        self.bytes -= bytes.len();
        Some(bytes)
    }

    fn enqueue(&mut self, tx: &mpsc::SyncSender<Bytes>, bytes: Bytes) -> Result<(), Bytes> {
        let len = bytes.len();
        if self.bytes + len > LIMIT {
            return Err(bytes);
        }
        match tx.try_send(bytes) {
            Ok(()) => {
                self.bytes += len;
                Ok(())
            }
            Err(mpsc::TrySendError::Full(b) | mpsc::TrySendError::Disconnected(b)) => Err(b),
        }
    }

    fn trim(&mut self) -> Vec<Bytes> {
        let old = std::mem::take(&mut self.ready);
        self.bytes -= old.iter().map(|b| b.len()).sum::<usize>();
        old
    }
}

struct Pool {
    stock: Arc<Mutex<Stock>>,
    tx: mpsc::SyncSender<Bytes>,
}

fn pool() -> Option<&'static Pool> {
    static POOL: std::sync::OnceLock<Option<Pool>> = std::sync::OnceLock::new();
    POOL.get_or_init(|| {
        let stock = Arc::new(Mutex::new(Stock::default()));
        let worker = stock.clone();
        let (tx, rx) = mpsc::sync_channel(32);
        std::thread::Builder::new()
            .name("larp-mip-zero".into())
            .spawn(move || {
                let mut cold = true;
                loop {
                    match rx.recv_timeout(Duration::from_secs(5)) {
                        Ok(bytes) => {
                            let room = crate::host::host_ram_ok();
                            clear(&worker, bytes, room);
                            if cold && room {
                                prepare_burst(&worker);
                            }
                            cold = !room;
                        }
                        Err(mpsc::RecvTimeoutError::Disconnected) => return,
                        Err(mpsc::RecvTimeoutError::Timeout) => {
                            let old = worker.lock().unwrap_or_else(|e| e.into_inner()).trim();
                            drop(old);
                            cold = true;
                        }
                    }
                }
            })
            .ok()?;
        Some(Pool { stock, tx })
    })
    .as_ref()
}

fn clear(stock: &Mutex<Stock>, mut bytes: Bytes, room: bool) {
    if !room {
        let mut locked = stock.lock().unwrap_or_else(|e| e.into_inner());
        locked.bytes -= bytes.len();
        let old = locked.trim();
        drop(locked);
        drop(old);
        return;
    }
    bytes.fill(0);
    let mut locked = stock.lock().unwrap_or_else(|e| e.into_inner());
    let i = locked.ready.partition_point(|b| b.len() < bytes.len());
    locked.ready.insert(i, bytes);
}

// Reserve under the lock, fault in pages on the worker without it.
fn prepare_burst(stock: &Mutex<Stock>) {
    for _ in 0..BURST_COUNT {
        {
            let mut locked = stock.lock().unwrap_or_else(|e| e.into_inner());
            let i = locked.ready.partition_point(|b| b.len() < BURST_SIZE);
            if locked.ready.len() - i >= BURST_COUNT || locked.bytes + BURST_SIZE > LIMIT {
                break;
            }
            locked.bytes += BURST_SIZE;
        }
        let mut bytes = Vec::new();
        if bytes.try_reserve_exact(BURST_SIZE).is_err() {
            stock.lock().unwrap_or_else(|e| e.into_inner()).bytes -= BURST_SIZE;
            break;
        }
        bytes.resize(BURST_SIZE, 0);
        let bytes = bytes.into_boxed_slice();
        let mut locked = stock.lock().unwrap_or_else(|e| e.into_inner());
        let i = locked.ready.partition_point(|b| b.len() < BURST_SIZE);
        locked.ready.insert(i, bytes);
    }
}

pub(super) fn take(len: usize) -> Option<Bytes> {
    if !(MIN..=MAX).contains(&len) {
        return None;
    }
    pool()?
        .stock
        .lock()
        .unwrap_or_else(|e| e.into_inner())
        .take(len)
}

pub(super) fn recycle(bytes: Bytes) {
    if (MIN..=MAX).contains(&bytes.len())
        && let Some(pool) = pool()
    {
        let unused = pool
            .stock
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .enqueue(&pool.tx, bytes);
        drop(unused);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn large_reads_before_retirement_use_zeroed_storage_within_the_pool_cap() {
        let stock = Mutex::new(Stock::default());
        prepare_burst(&stock);
        prepare_burst(&stock);
        {
            let mut s = stock.lock().unwrap();
            assert_eq!(s.bytes, BURST_COUNT * BURST_SIZE);
            let held = [4 << 20, 4 << 20, 2 << 20, (2 << 20) + (64 << 10)]
                .map(|len| s.take(len).unwrap());
            assert!(held.iter().all(|buf| buf.iter().all(|&b| b == 0)));
            assert_eq!(s.bytes, 0);
            s.bytes = LIMIT - BURST_SIZE;
        }
        prepare_burst(&stock);
        let mut s = stock.lock().unwrap();
        assert_eq!(s.bytes, LIMIT);
        assert_eq!(s.trim().len(), 1);
        assert_eq!(s.bytes, LIMIT - BURST_SIZE);
    }

    #[test]
    fn dirty_and_in_progress_bytes_are_charged_but_unavailable() {
        let stock = Mutex::new(Stock::default());
        let (tx, rx) = mpsc::sync_channel(1);
        let mut s = stock.lock().unwrap();
        s.enqueue(&tx, vec![0xa5; MIN * 2].into_boxed_slice())
            .unwrap();
        assert!(s.enqueue(&tx, vec![1; MIN].into_boxed_slice()).is_err());
        assert_eq!(s.bytes, MIN * 2);
        let dirty = rx.recv().unwrap();
        assert!(s.take(MIN).is_none());
        assert!(s.trim().is_empty());
        assert_eq!(s.bytes, MIN * 2);
        drop(s);
        clear(&stock, dirty, true);
        let mut s = stock.lock().unwrap();
        assert!(s.take(MIN * 2 + 1).is_none());
        let b = s.take(MIN).unwrap();
        assert_eq!(b.len(), MIN * 2);
        assert!(b.iter().all(|&x| x == 0));
        assert_eq!(s.bytes, 0);
    }

    #[test]
    fn cap_pressure_and_disconnect_return_storage_without_waiting() {
        let (tx, rx) = mpsc::sync_channel(2);
        let mut s = Stock {
            bytes: LIMIT,
            ..Stock::default()
        };
        let b = s.enqueue(&tx, vec![1; MIN].into_boxed_slice()).unwrap_err();
        assert_eq!(s.bytes, LIMIT);
        s.bytes = 0;
        s.enqueue(&tx, b).unwrap();
        s.enqueue(&tx, vec![2; MIN].into_boxed_slice()).unwrap();
        let stock = Mutex::new(s);
        clear(&stock, rx.recv().unwrap(), true);
        clear(&stock, rx.recv().unwrap(), false);
        drop(rx);
        let mut s = stock.lock().unwrap();
        assert!(s.ready.is_empty());
        assert!(s.enqueue(&tx, vec![1; MIN].into_boxed_slice()).is_err());
        assert_eq!(s.bytes, 0);
    }
}
