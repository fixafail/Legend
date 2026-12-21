// Adapted from fixafail/Razor c4adfb5 and skuza-oss/vodka v0.7.5 (GPL-3.0-or-later).
// Queue and upload bookkeeping adapted from fixafail/Razor 3ef9129 (GPL-3.0-or-later).
//! The console's DirectStorage (`XCRDAPI.dll`): a factory that opens files
//! and creates request queues and status arrays the title polls. Its
//! interfaces have grown since 2020 (new interface ids, new slots); the
//! slots here are the ones the title calls, read from its call
//! sites. Slots nobody has needed yet log their offset.
//!
//! Submitted requests of every queue run on one pool of workers, as the
//! console's hardware runs them: in parallel, started in queue order,
//! queues served by weighted round robin over their priorities (about 10x
//! per level, counted in bytes), with at most the staging buffer's worth of
//! compressed source in flight. Each request reads its source (a file or
//! memory), inflates zlib data and/or unpacks BCPack data, and writes the
//! destination, an address (a request whose destination is physical pages
//! fails, [`execute`]). Completion is what stays
//! in order: a status entry is written once every request enqueued before
//! it on its queue has finished, with the first failure (in queue order)
//! since the previous status entry, or success.
//!
//! A BCPack request from a file is served from the decoded-result store
//! when it holds the same request's bytes, and its decoded bytes are kept
//! there when not ([`store`]); every other request is decoded.
//! Diagnostics builds count the requests and their time ([`stats`]).
#![allow(non_snake_case)]
#![allow(clippy::not_unsafe_ptr_arg_deref)]

use std::collections::{BTreeMap, HashMap, VecDeque};
use std::ffi::{CStr, c_char, c_void};
use std::os::windows::fs::FileExt;
use std::os::windows::io::{AsRawHandle, FromRawHandle};
use std::sync::atomic::{AtomicBool, AtomicI32, AtomicU32, AtomicUsize, Ordering};
use std::sync::{Arc, Condvar, Mutex, MutexGuard, OnceLock};
use std::time::{Duration, Instant};

use larp_formats::bcpack::{self, Tables};
use larp_gpu::mips::Destination;

mod destinations;
mod stats;
mod store;

use stats::{Phase, Served, Stamp};

use super::xasync::{E_INVALIDARG, E_NOTIMPL, E_PENDING};
use super::xgameruntime::{Guid, HRESULT, Methods, Object, S_OK, add_ref, missing, put};
use crate::{HleModule, hle_export};

/// The factory interface the title asks for.
const FACTORY: Guid = Guid::new(
    0x6295_9d11,
    0xd45f,
    0x4884,
    [0xa0, 0xa3, 0xf7, 0x86, 0x2e, 0xa2, 0x43, 0xae],
);
const E_NOINTERFACE: HRESULT = 0x8000_4002_u32 as i32;
const E_OUTOFMEMORY: HRESULT = 0x8007_000E_u32 as i32;
/// `HRESULT_FROM_WIN32(ERROR_HANDLE_EOF)`: the source ends early.
const END_OF_FILE: HRESULT = 0x8007_0026_u32 as i32;
/// `HRESULT_FROM_WIN32(ERROR_INVALID_DATA)`: a bad compressed stream.
const INVALID_DATA: HRESULT = 0x8007_000D_u32 as i32;

type Out = *mut *mut c_void;

static FACTORY_OBJECT: Object = Object::new("dstorage factory", &FACTORY_VTABLE);

pub extern "system" fn DStorageGetFactory(iid: *const Guid, out: Out) -> HRESULT {
    // SAFETY: the title passes a GUID (null tolerated).
    match unsafe { iid.as_ref() } {
        Some(&iid) if iid == FACTORY => {
            put(out, std::ptr::from_ref(&FACTORY_OBJECT).cast_mut().cast())
        }
        iid => {
            tracing::warn!(iid = ?iid.map(Guid::to_string), "DStorageGetFactory: unknown interface");
            E_NOINTERFACE
        }
    }
}

/// One of our objects with state: the runtime's object header (method
/// table first), a reference count, then `T`.
#[repr(C)]
struct Instance<T> {
    base: Object,
    refs: AtomicU32,
    state: T,
}

impl<T> Instance<T> {
    fn create(base: Object, state: T) -> *mut c_void {
        Box::into_raw(Box::new(Instance {
            base,
            refs: AtomicU32::new(1),
            state,
        }))
        .cast()
    }
}

extern "system" fn add_ref_instance<T>(this: *const Instance<T>) -> u32 {
    // SAFETY: an instance we created and the title still holds.
    unsafe { &*this }.refs.fetch_add(1, Ordering::Relaxed) + 1
}

extern "system" fn release<T>(this: *mut Instance<T>) -> u32 {
    // SAFETY: as above.
    let left = unsafe { &*this }.refs.fetch_sub(1, Ordering::AcqRel) - 1;
    if left == 0 {
        // SAFETY: the last reference; created by `Instance::create`.
        drop(unsafe { Box::from_raw(this) });
    }
    left
}

fn iid_text(iid: *const Guid) -> String {
    // SAFETY: the title passes a GUID (null tolerated).
    unsafe { iid.as_ref() }.map_or_else(|| "null".into(), Guid::to_string)
}

/// `HRESULT_FROM_WIN32` of a host error.
fn from_win32(error: &std::io::Error) -> HRESULT {
    error
        .raw_os_error()
        .map_or(E_INVALIDARG, |e| (0x8007_0000 | (e as u32 & 0xffff)) as i32)
}

// The factory.

type Factory = *const Object;

/// Opens `path` for reading; the file object owns the handle.
extern "system" fn open_file(_: Factory, path: *const u16, iid: *const Guid, out: Out) -> HRESULT {
    const GENERIC_READ: u32 = 0x8000_0000;
    const FILE_SHARE_READ: u32 = 1;
    const OPEN_EXISTING: u32 = 3;
    if path.is_null() {
        return E_INVALIDARG;
    }
    // Goes through `files`, so paths on our virtual drives work too.
    let handle = super::files::CreateFileW(
        path,
        GENERIC_READ,
        FILE_SHARE_READ,
        std::ptr::null(),
        OPEN_EXISTING,
        0,
        std::ptr::null_mut(),
    );
    // SAFETY: the title passes a NUL-terminated path.
    let name = unsafe {
        let len = (0..).take_while(|&i| *path.add(i) != 0).count();
        String::from_utf16_lossy(std::slice::from_raw_parts(path, len))
    };
    if handle as isize == -1 {
        let error = std::io::Error::last_os_error();
        tracing::warn!(path = name, %error, "dstorage: opening a file failed");
        return from_win32(&error);
    }
    // SAFETY: a handle we just opened and nobody else owns.
    let file = unsafe { std::fs::File::from_raw_handle(handle) };
    let seeks = seek_penalty(&file);
    tracing::debug!(path = name, iid = iid_text(iid), seek_penalty = ?seeks, "dstorage: file opened");
    let id = store::FileId::of(&name, &file);
    let file = Instance::create(Object::new("dstorage file", &FILE_VTABLE), File::new(file, seeks, id));
    put(out, file)
}

/// `(capacity, name, iid, out)`.
extern "system" fn create_status_array(
    _: Factory,
    capacity: u32,
    name: *const c_char,
    iid: *const Guid,
    out: Out,
) -> HRESULT {
    tracing::debug!(
        capacity,
        name = text(name),
        iid = iid_text(iid),
        "dstorage: status array"
    );
    let entries = (0..capacity).map(|_| AtomicI32::new(S_OK)).collect();
    let array = Instance::create(
        Object::new("dstorage status array", &STATUS_VTABLE),
        StatusArray { entries },
    );
    put(out, array)
}

/// The queue's description: as in 2020 (source type, capacity, priority,
/// name), plus a field the title sets to 1.
#[repr(C)]
struct QueueDesc {
    source_type: u64,
    capacity: u16,
    priority: i8,
    name: *const c_char,
    unknown: u64,
}

extern "system" fn create_queue(
    _: Factory,
    desc: *const QueueDesc,
    iid: *const Guid,
    out: Out,
) -> HRESULT {
    // SAFETY: the title passes its description (null tolerated).
    let Some(desc) = (unsafe { desc.as_ref() }) else {
        return E_INVALIDARG;
    };
    let name = text(desc.name);
    tracing::debug!(
        source = desc.source_type,
        capacity = desc.capacity,
        priority = desc.priority,
        name,
        unknown = desc.unknown,
        iid = iid_text(iid),
        "dstorage: queue"
    );
    let Some(scheduler) = scheduler() else {
        return E_OUTOFMEMORY;
    };
    let mut lanes = scheduler.lock();
    let id = lanes.next_id;
    lanes.next_id += 1;
    let lane = Lane::new(desc.priority, desc.capacity);
    let queue = Queue {
        id,
        unsubmitted: Arc::clone(&lane.unsubmitted),
    };
    lanes.lanes.insert(id, lane);
    drop(lanes);
    put(
        out,
        Instance::create(Object::new("dstorage queue", &QUEUE_VTABLE), queue),
    )
}

/// Adapted from VGLALALA/vodka-rdna#80 (@ddxsuperman) and
/// VictoryX-dev/Revive#107. Keep the console budget for low or unknown RAM.
fn staging_floor(ram_gib: Option<u64>) -> u64 {
    match ram_gib {
        Some(20..) => 96 << 20,
        Some(14..) => 64 << 20,
        _ => STAGING,
    }
}

fn staging_override() -> Option<u64> {
    static BYTES: OnceLock<Option<u64>> = OnceLock::new();
    *BYTES.get_or_init(|| {
        std::env::var("LARP_DSTORAGE_STAGING_MB")
            .or_else(|_| std::env::var("DARNER_DSTORAGE_STAGING_MB"))
            .ok()
            .and_then(|s| s.trim().parse::<u64>().ok())
            .map(|mb| mb.clamp(16, 512) << 20)
    })
}

/// The title asks for 32 MiB and stops if this fails.
extern "system" fn set_staging_buffer_size(_: Factory, size: u32) -> HRESULT {
    let effective = staging_override()
        .unwrap_or_else(|| u64::from(size).max(staging_floor(total_ram_gib())));
    tracing::debug!(requested = size, effective, "dstorage: staging buffer size");
    if let Some(scheduler) = scheduler() {
        scheduler.lock().staging = effective;
    }
    S_OK
}

fn text(name: *const c_char) -> String {
    if name.is_null() {
        return String::new();
    }
    // SAFETY: a NUL-terminated name from the title.
    unsafe { CStr::from_ptr(name) }
        .to_string_lossy()
        .into_owned()
}

static FACTORY_VTABLE: Methods<16> = Methods([
    missing::<0> as *const (),
    add_ref as *const (),
    add_ref as *const (),
    missing::<3> as *const (),            // 0x18 (2020: queue creation)
    open_file as *const (),               // 0x20
    create_status_array as *const (),     // 0x28
    missing::<6> as *const (),            // 0x30 (2020: CPU affinity)
    missing::<7> as *const (),            // 0x38 (2020: debug flags)
    set_staging_buffer_size as *const (), // 0x40
    missing::<9> as *const (),
    create_queue as *const (), // 0x50
    missing::<11> as *const (),
    missing::<12> as *const (),
    missing::<13> as *const (),
    missing::<14> as *const (),
    missing::<15> as *const (),
]);

// Files.

// A pool slot is unique for the lifetime of each worker. Keeping the
// handles in File lets the last request release Windows sharing restrictions
// immediately, even when the worker stays parked indefinitely.
static WORKER_SLOTS: AtomicUsize = AtomicUsize::new(1);

thread_local! {
    static READER_SLOT: std::cell::Cell<(usize, usize)> = const { std::cell::Cell::new((0, 0)) };
}

struct File {
    file: std::fs::File,
    /// Per-worker reopened handles so concurrent `seek_read` calls don't
    /// serialize on Windows' kernel `FILE_OBJECT` lock or a reader mutex.
    slots: OnceLock<Box<[OnceLock<Option<std::fs::File>>]>>,
    /// No more handles are opened: `file` is on a drive that seeks (or one
    /// the host can't tell), or the host refused to reopen it. Reads then
    /// go through `file`, one at a time as before.
    no_readers: AtomicBool,
    /// What the decoded-result store knows it by (`None`: its size and
    /// time could not be read; nothing of it is stored).
    id: Option<store::FileId>,
}

impl File {
    /// `seeks`: whether the drive under `file` pays for seeks (`None`: the
    /// host can't tell). Reads go side by side only where it's known not to.
    fn new(file: std::fs::File, seeks: Option<bool>, id: Option<store::FileId>) -> Self {
        File {
            file,
            slots: OnceLock::new(),
            no_readers: AtomicBool::new(seeks != Some(false)),
            id,
        }
    }

    fn reader(&self) -> &std::fs::File {
        if self.no_readers.load(Ordering::Relaxed) {
            return &self.file;
        }
        let (slot, count) = READER_SLOT.get();
        let count = if count == 0 {
            WORKER_SLOTS.load(Ordering::Acquire).max(1)
        } else {
            count
        };
        let slots = self
            .slots
            .get_or_init(|| (0..count).map(|_| OnceLock::new()).collect());
        slots
            .get(slot)
            .and_then(|reader| reader.get_or_init(|| self.reopen()).as_ref())
            .unwrap_or(&self.file)
    }

    /// Reopens `file` into an independent OS file object (`None` on seek-penalty
    /// drives or if the host refuses; reads fall back to `self.file`).
    fn reopen(&self) -> Option<std::fs::File> {
        if self.no_readers.load(Ordering::Relaxed) {
            return None;
        }
        use windows_sys::Win32::Foundation::INVALID_HANDLE_VALUE;
        use windows_sys::Win32::Storage::FileSystem::{FILE_SHARE_READ, ReOpenFile};
        const GENERIC_READ: u32 = 0x8000_0000;
        // SAFETY: `file` is an open handle; the new one is ours alone.
        let handle = unsafe { ReOpenFile(self.file.as_raw_handle(), GENERIC_READ, FILE_SHARE_READ, 0) };
        if handle.is_null() || handle == INVALID_HANDLE_VALUE {
            if !self.no_readers.swap(true, Ordering::Relaxed) {
                tracing::debug!(error = %std::io::Error::last_os_error(), "dstorage: reopening a file failed");
            }
            return None;
        }
        // SAFETY: a handle we just opened and nobody else owns.
        Some(unsafe { std::fs::File::from_raw_handle(handle) })
    }
}

