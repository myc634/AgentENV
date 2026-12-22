"""Operator-side pinning for a disposable benchmark VM on a dedicated Linux worker.

The caller serializes launches, supplies a preallocated cgroup v2 threaded
partition and tears down the sandbox on any error. The Firecracker process
must already be in the same threaded domain. Call after vCPU creation and
verify again before accepting timings. Do not reuse a PID across restores.
"""

import os
from pathlib import Path


def _check_slot(slot: Path, cpu: int) -> None:
    if (slot / "cgroup.type").read_text().strip() != "threaded":
        raise ValueError("expected a threaded cgroup")
    if (slot / "cpuset.cpus.partition").read_text().strip() not in {"root", "isolated"}:
        raise ValueError("the CPU partition is inactive")
    if (slot / "cpuset.cpus.effective").read_text().strip() != str(cpu):
        raise ValueError("expected one reserved CPU")
    topology = Path(f"/sys/devices/system/cpu/cpu{cpu}/topology")
    if (topology / "thread_siblings_list").read_text().strip() != str(cpu):
        raise ValueError("this prototype requires a core without online SMT siblings")


def verify(pid: int, tid: int, slot: Path, cpu: int) -> None:
    """Reject a stale, shared or incorrectly pinned vCPU."""
    _check_slot(slot, cpu)
    if Path(f"/proc/{pid}/task/{tid}/comm").read_text().strip() != "fc_vcpu 0":
        raise RuntimeError("unexpected Firecracker vCPU")
    if (slot / "cgroup.threads").read_text().split() != [str(tid)]:
        raise RuntimeError("the partition must contain just the timed vCPU")
    if os.sched_getaffinity(tid) != {cpu}:
        raise RuntimeError("incorrect affinity")


def place(pid: int, slot: Path, cpu: int) -> int:
    """Move vCPU 0 into an empty partition. Leave other threads in the parent."""
    _check_slot(slot, cpu)
    if (slot / "cgroup.threads").read_text().split():
        raise RuntimeError("benchmark partition is occupied")
    proc = Path(f"/proc/{pid}")
    if (proc / "comm").read_text().strip() != "firecracker":
        raise ValueError("expected a Firecracker process")
    tasks = list((proc / "task").iterdir())
    targets = [t for t in tasks if (t / "comm").read_text().strip() == "fc_vcpu 0"]
    if len(targets) != 1:
        raise RuntimeError("expected exactly one vCPU 0")
    tid = int(targets[0].name)
    if any(cpu in os.sched_getaffinity(int(t.name)) for t in tasks):
        raise RuntimeError("reserved CPU still visible to parent tasks")
    (slot / "cgroup.threads").write_text(str(tid))
    os.sched_setaffinity(tid, {cpu})
    verify(pid, tid, slot, cpu)
    return tid
