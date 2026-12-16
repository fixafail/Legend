use std::cell::RefCell;
use std::fs;

use windows::Win32::Foundation::{E_ABORT, E_INVALIDARG};

use super::*;

const PSO: &str = "0123456789abcdef0123456789abcdef";
const A: WindowsIdentity = WindowsIdentity {
    adapter: [0xA1; 32],
    driver: 10,
    pix: false,
};
const BLOB_A: &[u8] = b"driver blob made by A";
const BLOB_B: &[u8] = b"driver blob made by B";

struct Scratch(PathBuf);

impl Scratch {
    fn new() -> Self {
        // The clock alone is not enough: tests that start on other threads
        // in the same tick got one folder, and the first to end deleted it
        // under the others (a blob read back as compiled). The count makes
        // each name this process's own.
        static MADE: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);
        let seq = MADE.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        let nonce = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let path = Path::new(env!("CARGO_MANIFEST_DIR"))
            .join("../../target")
            .join(format!("larp-pso-test-{}-{nonce}-{seq}", std::process::id()));
        fs::create_dir_all(&path).unwrap();
        Self(path)
    }
}

impl Drop for Scratch {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

/// Tests run on many threads, and each `Scratch` has to be its own: two
/// tests that start in the same clock tick must not share (and then delete)
/// one folder.
#[test]
fn scratch_folders_made_at_once_on_many_threads_are_all_different() {
    const THREADS: usize = 16;
    for _ in 0..50 {
        let start = std::sync::Barrier::new(THREADS);
        let paths: Vec<PathBuf> = std::thread::scope(|s| {
            let made: Vec<_> = (0..THREADS)
                .map(|_| {
                    s.spawn(|| {
                        start.wait();
                        let scratch = Scratch::new();
                        let path = scratch.0.clone();
                        std::mem::forget(scratch);
                        path
                    })
                })
                .collect();
            made.into_iter().map(|t| t.join().unwrap()).collect()
        });
        let mut unique = paths.clone();
        unique.sort();
        unique.dedup();
        for path in &unique {
            let _ = fs::remove_dir_all(path);
        }
        assert_eq!(unique.len(), paths.len(), "two scratch folders got one name");
    }
}

#[derive(Debug, PartialEq, Eq)]
enum Call<T> {
    Accepted(T),
    Rejected(T),
    Compiled,
}

#[derive(Default)]
struct Driver(RefCell<Vec<Call<Vec<u8>>>>);

impl Driver {
    fn request(&self, store: &Store, own: &[u8], warmup: bool) -> bool {
        let (result, skipped) = unless_on_disk(warmup, || {
            pipeline_in(
                Some(store),
                PSO,
                "graphics",
                |cached| {
                    let mut calls = self.0.borrow_mut();
                    match cached {
                        Some(cached) if cached == own => {
                            calls.push(Call::Accepted(cached.to_vec()))
                        }
                        Some(cached) => {
                            calls.push(Call::Rejected(cached.to_vec()));
                            return Err(E_INVALIDARG.into());
                        }
                        None => calls.push(Call::Compiled),
                    }
                    Ok(Arc::<[u8]>::from(own))
                },
                |pso| Ok(pso.clone()),
            )
        });
        if skipped {
            assert_eq!(result.unwrap_err().code(), E_ABORT);
        } else {
            assert_eq!(&*result.unwrap(), own);
        }
        skipped
    }