/// Whether the drive under `file` pays for seeks (a spinning disk), where
/// reads side by side could cost more seeks than they save. `None` if the
/// host can't tell.
pub(super) fn seek_penalty(file: &std::fs::File) -> Option<bool> {
    use windows_sys::Win32::Foundation::INVALID_HANDLE_VALUE;
    use windows_sys::Win32::Storage::FileSystem::{
        CreateFileW, FILE_SHARE_READ, FILE_SHARE_WRITE, GetFinalPathNameByHandleW, OPEN_EXISTING, VOLUME_NAME_GUID,
    };
    use windows_sys::Win32::System::IO::DeviceIoControl;
    use windows_sys::Win32::System::Ioctl::{
        DEVICE_SEEK_PENALTY_DESCRIPTOR, IOCTL_STORAGE_QUERY_PROPERTY, PropertyStandardQuery, STORAGE_PROPERTY_QUERY,
        StorageDeviceSeekPenaltyProperty,
    };
    // `\\?\Volume{...}\the\path`: the volume is the part before the 4th `\`.
    let mut path = vec![0u16; 512];
    loop {
        // SAFETY: `path` holds `path.len()` characters.
        let n = unsafe {
            GetFinalPathNameByHandleW(file.as_raw_handle(), path.as_mut_ptr(), path.len() as u32, VOLUME_NAME_GUID)
        } as usize;
        match n {
            0 => return None,
            n if n >= path.len() => path.resize(n + 1, 0),
            n => break path.truncate(n),
        }
    }
    let end = path.iter().enumerate().filter(|&(_, &c)| c == u16::from(b'\\')).nth(3)?.0;
    path.truncate(end);
    path.push(0);
    // SAFETY: a NUL-terminated path; no access is asked, only queries.
    let handle = unsafe {
        CreateFileW(path.as_ptr(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, std::ptr::null(), OPEN_EXISTING, 0, std::ptr::null_mut())
    };
    if handle == INVALID_HANDLE_VALUE {
        return None;
    }
    // SAFETY: a handle we just opened and nobody else owns; closed on drop.
    let volume = unsafe { std::fs::File::from_raw_handle(handle) };
    let query = STORAGE_PROPERTY_QUERY {
        PropertyId: StorageDeviceSeekPenaltyProperty,
        QueryType: PropertyStandardQuery,
        AdditionalParameters: [0],
    };
    let mut answer = DEVICE_SEEK_PENALTY_DESCRIPTOR::default();
    let mut size = 0u32;
    // SAFETY: both buffers are the sizes passed; the call is synchronous.
    let ok = unsafe {
        DeviceIoControl(
            volume.as_raw_handle(),
            IOCTL_STORAGE_QUERY_PROPERTY,
            (&raw const query).cast(),
            size_of_val(&query) as u32,
            (&raw mut answer).cast(),
            size_of_val(&answer) as u32,
            &mut size,
            std::ptr::null_mut(),
        )
    };
    (ok != 0 && size as usize >= size_of_val(&answer)).then_some(answer.IncursSeekPenalty)
}

static FILE_VTABLE: Methods<8> = Methods([
    missing::<0> as *const (),
    add_ref_instance::<File> as *const (),
    release::<File> as *const (),
    missing::<3> as *const (),
    missing::<4> as *const (),
    missing::<5> as *const (),
    missing::<6> as *const (),
    missing::<7> as *const (),
]);

// Status arrays.

struct StatusArray {
    entries: Box<[AtomicI32]>,
}

type Array = *mut Instance<StatusArray>;

/// The result of the requests before entry `index`: pending, the first
/// failure, or success.
extern "system" fn status_result(this: Array, index: u32) -> HRESULT {
    // SAFETY: an array we created and the title still holds.
    let entries = &unsafe { &*this }.state.entries;
    entries
        .get(index as usize)
        .map_or(E_INVALIDARG, |e| e.load(Ordering::Acquire))
}

/// The title polls this (entry 0, a `Sleep(1)` loop) and never
/// reads the result itself.
extern "system" fn is_complete(this: Array, index: u32) -> bool {
    status_result(this, index) != E_PENDING
}

static STATUS_VTABLE: Methods<5> = Methods([
    missing::<0> as *const (),
    add_ref_instance::<StatusArray> as *const (),
    release::<StatusArray> as *const (),
    is_complete as *const (),   // 0x18
    status_result as *const (), // 0x20
]);

// Queues.

/// A queue object: its lane in the scheduler.
struct Queue {
    id: u64,
    unsubmitted: Arc<Mutex<Batch>>,
}

/// Enqueue only takes this queue's lock. Submit, close and the pager take
/// `Scheduler::lanes` first, then this lock. Never wait for `lanes` while
/// holding a `Batch`.
struct Batch {
    commands: Vec<Command>,
    /// O(log N) address-destination index for unsubmitted reads in this queue.
    destinations: destinations::Destinations,
    // Upper bound on the batch size at last submit or capacity check.
    // Completions only make more room, so workers never need this lock.
    limit: usize,
    closed: bool,
}

// SAFETY: the same retained requests and status references as in Lane,
// transferred under the queue mutex and never accessed concurrently.
unsafe impl Send for Batch {}

impl Drop for Queue {
    fn drop(&mut self) {
        close_lane(self.id);
    }
}

type QueueRef = *const Instance<Queue>;

/// Every queue's requests, run by a pool of workers.
struct Scheduler {
    lanes: Mutex<Lanes>,
    /// Requests to start, or staging space freed.
    work: Condvar,
    /// A request finished (for full queues and `close`).
    finished: Condvar,
}

/// Priority weights per class (low, normal, high and real-time), as the
/// console's: about 10x per level, counted against request sizes.
const PRIORITY_CLASSES: usize = 4;
const COST: [u64; PRIORITY_CLASSES] = [1000, 100, 10, 1];
/// The console's default staging buffer.
const STAGING: u64 = 32 << 20;
/// Maximum smaller requests that may bypass a blocked minimum-virtual-time
/// winner before `Lanes::start` pauses bypasses so in-flight staging drains.
const MAX_HOL_BYPASS: usize = 4;

#[derive(Clone, Copy)]
struct BlockedWinner {
    lane: u64,
    seq: u64,
    bypasses: usize,
}

struct Lanes {
    lanes: HashMap<u64, Lane>,
    destinations: destinations::Destinations,
    next_id: u64,
    /// Submission order over all queues.
    next_seq: u64,
    /// Bytes of staging held by running requests, and the limit.
    staged: u64,
    staging: u64,
    /// A start waited for staging space since the last finish.
    starved: bool,
    /// Number of threads currently blocked on `Scheduler::finished`.
    finished_waiters: usize,
    /// Blocked minimum-virtual-time winner and its bypass count for HoL fairness.
    blocked: Option<BlockedWinner>,
    /// Weighted round robin: each class's virtual time (bytes × cost), and
    /// the time of the last start; within a class, the lane clock of the
    /// last start.
    clock: [u64; PRIORITY_CLASSES],
    now: u64,
    lane_now: [u64; PRIORITY_CLASSES],
    #[cfg(feature = "diagnostics")]
    /// Most recent batch, including empty submits.
    last_submit: Option<Stamp>,
}

/// A queue's requests in the scheduler.
struct Lane {
    class: usize,
    capacity: usize,
    /// Bytes started, for round robin among the lanes of a class.
    clock: u64,
    /// Enqueued, not yet submitted.
    unsubmitted: Arc<Mutex<Batch>>,
    /// Submitted, by sequence number: reads not started (with when they
    /// were submitted, and their destination: [`Command::Read`]), status
    /// entries not written, reads running, and failures not yet reported.
    reads: VecDeque<(u64, QueuedRequest, Submission, Option<Destination>)>,
    statuses: VecDeque<SubmittedStatus>,
    /// Reads running, each with its destination range if it names an
    /// address ([`Request::address_destination`]).
    running: BTreeMap<u64, Option<(usize, usize)>>,
    failures: BTreeMap<u64, HRESULT>,
}

// SAFETY: requests point into title memory and our own objects; file sources
// and status arrays count their references atomically, and title buffers stay
// valid until the title has seen them complete.
unsafe impl Send for Lane {}

/// The diagnostics stamp is empty in ordinary builds. Keep a real clock
/// for queue age in both builds, sampled once per batch.
#[derive(Clone, Copy)]
struct Submission {
    stamp: Stamp,
    at: Instant,
}

/// A read a worker runs.
struct Job {
    lane: u64,
    seq: u64,
    request: QueuedRequest,
    /// Its destination ([`Command::Read`]), taken when it has run.
    into: Option<Destination>,
    staging: u64,
    queued: Stamp,
    boost: bool,
}

// SAFETY: as for `Lane`.
unsafe impl Send for Job {}

#[cfg(windows)]
fn total_ram_gib() -> Option<u64> {
    use windows_sys::Win32::System::SystemInformation::{GlobalMemoryStatusEx, MEMORYSTATUSEX};
    let mut mem = MEMORYSTATUSEX {
        dwLength: size_of::<MEMORYSTATUSEX>() as u32,
        ..Default::default()
    };
    // SAFETY: `dwLength` is initialized to the struct size and Windows fills the buffer.
    (unsafe { GlobalMemoryStatusEx(&mut mem) } != 0).then_some(mem.ullTotalPhys >> 30)
}

#[cfg(not(windows))]
fn total_ram_gib() -> Option<u64> {
    None
}

/// Physical-RAM worker tiers matching `larp_gpu::pipeline::make::memory_cap`.
///
/// Unset `LARP_DSTORAGE_WORKERS` shares system RAM with concurrent host
/// D3D12 pipeline compilation (~400–600 MiB working set per compile worker,
/// capped by the same tiers) and DirectStorage staging (`STAGING` = 32 MiB
/// default, plus per-worker decode allocations and thread stacks). Bounding
/// default decompression workers to `memory_cap(ram_gib)` (4 at <=16 GiB,
/// 6 at <=24 GiB, 12 at <=32 GiB, 16 at <=64 GiB, 24 above, 8 if unknown;
/// `GlobalMemoryStatusEx` rounds `ullTotalPhys >> 30` down, so 16/24/32/64 GiB
/// hosts typically report 15/23/31/63 GiB) prevents thread/allocator pressure
/// on high-core-count, 16–32 GiB PCs while workers run at
/// `THREAD_PRIORITY_BELOW_NORMAL`. Explicit `LARP_DSTORAGE_WORKERS` /
/// `DARNER_DSTORAGE_WORKERS` stays uncapped by RAM (`clamp(1, 64)`).
fn memory_cap(ram_gib: Option<u64>) -> usize {
    match ram_gib {
        Some(gb) if gb <= 16 => 4,
        Some(gb) if gb <= 24 => 6,
        Some(gb) if gb <= 32 => 12,
        Some(gb) if gb <= 64 => 16,
        Some(_) => 24,
        None => 8,
    }
}

fn dstorage_workers_for(ram_gib: Option<u64>, parallelism: usize) -> usize {
    parallelism.max(1).min(memory_cap(ram_gib))
}

/// The scheduler, with its workers started on first use; `None` if not
/// even one worker could start.
fn scheduler() -> Option<&'static Scheduler> {
    static SCHEDULER: OnceLock<Option<Scheduler>> = OnceLock::new();
    static STARTED: std::sync::Once = std::sync::Once::new();
    let scheduler = SCHEDULER
        .get_or_init(|| {
            Some(Scheduler {
                lanes: Mutex::new(Lanes {
                    lanes: HashMap::new(),
                    destinations: Default::default(),
                    next_id: 0,
                    next_seq: 0,
                    staged: 0,
                    staging: staging_override()
                        .unwrap_or_else(|| staging_floor(total_ram_gib())),
                    starved: false,
                    finished_waiters: 0,
                    blocked: None,
                    clock: [0; PRIORITY_CLASSES],
                    now: 0,
                    lane_now: [0; PRIORITY_CLASSES],
                    #[cfg(feature = "diagnostics")]
                    last_submit: None,
                }),
                work: Condvar::new(),
                finished: Condvar::new(),
            })
        })
        .as_ref()?;
    STARTED.call_once(|| {
        let parallelism = std::thread::available_parallelism().map_or(4, |n| n.get());
        let mut default_workers = dstorage_workers_for(total_ram_gib(), parallelism);
        let bg_cores = crate::modules::placement::background_core_count();
        if bg_cores > 0 {
            // Match E-core count minus one headroom core for `larp-reaper` so
            // 24 decompression threads do not thrash 8 efficiency cores.
            default_workers = default_workers.min(bg_cores.saturating_sub(1).max(2));
        } else if parallelism <= 12 {
            // Avoid oversubscribing mid-range homogeneous CPUs (e.g. 6C/12T) with
            // 12 decompression threads competing against 6-8 recording threads.
            default_workers = default_workers.min((parallelism / 2).max(2));
        }
        let workers = std::env::var("LARP_DSTORAGE_WORKERS")
            .or_else(|_| std::env::var("DARNER_DSTORAGE_WORKERS"))
            .ok()
            .and_then(|s| s.trim().parse::<usize>().ok())
            .map(|n| n.clamp(1, 64))
            .unwrap_or(default_workers);
        WORKER_SLOTS.store(workers.max(1), Ordering::Release);
        let mut slot = 0usize;
        let mut started = 0usize;
        for i in 0..workers {
            let reader = (slot, workers);
            let leading = reader.0 < 2;
            if std::thread::Builder::new()
                .name(format!("dstorage {i}"))
                .spawn(move || {
                    READER_SLOT.set(reader);
                    work(scheduler, leading);
                })
                .is_ok()
            {
                slot += 1;
                started += 1;
            }
        }
        #[cfg(feature = "diagnostics")]
        WORKERS.store(started, Ordering::Release);
        tracing::debug!(workers = started, "dstorage: workers");
        #[cfg(feature = "diagnostics")]
        larp_gpu::on_report(stats::report);
    });
    Some(scheduler)
}

impl Scheduler {
    // Registration and observation both happen with lanes locked. Only
    // Condvar::wait may release it between the increment and the wait.
    fn wait_finished<'a>(&self, mut lanes: MutexGuard<'a, Lanes>) -> MutexGuard<'a, Lanes> {
        lanes.finished_waiters += 1;
        let mut lanes = self.finished.wait(lanes).unwrap_or_else(|e| e.into_inner());
        lanes.finished_waiters -= 1;
        lanes
    }

    fn notify_finished(&self, lanes: &MutexGuard<'_, Lanes>) {
        if lanes.finished_waiters != 0 {
            self.finished.notify_all();
        }
    }

    fn lock(&self) -> MutexGuard<'_, Lanes> {
        self.lanes.lock().unwrap_or_else(|e| e.into_inner())
    }
}

#[cfg(feature = "diagnostics")]
/// Workers started ([`scheduler`]); 0 until the title's first queue.
static WORKERS: std::sync::atomic::AtomicUsize = std::sync::atomic::AtomicUsize::new(0);

#[cfg(feature = "diagnostics")]
/// What DirectStorage holds at one moment, for a line that explains a
/// stall ([`backlog`]).
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Backlog {
    /// Reads submitted and not started, over every queue.
    pub waiting: usize,
    /// Reads running.
    pub running: usize,
    /// Reads and status entries the title enqueued and has not submitted.
    pub unsubmitted: usize,
    /// How long ago the title submitted the status entry not yet written
    /// that it submitted longest ago; none when every one is written.
    pub oldest_status: Option<std::time::Duration>,
    /// How long ago the title last submitted a queue; none if never.
    pub last_submit: Option<std::time::Duration>,
    /// Workers running the reads.
    pub workers: usize,
}

#[cfg(feature = "diagnostics")]
impl std::fmt::Display for Backlog {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(
            f,
            "DirectStorage {} reads waiting, {} running on {} workers, {} enqueued and not submitted, ",
            self.waiting, self.running, self.workers, self.unsubmitted
        )?;
        match self.oldest_status {
            Some(age) => write!(
                f,
                "oldest unwritten status entry submitted {} ms ago",
                age.as_millis()
            )?,
            None => write!(f, "every submitted status entry written")?,
        }
        match self.last_submit {
            Some(age) => write!(f, ", last Submit {} ms ago", age.as_millis()),
            None => write!(f, ", no Submit yet"),
        }
    }
}

#[cfg(feature = "diagnostics")]
/// DirectStorage's backlog now; `None` before the title's first queue
/// started the workers. Takes the scheduler's lock once: for a line that
/// explains a stall, not for every frame.
pub fn backlog() -> Option<Backlog> {
    let workers = WORKERS.load(Ordering::Acquire);
    if workers == 0 {
        return None;
    }
    let lanes = scheduler()?.lock();
    Some(lanes.backlog(std::time::Instant::now(), workers))
}

#[cfg(feature = "diagnostics")]
impl Lanes {
    fn backlog(&self, now: std::time::Instant, workers: usize) -> Backlog {
        let mut backlog = Backlog {
            waiting: 0,
            running: 0,
            unsubmitted: 0,
            oldest_status: None,
            last_submit: self.last_submit.map(|at| at.age_at(now)),
            workers,
        };
        for lane in self.lanes.values() {
            backlog.waiting += lane.reads.len();
            backlog.running += lane.running.len();
            backlog.unsubmitted += lane
                .unsubmitted
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .commands
                .len();
            // (A lane's status entries are in submission order.)
            if let Some(pending) = lane.statuses.front() {
                let age = pending.since.age_at(now);
                backlog.oldest_status =
                    Some(backlog.oldest_status.map_or(age, |oldest| oldest.max(age)));
            }
        }
        backlog
    }
}

