//! Cold-boot CPU benchmarks on one operator-provisioned pair of logical CPUs.
//! Affinity controls our tasks only. The host owns physical core isolation.
use std::fs;
use std::path::PathBuf;
use std::sync::OnceLock;
use std::time::Duration;

use anyhow::{ensure, Context, Result};
use nix::sched::{sched_getaffinity, sched_setaffinity, CpuSet};
use nix::unistd::Pid;
use tokio::sync::{Semaphore, SemaphorePermit};
use tracing::info;

use crate::sandbox::envd::EnvdInstance;

static WORKER: OnceLock<Worker> = OnceLock::new();
static AVAILABLE: Semaphore = Semaphore::const_new(1);

#[derive(Debug)]
struct Worker {
    timed: usize,
    helper: usize,
    node: usize,
    pretouch: PathBuf,
}

fn single(cpu: usize) -> Result<CpuSet> {
    let mut mask = CpuSet::new();
    mask.set(cpu)?;
    Ok(mask)
}

fn pair(allowed: CpuSet) -> Result<(usize, usize)> {
    let cpus: Vec<_> = (0..CpuSet::count())
        .filter(|&i| allowed.is_set(i).unwrap_or(false))
        .collect();
    let [timed, helper] = cpus.as_slice() else {
        anyhow::bail!("benchmark_mode requires exactly two CPUs in the server launch affinity");
    };
    Ok((*timed, *helper))
}

fn node(cpu: usize) -> Result<usize> {
    for entry in fs::read_dir(format!("/sys/devices/system/cpu/cpu{cpu}"))? {
        if let Some(n) = entry?.file_name().to_string_lossy().strip_prefix("node") {
            return Ok(n.parse()?);
        }
    }
    anyhow::bail!("no NUMA topology for CPU {cpu}")
}

fn siblings(cpu: usize) -> Result<String> {
    Ok(fs::read_to_string(format!(
        "/sys/devices/system/cpu/cpu{cpu}/topology/thread_siblings_list"
    ))?
    .trim()
    .to_owned())
}

fn threads(pid: Pid) -> Result<Vec<Pid>> {
    fs::read_dir(format!("/proc/{pid}/task"))?
        .map(|entry| {
            let tid = entry?.file_name().to_string_lossy().parse()?;
            Ok(Pid::from_raw(tid))
        })
        .collect()
}

/// Call once at worker startup, before creating any sandbox or daemon.
/// The smaller CPU ID is reserved by the operator for guest CPU 0.
pub fn configure_benchmark_worker() -> Result<()> {
    let pretouch = std::env::current_exe()?.with_file_name("benchmark-pretouch");
    configure(pretouch)
}

fn configure(pretouch: PathBuf) -> Result<()> {
    let allowed = sched_getaffinity(Pid::from_raw(0))?;
    let (timed, helper) = pair(allowed)?;
    let timed_siblings = siblings(timed)?;
    ensure!(
        timed_siblings != siblings(helper)?,
        "benchmark CPUs share a physical core"
    );
    let node_id = node(timed)?;
    ensure!(
        node_id == node(helper)?,
        "benchmark CPUs must share a NUMA node"
    );
    ensure!(
        pretouch.is_file(),
        "missing benchmark-pretouch next to server"
    );

    // Tokio and the allocator may already have threads. Keep the whole
    // server on the helper so future children inherit this restriction.
    let helper_mask = single(helper)?;
    for tid in threads(Pid::this())? {
        ensure!(
            sched_getaffinity(tid)?.is_set(helper)?,
            "server thread excludes helper CPU"
        );
        sched_setaffinity(tid, &helper_mask)?;
    }
    check_helpers(Pid::this(), None, helper)?;
    WORKER
        .set(Worker {
            timed,
            helper,
            node: node_id,
            pretouch,
        })
        .map_err(|_| anyhow::anyhow!("benchmark worker already configured"))?;
    info!(timed, helper, node_id, %timed_siblings, "benchmark worker configured; host must reserve the timed core and its SMT siblings");
    Ok(())
}

fn ticks(stat: &str, cpu: usize) -> Result<(u64, u64)> {
    let name = format!("cpu{cpu}");
    let values = stat
        .lines()
        .find_map(|line| {
            let mut fields = line.split_whitespace();
            (fields.next()? == name).then_some(fields)
        })
        .context("missing benchmark CPU counters")?
        .take(8)
        .map(str::parse::<u64>)
        .collect::<Result<Vec<_>, _>>()?;
    ensure!(values.len() == 8, "incomplete CPU counters");
    Ok((values.iter().sum(), values[3]))
}

