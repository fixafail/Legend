// SPDX-License-Identifier: GPL-3.0-or-later
// Independent implementation of the worker/shard model in larp-more-better
// 58cf4da (GPL-3.0-or-later). One CLI invocation, no installed helpers.
use anyhow::{Context, Result, bail, ensure};
use larp_gpu::pipeline::precompile::{self, Parent, Summary};
use std::io::{BufRead, BufReader, Read};
use std::path::PathBuf;
use std::process::{Child, Command, Stdio};
use std::sync::mpsc;
use std::time::{Duration, Instant};

const WATCHDOG: Duration = Duration::from_secs(120);

#[derive(clap::Args)]
pub(super) struct Args {
    /// Isolated cache containing pipelines/created-{pipelines,shaders}.bin.
    #[arg(long)]
    cache_dir: PathBuf,
    /// Number of compiler processes (2 to 8).
    #[arg(long)]
    processes: Option<usize>,
    /// Threads in each child (2 to 4).
    #[arg(long)]
    threads: Option<usize>,
    #[arg(long, hide = true, requires = "scope")]
    worker: Option<usize>,
    #[arg(long, hide = true, requires = "worker")]
    scope: Option<String>,
}

fn split(logical: usize, ram: Option<u64>) -> (usize, usize) {
    let processes = match ram {
        None | Some(0..=16) => 2,
        Some(17..=32) => 4,
        Some(_) => 8,
    }
    .min((logical / 4).max(2));
    let threads = (logical.saturating_sub(1) / processes).clamp(2, 4);
    (processes, if ram.unwrap_or(0) <= 16 { 2 } else { threads })
}

fn physical() -> Option<u64> {
    use windows_sys::Win32::System::SystemInformation::{GlobalMemoryStatusEx, MEMORYSTATUSEX};
    // SAFETY: integer structure correctly sized before the query.
    let mut m: MEMORYSTATUSEX = unsafe { std::mem::zeroed() };
    m.dwLength = size_of::<MEMORYSTATUSEX>() as u32;
    (unsafe { GlobalMemoryStatusEx(&mut m) } != 0).then_some(m.ullTotalPhys >> 30)
}

struct Owned(Child);
impl Drop for Owned {
    fn drop(&mut self) {
        if !matches!(self.0.try_wait(), Ok(Some(_))) {
            let _ = self.0.kill();
            let _ = self.0.wait();
        }
    }
}

struct Job {
    child: Owned,
    beat: Instant,
    report: Option<Summary>,
    closed: bool,
    exited: bool,
}

fn summary(line: &str) -> Result<Summary> {
    let words: Vec<_> = line.split_whitespace().collect();
    ensure!(
        words.len() == 5
            && words[0] == "complete"
            && words[1].len() == 64
            && words[1].bytes().all(|b| b.is_ascii_hexdigit()),
        "malformed worker result"
    );
    Ok(Summary {
        fingerprint: words[1].into(),
        total: words[2].parse()?,
        done: words[3].parse()?,
        written: words[4].parse()?,
    })
}

fn validate(reports: &[Summary]) -> Result<(usize, usize)> {
    let first = reports.first().context("missing worker result")?;
    let mut writes = 0usize;
    for (index, r) in reports.iter().enumerate() {
        ensure!(
            r.fingerprint == first.fingerprint && r.total == first.total && r.total > 0,
            "inputs changed between workers"
        );
        let expected = r.total / reports.len() + usize::from(index < r.total % reports.len());
        ensure!(
            r.done == expected,
            "worker {index}: {} completed, {expected} expected",
            r.done
        );
        writes = writes
            .checked_add(r.written)
            .context("invalid blob count")?;
    }
    Ok((first.total, writes))
}