/// Keeps BCPack requests' decoded bytes in `dir` (a folder of the cache)
/// across runs ([`store`]).
pub fn use_cache(dir: std::path::PathBuf) {
    store::open(dir);
}

/// Requests waiting for a worker and running, over every queue.
#[cfg(feature = "diagnostics")]
fn depth_now() -> (usize, usize) {
    let Some(scheduler) = scheduler() else {
        return (0, 0);
    };
    let lanes = scheduler.lock();
    lanes
        .lanes
        .values()
        .fold((0, 0), |(w, r), l| (w + l.reads.len(), r + l.running.len()))
}

#[cfg(windows)]
const DSTORAGE_BASE_PRIORITY: i32 =
    windows_sys::Win32::System::Threading::THREAD_PRIORITY_BELOW_NORMAL;
#[cfg(windows)]
const DSTORAGE_BOOST_PRIORITY: i32 =
    windows_sys::Win32::System::Threading::THREAD_PRIORITY_NORMAL;
#[cfg(not(windows))]
const DSTORAGE_BASE_PRIORITY: i32 = -1;
#[cfg(not(windows))]
const DSTORAGE_BOOST_PRIORITY: i32 = 0;

// Priority ladder invariant (Rule R3): DirectStorage workers must never rise
// above NORMAL (0) so they cannot preempt async FIFO submit (+1), LPT critical
// path (+1), XMA decode (+2), or WASAPI audio (+15).
#[cfg(windows)]
const _: () = assert!(
    DSTORAGE_BOOST_PRIORITY <= windows_sys::Win32::System::Threading::THREAD_PRIORITY_NORMAL
);

/// Computes a worker's target priority for the current job. Only the first two
/// workers (`leading`) temporarily promote from `BELOW_NORMAL (-1)` to
/// `NORMAL (0)` when a streaming backlog accumulates, then demote back to
/// `BELOW_NORMAL` before sleeping.
fn active_priority(base: i32, leading: bool, boost: bool) -> i32 {
    if leading && boost {
        base.max(DSTORAGE_BOOST_PRIORITY)
    } else {
        base
    }
}

#[cfg(windows)]
fn set_worker_priority(priority: i32) -> bool {
    use windows_sys::Win32::System::Threading::{GetCurrentThread, SetThreadPriority};
    // SAFETY: the pseudo-handle refers to this worker.
    if unsafe { SetThreadPriority(GetCurrentThread(), priority) } == 0 {
        let error = std::io::Error::last_os_error();
        tracing::warn!(priority, %error, "dstorage: setting worker priority failed");
        false
    } else {
        true
    }
}

#[cfg(not(windows))]
fn set_worker_priority(_priority: i32) -> bool {
    true
}

/// A worker: runs the next read of the most deserving queue.
fn work(scheduler: &'static Scheduler, leading: bool) {
    crate::modules::placement::background_thread();
    let base = DSTORAGE_BASE_PRIORITY;
    let mut current = base;
    let mut jobs = 0u64;
    let mut last_time = r24_time();
    let _ = set_worker_priority(base);
    let mut lanes = scheduler.lock();
    loop {
        let mut job = match lanes.start() {
            Some(job) => job,
            None => {
                if current != base {
                    // Don't hold `lanes` across a priority change. Recheck the
                    // predicate before sleeping so Submit cannot lose a wake.
                    drop(lanes);
                    let restored = set_worker_priority(base);
                    lanes = scheduler.lock();
                    if restored {
                        current = base;
                        continue;
                    }
                    if let Some(next) = lanes.start() {
                        next
                    } else {
                        lanes = scheduler.work.wait(lanes).unwrap_or_else(|e| e.into_inner());
                        continue;
                    }
                } else {
                    lanes = scheduler.work.wait(lanes).unwrap_or_else(|e| e.into_inner());
                    continue;
                }
            }
        };
        drop(lanes);
        let priority = active_priority(base, leading, job.boost);
        if priority != current && set_worker_priority(priority) {
            current = priority;
        }
        stats::started(job.queued);
        let result = execute(&job.request, job.into.as_ref());
        // Release source staging budget before synchronous mip landing so another
        // queued read can enter staging without waiting on GPU upload scheduling.
        if matches!(job.into, Some(Destination::Buffer(_))) && job.staging > 0 {
            let mut lanes = scheduler.lock();
            lanes.release_staging(&mut job);
            if std::mem::take(&mut lanes.starved) {
                scheduler.work.notify_all();
            }
        }
        // A read into a mip handle's transient buffer: its bytes are in
        // (or failed), and the buffer it completes is detiled and its copy
        // queued here, before the status entry after it is written
        // (`Lanes::finish`): a view the title writes after the status never
        // names a level whose copy is not queued. Its hold on the buffer's
        // memory goes with it.
        if let Some(into) = job.into.take() {
            larp_gpu::mips::landed(into, result.is_ok());
        }
        stats::finished(&job.request, *result.as_ref().unwrap_or(&Served::Failed));
        jobs += 1;
        if jobs.is_multiple_of(64) {
            let time = r24_time();
            if let (Some(a), Some(b)) = (last_time, time) {
                r24_add(3,b.saturating_sub(a));
                r24_add(4,64);
            } else {
                r24_add(5,1);
            }
            last_time = time;
        }
        // Release the file handle before taking the scheduler lock and before
        // `Lanes::finish` publishes status completion.
        job.request.release_file();
        lanes = scheduler.lock();
        lanes.finish(&job, result.map(drop));
        if std::mem::take(&mut lanes.starved) {
            scheduler.work.notify_all();
        }
        scheduler.notify_finished(&lanes);
    }
}

impl Lanes {
    /// Starts the next read of the class with the least virtual time, from
    /// its lane that has started the fewest bytes, if the staging buffer
    /// has room for it (or nothing else holds any). If the winning lane's
    /// front request exceeds remaining staging, allows up to `MAX_HOL_BYPASS`
    /// smaller front requests from other lanes to bypass, then pauses bypasses
    /// until in-flight staging drains enough for the blocked winner (or
    /// `staged == 0` for oversized requests).
    fn start(&mut self) -> Option<Job> {
        if let Some(blocked) = self.blocked {
            let still_front = self
                .lanes
                .get(&blocked.lane)
                .and_then(|l| l.reads.front())
                .is_some_and(|(seq, ..)| *seq == blocked.seq);
            if !still_front {
                self.blocked = None;
            }
        }

        let clock = self.clock;
        let staged = self.staged;
        let staging = self.staging;
        let key = |l: &Lane, seq: u64| (clock[l.class], l.class, l.clock, seq);
        let fits = |bytes: u64| staged == 0 || staged.saturating_add(bytes) <= staging;

        let mut waiting = 0usize;
        let (_, winner_id, winner_seq, winner_staging) = self
            .lanes
            .iter()
            .filter_map(|(&id, l)| {
                let (seq, req, _, _) = l.reads.front()?;
                waiting += l.reads.len();
                Some((key(l, *seq), id, *seq, staging_bytes(req)))
            })
            .min_by_key(|&(k, _, _, _)| k)?;

        let id = if fits(winner_staging) {
            if self.blocked.is_some_and(|b| b.seq == winner_seq) {
                self.blocked = None;
            }
            winner_id
        } else {
            // Preserve accumulated bypasses if another blocked leader takes
            // over while `staged > 0` so alternating leaders cannot starve.
            let bypasses = self.blocked.map_or(0, |b| b.bypasses);
            if self.blocked.is_none_or(|b| b.seq != winner_seq) {
                self.blocked = Some(BlockedWinner {
                    lane: winner_id,
                    seq: winner_seq,
                    bypasses,
                });
            }
            if bypasses >= MAX_HOL_BYPASS {
                self.starved = true;
                stats::refused();
                return None;
            }
            let Some(bypass_id) = self
                .lanes
                .iter()
                .filter_map(|(&id, l)| {
                    let (seq, req, _, _) = l.reads.front()?;
                    fits(staging_bytes(req)).then_some((key(l, *seq), id))
                })
                .min_by_key(|&(k, _)| k)
                .map(|(_, id)| id)
            else {
                self.starved = true;
                stats::refused();
                return None;
            };
            if let Some(blocked) = &mut self.blocked {
                blocked.bypasses += 1;
            }
            bypass_id
        };
        let lane = self.lanes.get_mut(&id)?;
        let class = lane.class;
        let (seq, request, submitted, into) = lane.reads.pop_front()?;
        let staging = staging_bytes(&request);
        lane.running.insert(seq, request.address_destination());
        self.staged += staging;
        let size = u64::from(request.destination_size.max(request.source_size)).max(1);
        self.now = self.clock[class];
        self.clock[class] += size * COST[class];
        self.lane_now[class] = lane.clock;
        lane.clock += size;
        Some(Job {
            lane: id,
            seq,
            request,
            into,
            staging,
            queued: submitted.stamp,
            boost: waiting >= 8 || submitted.at.elapsed() >= Duration::from_millis(4),
        })
    }

    fn release_staging(&mut self, job: &mut Job) {
        self.staged -= std::mem::take(&mut job.staging);
    }

    fn finish(&mut self, job: &Job, result: Result<(), HRESULT>) {
        self.staged -= job.staging;
        if let Some(lane) = self.lanes.get_mut(&job.lane) {
            if let Some(dest) = lane.running.remove(&job.seq) { self.destinations.remove(dest); }
            if let Err(hr) = result {
                lane.failures.insert(job.seq, hr);
            }
            lane.flush();
        }
    }

    /// Moves a queue's enqueued commands to the workers (on the title's
    /// Submit, or because the queue fills).
    fn submit(&mut self, id: u64) {
        let Some(class) = self.lanes.get(&id).map(|l| l.class) else {
            return;
        };
        // A class that had nothing waiting starts from now, not from the
        // credit it left behind.
        if !self
            .lanes
            .values()
            .any(|l| l.class == class && !l.reads.is_empty())
        {
            self.clock[class] = self.clock[class].max(self.now);
        }
        // Reuse the batch start for the last-submit observation. Before
        // submission no status needs a timestamp, even in diagnostics.
        let submitted = Submission {
            stamp: Stamp::now(),
            at: Instant::now(),
        };
        #[cfg(feature = "diagnostics")]
        {
            self.last_submit = Some(submitted.stamp);
        }
        let Lanes { lanes, destinations, next_seq, lane_now, .. } = self;
        let Some(lane) = lanes.get_mut(&id) else {
            return;
        };
        if lane.reads.is_empty() {
            lane.clock = lane.clock.max(lane_now[class]);
        }
        let mut batch = lane.unsubmitted.lock().unwrap_or_else(|e| e.into_inner());
        tracing::trace!(commands = batch.commands.len(), "dstorage: submit");
        for command in batch.commands.drain(..) {
            let seq = *next_seq;
            *next_seq += 1;
            match command {
                Command::Read(request, into) => {
                    destinations.add(request.address_destination());
                    lane.reads.push_back((seq, request, submitted, into));
                }
                Command::Status(status) => lane.statuses.push_back(SubmittedStatus {
                    seq,
                    status,
                    batch: submitted.stamp,
                    #[cfg(feature = "diagnostics")]
                    since: Stamp::now(),
                }),
            }
        }
        batch.destinations = Default::default();
        batch.limit = lane.room();
        drop(batch);
        lane.flush();
        stats::depth(lanes.values().map(|l| l.reads.len()).sum());
    }
}

impl Lane {
    fn new(priority: i8, capacity: u16) -> Lane {
        let capacity = usize::from(capacity.max(2)) - 1;
        Lane {
            class: priority.clamp(-1, 2).wrapping_add(1) as usize,
            capacity,
            clock: 0,
            unsubmitted: Arc::new(Mutex::new(Batch {
                commands: Vec::new(),
                destinations: Default::default(),
                limit: capacity,
                closed: false,
            })),
            reads: VecDeque::new(),
            statuses: VecDeque::new(),
            running: BTreeMap::new(),
            failures: BTreeMap::new(),
        }
    }

    /// Space for unsubmitted commands, keeping one console slot free.
    fn room(&self) -> usize {
        self.capacity
            .saturating_sub(self.reads.len() + self.statuses.len() + self.running.len())
    }

    /// Writes the status entries whose earlier reads have all finished.
    fn flush(&mut self) {
        while let Some(seq) = self.statuses.front().map(|pending| pending.seq) {
            let waiting = self.reads.front().map(|r| r.0);
            if waiting.into_iter().chain(self.running.first_key_value().map(|r| *r.0)).any(|s| s < seq) {
                return;
            }
            let Some(pending) = self.statuses.pop_front() else {
                return;
            };
            let later = self.failures.split_off(&seq);
            let first = std::mem::replace(&mut self.failures, later)
                .into_values()
                .next();
            pending
                .status
                .entry()
                .store(first.unwrap_or(S_OK), Ordering::Release);
            stats::status_written(pending.batch);
        }
    }
}

/// Staging bytes a request holds while it runs: what it buffers between
/// the file and the destination. Ordinary plain reads `<= TLS_SCRATCH_CAP`
/// reuse the worker's already-retained scratch buffer without gating behind
/// compressed decodes; larger plain reads and compressed decodes share the
/// staging budget (including the inflated intermediate buffer for two-stage
/// zlib + BCPack requests).
fn staging_bytes(request: &Request) -> u64 {
    let file = request.options & MEMORY_SOURCE == 0;
    let plain_small = request.options & (ZLIB | BCPACK) == 0
        && request.source_size as usize <= TLS_SCRATCH_CAP;
    let two_stages = request.options & ZLIB != 0 && request.options & BCPACK != 0;
    u64::from(file && !plain_small) * u64::from(request.source_size)
        + u64::from(two_stages) * u64::from(request.intermediate_size)
}

/// Notifies `larp_gpu::mips` that an unrun read's transient mip buffer failed
/// so its buffer and open mip-change counter are released. Must be called
/// without holding the scheduler lock.
fn drop_unrun(command: Command) {
    if let Command::Read(_, Some(into)) = command {
        larp_gpu::mips::landed(into, false);
    }
}

/// Ends a queue: what was not started is dropped, and this waits for the
/// reads already running (they write title memory).
fn close_lane(id: u64) {
    let Some(scheduler) = scheduler() else {
        return;
    };
    let mut dropped = Vec::new();
    let mut dropped_requests = Vec::new();
    let mut lanes = scheduler.lock();
    let Lanes { lanes: queues, destinations, .. } = &mut *lanes;
    let Some(lane) = queues.get_mut(&id) else {
        return;
    };
    let pending = {
        let mut batch = lane.unsubmitted.lock().unwrap_or_else(|e| e.into_inner());
        batch.closed = true;
        batch.destinations = Default::default();
        std::mem::take(&mut batch.commands)
    };
    for command in pending {
        if let Command::Read(r, into) = command {
            dropped_requests.push(r);
            if let Some(into) = into {
                dropped.push(into);
            }
        }
    }
    for (_, r, _, into) in lane.reads.drain(..) {
        destinations.remove(r.address_destination());
        dropped_requests.push(r);
        if let Some(into) = into {
            dropped.push(into);
        }
    }
    lane.statuses.clear(); // releases their arrays
    while lanes.lanes.get(&id).is_some_and(|l| !l.running.is_empty()) {
        lanes = scheduler.wait_finished(lanes);
    }
    lanes.lanes.remove(&id);
    scheduler.notify_finished(&lanes);
    drop(lanes);
    drop(dropped_requests);
    for into in dropped {
        larp_gpu::mips::landed(into, false);
    }
}

