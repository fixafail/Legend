// SPDX-License-Identifier: GPL-3.0-or-later
// Independent integration of larp-more-better 58cf4da's offline worker
// model. No guest launch and no negative cache entries on failure.
use super::{blobs, created, roots};
use anyhow::{Context, Result, ensure};
use std::path::Path;
use std::sync::{
    Arc,
    atomic::{AtomicUsize, Ordering},
};

/// Keep this guard in the parent until all processes have been joined.
pub struct Parent(larp_pipeline::packfile::PackfileStore);

impl Parent {
    pub fn acquire(dir: &Path) -> Result<Self> {
        let host = crate::host::host().context("no D3D12 host")?;
        ensure!(
            !crate::host::on_wine() && host.is_discrete_nvidia(),
            "precompile requires native Windows NVIDIA"
        );
        ensure!(
            larp_pipeline::packfile::packfile_cache_enabled(),
            "precompile requires packed blobs"
        );
        Ok(Self(blobs::exclusive_pack(dir)?))
    }

    pub fn id(&self) -> String {
        blake3::Hash::from_bytes(self.0.scope_digest()).to_string()
    }

    pub fn merge(self, dir: &Path, expected: usize) -> Result<usize> {
        let id = self.id();
        drop(self);
        let pack = Self::acquire(dir)?;
        ensure!(pack.id() == id, "scope changed during precompile");
        let stats = pack.0.open_stats();
        ensure!(
            stats.merged_shards == expected
                && !stats.unlink_failed
                && stats.busy_shards == 0
                && stats.kept_shards == 0,
            "shard merge incomplete: {stats:?}"
        );
        Ok(stats.merged_shard_records)
    }
}

fn disable_native_disk_cache() -> Result<()> {
    use windows::core::Interface;
    use windows_sys::Win32::System::LibraryLoader::{
        GetProcAddress, LOAD_LIBRARY_SEARCH_SYSTEM32, LoadLibraryExW,
    };
    let host = crate::host::host().context("no D3D12 host")?;
    ensure!(
        !crate::host::on_wine() && host.is_discrete_nvidia(),
        "precompile requires native Windows NVIDIA"
    );
    // NVAPI public nvapi_interface.h and nvapi.h. Only on the disposable
    // worker's own D3D12 device. No DRS calls or changes to driver settings.
    type Query = unsafe extern "C" fn(u32) -> *mut std::ffi::c_void;
    type Init = unsafe extern "C" fn() -> i32;
    type Disable = unsafe extern "C" fn(*mut std::ffi::c_void) -> i32;
    let dll: Vec<u16> = "nvapi64.dll\0".encode_utf16().collect();
    // SAFETY: load from System32, keep the module alive for the process.
    // These are the NVIDIA C signatures and published interface IDs.
    unsafe {
        let module = LoadLibraryExW(
            dll.as_ptr(),
            std::ptr::null_mut(),
            LOAD_LIBRARY_SEARCH_SYSTEM32,
        );
        ensure!(!module.is_null(), "nvapi64.dll absent");
        let raw = GetProcAddress(module, c"nvapi_QueryInterface".as_ptr().cast())
            .context("no nvapi_QueryInterface")?;
        let query = std::mem::transmute::<unsafe extern "system" fn() -> isize, Query>(raw);
        let init = query(0x0150_e828);
        ensure!(
            !init.is_null() && std::mem::transmute::<*mut std::ffi::c_void, Init>(init)() == 0,
            "NvAPI_Initialize failed"
        );
        let disable = query(0xd0cb_ca7d);
        ensure!(!disable.is_null(), "no NvAPI_D3D1x_DisableShaderDiskCache");
        let status =
            std::mem::transmute::<*mut std::ffi::c_void, Disable>(disable)(host.device.as_raw());
        ensure!(status == 0, "NVAPI disk cache returned {status}");
    }
    Ok(())
}

pub struct Summary {
    pub fingerprint: String,
    pub total: usize,
    pub done: usize,
    pub written: usize,
}

pub fn worker(
    cache: &Path,
    id: &str,
    index: usize,
    processes: usize,
    threads: usize,
    progress: impl Fn(usize) + Sync,
) -> Result<Summary> {
    ensure!(
        (2..=8).contains(&processes) && (2..=4).contains(&threads) && index < processes,
        "invalid split"
    );
    let dir = cache.join("pipelines");
    crate::prewarm::init_host_and_cache(cache.join("shaders")).map_err(anyhow::Error::msg)?;
    crate::shader_replace::open().map_err(anyhow::Error::msg)?;
    disable_native_disk_cache()?;
    blobs::use_pipeline_cache(dir.clone());
    let quads = created::quads();
    let mut jobs = vec![];
    let mut total = 0;
    let listed = created::read_listed(&dir, |item| {
        let job = Arc::new(item);
        if total % processes == index {
            jobs.push(job.clone());
        }
        total += 1;
        job
    })?;
    ensure!(total > 0, "no listed pipelines");
    let mut identity = blake3::Hasher::new();
    identity.update(
        listed
            .offline_digest()
            .context("incomplete or damaged pipeline inputs")?
            .as_bytes(),
    );
    identity.update(&crate::shader_replace::identity());
    let mut keys: Vec<_> = quads.iter().collect();
    keys.sort_unstable();
    for key in keys {
        identity.update(key.as_bytes());
    }
    let fingerprint = identity.finalize().to_string();
    blobs::start_shard(id)?;
    let next = AtomicUsize::new(0);
    let done = AtomicUsize::new(0);
    let failures = AtomicUsize::new(0);
    std::thread::scope(|s| {
        for _ in 0..threads {
            s.spawn(|| {
                while let Some(p) = jobs.get(next.fetch_add(1, Ordering::Relaxed)) {
                    if !p.precompile(quads.contains(p.key())) {
                        failures.fetch_add(1, Ordering::Relaxed);
                        tracing::error!(key=%p.key(),"precompile creation failed");
                    }
                    progress(done.fetch_add(1, Ordering::Relaxed) + 1);
                }
            });
        }
    });
    let written = blobs::finish_shard()?;
    roots::save();
    let done = done.into_inner();
    let failed = failures.into_inner();
    ensure!(
        done == jobs.len() && failed == 0,
        "{failed} failed out of {done} recipes"
    );
    Ok(Summary {
        fingerprint,
        total,
        done,
        written,
    })
}