pub(super) fn run(args: Args) -> Result<()> {
    let start = Instant::now();
    let (n, t) = split(
        std::thread::available_parallelism().map_or(4, |p| p.get()),
        physical(),
    );
    let processes = args.processes.unwrap_or(n);
    let threads = args.threads.unwrap_or(t);
    ensure!(
        (2..=8).contains(&processes) && (2..=4).contains(&threads),
        "expected 2–8 processes with 2–4 threads each"
    );
    let cache = args.cache_dir.canonicalize()?;
    let dir = cache.join("pipelines");
    for path in [&dir, &cache.join("shaders")] {
        larp_core::ensure_outside_repo(path)?;
        if path.try_exists()? {
            let resolved = path.canonicalize()?;
            ensure!(
                resolved.parent() == Some(cache.as_path()),
                "cache subdirectory points outside its root"
            );
        }
    }
    for parent in cache.ancestors() {
        ensure!(
            !parent.join("game_scarlett_master.exe").try_exists()?
                && !parent.join("shaders.rpf").try_exists()?,
            "refusing to write in the game directory"
        );
    }
    if let Some(game) = std::env::var_os("LARP_GAME_DIR").filter(|p| !p.is_empty()) {
        ensure!(
            !cache.starts_with(PathBuf::from(game).canonicalize()?),
            "cache is in the game directory"
        );
    }
    ensure!(
        dir.join("created-shaders.bin").is_file() && dir.join("created-pipelines.bin").is_file(),
        "a complete recorded pipeline catalog is required"
    );
    if let Some(worker) = args.worker {
        // EOF means the parent has gone away. No child survives a lost parent.
        std::thread::Builder::new()
            .name("precompile-parent".into())
            .spawn(|| {
                let mut byte = [0u8; 1];
                let _ = std::io::stdin().read_exact(&mut byte);
                std::process::exit(2);
            })?;
        let result = precompile::worker(
            &cache,
            args.scope.as_deref().context("no scope")?,
            worker,
            processes,
            threads,
            |done| {
                if done == 1 || done % 16 == 0 {
                    println!("made {done}");
                }
            },
        )?;
        println!(
            "complete {} {} {} {}",
            result.fingerprint, result.total, result.done, result.written
        );
        return Ok(());
    }

    let exe = std::env::current_exe()?;
    let pack = Parent::acquire(&dir)?;
    let id = pack.id();
    let (tx, rx) = mpsc::channel::<(usize, Option<String>)>();
    let mut jobs = vec![];
    for i in 0..processes {
        let mut command = Command::new(&exe);
        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            command.creation_flags(0x0800_0000); // CREATE_NO_WINDOW
        }
        let mut child = Owned(
            command
                .args(["precompile", "--cache-dir"])
                .arg(&cache)
                .arg("--processes")
                .arg(processes.to_string())
                .arg("--threads")
                .arg(threads.to_string())
                .arg("--worker")
                .arg(i.to_string())
                .arg("--scope")
                .arg(&id)
                .stdin(Stdio::piped())
                .stdout(Stdio::piped())
                .stderr(Stdio::inherit())
                .spawn()?,
        );
        let stdout = child.0.stdout.take().context("missing worker output")?;
        let send = tx.clone();
        std::thread::Builder::new()
            .name(format!("precompile-log-{i}"))
            .spawn(move || {
                for line in BufReader::new(stdout).lines().map_while(Result::ok) {
                    if send.send((i, Some(line))).is_err() {
                        return;
                    }
                }
                let _ = send.send((i, None));
            })?;
        jobs.push(Job {
            child,
            beat: Instant::now(),
            report: None,
            closed: false,
            exited: false,
        });
    }
    while jobs.iter().any(|j| !j.closed || !j.exited) {
        if let Ok((i, line)) = rx.recv_timeout(Duration::from_millis(100)) {
            let job = &mut jobs[i];
            match line {
                None => job.closed = true,
                Some(line) if line.starts_with("complete ") => {
                    ensure!(job.report.is_none(), "duplicate result");
                    job.report = Some(summary(&line)?);
                    job.beat = Instant::now();
                }
                Some(line) if line.starts_with("made ") => job.beat = Instant::now(),
                Some(line) => eprintln!("[worker {i}] {line}"),
            }
        }
        for (i, j) in jobs.iter_mut().enumerate() {
            if j.closed && j.exited {
                continue;
            }
            if !j.exited
                && let Some(status) = j.child.0.try_wait()?
            {
                ensure!(
                    status.success(),
                    "precompile worker {i} exited with {status}"
                );
                j.exited = true;
            }
            if j.beat.elapsed() >= WATCHDOG {
                bail!("worker {i}: no progress for 120 s");
            }
        }
    }
    let reports = jobs
        .into_iter()
        .map(|j| j.report.context("missing result"))
        .collect::<Result<Vec<_>>>()?;
    let (total, writes) = validate(&reports)?;
    let merged = pack.merge(&dir, processes)?;
    ensure!(
        writes == merged,
        "workers wrote {writes} blobs, merged {merged}"
    );
    println!(
        "precompile: {total} recipes, {processes} processes x {threads} threads, {merged} new blobs, {:.3} s",
        start.elapsed().as_secs_f64()
    );
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn splits_remain_bounded() {
        assert_eq!(split(24, Some(31)), (4, 4));
        assert_eq!(split(8, Some(15)), (2, 2));
        for n in 1..128 {
            let (p, t) = split(n, Some(128));
            assert!((2..=8).contains(&p) && (2..=4).contains(&t));
        }
    }
    #[test]
    fn rejects_missing_work_and_inconsistent_inputs() {
        let a = "a".repeat(64);
        assert!(summary("complete need more fields").is_err());
        let mut r = [
            summary(&format!("complete {a} 13 7 3")).unwrap(),
            summary(&format!("complete {a} 13 6 1")).unwrap(),
        ];
        assert_eq!(validate(&r).unwrap(), (13, 4));
        r[0].done = 6;
        assert!(validate(&r).is_err());
        r[0].done = 7;
        r[1].fingerprint = "b".repeat(64);
        assert!(validate(&r).is_err());
    }
}