/// A read request as the title builds it, 0x48 bytes.
#[repr(C)]
#[derive(Clone, Copy)]
struct Request {
    options: u64,
    /// An address, or with `PAGE_DESTINATION` an array of 64 KiB page
    /// numbers (such a request fails, [`execute`]).
    destination: *mut c_void,
    /// With `PAGE_DESTINATION`, the low 16 bits are where in the first page
    /// the destination starts.
    _page_offset: u64,
    destination_size: u32,
    /// Our file object, or with `MEMORY_SOURCE` an address.
    source: *const c_void,
    offset: u64,
    source_size: u32,
    /// Compressed size between two decompression stages; unused here.
    intermediate_size: u32,
    /// Matched by cancellation; the title leaves it 0.
    tag: u64,
    name: *const c_char,
}

impl Request {
    /// The range of title memory the read writes, if it names it by address
    /// (not with `PAGE_DESTINATION`).
    fn address_destination(&self) -> Option<(usize, usize)> {
        (self.options & PAGE_DESTINATION == 0).then_some((self.destination as usize, self.destination_size as usize))
    }

    /// Our file object for a file-backed request (`None` for memory sources,
    /// unsupported options that never dereference `source`, or null).
    fn file_source(&self) -> Option<*mut Instance<File>> {
        (self.options & !(ZLIB | BCPACK) == 0 && !self.source.is_null())
            .then(|| self.source.cast_mut().cast())
    }
}

/// A queued read request, holding a reference on its file source (if any) so
/// releasing an `IDStorageFile` after enqueueing cannot free it while the
/// request is still queued or running.
struct QueuedRequest {
    request: Request,
}

impl QueuedRequest {
    fn new(request: Request) -> Self {
        if let Some(file) = request.file_source() {
            add_ref_instance(file);
        }
        Self { request }
    }

    /// Releases the held file reference early (outside the scheduler lock and
    /// before status completion is published).
    fn release_file(&mut self) {
        if let Some(file) = self.request.file_source() {
            self.request.source = std::ptr::null();
            release(file);
        }
    }
}

impl Drop for QueuedRequest {
    fn drop(&mut self) {
        self.release_file();
    }
}

impl std::ops::Deref for QueuedRequest {
    type Target = Request;

    fn deref(&self) -> &Request {
        &self.request
    }
}

/// Whether a read the layer serves, enqueued and not finished or dropped,
/// writes title memory in `[at, at + len)` by address: the streaming
/// allocator's question before it hands a released block out again
/// (`larp_gpu::pager` `install`).
pub fn destination_in_flight(at: usize, len: usize) -> bool {
    let Some(scheduler) = scheduler() else {
        return false;
    };
    in_flight(&scheduler.lock(), at, len)
}

fn in_flight(lanes: &Lanes, at: usize, len: usize) -> bool {
    lanes.destinations.meets(at, len)
        || lanes.lanes.values().any(|l| {
            l.unsubmitted
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .destinations
                .meets(at, len)
        })
}

// Request options.
/// Inflate zlib (RFC 1950) data.
const ZLIB: u64 = 1;
/// Bits 1-4: decode BCPack data of this BC format number (0: none).
const BCPACK: u64 = 0xf << 1;
/// The destination is physical pages: the title's streaming pager's pool
/// named its pages so, and it does not run (`larp_gpu::pager`), so every
/// read names its destination by address. A request with it fails, said
/// once ([`execute`]).
const PAGE_DESTINATION: u64 = 1 << 21;
const MEMORY_SOURCE: u64 = 1 << 22;
// Bits 5-20 select a further transform, bit 23 a source in physical pages;
// The title's packages need neither, so requests with them fail.

enum Command {
    /// A read, with where its address destination lies, asked at its
    /// enqueue (`larp_gpu::mips::destination`; none for page
    /// destinations): from then on the request names that memory, and one
    /// in a mip handle's transient buffer holds the buffer's memory until
    /// the request has run (`larp_gpu::mips::landed`) or is dropped
    /// unrun (a queue closed).
    Read(QueuedRequest, Option<Destination>),
    Status(Status),
}

/// Keep status age distinct from the latency of its whole batch.
/// Outside diagnostics the batch stamp is zero-sized.
struct SubmittedStatus {
    seq: u64,
    status: Status,
    batch: Stamp,
    #[cfg(feature = "diagnostics")]
    since: Stamp,
}

/// A status entry to write, holding a reference on its array.
struct Status {
    array: Array,
    index: u32,
}

impl Drop for Status {
    fn drop(&mut self) {
        release(self.array);
    }
}

impl Status {
    fn entry(&self) -> &AtomicI32 {
        // SAFETY: we hold a reference; the index was checked when enqueued.
        &unsafe { &*self.array }.state.entries[self.index as usize]
    }
}

extern "system" fn enqueue_request(this: QueueRef, request: *const Request) {
    // SAFETY: the title passes its request (null tolerated).
    let Some(&request) = (unsafe { request.as_ref() }) else {
        return;
    };
    let into = request
        .address_destination()
        .map(|(at, len)| larp_gpu::mips::destination(at, len));
    queue(this, Command::Read(QueuedRequest::new(request), into));
}

extern "system" fn enqueue_status(this: QueueRef, array: Array, index: u32) {
    // SAFETY: the title passes an array we created (null tolerated).
    let Some(entries) = (unsafe { array.as_ref() }).map(|a| &a.state.entries) else {
        return;
    };
    let Some(entry) = entries.get(index as usize) else {
        tracing::warn!(index, "dstorage: status entry out of range");
        return;
    };
    entry.store(E_PENDING, Ordering::Release);
    add_ref_instance(array);
    queue(this, Command::Status(Status { array, index }));
}

/// Adds a command to the queue; blocks while the queue is full. A queue's
/// requests start at the title's Submit and not before.
///
/// The title fills a batch of up to 4,095 requests into a queue of 4,159
/// (`g_xmem_stream_batch_request_limit` 4095, set by sub_1428CB7D0; the
/// queue line in the log says its capacity) and only at its own Submit
/// (`xmem_pager_submit_vfn` 0x1400E88F0) makes their destinations: first
/// `xmem_pager_flush` 0x140F2C470 maps the batch's pages in its CPU window
/// (`XMemMapPhysicalPagesScatter`) and its GPU window (the page-mapping
/// copies) and writes each mapped page's physical frame into
/// `g_xmem_pager_page_frames` (`xmem_pager_set_page_frame` 0x1455AA6A0,
/// called only there), the array a page-destination request names; then
/// it enqueues the status entry and submits. A request started before
/// that reads the page array of the last mapping of those pages (no code
/// clears an entry when a page is unmapped: `xmem_pager_take_page_frame`
/// 0x14221BA60 leaves it) or zeros (`filled`), and an address destination
/// in the CPU window is written before its pages are mapped there: the
/// bytes go to the pages of the range's previous owner, and the pages the
/// title's resource gets keep what they held. The title sees the request
/// complete all the same and places the resource.
///
/// A queue submits on its own only when it is full and the title could
/// otherwise wait for room forever (never with the title's batches, which
/// fit).
fn queue(this: QueueRef, command: Command) {
    // SAFETY: a queue we created and the title still holds.
    let queue = &unsafe { &*this }.state;
    let Some(scheduler) = scheduler() else {
        drop_unrun(command);
        return;
    };
    scheduler.enqueue(queue.id, &queue.unsubmitted, command);
}

impl Scheduler {
    fn enqueue(&self, id: u64, pending: &Mutex<Batch>, command: Command) {
        let dest = match &command {
            Command::Read(r, _) => r.address_destination(),
            Command::Status(_) => None,
        };
        {
            let mut batch = pending.lock().unwrap_or_else(|e| e.into_inner());
            if !batch.closed && batch.commands.len() < batch.limit {
                batch.destinations.add(dest);
                batch.commands.push(command);
                return;
            }
        }
        let mut lanes = self.lock();
        while let Some(lane) = lanes.lanes.get(&id) {
            let mut batch = pending.lock().unwrap_or_else(|e| e.into_inner());
            if batch.closed {
                break;
            }
            // A completion since the last submit may have freed slots.
            // Never flush a batch early against a stale capacity estimate.
            batch.limit = lane.room();
            if batch.commands.len() < batch.limit {
                batch.destinations.add(dest);
                batch.commands.push(command);
                return;
            }
            let submit = !batch.commands.is_empty();
            drop(batch);
            if submit {
                lanes.submit(id);
                self.work.notify_all();
                continue;
            }
            lanes = self.wait_finished(lanes);
        }
        drop(lanes);
        drop_unrun(command);
    }
}

extern "system" fn submit(this: QueueRef) {
    let _zone = larp_tracy::zone!("dstorage: the title submits");
    // SAFETY: as above.
    let id = unsafe { &*this }.state.id;
    let Some(scheduler) = scheduler() else {
        return;
    };
    let mut lanes = scheduler.lock();
    lanes.submit(id);
    // Workers recheck the lane predicate under this lock. Release it first
    // so a woken worker can start a read without contending with Submit.
    drop(lanes);
    scheduler.work.notify_all();
}

/// Ends the queue whatever its reference count: what was not started never
/// completes, and this returns once the reads already running have
/// finished. The title calls this, not `Release`.
extern "system" fn close(this: QueueRef) {
    // SAFETY: as above.
    close_lane(unsafe { &*this }.state.id);
}

/// A short actionable hint for common source-data failures.
fn failure_hint(hr: HRESULT) -> Option<&'static str> {
    match hr {
        INVALID_DATA => Some(
            "the compressed source was rejected as invalid; if this repeats for one title, verify its game files",
        ),
        END_OF_FILE => Some(
            "the requested range extends past the source length; check the request offset and file size",
        ),
        _ => None,
    }
}

/// Says why a request failed; its result.
fn fail(request: &Request, hr: HRESULT, why: &str) -> HRESULT {
    tracing::warn!(
        options = format_args!("{:#x}", request.options),
        offset = request.offset,
        source_size = request.source_size,
        destination_size = request.destination_size,
        intermediate_size = request.intermediate_size,
        tag = request.tag,
        name = text(request.name),
        hr = format_args!("{:#010x}", hr as u32),
        hint = ?failure_hint(hr),
        "dstorage: request failed: {why}"
    );
    hr
}

/// Maximum capacity retained by each DirectStorage worker thread's reusable
/// scratch buffer between requests, preventing repeated multi-MiB heap/VAD
/// allocations from contending with `GetWriteWatch` on the GPU submit thread.
const TLS_SCRATCH_CAP: usize = 2 << 20;

thread_local! {
    static SRC_SCRATCH: std::cell::RefCell<Vec<u8>> = const { std::cell::RefCell::new(Vec::new()) };
    static MID_SCRATCH: std::cell::RefCell<Vec<u8>> = const { std::cell::RefCell::new(Vec::new()) };
}

// Temporary R2-3 counters. One launch setting, sampled only at the two markers.
static R24_IO: [std::sync::atomic::AtomicU64; 6] = [const { std::sync::atomic::AtomicU64::new(0) }; 6];

fn r24_reuse() -> bool {
    static REUSE: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *REUSE.get_or_init(|| !larp_core::switch::on("LARP_R24_OLD_SOURCE"))
}

fn r24_add(i:usize, n:u64) {
    R24_IO[i].fetch_add(n, std::sync::atomic::Ordering::Relaxed);
}

pub(crate) fn r24_io() {
    let v = R24_IO.each_ref().map(|x| x.load(std::sync::atomic::Ordering::Relaxed));
    tracing::info!("R24 IO reuse={} counters={v:?}", r24_reuse());
}

// Aggregate worker CPU time near the previous group of 64 jobs. This misses
// the last partial group and includes the tail before the first marker.
fn r24_time() -> Option<u64> {
    use windows_sys::Win32::Foundation::FILETIME;
    use windows_sys::Win32::System::Threading::{GetCurrentThread, GetThreadTimes};
    let mut t = [FILETIME { dwLowDateTime: 0, dwHighDateTime: 0 };4];
    // SAFETY: pseudo-handle of this thread, four writable FILETIMEs.
    if unsafe { GetThreadTimes(GetCurrentThread(), &mut t[0], &mut t[1], &mut t[2], &mut t[3]) } == 0 {
        return None;
    }
    Some(t[2..].iter().map(|x| u64::from(x.dwHighDateTime)<<32 | u64::from(x.dwLowDateTime)).sum())
}

/// Checked-out thread-local scratch buffer that returns to its TLS cell on drop
/// (shrinking back to [`TLS_SCRATCH_CAP`] if a single large request overshot).
struct TlsScratch {
    cell: &'static std::thread::LocalKey<std::cell::RefCell<Vec<u8>>>,
    buf: Vec<u8>,
    len: usize,
}

impl TlsScratch {
    /// A decoder can inspect its destination. Keep the existing zero fill
    /// on that path, including any previously initialized prefix.
    fn take(cell: &'static std::thread::LocalKey<std::cell::RefCell<Vec<u8>>>, len: usize) -> Self {
        let mut buf = cell.with(|c| std::mem::take(&mut *c.borrow_mut()));
        buf.clear();
        buf.resize(len, 0);
        Self { cell, buf, len }
    }

    /// Only file reads may reuse the initialized prefix without clearing it.
    /// The caller gets the active slice only after every byte has been written.
    fn read(request: &Request) -> Result<Self, HRESULT> {
        let len = request.source_size as usize;
        let mut buf = SRC_SCRATCH.with(|c| std::mem::take(&mut *c.borrow_mut()));
        if !r24_reuse() {
            buf.clear();
        }
        let zero = len.saturating_sub(buf.len());
        if len > buf.len() {
            buf.resize(len, 0);
        }
        r24_add(0,1);
        r24_add(1,len as u64);
        r24_add(2,zero as u64);
        let mut data = Self { cell: &SRC_SCRATCH, buf, len };
        read_into(request, &mut data)?;
        Ok(data)
    }
}

impl std::ops::Deref for TlsScratch {
    type Target = [u8];
    fn deref(&self) -> &[u8] {
        &self.buf[..self.len]
    }
}

impl std::ops::DerefMut for TlsScratch {
    fn deref_mut(&mut self) -> &mut [u8] {
        &mut self.buf[..self.len]
    }
}

impl Drop for TlsScratch {
    fn drop(&mut self) {
        let mut buf = std::mem::take(&mut self.buf);
        if r24_reuse() { buf.truncate(TLS_SCRATCH_CAP); } else { buf.clear(); }
        if buf.capacity() > TLS_SCRATCH_CAP {
            buf.shrink_to(TLS_SCRATCH_CAP);
        }
        let _ = self.cell.try_with(|c| {
            let mut slot = c.borrow_mut();
            if buf.capacity() > slot.capacity() {
                *slot = buf;
            }
        });
    }
}

