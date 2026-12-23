# CPU timing on a disposable worker

These optional tools are for a trusted operator running one benchmark at a time.
They leave normal server behavior unchanged. Pinning constrains where a thread
can run. Other processes, interrupts and shared memory traffic can still affect
the core. Use [benchmark_vcpu.py](benchmark_vcpu.py) separately if the platform
already supplies an exclusive threaded partition.

## Prepare the worker

1. Use an isolated test worker, a fresh cold sandbox and the worker option
   [`AENV_FIRECRACKER_FREE_PAGE_REPORTING=false`](../docs/src/configuration/env-vars.md).
   Check the negotiated balloon features. Keep the balloon and DAMON enabled.
   Existing snapshots can retain the old device state.
2. Choose a NUMA node with capacity for both memory and CPU. Start the process
   that owns guest memory with a **process-local** NUMA preference. For example,
   prepend `numactl --preferred="$NODE"` to its usual launch command. In nested
   KVM this is the outer QEMU process. Check the worker's memory budget and
   pressure before admission. A preference permits fallback.
3. Obtain the PID and timed thread ID from the runtime that owns the VM.
   Use Firecracker's `fc_vcpu 0` for guest CPU 0. With nesting, obtain the
   corresponding outer thread ID from QMP `query-cpus-fast` on the verified
   instance socket. Refresh both IDs on every boot or restore. Run the helper
   as the VM owner with access to the VM's procfs entries.

## Place the benchmark

The [placement context](benchmark_locality.py) is a library for the operator's
supervisor. For a native worker, import it from the repository root and pass
the IDs and node selected above. The callable runs the guest preparation and
the original benchmark synchronously. Accept its result only after context exit.

```python
from scripts.benchmark_locality import placement


def measure(pid, tid, node, reserved, recent, run_guest):
    with placement(pid, tid, node=node, exclude=reserved, recent=recent[-4:]) as cpu:
        result = run_guest()
    return cpu, result
```

For nested workers, run this outer context on the physical host. During its
lifetime, use a second context inside the worker around guest preparation and
timing. For example, if the chosen outer thread backs worker CPU 2, use
`with placement(fc_pid, fc_tid, worker_cpu=2):` on the worker. Keep the
benchmark on CPU 0 in the inner guest. The inner context only separates vCPU 0
from the other Firecracker threads.

The host checks the VM's anonymous page distribution before and after the trial
and requires at least 98% on the selected node. This is a process-level proxy.
The prototype assumes a Linux host with an exposed L3 topology, at least two L3
groups on the node, and no online SMT sibling on the selected core. It samples
CPU counters for three seconds, requires at least 98% idle on the chosen CPU
and more than 31.25% aggregate idle capacity, and prefers less busy L3 groups.
Keep other users' fixed allocations and housekeeping CPUs in `exclude`. The
single-CPU affinity scan is best effort. The operator still owns admission and
serialization. The percentages are experimental settings, not a stability SLA.

The helper narrows existing thread masks and restores them on exit. Changing
thread sets, failed placement, loss of locality or failed restoration invalidate
the trial. Tear down the disposable instance on error. Always enforce a lifetime
limit outside the controller to handle abrupt process exit. Never run this
against a shared production VM.

## Guest pre-touch

Build the [helper](benchmark_pretouch.c) on a compatible Linux build node.

```sh
cc -std=c11 -O2 -Wall -Wextra -Werror -static scripts/benchmark_pretouch.c -o benchmark-pretouch
```

Copy the binary into the disposable guest. Run it once on an otherwise idle
guest before *either* timing phase, with CPU 0 available and enough memory
in both the guest and its cgroup. The experiment used 1,536 MiB guests with
more than 780,000 KiB available. Account for the worker's peak memory too.

```sh
set -eu
awk '/^MemAvailable:/ {ok = $2 > 780000} END {exit !ok}' /proc/meminfo
./benchmark-pretouch
```

The helper touches one byte per 4 KiB page in a fresh 512 MiB mapping, releases
it and reports elapsed nanoseconds, peak resident KiB and minor faults.
Abort on failure. Account for this one-time cost separately. Keep the original
warm-up, clock, input order and scoring guard. Measure identical code on both
sides as well as the actual optimization. Preserve slow observations and report
the dispersion across distinct guests. Performance depends on workload and host
pressure. Validate on the target worker before enabling a deployment policy.

## Focused tests

```sh
python3 -B -m unittest discover -s scripts/tests -p test_benchmark_locality.py -v
```
