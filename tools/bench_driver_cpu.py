#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Offline CPU microbenchmarks. Run in a clone with the pinned base commit.
--with-fork also needs the named andyli386 commit in the local Git object store.
Builds both sides from the same C harness. Never builds or installs the driver.
"""
import argparse
import csv
from pathlib import Path
import statistics
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BASE = "9b26f2568be635f99f492371d9d409112d43a1a7"
FORK = "722c8ee251859793de8d385808dff48e287006fc"


def revision(work, name, ref):
    include = work / name
    include.mkdir()
    for header in ("nvmtl_mem.h", "nvmtl_pretranslate.h"):
        (include / header).write_bytes(subprocess.check_output(
            ["git", "show", f"{ref}:plugin/{header}"], cwd=ROOT))
    return include


def run(args, work):
    builds = {"upstream": revision(work, "base", BASE), "candidate": ROOT / "plugin"}
    if args.with_fork:
        builds["andyli386"] = revision(work, "fork", FORK)
    print(subprocess.check_output([args.cc, "--version"], text=True).splitlines()[0], flush=True)
    flags = [args.cc, "-Wall", "-Wextra", "-Werror", "-O2"]
    for name, inc in builds.items():
        extra = [] if name == "upstream" else ["-DHAS_MEMORY_INDEX"]
        if name == "candidate":
            extra.append("-DDEMAND")
        subprocess.run(flags + ["-std=c11", "-I", inc] + extra + [
            ROOT / "tools/bench_memory_index.c", "-o", work / name], check=True)
        if name != "andyli386":
            extra = [] if name == "candidate" else ["-DMEASURE_BASELINE"]
            subprocess.run(flags + ["-std=gnu11", "-pthread", "-I", inc] + extra + [
                ROOT / "tools/test_shader_wait.c", "-o", work / "wait"], check=True)
            print(name, "shader", flush=True)
            subprocess.run([work / "wait"], check=True, timeout=30)
    checksums, samples, rows = {}, {}, []
    order = list(builds)
    for i in range(args.rounds):
        for name in order:
            output = subprocess.check_output([work / name], text=True, timeout=120)
            seen = set()
            for case, n, elapsed, digest, size in csv.reader(output.splitlines()):
                if case in seen or checksums.setdefault(case, digest) != digest:
                    raise ValueError(f"{case}: duplicate row or history mismatch for {name}")
                seen.add(case)
                ns = int(elapsed) / int(n)
                samples.setdefault(case, {}).setdefault(name, []).append(ns)
                rows.append((i + 1, name, case, n, elapsed, ns, digest, size))
            if not seen or seen != checksums.keys():
                raise ValueError(f"incomplete results for {name}")
        order = order[1:] + order[:1]
    if args.csv:
        with args.csv.open("w", newline="") as f:
            out = csv.writer(f)
            out.writerow(["round", "variant", "case", "operations", "elapsed_ns",
                          "ns_per_op", "batch_digest", "index_bytes"])
            out.writerows(rows)
    print(f"{args.rounds} rounds, ns/op, median (median absolute deviation)")
    print(f"{'workload':<20}", " ".join(f"{name:>19}" for name in builds))
    for case, group in samples.items():
        line = f"{case:<20}"
        for name in builds:
            values = group[name]
            if len(values) != args.rounds:
                raise ValueError(f"missing samples for {name} {case}")
            med = statistics.median(values)
            mad = statistics.median(abs(t - med) for t in values)
            line += f" {med:>10.2f} ({mad:>6.2f})"
        print(line)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default="cc")
    parser.add_argument("--rounds", type=int, default=11)
    parser.add_argument("--csv", type=Path)
    parser.add_argument("--with-fork", action="store_true")
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("rounds must be positive")
    with tempfile.TemporaryDirectory() as path:
        run(args, Path(path))