enum SourceBytes {
    Borrowed(&'static [u8]),
    Scratch(TlsScratch),
}

impl std::ops::Deref for SourceBytes {
    type Target = [u8];
    fn deref(&self) -> &[u8] {
        match self {
            SourceBytes::Borrowed(s) => s,
            SourceBytes::Scratch(b) => b,
        }
    }
}

/// Reads, inflates and/or unpacks, and writes one request; how it was
/// served.
fn execute(request: &Request, into: Option<&Destination>) -> Result<Served, HRESULT> {
    let _zone = larp_tracy::zone!("dstorage: request", "{} B", request.destination_size);
    let options = request.options;
    let fail = |hr: HRESULT, why: &str| fail(request, hr, why);
    if options & PAGE_DESTINATION != 0 {
        static SAID: std::sync::Once = std::sync::Once::new();
        SAID.call_once(|| {
            tracing::error!(
                options = format_args!("{options:#x}"),
                destination_size = request.destination_size,
                name = text(request.name),
                "dstorage: requests that name their destination by physical pages are not supported: they fail \
                 with their destinations unwritten"
            );
        });
        return Err(E_NOTIMPL);
    }
    if options & !(ZLIB | BCPACK | MEMORY_SOURCE) != 0 {
        return Err(fail(E_NOTIMPL, "unsupported options"));
    }
    if request.source.is_null() || request.destination.is_null() {
        return Err(fail(E_INVALIDARG, "no source or destination"));
    }
    let bc = ((options & BCPACK) >> 1) as u8;
    let size = request.destination_size as usize;
    if options & (ZLIB | BCPACK) == 0 {
        if request.source_size > request.destination_size {
            return Err(fail(E_INVALIDARG, "source larger than destination"));
        }
        let size = request.source_size as usize;
        if !matches!(into, Some(Destination::Title | Destination::Buffer(_))) {
            return Err(fail(E_INVALIDARG, "copying"));
        }
        // A file read into a title address is the kernel's write, and the
        // kernel does not fault into the GPU side's guard: a block guarded
        // again between `kernel_write_begins` and the read (the guard over all
        // the views of a page protects other views from other threads) made
        // the read fail with ERROR_INVALID_USER_BUFFER, and the title stops
        // at the failed request (runs amd-C and amd-C2, seconds after the
        // world's first frame). It is read beside and copied in: our copy
        // faults into the guard like the title's own writes.
        // Opening title pages before file I/O leaves them exposed throughout
        // the disk wait, and reports a write even if no bytes could be read.
        let bytes = if options & MEMORY_SOURCE == 0 {
            Some(TlsScratch::read(request).map_err(|hr| fail(hr, "reading the plain source"))?)
        } else { None };
        return stats::timed(Phase::Write, || {
            into_destination(request, into, size, |out| {
                if let Some(data) = &bytes { out.copy_from_slice(data); }
                else { read_into(request, out)?; }
                Ok(size)
            })
        })
        .map(|()| Served::Plain)
        .map_err(|hr| fail(hr, "copying"));
    }
    let tables = if bc != 0 { Some(bcpack_tables()?) } else { None };
    // The store: a BCPack request from a file it holds is written from
    // there, through the same destination path as a decode.
    let wanted = store::wanted(request, file_id(request));
    let stored = wanted.as_ref().and_then(|w| stats::timed(Phase::Store, || w.get()));
    if let (Some(wanted), Some(stored)) = (&wanted, stored) {
        let bytes = stored.bytes();
        if store::check() {
            let mut decoded = vec![0; size];
            let n = unpacked_source(request, bc)
                .and_then(|source| unpack(request, bc, tables, &source, &mut decoded))
                .ok();
            wanted.checked(request, bytes, n.map(|n| &decoded[..n]));
        }
        let n = bytes.len().min(size);
        stats::timed(Phase::Write, || {
            into_destination(request, into, size, |out| {
                out[..n].copy_from_slice(&bytes[..n]);
                Ok(n)
            })
        })?;
        return Ok(Served::Stored);
    }
    let source = unpacked_source(request, bc)?;
    let mut kept = None;
    stats::timed(Phase::Write, || {
        into_destination(request, into, size, |out| {
            let n = unpack(request, bc, tables, &source, out)?;
            if let Some(wanted) = &wanted {
                kept = stats::timed(Phase::Store, || wanted.keep(&out[..n]));
            }
            Ok(n)
        })
    })?;
    if let (Some(wanted), Some(kept)) = (wanted, kept) {
        wanted.put(kept);
    }
    tracing::trace!(
        options = format_args!("{options:#x}"),
        offset = request.offset,
        size,
        "dstorage: request done"
    );
    Ok(Served::Decoded)
}

/// The store's name for a request's file (none for a memory source).
fn file_id(request: &Request) -> Option<&store::FileId> {
    if request.options & MEMORY_SOURCE != 0 {
        return None;
    }
    // SAFETY: a file object we created; `QueuedRequest` holds a reference on
    // it until the request finishes.
    unsafe { &*request.source.cast::<Instance<File>>() }
        .state
        .id
        .as_ref()
}

/// A compressed request's source as the last stage takes it: read, and
/// with zlib before BCPack (the console's order) inflated.
fn unpacked_source(request: &Request, bc: u8) -> Result<SourceBytes, HRESULT> {
    let source = read_source(request).map_err(|hr| fail(request, hr, "reading the source"))?;
    if bc != 0 && request.options & ZLIB != 0 {
        let mut packed = TlsScratch::take(&MID_SCRATCH, request.intermediate_size as usize);
        let n = inflate(&source, &mut packed).map_err(|hr| fail(request, hr, "zlib"))?;
        packed.buf.truncate(n);
        return Ok(SourceBytes::Scratch(packed));
    }
    Ok(source)
}

/// The last stage into `out` (the destination's size): BCPack with
/// `tables`, else zlib. Returns the bytes it produced.
fn unpack(request: &Request, bc: u8, tables: Option<&Tables>, source: &[u8], out: &mut [u8]) -> Result<usize, HRESULT> {
    match tables {
        Some(tables) => stats::timed(Phase::Unpack, || bcpack::decode(bc, source, out, tables))
            .map(|()| out.len())
            .map_err(|e| fail(request, INVALID_DATA, &e.to_string())),
        None => inflate(source, out).map_err(|hr| fail(request, hr, "zlib")),
    }
}

/// Inflates a zlib stream into `out`, returning the bytes written. A stream
/// that ends short of `out` passes: the title's chunks fill it exactly, and
/// nothing says that is required.
fn inflate(source: &[u8], out: &mut [u8]) -> Result<usize, HRESULT> {
    let _zone = larp_tracy::zone!("dstorage: inflate");
    stats::timed(Phase::Inflate, || inflate_into(source, out))
}

/// The whole stream and its whole destination are at hand, so it is unpacked
/// in one call, with no window kept between calls (libdeflate). Bytes after
/// the stream's checksum are ignored; a stream that does not end in `source`,
/// does not fit `out`, names a preset dictionary or fails its checksum is
/// refused, as is a stream that is damaged.
fn inflate_into(source: &[u8], out: &mut [u8]) -> Result<usize, HRESULT> {
    thread_local! {
        static INFLATE: std::cell::RefCell<libdeflater::Decompressor> =
            std::cell::RefCell::new(libdeflater::Decompressor::new());
    }
    INFLATE.with_borrow_mut(|state| {
        state.zlib_decompress(source, out).map_err(|error| {
            tracing::debug!(%error, "dstorage: zlib stream");
            INVALID_DATA
        })
    })
}

/// The BCPack format's constant tables, parsed once for the process. If
/// they do not parse every BCPack request fails: one warning, then debug.
fn bcpack_tables() -> Result<&'static Tables, HRESULT> {
    static TABLES: OnceLock<Result<Tables, String>> = OnceLock::new();
    static WARNED: AtomicBool = AtomicBool::new(false);
    match TABLES.get_or_init(load_bcpack_tables) {
        Ok(tables) => Ok(tables),
        Err(why) if !WARNED.swap(true, Ordering::Relaxed) => {
            tracing::warn!("dstorage: BCPack requests fail: {why}");
            Err(E_NOTIMPL)
        }
        Err(_) => {
            tracing::trace!("dstorage: BCPack request failed: no tables");
            Err(E_NOTIMPL)
        }
    }
}

/// The tables larp ships with.
fn load_bcpack_tables() -> Result<Tables, String> {
    Tables::builtin().map_err(|e| format!("the built-in BCPack tables: {e}"))
}

/// A compressed request's source: borrowed from memory, or read from the
/// file into the worker's reusable thread-local scratch buffer.
fn read_source(request: &Request) -> Result<SourceBytes, HRESULT> {
    let _zone = larp_tracy::zone!("dstorage: read the source");
    let size = request.source_size as usize;
    if request.options & MEMORY_SOURCE != 0 {
        // SAFETY: the title's source holds `size` bytes until completion.
        let bytes = unsafe { std::slice::from_raw_parts(request.source.cast(), size) };
        return Ok(SourceBytes::Borrowed(bytes));
    }
    TlsScratch::read(request).map(SourceBytes::Scratch)
}

/// Fills `out` (the source size) from the request's file or memory.
fn read_into(request: &Request, out: &mut [u8]) -> Result<(), HRESULT> {
    let _zone = larp_tracy::zone!("dstorage: read");
    stats::timed(Phase::Read, || read_from(request, out))
}

fn read_from(request: &Request, out: &mut [u8]) -> Result<(), HRESULT> {
    if request.options & MEMORY_SOURCE != 0 {
        // SAFETY: the title's source holds `out.len()` bytes until completion.
        out.copy_from_slice(unsafe { std::slice::from_raw_parts(request.source.cast(), out.len()) });
        return Ok(());
    }
    // SAFETY: a file object we created; `QueuedRequest` holds a reference on
    // it until the request finishes.
    let state = &unsafe { &*request.source.cast::<Instance<File>>() }.state;
    let file = state.reader();
    let mut done = 0;
    loop {
        if done == out.len() {
            break Ok(());
        }
        match file.seek_read(&mut out[done..], request.offset + done as u64) {
            Ok(0) => break Err(END_OF_FILE),
            Ok(n) => done += n,
            Err(error) => break Err(from_win32(&error)),
        }
    }
}

/// Runs `fill` on the destination's first `len` bytes; `fill` returns how
/// many it produced. GPU-visible destinations are host memory like the
/// rest (GPU address = CPU address), so the address is written in place.
/// `into` is where the destination lies, asked at the request's enqueue
/// ([`Command::Read`]). One inside a mip handle's transient buffer
/// (`larp_gpu::mips::read_into`) is the layer's own memory: written
/// there, with nothing announced. One that is a handle, or that runs past
/// such a buffer, is no memory to write: the request fails.
fn into_destination(
    request: &Request,
    into: Option<&Destination>,
    len: usize,
    fill: impl FnOnce(&mut [u8]) -> Result<usize, HRESULT>,
) -> Result<(), HRESULT> {
    let _zone = larp_tracy::zone!("dstorage: into the destination");
    match into {
        Some(Destination::Title) => {}
        Some(Destination::Buffer(_)) => {
            // SAFETY: the buffer holds the request's `destination_size`
            // bytes, at least `len`, and the request's hold keeps them until
            // it has run.
            let out = unsafe { std::slice::from_raw_parts_mut(request.destination.cast::<u8>(), len) };
            return fill(out).map(drop);
        }
        // (None: a page destination, which `execute` fails before.)
        Some(Destination::Refused) | None => return Err(E_INVALIDARG),
    }
    // Opens the guarded blocks. `fill` writes from user mode (a file read is
    // read beside first, see `execute`), so a block guarded again meanwhile
    // faults into the guard instead of failing the write.
    larp_gpu::kernel_write_begins(request.destination as usize, len);
    // SAFETY: the title's destination holds `destination_size` bytes, at
    // least `len`, and nothing else writes it until completion.
    let out = unsafe { std::slice::from_raw_parts_mut(request.destination.cast::<u8>(), len) };
    let done = fill(out);
    // The GPU side is told the bytes changed once they are in: `fill` reads
    // the file and decodes, and told before it a submission or a texture
    // drain that began meanwhile took the destination half written, with
    // nothing to tell it again. (After a failure too: part may be written.)
    larp_gpu::kernel_wrote(request.destination as usize, len);
    done.map(drop)
}

/// Slots by the 2020 order, which the argument shapes at
/// the title's call sites match (0x18, 0x20, 0x30 and 0x40 are called).
/// Spare slots follow, as on the factory: a method a newer interface adds
/// logs its offset instead of jumping into whatever lies past the table.
static QUEUE_VTABLE: Methods<16> = Methods([
    missing::<0> as *const (),
    add_ref_instance::<Queue> as *const (),
    release::<Queue> as *const (),
    enqueue_request as *const (), // 0x18
    enqueue_status as *const (),  // 0x20
    missing::<5> as *const (),    // 0x28 (2020: fence signal)
    submit as *const (),          // 0x30
    missing::<7> as *const (),    // 0x38 (2020: cancel by tag)
    close as *const (),           // 0x40
    missing::<9> as *const (),    // 0x48 (2020: error event)
    missing::<10> as *const (),   // 0x50 (2020: error record)
    missing::<11> as *const (),   // 0x58 (2020: queue info)
    missing::<12> as *const (),
    missing::<13> as *const (),
    missing::<14> as *const (),
    missing::<15> as *const (),
]);

pub(crate) fn module() -> HleModule {
    HleModule {
        name: "dstorage",
        dlls: &["xcrdapi.dll"],
        exports: vec![hle_export!(DStorageGetFactory)],
    }
}

#[cfg(test)]
mod inflate_tests {
    use super::*;

    fn packed(bytes: &[u8], level: i32) -> Vec<u8> {
        let mut out = vec![0; zlib_rs::compress_bound(bytes.len())];
        let (stream, code) = zlib_rs::compress_slice(&mut out, bytes, zlib_rs::DeflateConfig::new(level));
        assert_eq!(code, zlib_rs::ReturnCode::Ok);
        stream.to_vec()
    }

    /// Runs, text and noise: matches, literals and stored blocks.
    fn mixed(len: usize) -> Vec<u8> {
        let mut x = 0x9e37_79b9u32;
        (0..len)
            .map(|i| {
                x ^= x << 13;
                x ^= x >> 17;
                x ^= x << 5;
                match i / 700 % 3 {
                    0 => (i / 90) as u8,
                    1 => b"the title's chunk "[i % 18],
                    _ => x as u8,
                }
            })
            .collect()
    }

    #[test]
    fn a_stream_gives_back_its_bytes() {
        for len in [0, 1, 2, 63, 64, 65, 4096, 65_535, 65_536, 300_001] {
            let bytes = mixed(len);
            for level in [0, 1, 6, 9] {
                let mut out = vec![0xcd; len];
                assert_eq!(inflate_into(&packed(&bytes, level), &mut out), Ok(len), "{len} bytes, level {level}");
                assert!(out == bytes, "{len} bytes, level {level}");
            }
        }
    }

    #[test]
    fn a_stream_that_ends_short_of_its_destination_passes() {
        let bytes = mixed(5000);
        let mut out = vec![0xcd; 9000];
        assert_eq!(inflate_into(&packed(&bytes, 6), &mut out), Ok(5000));
        assert!(out[..5000] == bytes);
    }

    #[test]
    fn bytes_after_the_stream_are_ignored() {
        let bytes = mixed(5000);
        let mut stream = packed(&bytes, 6);
        stream.extend_from_slice(&[0xee; 37]);
        let mut out = vec![0; 5000];
        assert_eq!(inflate_into(&stream, &mut out), Ok(5000));
        assert!(out == bytes);
    }

    #[test]
    fn a_stream_larger_than_its_destination_is_refused() {
        let stream = packed(&mixed(5000), 6);
        for room in [0, 1, 4999] {
            let mut out = vec![0; room];
            assert_eq!(inflate_into(&stream, &mut out), Err(INVALID_DATA), "{room} bytes of room");
        }
    }

    #[test]
    fn a_cut_or_damaged_stream_is_refused() {
        let bytes = mixed(5000);
        let stream = packed(&bytes, 6);
        let mut out = vec![0; 5000];
        for end in [0, 1, 2, 10, stream.len() / 2, stream.len() - 4, stream.len() - 1] {
            assert_eq!(inflate_into(&stream[..end], &mut out), Err(INVALID_DATA), "cut at {end}");
        }
        let mut checksum = stream.clone();
        *checksum.last_mut().unwrap() ^= 1;
        assert_eq!(inflate_into(&checksum, &mut out), Err(INVALID_DATA));
        let mut dictionary = stream.clone();
        // A well-formed header that asks for a preset dictionary.
        dictionary[..2].copy_from_slice(&[0x78, 0xbb]);
        assert_eq!(inflate_into(&dictionary, &mut out), Err(INVALID_DATA));
        // The thread's state serves the next stream after a refusal.
        assert_eq!(inflate_into(&stream, &mut out), Ok(5000));
        assert!(out == bytes);
    }
}

#[cfg(test)]
mod queue_tests {
    use super::*;

    #[test]
    fn invalid_source_errors_include_a_repair_hint() {
        assert!(failure_hint(INVALID_DATA).is_some_and(|hint| {
            hint.contains("compressed source") && hint.contains("verify its game files")
        }));
        assert!(failure_hint(END_OF_FILE).is_some_and(|hint| {
            hint.contains("requested range") && hint.contains("file size")
        }));
        assert_eq!(failure_hint(E_INVALIDARG), None);
    }

