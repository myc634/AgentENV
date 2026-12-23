"""Opt-in placement for one disposable Firecracker VM or its outer KVM worker.

The operator owns the VM and serializes its lifecycle, including teardown on
errors. This only narrows affinities. It cannot reserve hardware. See
benchmark_locality.md for NUMA policy, guest preparation and nested use.
"""

import os
import re
import time
from contextlib import contextmanager
from pathlib import Path

SYS = Path("/sys/devices/system")
PROC = Path("/proc")


def _cpus(path):
    result = set()
    for item in path.read_text().strip().split(","):
        first, _, last = item.partition("-")
        result.update(range(int(first), int(last or first) + 1))
    return result


def _llc(cpu):
    base = SYS / "cpu" / f"cpu{cpu}"
    if _cpus(base / "topology/thread_siblings_list") != {cpu}:
        return set()
    for cache in (base / "cache").glob("index*"):
        if (cache / "level").read_text().strip() == "3":
            return _cpus(cache / "shared_cpu_list")
    return set()


def _ticks():
    result = {}
    for line in (PROC / "stat").read_text().splitlines():
        name, *fields = line.split()
        if name.startswith("cpu") and name[3:].isdigit():
            result[int(name[3:])] = (sum(map(int, fields[:8])), int(fields[3]))
    return result


def _fixed(pid):
    """Best-effort observation of other user threads pinned to one CPU."""
    taken = set()
    for proc in PROC.glob("[0-9]*"):
        if int(proc.name) in (pid, os.getpid()):
            continue
        try:
            # PF_KTHREAD includes per-CPU kernel threads on otherwise idle cores.
            if int((proc / "stat").read_text().rsplit(")", 1)[1].split()[6]) & 0x200000:
                continue
            for task in (proc / "task").iterdir():
                try:
                    mask = os.sched_getaffinity(int(task.name))
                except ProcessLookupError:
                    continue
                if len(mask) == 1:
                    taken.update(mask)
        except (FileNotFoundError, ProcessLookupError):
            continue
    return taken


def _check_memory(pid, node):
    local = total = 0
    for line in (PROC / str(pid) / "numa_maps").read_text().splitlines():
        if " anon=" in line:
            for index, pages in re.findall(r"\bN(\d+)=(\d+)", line):
                total += int(pages)
                if int(index) == node:
                    local += int(pages)
    if not total or local < 0.98 * total:
        raise RuntimeError("VM anonymous pages are not concentrated on the requested node")


def _choose(idle, pool, excluded, recent):
    # Equivalent to >20 idle core-equivalents on a 64-CPU host.
    if not idle or sum(idle.values()) <= len(idle) * 20 / 64:
        raise RuntimeError("insufficient host headroom")
    ranked = []
    for cpu in pool - excluded:
        if idle.get(cpu, 0) < 0.98:
            continue
        cache = _llc(cpu)
        if cpu not in cache or not cache <= idle.keys() or not pool - cache:
            continue
        busy = sum(1 - idle[c] for c in cache)
        ranked.append((cpu in recent, round(4 * busy), -idle[cpu], cpu, cache))
    if not ranked:
        raise RuntimeError("no quiet non-SMT core with room for helpers")
    return min(ranked)[-2:]


def _threads(pid):
    return {int(t.name): (t / "stat").read_text().rsplit(")", 1)[1].split()[19]
            for t in (PROC / str(pid) / "task").iterdir()}


@contextmanager
def placement(pid, tid, *, node=None, worker_cpu=None, exclude=(), recent=()):
    """Pin the timed thread in a caller-owned VM for the duration of one trial.

    Use node on the physical host. Use worker_cpu only for the inner
    Firecracker process, after pinning its backing KVM thread on the host.
    """
    if (node is None) == (worker_cpu is None):
        raise ValueError("specify exactly one of node or worker_cpu")
    proc = PROC / str(pid)
    if pid <= 0 or tid <= 0 or proc.stat().st_uid != os.geteuid():
        raise ValueError("expected an owned, running VM")
    name = (proc / "comm").read_text().strip()
    thread = (proc / "task" / str(tid) / "comm").read_text().strip()
    fc = name == "firecracker" and thread == "fc_vcpu 0"
    outer = name.startswith("qemu-system-") and re.fullmatch(r"CPU \d+/KVM", thread)
    if not (fc or (outer and node is not None)):
        raise ValueError("unexpected VM or vCPU thread")

    initial = _threads(pid)
    saved = {t: os.sched_getaffinity(t) for t in initial}
    if node is not None:
        _check_memory(pid, node)
        local = _cpus(SYS / "node" / f"node{node}" / "cpulist")
        blocked = set(exclude) | _fixed(pid)
        before = _ticks()
        time.sleep(3)
        after = _ticks()
        if before.keys() != after.keys():
            raise RuntimeError("CPU topology changed while sampling")
        idle = {k: (v[1] - before[k][1]) / max(1, v[0] - before[k][0])
                for k, v in after.items()}
        cpu, cache = _choose(idle, local & saved[tid], blocked | _fixed(pid), recent)
        helpers = local - cache
    else:
        cpu = worker_cpu
        helpers = set.union(*saved.values()) - {cpu}

    masks = {t: mask & ({cpu} if t == tid else helpers) for t, mask in saved.items()}
    if not all(masks.values()) or tid not in masks:
        raise RuntimeError("placement would violate an existing affinity")

    def verify(expected):
        if _threads(pid) != initial or any(
            os.sched_getaffinity(t) != mask for t, mask in expected.items()
        ):
            raise RuntimeError("VM threads or affinity changed during placement")

    verify(saved)
    changed = []
    try:
        for t, mask in masks.items():
            if mask != saved[t]:
                os.sched_setaffinity(t, mask)
                changed.append(t)
        verify(masks)
        yield cpu
        verify(masks)
        if node is not None:
            _check_memory(pid, node)
    finally:
        # Even a partial pin or failed benchmark must release surviving threads.
        failures = []
        for t in reversed(changed):
            try:
                path = proc / "task" / str(t) / "stat"
                if path.read_text().rsplit(")", 1)[1].split()[19] != initial[t]:
                    raise RuntimeError("thread replaced")
                os.sched_setaffinity(t, saved[t])
                if os.sched_getaffinity(t) != saved[t]:
                    raise RuntimeError("affinity did not restore")
            except (OSError, RuntimeError):
                failures.append(t)
        if failures:
            raise RuntimeError(f"could not restore VM threads {failures}")
