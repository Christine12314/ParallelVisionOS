#!/usr/bin/env python3
"""Run fixed-pool, elasticity and failure experiments against pv_worker_demo."""

import argparse
import csv
import json
import os
import platform
import statistics
import subprocess
from pathlib import Path


OPERATIONS = ("gray", "invert", "blur")
COUNTS = (1, 2, 4, 8)
SCALE = (
    "--dynamic", "--scale-max", "8", "--scale-period-ms", "5",
    "--scale-samples", "2", "--scale-cooldown-ms", "15",
)


def fields(line):
    return dict(part.split("=", 1) for part in line.split() if "=" in part)


def run(demo, sample, operation, flags):
    completed = subprocess.run(
        [str(demo), sample, operation, "-", *flags], check=True,
        capture_output=True, text=True, timeout=120,
    )
    lines = completed.stdout.splitlines()
    if not any(fields(line).get("pixel_difference") == "0" for line in lines):
        raise RuntimeError("pixel comparison was not reported")
    result, = (fields(line) for line in lines if line.startswith("tiles="))
    events = [fields(line) for line in lines if line.startswith("event=")]
    return result, events


def event_key(event):
    return tuple(int(event[field]) for field in ("job", "tile", "attempt"))


def failure_intervals(events, requested):
    injected = [event for event in events if event["event"] == "terminate"]
    exits = {event_key(event): event for event in events if event["event"] == "exit"}
    requeues = {event_key(event): event for event in events if event["event"] == "requeue"}
    dispatches = {event_key(event): event for event in events if event["event"] == "dispatch"}
    results = {}
    for event in events:
        if event["event"] != "result":
            continue
        tile = event_key(event)[:2]
        if tile in results:
            raise RuntimeError("tile committed twice")
        results[tile] = event
    if len(injected) != requested:
        raise RuntimeError("fault count differs from the request")
    for event in injected:
        job, tile, attempt = event_key(event)
        key = (job, tile, attempt)
        exit_event = exits[key]
        requeue = requeues[key]
        dispatch = dispatches[(job, tile, attempt + 1)]
        result = results[(job, tile)]
        if exit_event["pid"] != event["pid"] or int(result["attempt"]) <= attempt:
            raise RuntimeError("fault lifecycle did not advance the failed attempt")
        kill_ms, exit_ms, requeue_ms, dispatch_ms, result_ms = (
            float(entry["ms"]) for entry in (event, exit_event, requeue, dispatch, result)
        )
        if not kill_ms <= exit_ms <= requeue_ms <= dispatch_ms <= result_ms:
            raise RuntimeError("fault lifecycle timestamps are out of order")
        yield {
            "job": job, "tile": tile, "failed_attempt": attempt,
            "successful_attempt": result["attempt"], "failed_pid": event["pid"],
            "retry_pid": dispatch["pid"],
            "terminate_to_exit_ms": round(exit_ms - kill_ms, 3),
            "exit_to_redispatch_ms": round(dispatch_ms - exit_ms, 3),
            "exit_to_success_ms": round(result_ms - exit_ms, 3),
        }