    /// The queue's table has spare slots past the 2020 ones, each its own
    /// logging stub, so a newer method never jumps past the table.
    #[test]
    fn the_queue_table_has_room_after_its_last_method() {
        let table = &QUEUE_VTABLE.0;
        assert!(table.len() >= 16, "{} slots", table.len());
        let spares = &table[12..];
        assert!(spares.iter().all(|f| !f.is_null()));
        for (i, f) in spares.iter().enumerate() {
            assert!(!spares[..i].contains(f), "spare slot {} repeats", 12 + i);
        }
    }

    #[test]
    fn the_staging_gate_charges_plain_files_and_the_overlapping_decode_buffers() {
        let base = Request {
            options: 0, destination: std::ptr::null_mut(), _page_offset: 0, destination_size: 64 << 20,
            source: std::ptr::null(), offset: 0, source_size: 8 << 20, intermediate_size: 24 << 20,
            tag: 0, name: std::ptr::null(),
        };
        let size = |options| staging_bytes(&Request { options, ..base });
        assert_eq!(size(0) * 4, STAGING);
        assert_eq!(size(MEMORY_SOURCE), 0);
        assert_eq!(size(ZLIB), 8 << 20);
        assert_eq!(size(ZLIB | 2), STAGING);
        assert_eq!(size(MEMORY_SOURCE | ZLIB | 2), 24 << 20);
    }

    /// Workers reading one file at once each read through a handle of
    /// their own, kept per worker slot without a mutex.
    #[test]
    fn concurrent_reads_of_a_file_take_handles_of_their_own() {
        let path = std::env::temp_dir().join(format!("larp-dstorage-readers-{}", std::process::id()));
        let bytes: Vec<u8> = (0..64u8).collect();
        std::fs::write(&path, &bytes).unwrap();
        let state = File {
            file: std::fs::File::open(&path).unwrap(),
            slots: OnceLock::new(),
            no_readers: AtomicBool::new(false),
            id: None,
        };
        let (mut a, mut b) = (state.reopen().unwrap(), state.reopen().unwrap());
        let handles = [state.file.as_raw_handle(), a.as_raw_handle(), b.as_raw_handle()];
        assert!(handles[0] != handles[1] && handles[0] != handles[2] && handles[1] != handles[2]);
        // Each its own file object (a duplicated handle would share one, and
        // its reads would still wait for each other): positions are apart.
        use std::io::Seek;
        a.seek(std::io::SeekFrom::Start(9)).unwrap();
        assert_eq!(b.stream_position().unwrap(), 0);
        drop((a, b));

        let file = Instance::create(Object::new("dstorage file", &FILE_VTABLE), state);
        let request = Request {
            options: 0, destination: std::ptr::null_mut(), _page_offset: 0, destination_size: 16,
            source: file.cast_const(), offset: 40, source_size: 16, intermediate_size: 0, tag: 0,
            name: std::ptr::null(),
        };
        READER_SLOT.set((0, 2));
        let mut out = [0u8; 16];
        assert_eq!(read_from(&request, &mut out), Ok(()));
        assert_eq!(out[..], bytes[40..56]);
        let mut past = [0u8; 32];
        assert_eq!(read_from(&request, &mut past), Err(END_OF_FILE));
        let mut request = request;
        let address = {
            let full = TlsScratch::read(&request).unwrap();
            assert_eq!(&*full, &bytes[40..56]);
            full.as_ptr()
        };
        request.source_size = 4;
        request.offset = 0;
        {
            let short = TlsScratch::read(&request).unwrap();
            assert_eq!(&*short, &bytes[..4]);
            assert_eq!(short.as_ptr(), address);
            assert!(short.buf.len() >= 16);
        }
        request.source_size = 16;
        {
            let again = TlsScratch::read(&request).unwrap();
            assert_eq!(again.as_ptr(), address);
            assert_eq!(&*again, &bytes[..16]);
        }
        request.offset = 40;
        request.source_size = 32;
        assert!(matches!(TlsScratch::read(&request), Err(END_OF_FILE)));
        request.offset = 1;
        request.source_size = 9;
        assert_eq!(&*TlsScratch::read(&request).unwrap(), &bytes[1..10]);
        request.source_size = 0;
        assert!(TlsScratch::read(&request).unwrap().is_empty());
        request.source_size = TLS_SCRATCH_CAP as u32 + 64;
        assert!(matches!(TlsScratch::read(&request), Err(END_OF_FILE)));
        SRC_SCRATCH.with(|cell| assert!(cell.borrow().capacity() <= TLS_SCRATCH_CAP));
        request.source_size = 12;
        assert_eq!(&*TlsScratch::read(&request).unwrap(), &bytes[1..13]);
        // SAFETY: created above and not shared.
        let slot0 = unsafe { &*file.cast::<Instance<File>>() }.state.reader().as_raw_handle();
        READER_SLOT.set((1, 2));
        // SAFETY: created above and not shared.
        let slot1 = unsafe { &*file.cast::<Instance<File>>() }.state.reader().as_raw_handle();
        assert_ne!(slot0, slot1);
        READER_SLOT.set((0, 0));
        release::<File>(file.cast());
        std::fs::remove_file(&path).unwrap();
    }

    /// Only a drive known not to seek reads side by side: one that seeks,
    /// or one the host can't tell, keeps reading through its one handle.
    #[test]
    fn only_a_drive_known_not_to_seek_reads_side_by_side() {
        let path = std::env::temp_dir().join(format!("larp-dstorage-seeks-{}", std::process::id()));
        let bytes: Vec<u8> = (0..64u8).collect();
        std::fs::write(&path, &bytes).unwrap();
        for (seeks, side_by_side) in [(Some(false), true), (Some(true), false), (None, false)] {
            let state = File::new(std::fs::File::open(&path).unwrap(), seeks, None);
            assert_eq!(state.reopen().is_some(), side_by_side, "{seeks:?}");
            let base_handle = state.file.as_raw_handle();
            let file = Instance::create(Object::new("dstorage file", &FILE_VTABLE), state);
            let request = Request {
                options: 0, destination: std::ptr::null_mut(), _page_offset: 0, destination_size: 16,
                source: file.cast_const(), offset: 8, source_size: 16, intermediate_size: 0, tag: 0,
                name: std::ptr::null(),
            };
            let mut out = [0u8; 16];
            assert_eq!(read_from(&request, &mut out), Ok(()));
            assert_eq!(out[..], bytes[8..24]);
            // A reopened handle is stored in the slot; none is opened on seek-penalty drives.
            // SAFETY: created above and not shared.
            let used_handle = unsafe { &*file.cast::<Instance<File>>() }.state.reader().as_raw_handle();
            assert_eq!(used_handle != base_handle, side_by_side, "{seeks:?}");
            release::<File>(file.cast());
        }

        // The real query, through `open_file`: the file starts the way
        // `File::new` says for whatever this drive answers.
        use std::os::windows::ffi::OsStrExt;
        let wide: Vec<u16> = path.as_os_str().encode_wide().chain([0]).collect();
        let mut raw = std::ptr::null_mut();
        assert_eq!(open_file(std::ptr::null(), wide.as_ptr(), std::ptr::null(), &mut raw), 0);
        // SAFETY: just created and not shared.
        let state = &unsafe { &*raw.cast::<Instance<File>>() }.state;
        assert_eq!(state.no_readers.load(Ordering::Relaxed), seek_penalty(&state.file) != Some(false));
        release::<File>(raw.cast());
        std::fs::remove_file(&path).unwrap();
    }

    /// A file the host refuses to reopen (here: held without sharing)
    /// stops trying and reads through its own handle, to the end and past.
    #[test]
    fn a_file_that_cannot_be_reopened_reads_through_its_own_handle() {
        use std::os::windows::fs::OpenOptionsExt;
        let path = std::env::temp_dir().join(format!("larp-dstorage-unshared-{}", std::process::id()));
        let bytes: Vec<u8> = (0..64u8).collect();
        std::fs::write(&path, &bytes).unwrap();
        let state = File {
            file: std::fs::OpenOptions::new().read(true).share_mode(0).open(&path).unwrap(),
            slots: OnceLock::new(),
            no_readers: AtomicBool::new(false),
            id: None,
        };
        let base_handle = state.file.as_raw_handle();
        assert!(state.reopen().is_none());
        assert!(state.no_readers.load(Ordering::Relaxed));

        let file = Instance::create(Object::new("dstorage file", &FILE_VTABLE), state);
        let request = |offset| Request {
            options: 0, destination: std::ptr::null_mut(), _page_offset: 0, destination_size: 16,
            source: file.cast_const(), offset, source_size: 16, intermediate_size: 0, tag: 0,
            name: std::ptr::null(),
        };
        for _ in 0..2 {
            let mut out = [0u8; 16];
            assert_eq!(read_from(&request(48), &mut out), Ok(()));
            assert_eq!(out[..], bytes[48..64]);
            assert_eq!(read_from(&request(56), &mut out), Err(END_OF_FILE));
        }
        // SAFETY: created above and not shared.
        assert_eq!(unsafe { &*file.cast::<Instance<File>>() }.state.reader().as_raw_handle(), base_handle);
        release::<File>(file.cast());
        std::fs::remove_file(&path).unwrap();
    }

    // The cancellation test manually dequeues the global scheduler's
    // next job. Do not let it steal a live file read belonging to a
    // parallel test. Other real submitters may still run concurrently.
    static TEST_SUBMIT: std::sync::RwLock<()> = std::sync::RwLock::new(());

    fn queue_for_test() -> *mut Instance<Queue> {
        let desc = QueueDesc { source_type: 0, capacity: 8, priority: 0, name: std::ptr::null(), unknown: 1 };
        let mut raw = std::ptr::null_mut();
        assert_eq!(create_queue(std::ptr::null(), &desc, std::ptr::null(), &mut raw), S_OK);
        raw.cast()
    }

    #[test]
    fn cancelling_a_queue_leaves_an_overlapping_running_read_protected() {
        let _submit = TEST_SUBMIT.write().unwrap_or_else(|e| e.into_inner());
        let (a, b) = (queue_for_test(), queue_for_test());
        let mut bytes = [0u8; 96];
        let source = [1u8; 32];
        let at = bytes.as_ptr() as usize;
        let r = Request {
            options: MEMORY_SOURCE, destination: bytes.as_mut_ptr().cast(), _page_offset: 0, destination_size: 32,
            source: source.as_ptr().cast(), offset: 0, source_size: 32, intermediate_size: 0, tag: 0, name: std::ptr::null(),
        };
        enqueue_request(a, &r);
        enqueue_request(b, &r);
        enqueue_request(b, &Request { destination: bytes[64..].as_mut_ptr().cast(), ..r });
        assert!(destination_in_flight(at + 64, 32));

        let scheduler = scheduler().unwrap();
        let job = {
            let mut lanes = scheduler.lock();
            // SAFETY: the test holds its newly created queue until `release`.
            let id = unsafe { (*a).state.id };
            lanes.submit(id);
            assert!(lanes.destinations.meets(at, 32));
            let job = lanes.start().expect("the submitted read");
            assert_eq!(job.lane, id);
            job
        };
        close(b);
        assert!(!destination_in_flight(at + 64, 32));
        assert!(destination_in_flight(at + 31, 1));
        scheduler.lock().finish(&job, Err(E_INVALIDARG));
        assert!(!destination_in_flight(at, 32));
        release(a);
        release(b);
    }

    #[test]
    fn dstorage_workers_are_capped_by_installed_memory() {
        assert_eq!(dstorage_workers_for(Some(15), 16), 4);
        assert_eq!(dstorage_workers_for(Some(16), 16), 4);
        assert_eq!(dstorage_workers_for(Some(17), 16), 6);
        assert_eq!(dstorage_workers_for(Some(23), 16), 6);
        assert_eq!(dstorage_workers_for(Some(24), 16), 6);
        assert_eq!(dstorage_workers_for(Some(25), 16), 12);
        assert_eq!(dstorage_workers_for(Some(31), 24), 12);
        assert_eq!(dstorage_workers_for(Some(32), 16), 12);
        assert_eq!(dstorage_workers_for(Some(33), 32), 16);
        assert_eq!(dstorage_workers_for(Some(63), 32), 16);
        assert_eq!(dstorage_workers_for(Some(64), 32), 16);
        assert_eq!(dstorage_workers_for(Some(65), 32), 24);
        assert_eq!(dstorage_workers_for(Some(128), 32), 24);
        assert_eq!(dstorage_workers_for(None, 12), 8);
        assert_eq!(dstorage_workers_for(Some(32), 4), 4);
        assert_eq!(dstorage_workers_for(Some(16), 0), 1);
    }

    #[test]
    fn completion_wakes_all_registered_waiters_under_the_lanes_lock() {
        let scheduler = Scheduler {
            lanes: Mutex::new(test_lanes(1)),
            work: Condvar::new(),
            finished: Condvar::new(),
        };
        std::thread::scope(|scope| {
            let (tx, rx) = std::sync::mpsc::channel();
            for _ in 0..4 {
                let ready = tx.clone();
                let scheduler = &scheduler;
                scope.spawn(move || {
                    let mut lanes = scheduler.lock();
                    ready.send(()).unwrap();
                    while lanes.next_id == 0 {
                        lanes = scheduler.wait_finished(lanes);
                    }
                });
            }
            drop(tx);
            for _ in 0..4 {
                rx.recv().unwrap();
            }
            let mut lanes = scheduler.lock();
            let registered = lanes.finished_waiters;
            lanes.next_id = 1;
            scheduler.notify_finished(&lanes);
            if registered != 4 {
                scheduler.finished.notify_all();
            }
            assert_eq!(registered, 4);
        });
        assert_eq!(scheduler.lock().finished_waiters, 0);
    }

    fn test_lanes(staging: u64) -> Lanes {
        Lanes {
            lanes: HashMap::new(),
            destinations: Default::default(),
            next_id: 0,
            next_seq: 0,
            staged: 0,
            staging,
            starved: false,
            finished_waiters: 0,
            blocked: None,
            clock: [0; PRIORITY_CLASSES],
            now: 0,
            lane_now: [0; PRIORITY_CLASSES],
            #[cfg(feature = "diagnostics")]
            last_submit: None,
        }
    }

    fn test_req(source_size: u32, options: u64) -> Request {
        Request {
            options,
            destination: std::ptr::null_mut(),
            _page_offset: 0,
            destination_size: source_size,
            source: std::ptr::null(),
            offset: 0,
            source_size,
            intermediate_size: 0,
            tag: 0,
            name: std::ptr::null(),
        }
    }

    #[test]
    fn submit_keeps_command_capacity_and_global_read_order_across_batches() {
        let mut lanes = test_lanes(32 << 20);
        lanes.lanes.insert(1, Lane::new(0, 8));
        lanes.lanes.insert(2, Lane::new(0, 8));
        let mut capacity = None;
        let mut address = None;
        for (batch, id) in [1, 2, 1].into_iter().enumerate() {
            {
                let lane = lanes.lanes.get_mut(&id).unwrap();
                let mut unsub = lane.unsubmitted.lock().unwrap();
                for item in 0..4 {
                    let mut request = test_req(16, 0);
                    request.tag = (batch * 4 + item) as u64;
                    unsub.commands.push(Command::Read(QueuedRequest::new(request), None));
                }
                if id == 1 {
                    let held = *capacity.get_or_insert(unsub.commands.capacity());
                    let at = *address.get_or_insert(unsub.commands.as_ptr());
                    assert_eq!(unsub.commands.capacity(), held);
                    assert_eq!(unsub.commands.as_ptr(), at);
                }
            }
            lanes.submit(id);
            let lane = &lanes.lanes[&id];
            let unsub = lane.unsubmitted.lock().unwrap();
            assert!(unsub.commands.is_empty());
            if id == 1 {
                assert_eq!(unsub.commands.capacity(), capacity.unwrap());
                assert_eq!(unsub.commands.as_ptr(), address.unwrap());
            }
        }
        assert_eq!(lanes.next_seq, 12);
        let mut reads: Vec<_> = lanes.lanes.values().flat_map(|lane| {
            lane.reads.iter().map(|(seq, request, _, _)| (*seq, request.tag))
        }).collect();
        reads.sort_unstable();
        assert_eq!(reads, (0..12).map(|n| (n, n)).collect::<Vec<_>>());
        lanes.submit(1);
        assert_eq!(lanes.next_seq, 12);
        assert_eq!(lanes.lanes[&1].unsubmitted.lock().unwrap().commands.capacity(), capacity.unwrap());
    }