    fn assert_calls(&self, expected: &[Call<&[u8]>]) {
        let calls = self.0.take();
        let actual: Vec<_> = calls
            .iter()
            .map(|call| match call {
                Call::Accepted(blob) => Call::Accepted(blob.as_slice()),
                Call::Rejected(blob) => Call::Rejected(blob.as_slice()),
                Call::Compiled => Call::Compiled,
            })
            .collect();
        assert_eq!(actual, expected);
    }
}

/// The in-process retention cap tests give their stores: the default's,
/// whatever `LARP_PIPELINE_BLOBS_MEMORY_MB` says in the environment.
const CAP: u64 = RETAINED_MB_DEFAULT << 20;

fn disk(root: &Path, identity: WindowsIdentity) -> Store {
    Store::new(root, Scope::NativeWindows(Some(identity)), CAP)
}

fn entry(store: &Store) -> PathBuf {
    path_of(store.entries.as_deref().unwrap(), PSO)
}

/// How long the writer may take to finish a store's entries before the
/// test calls it hung. Only a guard against a hang: the writer is one
/// thread below normal priority behind every test's entries, which a
/// loaded runner has taken more than 5 s to reach, so no test asserts how
/// soon an entry is written.
const HANG_GUARD: Duration = Duration::from_secs(120);

/// Waits until the writer has finished with every entry `store` gave it
/// (it takes each off `store.pending` once written, or once its write
/// failed), then asserts that the entry on disk is `blob`.
fn await_persistence(store: &Store, blob: &[u8]) {
    let path = entry(store);
    let began = Instant::now();
    while !store.pending.lock().unwrap().is_empty() {
        assert!(
            began.elapsed() < HANG_GUARD,
            "the writer still had {path:?} after {HANG_GUARD:?}"
        );
        std::thread::sleep(Duration::from_millis(5));
    }
    let bytes = [header(blob).as_slice(), blob].concat();
    assert!(
        fs::read(&path).is_ok_and(|actual| actual == bytes),
        "entry did not reach disk: {path:?}"
    );
}

#[test]
fn resident_warmup_materializes_a_graphics_blob_that_default_warmup_skips() {
    use super::super::make::Pending;

    let scratch = Scratch::new();
    let driver = Driver::default();
    let first_run = disk(&scratch.0, A);
    assert!(!driver.request(&first_run, BLOB_A, true));
    driver.assert_calls(&[Call::Compiled]);
    await_persistence(&first_run, BLOB_A);
    drop(first_run);

    let store = disk(&scratch.0, A);
    let default = Pending::new(Vec::new(), None);
    assert!(driver.request(&store, BLOB_A, default.needs_blob_only(false)));
    driver.assert_calls(&[]);
    assert!(default.release_if_unasked(false));

    let resident = Pending::new(Vec::new(), None);
    assert!(!driver.request(&store, BLOB_A, resident.needs_blob_only(true)));
    driver.assert_calls(&[Call::Accepted(BLOB_A)]);
    assert!(!resident.release_if_unasked(true));
}

fn a_b_a(identity_b: WindowsIdentity) {
    let scratch = Scratch::new();
    let driver = Driver::default();

    let a = disk(&scratch.0, A);
    assert!(
        !driver.request(&a, BLOB_A, true),
        "A's initial warmup must miss"
    );
    driver.assert_calls(&[Call::Compiled]);
    await_persistence(&a, BLOB_A);
    drop(a);

    let b = disk(&scratch.0, identity_b);
    assert!(
        !b.on_disk(PSO),
        "A's on-disk blob must not be a warmup hit for B"
    );
    assert!(!driver.request(&b, BLOB_B, true));
    driver.assert_calls(&[Call::Compiled]);
    await_persistence(&b, BLOB_B);
    drop(b);

    // Reopen with empty in-memory queues. Both entries must survive on disk.
    let a = disk(&scratch.0, A);
    let b = disk(&scratch.0, identity_b);
    for (store, blob) in [(&a, BLOB_A), (&b, BLOB_B)] {
        assert!(
            driver.request(store, blob, true),
            "warmup must find this configuration's file"
        );
        driver.assert_calls(&[]);
        assert!(!driver.request(store, blob, false));
        driver.assert_calls(&[Call::Accepted(blob)]);
    }
}

#[test]
fn adapter_change_preserves_both_blob_sets() {
    a_b_a(WindowsIdentity {
        adapter: [0xB2; 32],
        ..A
    });
}

#[test]
fn driver_change_preserves_both_blob_sets() {
    a_b_a(WindowsIdentity { driver: 20, ..A });
}

#[test]
fn pix_change_preserves_both_blob_sets() {
    a_b_a(WindowsIdentity { pix: true, ..A });
}

#[test]
fn legacy_windows_blobs_are_ignored_and_incomplete_identity_reuses_only_memory() {
    let scratch = Scratch::new();
    let driver = Driver::default();
    let legacy_blobs = [
        ("blobs", b"legacy default blob".as_slice()),
        ("blobs-pix", b"legacy PIX blob".as_slice()),
    ];
    for (folder, blob) in legacy_blobs {
        write(&scratch.0.join(folder), PSO, blob, false);
    }

    let memory = Store::new(&scratch.0, Scope::NativeWindows(None), CAP);
    assert!(memory.entries.is_none());
    assert!(!driver.request(&memory, BLOB_A, true));
    driver.assert_calls(&[Call::Compiled]);
    assert!(driver.request(&memory, BLOB_A, true));
    assert!(!driver.request(&memory, BLOB_A, false));
    driver.assert_calls(&[Call::Accepted(BLOB_A)]);
    drop(memory);

    let next_process = Store::new(&scratch.0, Scope::NativeWindows(None), CAP);
    assert!(!next_process.on_disk(PSO));
    assert_eq!(
        fs::read_dir(&scratch.0).unwrap().count(),
        legacy_blobs.len()
    );
    assert!(!driver.request(&next_process, BLOB_B, false));
    driver.assert_calls(&[Call::Compiled]);

    for pix in [false, true] {
        let store = disk(&scratch.0, WindowsIdentity { pix, ..A });
        assert!(!driver.request(&store, BLOB_A, true));
        driver.assert_calls(&[Call::Compiled]);
        await_persistence(&store, BLOB_A);
    }
    for (folder, blob) in legacy_blobs {
        assert_eq!(
            fs::read(path_of(&scratch.0.join(folder), PSO)).unwrap(),
            [header(blob).as_slice(), blob].concat()
        );
    }
}

#[test]
fn corrupt_or_refused_blob_is_repaired_once_and_other_scope_stays_warm() {
    let scratch = Scratch::new();
    let driver = Driver::default();
    let identity_b = WindowsIdentity { driver: 20, ..A };
    for (identity, blob) in [(A, BLOB_A), (identity_b, BLOB_B)] {
        let store = disk(&scratch.0, identity);
        driver.request(&store, blob, false);
        driver.assert_calls(&[Call::Compiled]);
        await_persistence(&store, blob);
    }

    let a = disk(&scratch.0, A);
    let path = entry(&a);
    let mut broken = fs::read(&path).unwrap();
    broken[HEADER] ^= 1;
    fs::write(&path, broken).unwrap();
    assert!(
        a.on_disk(PSO),
        "prewarm stat still sees a file of the expected size"
    );
    driver.request(&a, BLOB_A, false);
    driver.assert_calls(&[Call::Compiled]); // The failed checksum stopped the driver call.
    await_persistence(&a, BLOB_A);
    drop(a);

    let a = disk(&scratch.0, A);
    driver.request(&a, BLOB_A, false);
    driver.assert_calls(&[Call::Accepted(BLOB_A)]);

    let incompatible = b"intact blob the test driver will reject";
    write(a.entries.as_deref().unwrap(), PSO, incompatible, true);
    driver.request(&a, BLOB_A, false);
    driver.assert_calls(&[Call::Rejected(incompatible), Call::Compiled]);
    await_persistence(&a, BLOB_A);
    drop(a);

    let a = disk(&scratch.0, A);
    let b = disk(&scratch.0, identity_b);
    driver.request(&a, BLOB_A, false);
    driver.request(&b, BLOB_B, false);
    driver.assert_calls(&[Call::Accepted(BLOB_A), Call::Accepted(BLOB_B)]);
}

#[test]
fn wine_preserves_existing_blob_paths_and_reads() {
    let scratch = Scratch::new();
    let driver = Driver::default();
    let build = "0123456789abcdef";
    for (pix, vkd3d, folder) in [
        (false, None, "blobs"),
        (false, Some(build), "blobs-0123456789abcdef"),
        (true, Some(build), "blobs-pix"),
    ] {
        let legacy = scratch.0.join(folder);
        write(&legacy, PSO, BLOB_A, false);
        let store = Store::new(&scratch.0, Scope::Wine { pix, vkd3d }, CAP);
        assert_eq!(store.entries.as_deref(), Some(legacy.as_path()));
        assert!(driver.request(&store, BLOB_A, true));
        driver.assert_calls(&[]);
        driver.request(&store, BLOB_A, false);
        driver.assert_calls(&[Call::Accepted(BLOB_A)]);
    }
}

fn retained_names(retained: &Retained) -> Vec<&str> {
    retained.order.iter().map(|(name, _)| name.as_str()).collect()
}

/// The ledger matches the map: the same names, and bytes the sum of both.
fn assert_ledger(map: &HashMap<String, Arc<[u8]>>, retained: &Retained) {
    let mut names = retained_names(retained);
    names.sort_unstable();
    let mut keys: Vec<&str> = map.keys().map(String::as_str).collect();
    keys.sort_unstable();
    assert_eq!(names, keys);
    let ledger: u64 = retained.order.iter().map(|(_, len)| *len as u64).sum();
    let held: u64 = map.values().map(|blob| blob.len() as u64).sum();
    assert_eq!(retained.bytes, ledger);
    assert_eq!(retained.bytes, held);
}

fn blob(len: usize) -> Arc<[u8]> {
    vec![0xAB; len].into()
}

#[test]
fn retained_blobs_evict_oldest_first_within_the_cap() {
    let (mut map, mut retained) = (HashMap::new(), Retained::default());
    retain(&mut map, &mut retained, "a", blob(4), 10);
    retain(&mut map, &mut retained, "b", blob(4), 10);
    assert_eq!(retained_names(&retained), ["a", "b"]);
    assert_eq!(retained.bytes, 8);
    retain(&mut map, &mut retained, "c", blob(4), 10);
    assert_eq!(retained_names(&retained), ["b", "c"]);
    assert!(!map.contains_key("a"));
    assert_ledger(&map, &retained);
    // Exactly at the cap stays.
    retain(&mut map, &mut retained, "d", blob(2), 10);
    assert_eq!(retained_names(&retained), ["b", "c", "d"]);
    assert_eq!(retained.bytes, 10);
    // One that needs two evicted.
    retain(&mut map, &mut retained, "e", blob(7), 10);
    assert_eq!(retained_names(&retained), ["d", "e"]);
    assert_eq!(retained.bytes, 9);
    assert_ledger(&map, &retained);
}

#[test]
fn a_retained_blob_replaced_is_counted_once_and_as_the_newest() {
    let (mut map, mut retained) = (HashMap::new(), Retained::default());
    retain(&mut map, &mut retained, "a", blob(4), 10);
    retain(&mut map, &mut retained, "b", blob(4), 10);
    let replacement = blob(3);
    retain(&mut map, &mut retained, "a", replacement.clone(), 10);
    assert_eq!(retained_names(&retained), ["b", "a"]);
    assert_eq!(retained.bytes, 7);
    assert!(Arc::ptr_eq(&map["a"], &replacement));
    assert_ledger(&map, &retained);
    // The oldest is now "b", not the replaced "a".
    retain(&mut map, &mut retained, "c", blob(4), 10);
    assert_eq!(retained_names(&retained), ["a", "c"]);
    assert_ledger(&map, &retained);
    // The same name again and again never drifts.
    for len in [1, 5, 2, 6] {
        retain(&mut map, &mut retained, "c", blob(len), 10);
        assert_ledger(&map, &retained);
    }
    assert_eq!(retained_names(&retained), ["a", "c"]);
    assert_eq!(retained.bytes, 9);
}

#[test]
fn a_blob_over_the_cap_is_not_retained_and_drops_the_one_it_replaces() {
    let (mut map, mut retained) = (HashMap::new(), Retained::default());
    retain(&mut map, &mut retained, "a", blob(4), 10);
    retain(&mut map, &mut retained, "big", blob(11), 10);
    assert_eq!(retained_names(&retained), ["a"]);
    assert!(!map.contains_key("big"));
    // A refused blob's replacement too large: the refused one goes as well.
    retain(&mut map, &mut retained, "a", blob(11), 10);
    assert!(map.is_empty());
    assert_eq!(retained.bytes, 0);
    assert_ledger(&map, &retained);
}

#[test]
fn a_cap_of_zero_retains_nothing() {
    let (mut map, mut retained) = (HashMap::new(), Retained::default());
    retain(&mut map, &mut retained, "a", blob(4), 0);
    retain(&mut map, &mut retained, "empty", blob(0), 0);
    assert!(map.is_empty());
    assert!(retained.order.is_empty());
    assert_eq!(retained.bytes, 0);
}

/// The cap a store is given is the one it keeps to, whatever the
/// environment says (`retained_cap_now` is read only for the run's store):
/// with 0, a store without a folder reuses nothing, and with room, the same
/// store reuses its blob.
#[test]
fn a_process_store_keeps_to_the_cap_it_is_given() {
    let scratch = Scratch::new();
    let driver = Driver::default();
    let none = Store::new(&scratch.0, Scope::NativeWindows(None), 0);
    assert!(none.entries.is_none());
    for _ in 0..2 {
        assert!(!driver.request(&none, BLOB_A, true), "nothing retained to pass over for");
        driver.assert_calls(&[Call::Compiled]);
        assert!(!none.on_disk(PSO));
    }
    assert!(none.pending.lock().unwrap().is_empty());

    let room = Store::new(&scratch.0, Scope::NativeWindows(None), BLOB_A.len() as u64);
    assert!(!driver.request(&room, BLOB_A, true));
    driver.assert_calls(&[Call::Compiled]);
    assert!(room.on_disk(PSO));
    assert!(driver.request(&room, BLOB_A, true), "retained: passed over");
    assert!(!driver.request(&room, BLOB_A, false));
    driver.assert_calls(&[Call::Accepted(BLOB_A)]);
}

#[test]
fn retained_cap_reads_megabytes_with_a_default() {
    assert_eq!(retained_cap(None), RETAINED_MB_DEFAULT << 20);
    assert_eq!(retained_cap(Some("not a number")), RETAINED_MB_DEFAULT << 20);
    assert_eq!(retained_cap(Some(" 16 ")), 16 << 20);
    assert_eq!(retained_cap(Some("0")), 0);
    assert_eq!(retained_cap(Some(&u64::MAX.to_string())), u64::MAX);
}

#[test]
fn pipeline_blobs_switch_turns_off_only_on_zero_or_off() {
    assert!(blobs_switch(None));
    assert!(blobs_switch(Some("1")));
    assert!(blobs_switch(Some("")));
    assert!(!blobs_switch(Some("0")));
    assert!(!blobs_switch(Some(" 0 ")));
    assert!(!blobs_switch(Some("OFF")));
}

#[test]
fn prepare_host_skips_vkd3d_app_cache_when_blobs_are_off() {
    assert_eq!(vkd3d_app_cache_config(true, true, false, ""), None);
    assert_eq!(vkd3d_app_cache_config(true, true, false, "no_descriptor_heap"), None);
    assert_eq!(vkd3d_app_cache_config(false, true, true, ""), None);
    assert_eq!(vkd3d_app_cache_config(true, false, true, ""), None);
    assert_eq!(vkd3d_app_cache_config(true, true, true, ""), Some(APP_CACHE.to_owned()));
    assert_eq!(
        vkd3d_app_cache_config(true, true, true, "no_descriptor_heap"),
        Some(format!("no_descriptor_heap,{APP_CACHE}"))
    );
    assert_eq!(vkd3d_app_cache_config(true, true, true, "no_descriptor_heap,pipeline_library_app_cache"), None);
}

/// The only user of [`in_play`] among the tests, so no other test writes
/// these counters.
#[test]
fn in_play_splits_creations_from_their_blob_and_compiled() {
    let scratch = Scratch::new();
    let store = disk(&scratch.0, A);
    let driver = Driver::default();
    let (before_from_blob, before_compiled) = in_play_counts();

    // No entry yet: compiled without one, its blob kept for the next.
    in_play(|| driver.request(&store, BLOB_A, false));
    // The kept blob: created from it.
    in_play(|| driver.request(&store, BLOB_A, false));
    driver.assert_calls(&[Call::Compiled, Call::Accepted(BLOB_A)]);

    let (from_blob, compiled) = in_play_counts();
    assert_eq!(compiled.n, before_compiled.n + 1);
    assert_eq!(from_blob.n, before_from_blob.n + 1);
    assert!(compiled.total_ms >= before_compiled.total_ms);
    assert!(from_blob.total_ms >= before_from_blob.total_ms);

    // Outside `in_play` a creation is not counted.
    driver.request(&store, BLOB_A, false);
    driver.assert_calls(&[Call::Accepted(BLOB_A)]);
    assert_eq!(in_play_counts(), (from_blob, compiled));
}

#[test]
fn folder_mode_writer_queue_enforces_retained_cap_and_resumes_after_drain() {
    let scratch = Scratch::new();
    let store = Store::new(&scratch.0, Scope::NativeWindows(Some(A)), 10);
    assert!(store.entries.is_some());

    let mut jobs = Vec::new();
    // Single oversized blob is skipped without entering pending or queue.
    assert!(!keep_with(&store, "huge", blob(11), false, |job| {
        jobs.push(job);
        true
    }));
    assert_eq!(store.queued_bytes.load(Relaxed), 0);
    assert!(store.pending.lock().unwrap().is_empty());
    assert!(jobs.is_empty());

    // Enqueue up to exact cap (4 + 6 == 10).
    assert!(keep_with(&store, "a", blob(4), false, |job| {
        jobs.push(job);
        true
    }));
    assert!(keep_with(&store, "b", blob(6), false, |job| {
        jobs.push(job);
        true
    }));
    assert_eq!(store.queued_bytes.load(Relaxed), 10);
    assert_eq!(jobs.len(), 2);

    // Additional blob past cap is skipped cleanly while queued entries stay intact.
    assert!(!keep_with(&store, "c", blob(1), false, |job| {
        jobs.push(job);
        true
    }));
    assert_eq!(store.queued_bytes.load(Relaxed), 10);
    assert!(!store.pending.lock().unwrap().contains_key("c"));
    assert_eq!(jobs.len(), 2);

    // Simulate the writer finishing "a": 4 bytes freed, so "c" (4 bytes) now fits.
    match jobs.remove(0) {
        Job::Entry { pending, queued_bytes, name, blob, .. } => {
            assert_eq!(name, "a");
            forget(&pending, &queued_bytes, &name, &blob);
        }
        Job::Created => unreachable!(),
    }
    assert_eq!(store.queued_bytes.load(Relaxed), 6);
    assert!(!store.pending.lock().unwrap().contains_key("a"));

    assert!(keep_with(&store, "c", blob(4), false, |job| {
        jobs.push(job);
        true
    }));
    assert_eq!(store.queued_bytes.load(Relaxed), 10);
    assert!(store.pending.lock().unwrap().contains_key("c"));

    // Failed send rolls back pending and queued_bytes cleanly.
    for job in jobs.drain(..) {
        match job {
            Job::Entry { pending, queued_bytes, name, blob, .. } => {
                forget(&pending, &queued_bytes, &name, &blob);
            }
            Job::Created => unreachable!(),
        }
    }
    assert_eq!(store.queued_bytes.load(Relaxed), 0);
    assert!(store.pending.lock().unwrap().is_empty());
    assert!(!keep_with(&store, "d", blob(4), false, |_| false));
    assert_eq!(store.queued_bytes.load(Relaxed), 0);
    assert!(store.pending.lock().unwrap().is_empty());

    // End-to-end: folder mode with cap 0 compiles cleanly without writing or queueing.
    let zero_cap = Store::new(&scratch.0, Scope::NativeWindows(Some(A)), 0);
    let driver = Driver::default();
    assert!(!driver.request(&zero_cap, BLOB_A, false));
    assert!(!driver.request(&zero_cap, BLOB_A, false));
    driver.assert_calls(&[Call::Compiled, Call::Compiled]);
    assert_eq!(zero_cap.queued_bytes.load(Relaxed), 0);
    assert!(zero_cap.pending.lock().unwrap().is_empty());
    assert!(!entry(&zero_cap).exists());
}

#[test]
fn disk_index_parallel_scan_indexes_buckets_ignores_short_files_and_supports_invalidation() {
    let scratch = Scratch::new();
    let store = disk(&scratch.0, A);
    let dir = store.entries.as_deref().unwrap();

    // Populate 24 valid 32-hex entries across 12 distinct buckets (exercises the 8-thread scan).
    let keys: Vec<String> = (0u8..24)
        .map(|i| format!("{:02x}{:030x}", (i % 12) * 17, u128::from(i) + 0x100))
        .collect();
    for (i, key) in keys.iter().enumerate() {
        let payload = format!("blob-payload-{i}");
        write(dir, key, payload.as_bytes(), false);
    }

    // Truncated file (<= HEADER), temp file in a valid bucket, and non-hex directory must be ignored.
    let truncated_key = "fe000000000000000000000000000001";
    let truncated_path = path_of(dir, truncated_key);
    fs::create_dir_all(truncated_path.parent().unwrap()).unwrap();
    fs::write(&truncated_path, [0u8; HEADER]).unwrap();
    fs::write(dir.join("00").join("stray.123.tmp"), vec![0u8; HEADER + 32]).unwrap();
    fs::create_dir_all(dir.join("nothex")).unwrap();
    fs::write(dir.join("nothex").join("ignored"), vec![0u8; HEADER + 32]).unwrap();

    // Lazy init: not scanned before the first `on_disk` lookup.
    assert!(store.disk_index.get().is_none());
    for key in &keys {
        assert!(store.on_disk(key), "indexed key {key} must report on_disk");
    }
    assert!(store.disk_index.get().is_some());
    assert!(!store.on_disk(truncated_key), "header-only file must not be indexed");
    assert!(!store.on_disk("ff000000000000000000000000000099"));

    // Per-store isolation: a different Windows identity does not see store A's DiskIndex.
    let other = disk(&scratch.0, WindowsIdentity { driver: 99, ..A });
    assert!(!other.on_disk(&keys[0]));

    // If a file vanishes or becomes corrupt after scanning, `invalidate_indexed` evicts it.
    fs::remove_file(path_of(dir, &keys[0])).unwrap();
    assert!(store.on_disk(&keys[0]), "cached DiskIndex serves lookup without re-stat");
    store.invalidate_indexed(&keys[0]);
    assert!(!store.on_disk(&keys[0]), "invalidation must clear stale key from DiskIndex");
}

#[test]
fn sharded_writers_persist_concurrent_keys_and_created_flag_preempts_backlog() {
    assert_eq!(writer_count(1), 2);
    assert_eq!(writer_count(4), 2);
    assert_eq!(writer_count(8), 2);
    assert_eq!(writer_count(12), 3);
    assert_eq!(writer_count(16), 4);
    assert_eq!(writer_count(64), 4);

    // Sharding is deterministic per key and spreads across all shards.
    let mut seen_shards = HashSet::new();
    for i in 0u32..64 {
        let key = format!("{i:032x}");
        let s = shard(&key, 4);
        assert_eq!(s, shard(&key, 4));
        assert!(s < 4);
        seen_shards.insert(s);
    }
    assert_eq!(seen_shards.len(), 4);

    // `run_writer` executes `save` ahead of queued entries once when `created` is set.
    let (tx, rx) = channel();
    let created = AtomicBool::new(true);
    let scratch = Scratch::new();
    let store = disk(&scratch.0, A);
    let dir = store.entries.as_deref().unwrap().to_path_buf();
    for name in ["first", "second"] {
        tx.send(Job::Entry {
            dir: dir.clone(),
            pending: store.pending.clone(),
            queued_bytes: store.queued_bytes.clone(),
            disk_index: store.disk_index.clone(),
            name: name.to_owned(),
            blob: blob(8),
            replace: false,
        })
        .unwrap();
    }
    tx.send(Job::Created).unwrap();
    drop(tx);
    let events = RefCell::new(Vec::new());
    run_writer(
        rx,
        &created,
        |_, _, _, _, name, _, _| events.borrow_mut().push(format!("entry:{name}")),
        || events.borrow_mut().push("save".to_owned()),
    );
    assert_eq!(events.into_inner(), ["save", "entry:first", "entry:second"]);
    assert!(!created.load(Relaxed));

    // Real sharded writer pool: initialize an empty DiskIndex first, enqueue 32 keys,
    // wait for drain, and verify both disk persistence and live DiskIndex updates.
    let keys: Vec<String> = (0u8..32)
        .map(|i| format!("{:02x}{:030x}", i.wrapping_mul(7), u128::from(i) + 1))
        .collect();
    assert!(!store.on_disk(&keys[0]));
    assert!(store.disk_index.get().is_some());
    for (i, key) in keys.iter().enumerate() {
        let payload: Arc<[u8]> = format!("sharded-blob-{i}").into_bytes().into();
        keep(&store, key, payload, false);
    }
    let deadline = Instant::now() + Duration::from_secs(5);
    while !store.pending.lock().unwrap().is_empty() || store.queued_bytes.load(Relaxed) > 0 {
        assert!(Instant::now() < deadline, "sharded writers did not drain in time");
        std::thread::sleep(Duration::from_millis(5));
    }
    for (i, key) in keys.iter().enumerate() {
        let expected = format!("sharded-blob-{i}");
        assert!(store.on_disk(key), "DiskIndex must include newly written key {key}");
        let on_disk = fs::read(path_of(&dir, key)).unwrap();
        assert_eq!(on_disk, [header(expected.as_bytes()).as_slice(), expected.as_bytes()].concat());
    }

    // `CREATED_DIRS` NotFound recovery: deleting a cached bucket directory still writes cleanly.
    let bucket_dir = dir.join(&keys[0][..2]);
    fs::remove_dir_all(&bucket_dir).unwrap();
    let replacement = b"recovered-after-bucket-removal";
    write_indexed(&dir, Some(&store.disk_index), &keys[0], replacement, true);
    assert_eq!(
        fs::read(path_of(&dir, &keys[0])).unwrap(),
        [header(replacement).as_slice(), replacement].concat()
    );
}


// The legacy folder has a separate file for each key. The packed writer must
// preserve the same bytes across a restart and honor the same scope boundary.
#[test]
fn packed_blobs_round_trip_and_keep_adapter_driver_pix_scopes_separate() {
    let dir = Scratch::new();
    let open = |id| {
        let mut store = Store::new(&dir.0, Scope::NativeWindows(id), 1 << 20);
        store.enable_pack();
        store
    };
    {
        let first = open(Some(A));
        assert!(first.pack.is_some());
        keep(&first, PSO, Arc::from(BLOB_A), false);
        assert!(first.on_disk(PSO));
        assert!(matches!(read(&first, PSO), Found::Blob(b) if b.as_ref() == BLOB_A));
        first.pack.as_ref().unwrap().flush().unwrap();
        assert!(!path_of(first.entries.as_ref().unwrap(), PSO).exists());
    }
    for id in [
        None,
        Some(WindowsIdentity { adapter: [0; 32], ..A }),
        Some(WindowsIdentity { driver: A.driver + 1, ..A }),
        Some(WindowsIdentity { pix: true, ..A }),
    ] {
        let other = open(id);
        assert_eq!(other.pack.is_some(), id.is_some());
        assert!(!other.on_disk(PSO));
        assert!(matches!(read(&other, PSO), Found::Absent));
    }
    {
        let store = open(Some(A));
        assert!(store.on_disk(PSO));
        assert!(matches!(read(&store, PSO), Found::Blob(b) if b.as_ref() == BLOB_A));
        store.invalidate_indexed(PSO);
        assert!(!store.on_disk(PSO));
        keep(&store, PSO, Arc::from(BLOB_B), true);
        store.pack.as_ref().unwrap().flush().unwrap();
    }
    let store = open(Some(A));
    assert!(matches!(read(&store, PSO), Found::Blob(b) if b.as_ref() == BLOB_B));
}

#[test]
fn packed_blobs_read_legacy_and_reject_a_bad_inner_digest() {
    let dir = Scratch::new();
    let mut store = Store::new(&dir.0, Scope::NativeWindows(Some(A)), 1 << 20);
    write(store.entries.as_ref().unwrap(), PSO, BLOB_A, false);
    store.enable_pack();
    assert!(matches!(read(&store, PSO), Found::Blob(b) if b.as_ref() == BLOB_A));
    let mut damaged = header(BLOB_B).to_vec();
    damaged.extend_from_slice(BLOB_B);
    damaged[HEADER] ^= 1;
    store.pack.as_ref().unwrap().put(pack_key(PSO), damaged).unwrap();
    assert!(matches!(read(&store, PSO), Found::Damaged));
    store.invalidate_indexed(PSO);
    keep(&store, PSO, Arc::from(BLOB_B), true);
    assert!(matches!(read(&store, PSO), Found::Blob(b) if b.as_ref() == BLOB_B));
}


#[test]
fn packed_blob_readonly_rejection_is_local() {
    let dir = Scratch::new();
    let mut owner = Store::new(&dir.0, Scope::NativeWindows(Some(A)), 1 << 20);
    owner.enable_pack();
    keep(&owner, PSO, Arc::from(BLOB_A), false);
    owner.pack.as_ref().unwrap().flush().unwrap();
    let mut reader = Store::new(&dir.0, Scope::NativeWindows(Some(A)), 1 << 20);
    reader.enable_pack();
    assert!(reader.pack.as_ref().unwrap().is_read_only());
    assert!(reader.on_disk(PSO));
    reader.invalidate_indexed(PSO);
    assert!(!reader.on_disk(PSO));
    assert!(matches!(read(&reader, PSO), Found::Absent));
    assert!(matches!(read(&owner, PSO), Found::Blob(b) if b.as_ref() == BLOB_A));
}

#[test]
fn packed_and_loose_writers_share_the_original_budget() {
    for cap in [0, 100, 1 << 20, 2 << 20, 1024 << 20] {
        let dir = Scratch::new();
        let mut store = Store::new(&dir.0, Scope::NativeWindows(Some(A)), cap);
        store.enable_pack();
        if let Some(pack) = &store.pack {
            assert!(pack.byte_limit() <= cap);
            assert_eq!(store.loose_limit() + pack.byte_limit(), cap);
            keep(&store, PSO, Arc::from(BLOB_A), false);
            pack.flush().unwrap();
            assert_eq!(pack.queue_peak(), 1);
            assert_eq!(pack.queued_puts(), 0);
        } else {
            assert!(cap < 1 << 20);
            assert_eq!(store.loose_limit(), cap);
        }
    }
}

/// Exercise both real writers and reopen each cache. No game or driver data.
/// Timings describe storage only. Hot OS pages and test profile affect them.
#[test]
#[ignore = "writes several hundred MiB in isolated scratch directories"]
fn storage_round_trip_comparison() {
    let entries: Vec<_> = (0..4096u32).map(|i| {
        let mut bytes = vec![0u8; (4096 << (i % 5)) + i as usize];
        blake3::Hasher::new().update(&i.to_le_bytes()).finalize_xof().fill(&mut bytes);
        (format!("{:08x}{i:024x}", i.swap_bytes()), Arc::<[u8]>::from(bytes))
    }).collect();
    for packed in [false, true, true, false] {
        let scratch = Scratch::new();
        let open = || {
            let mut store = Store::new(&scratch.0, Scope::NativeWindows(Some(A)), 256 << 20);
            if packed {
                store.enable_pack();
                assert!(!store.pack.as_ref().unwrap().is_read_only());
            }
            store
        };
        let start = Instant::now();
        let store = open();
        for (name, payload) in &entries {
            keep(&store, name, payload.clone(), false);
        }
        if let Some(pack) = &store.pack {
            pack.flush().unwrap();
            assert_eq!(pack.written_records(), entries.len() as u64);
        }
        while store.queued_bytes.load(Acquire) != 0 {
            assert!(start.elapsed() < Duration::from_secs(60));
            std::thread::sleep(Duration::from_millis(1));
        }
        drop(store);
        let write_ms = start.elapsed().as_millis();
        let start = Instant::now();
        let store = open();
        for (name, payload) in &entries {
            assert!(matches!(read(&store, name), Found::Blob(b) if b == *payload));
        }
        eprintln!("4096 entries packed={packed}, write_ms={write_ms}, reopen_and_read_ms={}", start.elapsed().as_millis());
    }
}
