"""Build and run a paired Linux timing diagnostic with fresh processes."""
import argparse
import csv
import hashlib
import math
import os
from pathlib import Path
from statistics import mean, median, stdev
import subprocess
import sys

HERE = Path(__file__).resolve().parent
CASES = ("member-heavy", "miss-heavy")
HEADER = "3ea8d9ac122dec9b55de0bad7516806ab744e6060130cae5fb1dda29ced62667"
p = argparse.ArgumentParser(description=__doc__)
p.add_argument("--case", choices=CASES + ("both",), default="both")
p.add_argument("--mode", choices=("agent-aa", "upstream-aa", "compare"), default="agent-aa")
p.add_argument("--pairs", type=int, default=21)
p.add_argument("--cpu", type=int, default=0)
p.add_argument("--output", type=Path, required=True)
p.add_argument("--expect", choices=("on", "off"), help="require the negotiated balloon bit")
p.add_argument("--profile", type=int, choices=range(4), help="default runs all four")
args = p.parse_args()
if args.pairs < 2 or args.cpu not in os.sched_getaffinity(0):
    p.error("need at least two pairs and an available guest CPU")
if args.output.exists():
    p.error("choose a new output file")


def reporting():
    devices = list(Path("/sys/bus/virtio/drivers/virtio_balloon").glob("virtio*/features"))
    if len(devices) == 1:
        bits = devices[0].read_text().strip()
        if len(bits) > 5 and bits[5] in "01":
            return "on" if bits[5] == "1" else "off"
    return "unknown"


def compile_case(case, upstream, folder):
    out = folder / (case + ("-public" if upstream else "-agent"))
    command = [os.environ.get("CXX", "g++"), "-std=c++17", "-O2", "-march=x86-64",
               "-mstringop-strategy=libcall", "-fno-exceptions", "-I", str(HERE / case)]
    if case == CASES[0]:
        command += ["-DMEMBER"]
    if upstream:
        header = HERE / "binaryfusefilter.h"
        if not header.exists() or hashlib.sha256(header.read_bytes()).hexdigest() != HEADER:
            sys.exit("provide the pinned public binaryfusefilter.h as described in README.md")
        command += ["-DUPSTREAM", "-I", str(HERE)]
    else:
        command += [str(HERE / case / "solution.cpp")]
    subprocess.run(command + [str(HERE / "replay.cpp"), "-o", str(out)], check=True)
    return out


def measure(exe, w):
    raw = subprocess.check_output([str(exe), str(w)], timeout=60, text=True)
    result = tuple(map(int, raw.split()))
    if len(result) != 6 or min(result[:3]) <= 0 or not 0 <= result[3] <= result[4]:
        raise RuntimeError("invalid result")
    return result


def summarize(case, profile, values):
    for index, region in enumerate(("build", "lookup")):
        a, b = [[row[side][index] / 1e6 for row in values] for side in range(2)]
        logs = [math.log(y / x) for x, y in zip(a, b)]
        noise = 100 * stdev(logs)
        gain = 100 * (1 - math.exp(mean(logs)))
        threshold = 100 * (1 - 0.95 * math.exp(-3 * noise / 100 / math.sqrt(len(logs))))
        tails = [sum(x > 2 * median(side) for x in side) for side in (a, b)]
        print(f"{case} {profile} {region}: median_ms={median(a):.2f}/{median(b):.2f} "
              f"slow={tails[0]}/{tails[1]} noise={noise:.2f} "
              f"observed_reduction={gain:.2f}% required={threshold:.2f}%", flush=True)


def main():
    from tempfile import TemporaryDirectory
    initial = reporting()
    if args.expect and args.expect != initial:
        sys.exit(f"reporting={initial}, expected {args.expect}")
    print(f"reporting={initial} mode={args.mode} pairs={args.pairs}", flush=True)
    cases = CASES if args.case == "both" else (args.case,)
    profiles = range(4) if args.profile is None else (args.profile,)
    with TemporaryDirectory() as tmp:
        exes = {}
        for case in cases:
            first = compile_case(case, args.mode != "agent-aa", Path(tmp))
            second = compile_case(case, False, Path(tmp)) if args.mode == "compare" else first
            exes[case] = (first, second)
        os.sched_setaffinity(0, {args.cpu})
        with args.output.open("x", newline="") as fp:
            writer = csv.writer(fp)
            writer.writerow("reporting mode task profile pair position slot build_ns lookup_ns "
                            "bytes fp misses digest".split())
            for case in cases:
                for w in profiles:
                    checked = {}
                    values = []
                    for i in range(args.pairs + 1):
                        row = [None, None]
                        # Pair 0 is the warm-up. Preserve it in the CSV only.
                        for position, side in enumerate((0, 1) if i % 2 else (1, 0)):
                            exe = exes[case][side]
                            result = measure(exe, w)
                            if checked.setdefault(exe, result[2:]) != result[2:]:
                                raise RuntimeError("non-deterministic result")
                            row[side] = result
                            writer.writerow([initial, args.mode, case, w, i, position, "AB"[side], *result])
                        if i:
                            values.append(row)
                    fp.flush()
                    summarize(case, w, values)
            if reporting() != initial:
                raise RuntimeError("balloon feature changed during timing")


if __name__ == "__main__":
    main()
