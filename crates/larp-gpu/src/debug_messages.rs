//! Single consumer of this device's debug queue. Never clear beneath producers.
//! D3D12 evicts the oldest entry at the limit. The eviction count is the
//! absolute zero-based index of slot zero. A consumed eviction is not a loss.
use std::sync::{Mutex, TryLockError};
use windows::{Win32::Graphics::Direct3D12::*, core::Interface};

const LIMIT: u64 = 8192;

pub(crate) struct Messages {
    info: ID3D12InfoQueue,
    cursor: Mutex<Cursor>,
}

#[derive(Default)]
struct Cursor {
    next: u64,
    lost: u64,
    errors: u64,
    deferred: u64,
}

impl Cursor {
    fn catch_up(&mut self, oldest: u64) -> u64 {
        let skipped = oldest.saturating_sub(self.next);
        self.lost += skipped;
        self.next += skipped;
        skipped
    }

    // Only advance after both GetMessage calls refer to the same entry.
    fn consume(&mut self, before: u64, after: u64) -> Option<u64> {
        if before != after {
            return None;
        }
        self.next += 1;
        Some(self.next)
    }
}

impl Messages {
    pub(crate) fn new(device: &ID3D12Device) -> Option<Self> {
        let info = device.cast::<ID3D12InfoQueue>().ok()?;
        // SAFETY: the live device owns this queue. No filters are installed here.
        if let Err(e) = unsafe { info.SetMessageCountLimit(LIMIT) } {
            tracing::error!(%e, "D3D12 debug queue: cannot set message limit");
        }
        Some(Self {
            info,
            cursor: Mutex::default(),
        })
    }

    fn oldest(&self) -> u64 {
        // SAFETY: read-only query on the live queue.
        unsafe { self.info.GetNumMessagesDiscardedByMessageCountLimit() }
    }

    fn end(&self) -> Option<u64> {
        let base = self.oldest();
        // SAFETY: no retrieval filter is used on this queue. Refuse an
        // incomplete snapshot rather than count hidden entries as consumed.
        let (stored, visible) = unsafe {
            (
                self.info.GetNumStoredMessages(),
                self.info.GetNumStoredMessagesAllowedByRetrievalFilter(),
            )
        };
        (base == self.oldest() && stored == visible).then_some(base + stored)
    }

    pub(crate) fn drain(&self, ending: bool) -> Option<String> {
        let mut c = match self.cursor.try_lock() {
            Ok(c) => c,
            Err(TryLockError::Poisoned(e)) => e.into_inner(),
            Err(TryLockError::WouldBlock) => {
                if ending {
                    tracing::error!(
                        "D3D12 debug queue: reader busy at exit, final count incomplete"
                    );
                }
                return None;
            }
        };
        let mut first = None;
        let mut buffer = Vec::<u64>::new();
        // Bound retries even if the driver keeps producing messages.
        for _ in 0..4 {
            let Some(end) = self.end() else { continue };
            while c.next < end {
                let base = self.oldest();
                let skipped = c.catch_up(base);
                if skipped != 0 {
                    tracing::error!(
                        skipped,
                        through = c.next,
                        "D3D12 debug queue: unread events evicted"
                    );
                }
                if c.next >= end {
                    break;
                }
                let msg = self.read(c.next - base, &mut buffer);
                let Some((id, severity, text)) = msg else {
                    if base == self.oldest() {
                        tracing::error!(event = c.next + 1, "D3D12 debug queue: unreadable event");
                    }
                    break;
                };
                let Some(event) = c.consume(base, self.oldest()) else {
                    break;
                };
                tracing::warn!(id, severity, event, "D3D12 debug layer: {text}");
                if severity <= D3D12_MESSAGE_SEVERITY_ERROR.0 {
                    c.errors += 1;
                    first.get_or_insert(text);
                }
            }
            if c.next == end && (!ending || self.end() == Some(end)) {
                if ending {
                    tracing::info!(
                        through = end,
                        lost = c.lost,
                        errors = c.errors,
                        deferred = c.deferred,
                        evicted = self.oldest(),
                        "D3D12 debug queue: final snapshot"
                    );
                }
                return first;
            }
        }
        // While a full queue is rolling, the next poll can resume at
        // exactly this cursor. A retry isn't a loss. Any missed range
        // still goes through catch_up, including at the final drain.
        if ending {
            tracing::error!(
                through = c.next,
                lost = c.lost,
                deferred = c.deferred,
                "D3D12 debug queue: incomplete final snapshot"
            );
        } else {
            c.deferred += 1;
            if c.deferred.is_power_of_two() {
                tracing::warn!(
                    through = c.next,
                    deferred = c.deferred,
                    "D3D12 debug queue: snapshot pending, resuming at next poll"
                );
            }
        }
        first
    }

    fn read(&self, index: u64, buffer: &mut Vec<u64>) -> Option<(i32, i32, String)> {
        let mut size = 0;
        // SAFETY: the first call queries the byte count. The second gets an
        // aligned buffer with at least that size. The queue may have rolled
        // between calls, so validate the returned size and inline text range.
        unsafe {
            self.info.GetMessage(index, None, &mut size).ok()?;
            if size < size_of::<D3D12_MESSAGE>() || size > 1 << 20 {
                return None;
            }
            buffer.resize(size.div_ceil(8), 0);
            let ptr = buffer.as_mut_ptr().cast::<D3D12_MESSAGE>();
            self.info.GetMessage(index, Some(ptr), &mut size).ok()?;
            let bytes = buffer.len() * 8;
            if !(size_of::<D3D12_MESSAGE>()..=bytes).contains(&size) {
                return None;
            }
            let m = &*ptr;
            let text = if m.DescriptionByteLength == 0 {
                String::new()
            } else {
                let offset = (m.pDescription as usize).checked_sub(ptr as usize)?;
                let end = offset.checked_add(m.DescriptionByteLength)?;
                let raw = std::slice::from_raw_parts(ptr.cast::<u8>(), size);
                String::from_utf8_lossy(raw.get(offset..end)?)
                    .trim_end_matches('\0')
                    .to_owned()
            };
            Some((m.ID.0, m.Severity.0, text))
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn arrival_after_snapshot_is_consumed_once_on_the_next_pass() {
        let mut c = Cursor::default();
        let mut seen = Vec::new();
        for end in [2, 3, 3] {
            while c.next < end {
                seen.push(c.consume(0, 0).unwrap());
            }
        }
        assert_eq!(seen, [1, 2, 3]);
        assert_eq!((c.next, c.lost), (3, 0));
    }

    #[test]
    fn eviction_during_read_retries_without_counting_a_moved_slot() {
        let mut c = Cursor::default();
        assert_eq!(c.consume(0, 0), Some(1));
        assert_eq!(c.consume(0, 1), None);
        assert_eq!(c.catch_up(1), 0);
        assert_eq!(c.consume(1, 1), Some(2));
        assert_eq!(c.catch_up(5), 3);
        assert_eq!(c.catch_up(5), 0);
        assert_eq!(c.consume(5, 5), Some(6));
        assert_eq!(c.lost, 3);
    }
}