fn check_idle(before: (u64, u64), after: (u64, u64)) -> Result<()> {
    let elapsed = after
        .0
        .checked_sub(before.0)
        .context("CPU counters reset")?;
    let idle = after
        .1
        .checked_sub(before.1)
        .context("idle counters reset")?;
    ensure!(
        elapsed > 0 && idle <= elapsed && idle * 100 >= elapsed * 98,
        "benchmark CPU below 98% idle or counters unavailable ({idle}/{elapsed})"
    );
    Ok(())
}

fn check_helpers(pid: Pid, skip: Option<Pid>, helper: usize) -> Result<()> {
    let mask = single(helper)?;
    for tid in threads(pid)? {
        if Some(tid) != skip {
            ensure!(
                sched_getaffinity(tid)? == mask,
                "unexpected helper affinity on thread {tid}"
            );
        }
    }
    Ok(())
}

fn vcpu_zero(pid: Pid) -> Result<Pid> {
    let mut found = None;
    for tid in threads(pid)? {
        if fs::read_to_string(format!("/proc/{pid}/task/{tid}/comm"))?.trim() == "fc_vcpu 0" {
            ensure!(found.is_none(), "ambiguous Firecracker vCPU 0");
            found = Some(tid);
        }
    }
    found.context("missing Firecracker vCPU 0")
}

fn local_pages(maps: &str, node: usize) -> Result<(u64, u64)> {
    let mut total = 0;
    let mut local = 0;
    for line in maps.lines().filter(|line| line.contains(" anon=")) {
        for field in line.split_whitespace().filter_map(|s| s.strip_prefix('N')) {
            let (id, pages) = field.split_once('=').context("invalid NUMA count")?;
            let pages = pages.parse::<u64>()?;
            total += pages;
            if id.parse::<usize>()? == node {
                local += pages;
            }
        }
    }
    ensure!(
        total > 0 && local * 100 >= total * 98,
        "benchmark NUMA locality below 98% ({local}/{total})"
    );
    Ok((local, total))
}

pub(super) struct Slot {
    worker: &'static Worker,
    _permit: SemaphorePermit<'static>,
    timed_tid: OnceLock<Pid>,
    prepared: tokio::sync::OnceCell<()>,
}

impl Slot {
    pub async fn acquire(memory_mib: u32) -> Result<Self> {
        ensure!(
            memory_mib >= 1536,
            "benchmark_mode needs at least 1536 MiB guest RAM"
        );
        let worker = WORKER.get().context("benchmark worker not configured")?;
        let slot = Self::reserve(worker)?;
        let sample = || ticks(&fs::read_to_string("/proc/stat")?, worker.timed);
        let before = sample()?;
        tokio::time::sleep(Duration::from_secs(3)).await;
        check_idle(before, sample()?)?;
        Ok(slot)
    }

    fn reserve(worker: &'static Worker) -> Result<Self> {
        let permit = AVAILABLE
            .try_acquire()
            .context("benchmark worker already occupied")?;
        Ok(Self {
            worker,
            _permit: permit,
            timed_tid: OnceLock::new(),
            prepared: tokio::sync::OnceCell::new(),
        })
    }

    pub fn pin(&self, pid: Pid) -> Result<()> {
        // The child inherited the helper mask. Only vCPU 0 may move back
        // onto the other CPU in the original server launch mask.
        let tid = vcpu_zero(pid)?;
        check_helpers(pid, None, self.worker.helper)?;
        sched_setaffinity(tid, &single(self.worker.timed)?)?;
        self.timed_tid
            .set(tid)
            .map_err(|_| anyhow::anyhow!("benchmark vCPU was already pinned"))?;
        self.verify(pid)
    }

    fn verify(&self, pid: Pid) -> Result<()> {
        let tid = vcpu_zero(pid)?;
        ensure!(
            Some(&tid) == self.timed_tid.get()
                && sched_getaffinity(tid)? == single(self.worker.timed)?,
            "benchmark vCPU changed or lost affinity"
        );
        check_helpers(pid, Some(tid), self.worker.helper)
    }

    pub async fn prepare(&self, pid: Pid, envd: &EnvdInstance) -> Result<()> {
        self.verify(pid)?;
        self.prepared
            .get_or_try_init(|| async {
                let (ns, rss_kib, faults) = tokio::time::timeout(
                    Duration::from_secs(30),
                    envd.benchmark_pretouch(self.worker.pretouch.clone()),
                )
                .await
                .context("benchmark pre-touch timed out")??;
                info!(%pid, ns, rss_kib, faults, "benchmark guest pre-touch complete");
                Ok::<_, anyhow::Error>(())
            })
            .await?;
        self.verify_locality(pid)
    }

