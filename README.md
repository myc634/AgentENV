# Repeated filter construction and lookup inside AgentENV

This is the real workload behind [AgentENV #713](https://github.com/kvcache-ai/AgentENV/issues/713). An optimization run compares two versions of a static membership filter. Both receive the same keys and queries. We measure construction and batch lookup separately because a faster lookup can mask a slower build.

| Task | Public replay data | Agent implementation |
| --- | --- | --- |
| [Mostly positive queries](member-heavy/README.md) | 1–4 Mi keys, 8 Mi queries, 87.5–93.75% hits | [C++17](member-heavy/solution.cpp) · [API](member-heavy/api.h) |
| [Mostly negative queries](miss-heavy/README.md) | 0.5–2 Mi keys, 4 Mi queries, 95–100% misses | [C++17](miss-heavy/solution.cpp) · [API](miss-heavy/api.h) |

One Mi here is 1,048,576 items. The task descriptions have been anonymized. Both agent implementations match the measured sources byte for byte. [replay.cpp](replay.cpp) generates new deterministic public inputs. [run.py](run.py) compiles and times the programs. The original private fixtures, reference adapter and grader are excluded. The timing effect to look for is a change in the frequency of very slow builds across fresh guests.

## Quick check without external dependencies

Run inside a Linux x86-64 guest with GCC 12, Python 3.10+ and at least 1.5 GiB RAM. Keep the same image and resources for both settings. Guest CPU 0 must be available, or pass the same available `--cpu` in both settings. Use a new output filename for each run.

```sh
python3 run.py --mode agent-aa --output agent.csv
```

This compares each agent binary against itself. Use `--case member-heavy --profile 3 --pairs 2` for a short functionality check. Use 21 pairs for the timing comparison.

## Reproduce with a public baseline

The largest slowdowns in the historical runs were on the reference side. For the closest public comparison use FastFilter's [Binary Fuse 8](https://github.com/FastFilter/xor_singleheader/tree/5426b7d84994ecf60e596fde8ae70bc1ae7a9720). Fetch the pinned, unmodified header on a networked machine before copying this folder into the test guest. The runner checks its SHA-256. The upstream header is optional and is not bundled here.

```sh
curl -fLsS https://raw.githubusercontent.com/FastFilter/xor_singleheader/5426b7d84994ecf60e596fde8ae70bc1ae7a9720/include/binaryfusefilter.h -o binaryfusefilter.h
echo '3ea8d9ac122dec9b55de0bad7516806ab744e6060130cae5fb1dda29ced62667  binaryfusefilter.h' | sha256sum -c -
```

1. Use an isolated worker with [the opt-out patch](https://github.com/kvcache-ai/AgentENV/pull/714). Keep the balloon attached, DAMON enabled and guest reporting order at 6. Start with the unmodified default. Cold boot a new guest. Run the following inside it.

```sh
python3 run.py --mode compare --expect on --output compare-on.csv
```

2. Set `AENV_FIRECRACKER_FREE_PAGE_REPORTING=false` for the test worker process. Cold boot another guest from the same image. Run the following inside it.

```sh
python3 run.py --mode compare --expect off --output compare-off.csv
```

3. Repeat with fresh boots, alternating which setting runs first. Use separate outputs for each VM. For a same-code control, use `--mode upstream-aa` instead of `--mode compare` in both commands. To assess the two tasks in separate guests, specify `--case member-heavy` or `--case miss-heavy`.

The flag check reads negotiated feature bit 5 from the guest balloon device before and after the run. An unknown or inconsistent bit fails a run with `--expect`. Keep CPU placement and other policies fixed. Avoid snapshot restores because they carry saved device state. Budget for extra resident memory on the off worker.

## What to measure

Each profile runs one warm-up pair and 21 retained pairs in alternating AB/BA order. Each slot uses a fresh process. In compare mode A is the public upstream and B is the agent solution. An A/A control uses the same binary in both slots. Every input is fixed for that profile. Generation, process startup, result validation and destruction are outside the timed regions. There are no artificial sleeps, forced page faults or explicit page-discard calls.

The CSV includes the warm-up as pair 0. The summary excludes it. The harness checks every inserted key, the binary output and the repeatability of output digests, false positive counts and storage usage within each implementation. Different correct filters can have different false positives and layouts. Storage bytes reflect the respective allocation conventions.

- **Slow build** — elapsed time above twice the median of that slot, profile and guest. The two counts in the console are A and B.
- **Timing stability** — for each region, let `d = ln(time_B / time_A)` within a pair. Our engineering target for a same-code control is `100 × sample_sd(d) < 2`. This is roughly 2% scatter in the paired ratio. Individual samples can exceed that range.
- **Speed criterion** — we require at least 5% lower elapsed time with a three-standard-error margin. For 21 pairs the condition is `mean(d) + 3 × sample_sd(d) / sqrt(21) <= ln(0.95)`. At noise 2, the observed geometric-mean reduction must reach about 6.24%. At noise 10, it must reach about 11.02%. This explains why long tails matter even if end-to-end times look similar.

Compare distributions over fresh VMs. The repeated samples within one VM share the same environment.

## Public replay verification

We ran this package inside four fresh AgentENV guests with reporting negotiated on, GCC 12.2 and Python 3.12. One guest ran `compare` and three additional guests ran `upstream-aa`. All eight input profiles completed in each run, with the same output checksums for each implementation and profile across repeated invocations. See [64 profile and region summaries](public-results.csv). Each summary uses 21 pairs after one warm-up pair.

| Public upstream A/A control | Median build noise | Median lookup noise | Build profiles below 2 | Slow builds |
| --- | ---: | ---: | ---: | ---: |
| Member-heavy | 5.10 | 10.07 | 0 / 12 | 0 / 504 |
| Miss-heavy | 3.85 | 6.26 | 1 / 12 | 0 / 504 |

The values above are medians over three VM medians, using the four profile values per VM in the CSV. In this small verification, 23 of 24 build profiles missed the noise target. No build exceeded twice its local median in the 1,008 retained same-code observations or in the 336 retained reference-versus-agent observations. This public run demonstrates measurable variation. It did **not** reproduce the extreme construction tail from the earlier nested study. We did not control the worker setting for this public replay check, so it cannot measure the effect of disabling reporting. The public baseline calls the upstream header directly, the inputs are new, and the harness uses an in-process clock. Do not pool these observations with the original study.

## Original results with the two agent solutions

We tested one patched AgentENV v0.2.7 build on one nested KVM worker. Eighty fresh guests covered two tasks, ten repetitions, two placements and two reporting settings. A wave ran two guests for the same task and setting, one with ordinary placement and one with a reserved core. The setting used first alternated across repetitions. Every guest kept the balloon attached, DAMON enabled and the reporting order at 6. We verified the negotiated bit before and after measurement.

This table covers the original reference-versus-agent runs only. It excludes both the same-code tests and the page sweep. Each row represents 20 VMs. Each VM contributed four inputs × 21 pairs × two programs after warm-up.

| CPU placement | Reporting | Slow builds, both programs | VMs affected | Build checks passing the timing rule | Guests passing all four build checks |
| --- | --- | ---: | ---: | ---: | ---: |
| Ordinary | On | 170 / 3,360 | 15 / 20 | 66 / 80 | 10 / 20 |
| Ordinary | Off | 1 / 3,360 | 1 / 20 | 78 / 80 | 18 / 20 |
| Reserved core | On | 148 / 3,360 | 14 / 20 | 72 / 80 | 14 / 20 |
| Reserved core | Off | 0 / 3,360 | 0 / 20 | 77 / 80 | 17 / 20 |

Under ordinary placement all 80 build checks in both settings cleared the raw 5% point estimate. The uncertainty margin changed how many passed. With reporting on, 145 of the 170 slow builds were on the reference side and 25 were on the agent side. A delayed reference can make the apparent gain look larger while reducing confidence in that gain.

The following control used the original reference on both sides. Each cell shows the median noise over ten guests after taking the median over the four profiles in each guest. These use the same units as the target of 2 above.

| Task, ordinary placement | Build on | Build off | Lookup on | Lookup off |
| --- | ---: | ---: | ---: | ---: |
| Member-heavy | 43.27 | 7.51 | 5.09 | 3.55 |
| Miss-heavy | 10.83 | 6.61 | 5.18 | 4.50 |

Disabling reporting substantially reduced the construction tail in this environment. Neither task reached the target of 2. The worker may keep more memory resident between bursts when reporting is disabled. A dedicated worker can choose that tradeoff. The data do not establish an effect size for a native worker, all machines or general applications.