    fn status_array_for_test(count: u32) -> Array {
        let mut raw = std::ptr::null_mut();
        assert_eq!(create_status_array(std::ptr::null(), count, std::ptr::null(), std::ptr::null(), &mut raw), S_OK);
        raw.cast()
    }

    fn test_status(array: Array, index: u32) -> Command {
        add_ref_instance(array);
        unsafe { &*array }.state.entries[index as usize].store(E_PENDING, Ordering::Release);
        Command::Status(Status { array, index })
    }

    #[cfg(feature = "diagnostics")]
    #[test]
    fn backlog_counts_reads_and_ages_the_oldest_unwritten_status_entry() {
        let array = status_array_for_test(2);
        let mut lanes = test_lanes(32 << 20);
        lanes.lanes.insert(1, Lane::new(0, 8));
        lanes.lanes.insert(2, Lane::new(2, 8));
        let fresh = lanes.backlog(std::time::Instant::now(), 4);
        assert_eq!((fresh.last_submit, fresh.unsubmitted), (None, 0));
        assert!(
            fresh
                .to_string()
                .ends_with("every submitted status entry written, no Submit yet"),
            "{fresh}"
        );
        {
            let lane = lanes.lanes.get_mut(&1).unwrap();
            let mut unsub = lane.unsubmitted.lock().unwrap();
            unsub.commands
                .push(Command::Read(QueuedRequest::new(test_req(16, 0)), None));
            unsub.commands
                .push(Command::Read(QueuedRequest::new(test_req(16, 0)), None));
            unsub.commands.push(test_status(array, 0));
        }
        lanes.submit(1);
        let submitted = std::time::Instant::now();
        let first_batch = lanes.backlog(submitted, 4);
        // The batch begins at or before submission of its first status.
        assert!(first_batch.last_submit.unwrap() >= first_batch.oldest_status.unwrap());
        {
            let lane = lanes.lanes.get_mut(&2).unwrap();
            let mut unsub = lane.unsubmitted.lock().unwrap();
            unsub.commands
                .push(Command::Read(QueuedRequest::new(test_req(16, 0)), None));
            unsub.commands.push(test_status(array, 1));
        }
        lanes.submit(2);
        // Enqueued, not submitted: counted apart.
        lanes
            .lanes
            .get_mut(&2)
            .unwrap()
            .unsubmitted
            .lock()
            .unwrap()
            .commands
            .push(Command::Read(QueuedRequest::new(test_req(16, 0)), None));
        let first = lanes.start().unwrap();
        let later = submitted + std::time::Duration::from_millis(300);
        let backlog = lanes.backlog(later, 4);
        assert_eq!(
            (
                backlog.waiting,
                backlog.running,
                backlog.unsubmitted,
                backlog.workers
            ),
            (2, 1, 1, 4)
        );
        let oldest = backlog.oldest_status.unwrap();
        assert!(
            oldest >= std::time::Duration::from_millis(300),
            "{oldest:?}"
        );
        assert!(oldest < std::time::Duration::from_secs(5), "{oldest:?}");
        let last = backlog.last_submit.unwrap();
        assert!(last <= oldest, "{last:?} {oldest:?}");
        let line = backlog.to_string();
        assert!(
            line.starts_with(
                "DirectStorage 2 reads waiting, 1 running on 4 workers, 1 enqueued and not submitted, \
                 oldest unwritten status entry submitted "
            ) && line.contains(" ms ago, last Submit ")
                && line.ends_with(" ms ago"),
            "{line}"
        );
        lanes.finish(&first, Ok(()));
        while let Some(job) = lanes.start() {
            lanes.finish(&job, Ok(()));
        }
        lanes.lanes.get_mut(&2).unwrap().unsubmitted.lock().unwrap().commands.clear();
        let backlog = lanes.backlog(later, 4);
        assert_eq!(
            (
                backlog.waiting,
                backlog.running,
                backlog.unsubmitted,
                backlog.oldest_status
            ),
            (0, 0, 0, None)
        );
        let line = backlog.to_string();
        assert!(
            line.starts_with(
                "DirectStorage 0 reads waiting, 0 running on 4 workers, 0 enqueued and not submitted, \
                 every submitted status entry written, last Submit "
            ),
            "{line}"
        );
        release(array);
    }

    #[test]
    fn repeated_submit_preserves_status_boundaries_and_releases_status_ownership() {
        let array = status_array_for_test(2);
        let mut lanes = test_lanes(32 << 20);
        lanes.lanes.insert(1, Lane::new(0, 8));
        for _ in 0..3 {
            {
                let lane = lanes.lanes.get_mut(&1).unwrap();
                let mut unsub = lane.unsubmitted.lock().unwrap();
                unsub.commands.push(Command::Read(QueuedRequest::new(test_req(16, 0)), None));
                unsub.commands.push(test_status(array, 0));
                unsub.commands.push(Command::Read(QueuedRequest::new(test_req(16, 0)), None));
                unsub.commands.push(test_status(array, 1));
            }
            lanes.submit(1);
            assert_eq!(unsafe { &*array }.refs.load(Ordering::Acquire), 3);
            let first = lanes.start().unwrap();
            let second = lanes.start().unwrap();
            lanes.finish(&second, Err(E_INVALIDARG));
            assert_eq!(status_result(array, 0), E_PENDING);
            assert_eq!(status_result(array, 1), E_PENDING);
            lanes.finish(&first, Ok(()));
            assert_eq!(status_result(array, 0), S_OK);
            assert_eq!(status_result(array, 1), E_INVALIDARG);
            assert_eq!(unsafe { &*array }.refs.load(Ordering::Acquire), 1);
            assert!(lanes.lanes[&1].statuses.is_empty());
            assert!(lanes.lanes[&1].running.is_empty());
        }
        release(array);
    }

    #[test]
    fn closing_unsubmitted_status_releases_ownership_without_completing_it() {
        let queue = queue_for_test();
        let array = status_array_for_test(1);
        enqueue_status(queue, array, 0);
        assert_eq!(unsafe { &*array }.refs.load(Ordering::Acquire), 2);
        close(queue);
        assert_eq!(status_result(array, 0), E_PENDING);
        assert_eq!(unsafe { &*array }.refs.load(Ordering::Acquire), 1);
        release(queue);
        release(array);
    }

    include!("dstorage/submit_bench.rs");

    fn push_read(lanes: &mut Lanes, id: u64, source_size: u32) {
        lanes
            .lanes
            .get_mut(&id)
            .unwrap()
            .unsubmitted
            .lock()
            .unwrap()
            .commands
            .push(Command::Read(QueuedRequest::new(test_req(source_size, ZLIB)), None));
        lanes.submit(id);
    }

    #[test]
    fn queue_priority_preserves_all_four_console_classes() {
        let classes = [-1, 0, 1, 2].map(|priority| Lane::new(priority, 8).class);
        assert_eq!(classes, [0, 1, 2, 3]);
        assert_eq!(Lane::new(i8::MIN, 8).class, 0);
        assert_eq!(Lane::new(i8::MAX, 8).class, 3);
    }

    #[test]
    fn realtime_lane_has_its_own_virtual_clock_after_high_starts() {
        let mut lanes = test_lanes(32 << 20);
        lanes.lanes.insert(1, Lane::new(1, 8));
        lanes.lanes.insert(2, Lane::new(1, 8));
        lanes.lanes.insert(3, Lane::new(2, 8));
        push_read(&mut lanes, 1, 1 << 20);
        push_read(&mut lanes, 2, 1 << 20);
        push_read(&mut lanes, 3, 1 << 20);

        // The first high-priority request ties at virtual time zero and starts
        // before real-time. Once high advances its class clock, real-time must
        // win before another high lane; the old three-class clamp merged them.
        let high = lanes.start().expect("high-priority request starts");
        assert_eq!(high.lane, 1);
        lanes.finish(&high, Ok(()));

        let realtime = lanes.start().expect("real-time request starts next");
        assert_eq!(realtime.lane, 3);
        lanes.finish(&realtime, Ok(()));
    }

    #[test]
    fn start_bypasses_head_of_line_blocking_across_lanes_and_allows_first_large_request() {
        let mut lanes = test_lanes(16 << 20);
        lanes.lanes.insert(1, Lane::new(1, 8));
        lanes.lanes.insert(2, Lane::new(0, 8));

        // First large request (> staging) is still allowed when staged == 0.
        push_read(&mut lanes, 1, 20 << 20);
        let mut large = lanes.start().expect("first large request allowed");
        assert_eq!(large.lane, 1);
        assert_eq!(lanes.staged, 20 << 20);
        lanes.release_staging(&mut large);
        assert_eq!(lanes.staged, 0);
        assert_eq!(large.staging, 0);
        lanes.finish(&large, Ok(()));
        assert_eq!(lanes.staged, 0);

        // Hold 10 MiB in flight; high-priority lane 1 wants 12 MiB (doesn't fit),
        // normal-priority lane 2 wants 4 MiB (fits) -> lane 2 starts instead of HoL blocking.
        push_read(&mut lanes, 2, 10 << 20);
        let hold = lanes.start().expect("10 MiB request fits");
        assert_eq!(lanes.staged, 10 << 20);

        push_read(&mut lanes, 1, 12 << 20);
        push_read(&mut lanes, 2, 4 << 20);

        let small = lanes.start().expect("smaller lane 2 request bypasses HoL");
        assert_eq!(small.lane, 2);
        assert_eq!(lanes.staged, 14 << 20);
        assert!(!lanes.starved);

        // Now only lane 1's 12 MiB remains and doesn't fit -> starved.
        assert!(lanes.start().is_none());
        assert!(lanes.starved);

        lanes.finish(&hold, Ok(()));
        lanes.finish(&small, Ok(()));
        assert_eq!(lanes.staged, 0);
        let now_fits = lanes.start().expect("lane 1 fits once staging freed");
        assert_eq!(now_fits.lane, 1);
        lanes.finish(&now_fits, Ok(()));
    }

    #[test]
    fn start_prevents_hol_starvation_under_sustained_small_requests() {
        // 1. Sustained stream of small requests while a holding job keeps staging > 0.
        let mut lanes = test_lanes(16 << 20);
        lanes.lanes.insert(1, Lane::new(1, 32));
        lanes.lanes.insert(2, Lane::new(0, 64));

        push_read(&mut lanes, 2, 10 << 20);
        let hold = lanes.start().expect("10 MiB hold starts");
        assert_eq!(lanes.staged, 10 << 20);

        push_read(&mut lanes, 1, 12 << 20);
        for _ in 0..8 {
            push_read(&mut lanes, 2, 2 << 20);
        }

        let mut bypasses = 0usize;
        for _ in 0..(MAX_HOL_BYPASS + 4) {
            if let Some(job) = lanes.start() {
                assert_eq!(job.lane, 2, "only small fitting requests may bypass hold");
                bypasses += 1;
                lanes.finish(&job, Ok(()));
                push_read(&mut lanes, 2, 2 << 20);
            } else {
                assert!(lanes.starved);
                break;
            }
        }
        assert_eq!(bypasses, MAX_HOL_BYPASS);

        lanes.finish(&hold, Ok(()));
        assert_eq!(lanes.staged, 0);
        let large = lanes
            .start()
            .expect("blocked large winner starts immediately after drain");
        assert_eq!(large.lane, 1);
        assert_eq!(large.staging, 12 << 20);
        lanes.finish(&large, Ok(()));

        // 2. Partial drain where hold finishes while a 6 MiB bypass stays in flight:
        //    subsequent 6 MiB requests cannot keep staged >= 6 MiB forever.
        let mut lanes = test_lanes(16 << 20);
        lanes.lanes.insert(1, Lane::new(1, 32));
        lanes.lanes.insert(2, Lane::new(0, 64));

        push_read(&mut lanes, 2, 8 << 20);
        let hold = lanes.start().expect("8 MiB hold starts");
        push_read(&mut lanes, 1, 12 << 20);
        push_read(&mut lanes, 2, 6 << 20);
        push_read(&mut lanes, 2, 6 << 20);

        let mut in_flight = lanes.start().expect("first 6 MiB bypasses hold");
        assert_eq!(in_flight.lane, 2);
        lanes.finish(&hold, Ok(()));
        assert_eq!(lanes.staged, 6 << 20);

        let mut total_bypasses = 1usize;
        for _ in 0..MAX_HOL_BYPASS {
            push_read(&mut lanes, 2, 6 << 20);
            if let Some(next) = lanes.start() {
                assert_eq!(next.lane, 2);
                total_bypasses += 1;
                lanes.finish(&in_flight, Ok(()));
                in_flight = next;
            } else {
                assert!(lanes.starved);
                break;
            }
        }
        assert_eq!(total_bypasses, MAX_HOL_BYPASS);
        assert!(lanes.start().is_none());
        assert!(lanes.starved);

        lanes.finish(&in_flight, Ok(()));
        assert_eq!(lanes.staged, 0);
        let large = lanes
            .start()
            .expect("12 MiB winner starts once remaining bypass drains");
        assert_eq!(large.lane, 1);
        lanes.finish(&large, Ok(()));

        // 3. Oversized winner (> staging) still starts at staged == 0 even with small stream.
        let mut lanes = test_lanes(16 << 20);
        lanes.lanes.insert(1, Lane::new(1, 32));
        lanes.lanes.insert(2, Lane::new(0, 64));

        push_read(&mut lanes, 2, 10 << 20);
        let hold = lanes.start().expect("10 MiB hold starts");
        push_read(&mut lanes, 1, 20 << 20);
        for _ in 0..8 {
            push_read(&mut lanes, 2, 2 << 20);
        }

        for _ in 0..MAX_HOL_BYPASS {
            let job = lanes.start().expect("bypass within budget");
            assert_eq!(job.lane, 2);
            lanes.finish(&job, Ok(()));
            push_read(&mut lanes, 2, 2 << 20);
        }
        assert!(lanes.start().is_none());
        assert!(lanes.starved);

        lanes.finish(&hold, Ok(()));
        assert_eq!(lanes.staged, 0);
        let oversized = lanes
            .start()
            .expect("oversized request starts when staged == 0");
        assert_eq!(oversized.lane, 1);
        assert_eq!(lanes.staged, 20 << 20);
        lanes.finish(&oversized, Ok(()));

        let resumed = lanes
            .start()
            .expect("small stream resumes once oversized finishes");
        assert_eq!(resumed.lane, 2);
        lanes.finish(&resumed, Ok(()));
    }