    pub fn verify_locality(&self, pid: Pid) -> Result<()> {
        self.verify(pid)?;
        let (local, total) = local_pages(
            &fs::read_to_string(format!("/proc/{pid}/numa_maps"))?,
            self.worker.node,
        )?;
        info!(%pid, tid = ?self.timed_tid.get(), cpu = self.worker.timed, helper = self.worker.helper, node = self.worker.node,
            local, total, "benchmark VM placement verified");
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn benchmark_requires_an_explicit_cpu_pair() -> Result<()> {
        let mut mask = single(9)?;
        assert!(pair(mask).is_err());
        mask.set(3)?;
        assert_eq!(pair(mask)?, (3, 9));
        mask.set(12)?;
        assert!(pair(mask).is_err());
        Ok(())
    }

    #[test]
    fn benchmark_idle_uses_the_selected_cpu_and_rejects_stale_samples() -> Result<()> {
        let before = ticks("cpu12 100 0 0 0 0 0 0 0\ncpu1 1 0 2 200 1 2 3 4 8 9", 1)?;
        assert_eq!(before, (213, 200));
        check_idle(before, (313, 298))?;
        assert!(check_idle(before, (313, 297)).is_err());
        assert!(check_idle(before, before).is_err());
        assert!(check_idle(before, (200, 199)).is_err());
        assert!(ticks("cpu12 1 2 3 4 5 6 7 8", 1).is_err());
        Ok(())
    }

    #[test]
    fn benchmark_requires_local_anonymous_memory() -> Result<()> {
        let maps = "01 default anon=100 N0=98 N1=2\n02 file=lib N1=999";
        assert_eq!(local_pages(maps, 0)?, (98, 100));
        assert!(local_pages(maps, 1).is_err());
        assert!(local_pages("03 default file=other N0=22", 0).is_err());
        Ok(())
    }

    #[test]
    fn benchmark_pins_only_vcpu_zero_and_detects_drift() -> Result<()> {
        // Run in a separate process. Never change the suite's own affinity.
        const CHILD: &str = "AENV_TEST_BENCHMARK_CHILD";
        if std::env::var_os(CHILD).is_none() {
            let name = std::thread::current().name().unwrap().to_owned();
            let result = std::process::Command::new(std::env::current_exe()?)
                .env(CHILD, "1")
                .args(["--exact", &name, "--nocapture"])
                .output()?;
            ensure!(
                result.status.success()
                    && String::from_utf8_lossy(&result.stdout).contains("1 passed"),
                "affinity subprocess failed: {}",
                String::from_utf8_lossy(&result.stderr)
            );
            return Ok(());
        }

        let this = Pid::from_raw(0);
        let allowed = sched_getaffinity(this)?;
        let mut choices = (0..CpuSet::count()).filter(|&cpu| allowed.is_set(cpu).unwrap_or(false));
        let Some(first) = choices.next() else {
            return Ok(());
        };
        let Some(other) = choices.find(|&c| {
            siblings(c).ok() != siblings(first).ok() && node(c).ok() == node(first).ok()
        }) else {
            eprintln!("affinity fixture needs two visible cores on one NUMA node");
            return Ok(());
        };
        let mut mask = single(first)?;
        mask.set(other)?;
        sched_setaffinity(this, &mask)?;
        configure(std::env::current_exe()?)?;
        let worker = WORKER.get().unwrap();
        let pid = Pid::this();
        let slot = Slot::reserve(worker)?;
        assert!(slot.pin(pid).is_err());
        let (ready, start) = std::sync::mpsc::channel();
        let (stop, done) = std::sync::mpsc::channel::<()>();
        let thread = std::thread::Builder::new()
            .name("fc_vcpu 0".into())
            .spawn(move || {
                ready.send(()).unwrap();
                let _ = done.recv();
            })?;
        start.recv_timeout(Duration::from_secs(5))?;
        slot.pin(pid)?;
        assert_eq!(sched_getaffinity(this)?, single(other)?);
        let tid = vcpu_zero(pid)?;
        assert_eq!(sched_getaffinity(tid)?, single(first)?);
        sched_setaffinity(tid, &single(other)?)?;
        assert!(slot.verify(pid).is_err());
        drop(stop);
        thread.join().unwrap();
        Ok(())
    }

    #[tokio::test]
    async fn benchmark_slot_lasts_until_stop_or_drop() -> Result<()> {
        let dir = tempfile::tempdir()?;
        let worker = Box::leak(Box::new(Worker {
            timed: 0,
            helper: 1,
            node: 0,
            pretouch: PathBuf::new(),
        }));
        let mut fc = super::super::FirecrackerInstance::new(dir.path().to_owned());
        assert!(Slot::acquire(1024).await.is_err());
        fc.benchmark = Some(Slot::reserve(worker)?);
        assert!(Slot::reserve(worker).is_err());
        fc.stop(Duration::from_secs(1)).await?;
        fc.benchmark = Some(Slot::reserve(worker)?);
        drop(fc);
        drop(Slot::reserve(worker)?);
        Ok(())
    }
}
