#!/usr/bin/env python3
"""Compare untouched baseline and candidate binaries; verify every output pixel.

Slow profiles use an explicit synthetic per-tile delay. They measure scheduling
and elasticity, not image-algorithm speedup. Run without competing benchmarks.
"""
import argparse
import json
import os
from pathlib import Path
import platform
import statistics
import subprocess

from benchmark_worker import run, write_csv


PROFILES = {
    "tiny_real": ("--sample", ()),
    "short_bursts_real": ("--sample-large", ("--jobs", "2", "--gap-ms", "250")),
    "sustained_simulated": ("--sample-large", ("--delay-ms", "20")),
    "warm_bursts_simulated": ("--sample", ("--jobs", "3", "--gap-ms", "250", "--delay-ms", "70")),
    "idle_release_simulated": ("--sample", ("--jobs", "2", "--gap-ms", "1600", "--delay-ms", "70")),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before", type=Path)
    parser.add_argument("after", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--repeats", type=int, default=5)
    args = parser.parse_args()
    if args.repeats < 3:
        parser.error("use at least three alternating trials")
    before, after = args.before.resolve(strict=True), args.after.resolve(strict=True)
    modes = [
        ("fixed4", before, ()),
        ("old_default", before, ("--dynamic",)),
        ("old_fast", before, ("--dynamic", "--scale-period-ms", "5", "--scale-samples", "2", "--scale-cooldown-ms", "15")),
        ("adaptive", after, ("--dynamic",)),
    ]
    rows, timeline = [], []
    # Warm filesystem/code caches equally, outside measurements.
    for binary in (before, after):
        run(binary, "--sample", "blur", ())
    for trial in range(1, args.repeats + 1):
        offset = (trial - 1) % len(modes)
        ordered = modes[offset:] + modes[:offset]
        for profile, (sample, workload) in PROFILES.items():
            for mode, binary, policy in ordered:
                stats, events = run(binary, sample, "blur", workload + policy)
                row = {"profile": profile, "trial": trial, "mode": mode, **stats}
                rows.append(row)
                for event in events:
                    if event["event"] in ("pool_target", "job_released", "job_completed"):
                        timeline.append({"profile": profile, "trial": trial, "mode": mode, **event})
            print(f"verified trial={trial} profile={profile}", flush=True)
    args.output.mkdir(parents=True, exist_ok=True)
    write_csv(args.output / "timings.csv", rows)
    write_csv(args.output / "timeline.csv", timeline)
    summary = []
    for profile in PROFILES:
        for mode, _, _ in modes:
            selected = [row for row in rows if row["profile"] == profile and row["mode"] == mode]
            summary.append({"profile": profile, "mode": mode, **{
                key: round(statistics.median(float(row[key]) for row in selected), 6)
                for key in ("seconds", "active_seconds", "mean_queue_ms", "cpu_seconds", "peak_target", "grow_events", "shrink_events")
            }})
    write_csv(args.output / "summary.csv", summary)
    environment = {
        "os": platform.freedesktop_os_release()["PRETTY_NAME"],
        "kernel": platform.release(), "affinity_cpus": sorted(os.sched_getaffinity(0)),
        "cpu": next((line.split(":", 1)[1].strip() for line in Path("/proc/cpuinfo").read_text().splitlines()
                     if line.startswith("model name")), platform.machine()),
        "before_binary": str(before), "after_binary": str(after), "repeats": args.repeats,
        "profiles": PROFILES, "all_outputs_match_serial": True,
        "timing_scope": "pool construction through final tile; excludes PNG encoding and serial reference; includes stated gaps",
    }
    (args.output / "environment.json").write_text(json.dumps(environment, indent=2) + "\n")
    print(json.dumps(summary, indent=2))


if __name__ == "__main__":
    main()