    /// One at a time for the tests that hand out a mip buffer. They ask
    /// `larp_gpu::mips` what lies at their buffer's address after it is
    /// freed, and that table is the process's: run together, one test's new
    /// buffer can be given the address another's has just left, which then
    /// reads as a buffer where the test expects the title's own memory.
    fn mip_buffers() -> std::sync::MutexGuard<'static, ()> {
        static ONE: std::sync::Mutex<()> = std::sync::Mutex::new(());
        ONE.lock().unwrap_or_else(|e| e.into_inner())
    }

    fn mip_handle_with_buffer(len: u64) -> (u64, *mut u8) {
        let handle = larp_gpu::mips::hand_out(&larp_gpu::mips::Range {
            kind: larp_gpu::mips::Kind::Whole,
            texinfo: 0x1000,
            class: 0,
            desc: [0; 14],
            first: 0,
            size: len,
            cpu_read: true,
            shifted: false,
            content: None,
        });
        let ptr = larp_gpu::mips::read_into(handle, 0, len);
        larp_gpu::mips::issued(handle);
        assert!(larp_gpu::mips::reads_pending(handle));
        assert!(matches!(
            larp_gpu::mips::destination(ptr as usize, len as usize),
            Destination::Buffer(_)
        ));
        (handle, ptr)
    }

    #[test]
    fn close_lane_releases_unsubmitted_mip_destinations() {
        let _one = mip_buffers();
        let q = queue_for_test();
        let (handle, ptr) = mip_handle_with_buffer(64);
        let req = Request {
            options: MEMORY_SOURCE,
            destination: ptr.cast(),
            _page_offset: 0,
            destination_size: 64,
            source: std::ptr::null(),
            offset: 0,
            source_size: 64,
            intermediate_size: 0,
            tag: 0,
            name: std::ptr::null(),
        };
        enqueue_request(q, &req);
        close(q);

        assert!(
            !larp_gpu::mips::reads_pending(handle),
            "closing a queue with an unsubmitted mip read must land it failed"
        );
        assert!(
            matches!(larp_gpu::mips::destination(ptr as usize, 64), Destination::Title),
            "transient mip buffer must be removed after unsubmitted read is dropped"
        );
        larp_gpu::mips::release(handle);
        release(q);
    }

    #[test]
    fn close_lane_releases_submitted_unstarted_mip_destinations() {
        let _submit = TEST_SUBMIT.read().unwrap_or_else(|e| e.into_inner());
        let _one = mip_buffers();
        let q = queue_for_test();
        let (handle, ptr) = mip_handle_with_buffer(64);
        let scheduler = scheduler().unwrap();

        // Reserve 1 byte of staging while submitting a read whose staging size
        // equals `lanes.staging`, so workers cannot start it before `close(q)`
        // drains `lane.reads` (without blocking other tests' 0-staging reads).
        let source_size = {
            let mut lanes = scheduler.lock();
            lanes.staged += 1;
            u32::try_from(lanes.staging.max(1)).unwrap_or(u32::MAX)
        };

        let req = Request {
            options: 0,
            destination: ptr.cast(),
            _page_offset: 0,
            destination_size: 64,
            source: std::ptr::null(),
            offset: 0,
            source_size,
            intermediate_size: 0,
            tag: 0,
            name: std::ptr::null(),
        };
        enqueue_request(q, &req);
        {
            let mut lanes = scheduler.lock();
            // SAFETY: test holds `q` until `release(q)`.
            let q_id = unsafe { (*q).state.id };
            lanes.submit(q_id);
            assert_eq!(lanes.lanes[&q_id].reads.len(), 1);
        }

        close(q);
        {
            let mut lanes = scheduler.lock();
            lanes.staged -= 1;
            scheduler.work.notify_all();
        }

        assert!(
            !larp_gpu::mips::reads_pending(handle),
            "closing a queue with a submitted unstarted mip read must land it failed"
        );
        assert!(
            matches!(larp_gpu::mips::destination(ptr as usize, 64), Destination::Title),
            "transient mip buffer must be removed after queued read is dropped"
        );
        larp_gpu::mips::release(handle);
        release(q);
    }

    #[test]
    fn enqueue_on_closed_queue_releases_mip_destination() {
        let _one = mip_buffers();
        let q = queue_for_test();
        close(q);

        let (handle, ptr) = mip_handle_with_buffer(64);
        let req = Request {
            options: MEMORY_SOURCE,
            destination: ptr.cast(),
            _page_offset: 0,
            destination_size: 64,
            source: std::ptr::null(),
            offset: 0,
            source_size: 64,
            intermediate_size: 0,
            tag: 0,
            name: std::ptr::null(),
        };
        enqueue_request(q, &req);

        assert!(
            !larp_gpu::mips::reads_pending(handle),
            "enqueueing onto an already-closed queue must land the mip destination failed"
        );
        assert!(
            matches!(larp_gpu::mips::destination(ptr as usize, 64), Destination::Title),
            "transient mip buffer must be removed when enqueue drops a read on a closed queue"
        );
        larp_gpu::mips::release(handle);
        release(q);
    }

    fn open_file_for_test(path: &std::path::Path) -> *mut Instance<File> {
        use std::os::windows::ffi::OsStrExt;
        let wide: Vec<u16> = path.as_os_str().encode_wide().chain([0]).collect();
        let mut raw = std::ptr::null_mut();
        assert_eq!(open_file(std::ptr::null(), wide.as_ptr(), std::ptr::null(), &mut raw), S_OK);
        raw.cast()
    }

    #[test]
    fn file_read_completes_after_title_releases_file_handle() {
        let _submit = TEST_SUBMIT.read().unwrap_or_else(|e| e.into_inner());
        let path = std::env::temp_dir().join(format!("larp-dstorage-file-addref-{}", std::process::id()));
        let expected: Vec<u8> = (0..64u8).map(|b| b.wrapping_mul(3).wrapping_add(7)).collect();
        std::fs::write(&path, &expected).unwrap();

        let file = open_file_for_test(&path);
        // SAFETY: newly created file with refcount 1.
        assert_eq!(unsafe { &*file }.refs.load(Ordering::Acquire), 1);

        let q = queue_for_test();
        let array = status_array_for_test(1);
        let mut out = [0u8; 32];
        let req = Request {
            options: 0,
            destination: out.as_mut_ptr().cast(),
            _page_offset: 0,
            destination_size: out.len() as u32,
            source: file.cast(),
            offset: 16,
            source_size: out.len() as u32,
            intermediate_size: 0,
            tag: 0,
            name: std::ptr::null(),
        };
        enqueue_request(q, &req);
        // SAFETY: queue now holds a second reference on `file`.
        assert_eq!(unsafe { &*file }.refs.load(Ordering::Acquire), 2);

        // Title drops its own reference immediately after enqueueing, before Submit.
        assert_eq!(release::<File>(file), 1);

        enqueue_status(q, array, 0);
        submit(q);

        let deadline = std::time::Instant::now() + std::time::Duration::from_secs(5);
        while !is_complete(array, 0) {
            assert!(std::time::Instant::now() < deadline, "file read did not complete in time");
            std::thread::sleep(std::time::Duration::from_millis(1));
        }

        assert_eq!(status_result(array, 0), S_OK);
        assert_eq!(&out[..], &expected[16..48]);
        // `open_file` opens without `FILE_SHARE_DELETE`; immediate removal proves
        // the worker released the last `IDStorageFile` reference and closed its
        // OS handles before publishing status completion.
        std::fs::remove_file(&path).unwrap();

        release(array);
        release(q);
    }

    #[test]
    fn closing_queue_and_closed_enqueue_release_file_reference() {
        let _submit = TEST_SUBMIT.read().unwrap_or_else(|e| e.into_inner());
        let path = std::env::temp_dir().join(format!("larp-dstorage-file-close-{}", std::process::id()));
        std::fs::write(&path, [0x5Au8; 64]).unwrap();
        let file = open_file_for_test(&path);

        let make_req = |options: u64, source_size: u32| Request {
            options,
            destination: std::ptr::null_mut(),
            _page_offset: 0,
            destination_size: source_size,
            source: file.cast(),
            offset: 0,
            source_size,
            intermediate_size: 0,
            tag: 0,
            name: std::ptr::null(),
        };

        // 1. Unsubmitted file read dropped by `close(q)` releases its reference.
        let q1 = queue_for_test();
        enqueue_request(q1, &make_req(0, 16));
        assert_eq!(unsafe { &*file }.refs.load(Ordering::Acquire), 2);
        close(q1);
        assert_eq!(unsafe { &*file }.refs.load(Ordering::Acquire), 1);
        release(q1);

        // 2. Submitted-but-unstarted file read dropped by `close(q)` releases its reference.
        let q2 = queue_for_test();
        let scheduler = scheduler().unwrap();
        let source_size = {
            let mut lanes = scheduler.lock();
            lanes.staged += 1;
            u32::try_from(lanes.staging.max(1)).unwrap_or(u32::MAX)
        };
        enqueue_request(q2, &make_req(0, source_size));
        assert_eq!(unsafe { &*file }.refs.load(Ordering::Acquire), 2);
        {
            let mut lanes = scheduler.lock();
            // SAFETY: test holds `q2` until `release(q2)`.
            let q_id = unsafe { (*q2).state.id };
            lanes.submit(q_id);
            assert_eq!(lanes.lanes[&q_id].reads.len(), 1);
        }
        close(q2);
        {
            let mut lanes = scheduler.lock();
            lanes.staged -= 1;
            scheduler.work.notify_all();
        }
        assert_eq!(unsafe { &*file }.refs.load(Ordering::Acquire), 1);
        release(q2);

        // 3. Enqueueing onto an already-closed queue releases its reference immediately.
        let q3 = queue_for_test();
        close(q3);
        enqueue_request(q3, &make_req(0, 16));
        assert_eq!(unsafe { &*file }.refs.load(Ordering::Acquire), 1);

        // 4. Memory-source and unsupported-option requests do not touch `file`'s refcount.
        let q4 = queue_for_test();
        enqueue_request(q4, &make_req(MEMORY_SOURCE, 16));
        enqueue_request(q4, &make_req(PAGE_DESTINATION, 16));
        enqueue_request(q4, &make_req(1 << 23, 16));
        assert_eq!(unsafe { &*file }.refs.load(Ordering::Acquire), 1);
        close(q4);
        release(q3);
        release(q4);

        assert_eq!(release::<File>(file), 0);
        std::fs::remove_file(&path).unwrap();
    }

    #[test]
    fn tls_scratch_reuses_allocation_and_shrinks_above_cap() {
        let ptr1 = {
            let mut s = TlsScratch::take(&SRC_SCRATCH, 64 * 1024);
            assert_eq!(s.len(), 64 * 1024);
            s[0] = 0xAA;
            s.as_ptr() as usize
        };
        let ptr2 = {
            let s = TlsScratch::take(&SRC_SCRATCH, 32 * 1024);
            assert_eq!(s.len(), 32 * 1024);
            assert_eq!(s[0], 0, "reused scratch must be zeroed");
            s.as_ptr() as usize
        };
        assert_eq!(ptr1, ptr2, "sub-cap scratch should reuse the same backing allocation");

        // Oversized request shrinks back to TLS_SCRATCH_CAP on drop.
        {
            let s = TlsScratch::take(&SRC_SCRATCH, TLS_SCRATCH_CAP + 1024 * 1024);
            assert!(s.buf.capacity() > TLS_SCRATCH_CAP);
        }
        SRC_SCRATCH.with(|c| {
            let cap = c.borrow().capacity();
            assert!(cap <= TLS_SCRATCH_CAP, "scratch capacity {cap} exceeded cap {TLS_SCRATCH_CAP}");
        });
    }

    #[test]
    fn staging_floor_respects_ram_and_bounds_uncharged_plain_buffers() {
        assert_eq!(staging_floor(None), STAGING);
        assert_eq!(staging_floor(Some(13)), STAGING);
        assert_eq!(staging_floor(Some(14)), 64 << 20);
        assert_eq!(staging_floor(Some(19)), 64 << 20);
        assert_eq!(staging_floor(Some(20)), 96 << 20);
        let limit = TLS_SCRATCH_CAP as u32;
        assert_eq!(staging_bytes(&test_req(limit, 0)), 0);
        assert_eq!(staging_bytes(&test_req(limit + 1, 0)), u64::from(limit + 1));
        assert_eq!(staging_bytes(&test_req(limit, BCPACK)), u64::from(limit));
    }

    #[test]
    fn active_priority_caps_adaptive_boost_at_normal() {
        let mut lanes = test_lanes(STAGING);
        lanes.lanes.insert(1, Lane::new(0, 16));
        for _ in 0..8 {
            push_read(&mut lanes, 1, 4096);
        }
        let first = lanes.start().unwrap();
        assert!(first.boost);
        assert_eq!(
            active_priority(DSTORAGE_BASE_PRIORITY, true, first.boost),
            DSTORAGE_BOOST_PRIORITY
        );
        assert_eq!(
            active_priority(DSTORAGE_BASE_PRIORITY, false, first.boost),
            DSTORAGE_BASE_PRIORITY
        );
        assert_eq!(
            active_priority(DSTORAGE_BASE_PRIORITY, true, false),
            DSTORAGE_BASE_PRIORITY
        );
        lanes.finish(&first, Ok(()));
        // Aging request (>= 4 ms) also triggers leading-worker promotion to NORMAL.
        let front = lanes.lanes.get_mut(&1).unwrap().reads.front_mut().unwrap();
        front.2.at -= Duration::from_millis(5);
        assert!(lanes.start().unwrap().boost);
    }

    #[test]
    fn enqueue_is_local_and_pager_sees_every_stage_until_finish_or_close() {
        let mut lanes = test_lanes(STAGING);
        let lane = Lane::new(0, 4);
        let pending = Arc::clone(&lane.unsubmitted);
        lanes.lanes.insert(1, lane);
        let scheduler = Scheduler {
            lanes: Mutex::new(lanes),
            work: Condvar::new(),
            finished: Condvar::new(),
        };
        let read = |at: usize| {
            let request = Request {
                destination: at as *mut c_void,
                ..test_req(64, 0)
            };
            Command::Read(QueuedRequest::new(request), None)
        };
        // Holding `lanes` must not block an ordinary enqueue.
        std::thread::scope(|scope| {
            let mut lanes = scheduler.lock();
            let (tx, rx) = std::sync::mpsc::channel();
            let s = &scheduler;
            let batch = &pending;
            scope.spawn(move || {
                s.enqueue(1, batch, read(0x1000));
                tx.send(()).unwrap();
            });
            rx.recv_timeout(Duration::from_secs(5)).unwrap();
            assert!(lanes.start().is_none());
            assert!(in_flight(&lanes, 0x103f, 1));
            assert!(!in_flight(&lanes, 0x1040, 1));
            lanes.submit(1);
            assert!(in_flight(&lanes, 0x1000, 64));
            let job = lanes.start().unwrap();
            assert!(in_flight(&lanes, 0x1000, 64));
            lanes.finish(&job, Ok(()));
            assert!(!in_flight(&lanes, 0x1000, 64));
        });
        // Last submit left a conservative limit of 3; completion made room for
        // three commands without early auto-submit.
        for at in [0x2000, 0x3000, 0x4000] {
            scheduler.enqueue(1, &pending, read(at));
        }
        assert!(scheduler.lock().start().is_none());
        assert!(in_flight(&scheduler.lock(), 0x2000, 64));
        // Closing drops unsubmitted reads and clears their destinations.
        {
            let mut lanes = scheduler.lock();
            let lane = lanes.lanes.get_mut(&1).unwrap();
            let mut b = lane.unsubmitted.lock().unwrap();
            b.closed = true;
            b.destinations = Default::default();
            b.commands.clear();
        }
        scheduler.enqueue(1, &pending, read(0x5000));
        assert!(pending.lock().unwrap().commands.is_empty());
        assert!(!in_flight(&scheduler.lock(), 0x2000, 0x4000));
    }

    #[test]
    fn full_queue_submits_only_the_previous_batch() {
        let mut lanes = test_lanes(STAGING);
        let lane = Lane::new(0, 2); // One usable slot.
        let pending = Arc::clone(&lane.unsubmitted);
        lanes.lanes.insert(1, lane);
        let scheduler = Scheduler {
            lanes: Mutex::new(lanes),
            work: Condvar::new(),
            finished: Condvar::new(),
        };
        let array = status_array_for_test(1);
        scheduler.enqueue(1, &pending, test_status(array, 0));
        assert_eq!(status_result(array, 0), E_PENDING);
        scheduler.enqueue(
            1,
            &pending,
            Command::Read(QueuedRequest::new(test_req(64, 0)), None),
        );
        assert_eq!(status_result(array, 0), S_OK);
        assert_eq!(pending.lock().unwrap().commands.len(), 1);
        assert!(scheduler.lock().start().is_none());
        release(array);
    }
}