def collect(demo, repeats, image):
    timing, timeline, failures = [], [], []
    for trial in range(1, repeats + 1):
        # Rotate the process-count order to reduce systematic warm-up bias.
        counts = COUNTS[(trial - 1) % len(COUNTS):] + COUNTS[:(trial - 1) % len(COUNTS)]
        for operation in OPERATIONS:
            round_rows = []
            for count in counts:
                stats, _ = run(demo, image, operation, ("--workers", str(count), "--quiet"))
                round_rows.append({
                    "suite": "scaling", "trial": trial, "input": image, "mode": "fixed",
                    "operation": operation, "initial_workers": count, **stats,
                })
            baseline = float(next(row["seconds"] for row in round_rows if row["initial_workers"] == 1))
            for row in round_rows:
                row["speedup"] = round(baseline / float(row["seconds"]), 4)
            timing.extend(round_rows)

        modes = ("fixed", "dynamic") if trial % 2 else ("dynamic", "fixed")
        for mode in modes:
            profile = ("--jobs", "2", "--gap-ms", "250")
            stats, events = run(demo, "--sample-large", "blur", profile + (SCALE if mode == "dynamic" else ()))
            timing.append({
                "suite": "elasticity", "trial": trial, "input": "--sample-large", "mode": mode,
                "operation": "blur", "initial_workers": 4, **stats,
            })
            for event in events:
                if event["event"] in ("pool_target", "job_released", "job_completed"):
                    timeline.append({"trial": trial, "mode": mode, **event})

        for requested in (1, 6):
            seed = 41 + trial
            flags = (
                "--faults", str(requested), "--seed", str(seed), "--delay-ms", "70",
                "--fault-interval-ms", "35",
            )
            stats, events = run(demo, "--sample", "blur", flags)
            if len([event for event in events if event["event"] == "result"]) != int(stats["tiles"]):
                raise RuntimeError("fault run has missing or duplicate result events")
            timing.append({
                "suite": "recovery", "trial": trial, "input": "--sample", "mode": "fixed",
                "operation": "blur", "initial_workers": 4, "seed": seed,
                "requested_faults": requested, **stats,
            })
            failures.extend(
                {"trial": trial, "seed": seed, "requested_faults": requested, **entry}
                for entry in failure_intervals(events, requested)
            )
        print(f"experiment round {trial}/{repeats} verified", flush=True)
    return timing, timeline, failures


def write_csv(path, rows):
    columns = list(dict.fromkeys(key for row in rows for key in row))
    with path.open("w", newline="", encoding="utf-8") as output:
        writer = csv.DictWriter(output, fieldnames=columns, lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)


def smoke(demo):
    stats, events = run(
        demo, "--sample", "blur",
        ("--jobs", "2", "--gap-ms", "20", "--faults", "3", "--seed", "42",
         "--delay-ms", "70", "--fault-interval-ms", "35"),
    )
    if int(stats["jobs"]) != 2 or int(stats["tiles"]) != 40:
        raise RuntimeError("the two-job demo did not process all 40 tiles")
    if len([event for event in events if event["event"] == "job_completed"]) != 2:
        raise RuntimeError("missing job completion events")
    if len(list(failure_intervals(events, 3))) != 3:
        raise RuntimeError("missing measured recovery intervals")
    stats, events = run(
        demo, "--sample-large", "blur",
        ("--dynamic", "--scale-max", "8", "--faults", "6", "--seed", "42",
         "--delay-ms", "20", "--fault-interval-ms", "70"),
    )
    if not 4 <= int(stats["peak_target"]) <= 8:
        raise RuntimeError("dynamic pool exceeded its capacity bounds")
    if len(list(failure_intervals(events, 6))) != 6:
        raise RuntimeError("dynamic pool lost a fault lifecycle")
    if len([event for event in events if event["event"] == "result"]) != int(stats["tiles"]):
        raise RuntimeError("dynamic recovery has missing or duplicate results")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("demo", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--image", default="--sample-large")
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--smoke", action="store_true")
    args = parser.parse_args()
    demo = args.demo.resolve(strict=True)
    if args.smoke:
        smoke(demo)
        return
    if args.output is None or args.repeats < 1:
        parser.error("full experiments require --output and a positive --repeats")
    timing, timeline, failures = collect(demo, args.repeats, args.image)
    args.output.mkdir(parents=True, exist_ok=True)
    for name, rows in (("timings", timing), ("pool_timeline", timeline), ("fault_recovery", failures)):
        write_csv(args.output / f"{name}.csv", rows)
    cpu_model = next(
        (line.split(":", 1)[1].strip() for line in Path("/proc/cpuinfo").read_text().splitlines()
         if line.startswith("model name")),
        platform.machine(),
    )
    environment = {
        "os": platform.freedesktop_os_release()["PRETTY_NAME"],
        "kernel": platform.release(), "cpu": cpu_model,
        "logical_cpu_affinity": len(os.sched_getaffinity(0)), "repeats": args.repeats,
        "recovery_samples": len(failures),
        "median_exit_to_success_ms": statistics.median(
            row["exit_to_success_ms"] for row in failures
        ),
    }
    (args.output / "environment.json").write_text(
        json.dumps(environment, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
    )


if __name__ == "__main__":
    main()
