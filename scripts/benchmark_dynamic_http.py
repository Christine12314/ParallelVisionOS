#!/usr/bin/env python3
"""Compare pool modes through two authenticated clients and the real inode store."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import subprocess
import tempfile
from threading import Barrier
import time

from a_schedule_http_benchmark import fixture, ready_detail, request, service, upload, wait_for
from benchmark_worker import write_csv


def trial(build, mode, delay, root, image, reference):
    disk = root / "disk.img"
    subprocess.run([str(build / "mkfs"), str(disk), "64", "512"], check=True,
                   stdout=subprocess.DEVNULL)
    previous = os.environ.pop("PV_DYNAMIC_WORKERS", None)
    if mode != "fixed4":
        os.environ["PV_DYNAMIC_WORKERS"] = "1"
    try:
        with service(str(build / "src/server/pv_server"), str(build / "src/worker/pv_worker_process"),
                     disk, "priority", delay_ms=delay) as port:
            credentials = (
                b'{"username":"user1","password":"schedule-benchmark"}',
                b'{"username":"user2","password":"schedule-benchmark-2"}',
            )
            tokens = [request(port, "/api/login", data=value)["token"] for value in credentials]
            admin = request(port, "/api/login", data=b'{"username":"admin","password":"schedule-benchmark-admin"}')["token"]
            start = Barrier(3, timeout=10)

            def client(token):
                start.wait()
                began = time.monotonic()
                identifier = upload(port, token, image, "blur", "normal")
                wait_for(lambda: ready_detail(port, token, identifier))
                png = request(port, f"/api/jobs/{identifier}/download", token, raw=True)
                ended = time.monotonic()
                if png != reference:
                    raise AssertionError("HTTP result differs from serial PNG")
                return began, ended

            with ThreadPoolExecutor(max_workers=2) as clients:
                futures = [clients.submit(client, token) for token in tokens]
                start.wait()
                peak = 4
                while not all(future.done() for future in futures):
                    peak = max(peak, len(request(port, "/api/admin/state", admin)["workers"]))
                    time.sleep(0.05)
                spans = [future.result() for future in futures]
            # Also verify idle reclamation on the deployed service, outside timing.
            wait_for(lambda: len(request(port, "/api/admin/state", admin)["workers"]) == 4)
            return {
                "wall_seconds": max(end for _, end in spans) - min(begin for begin, _ in spans),
                "mean_client_seconds": sum(end - begin for begin, end in spans) / len(spans),
                "peak_workers": peak, "jobs": 2, "pixel_difference": 0,
            }
    finally:
        os.environ.pop("PV_DYNAMIC_WORKERS", None)
        if previous is not None:
            os.environ["PV_DYNAMIC_WORKERS"] = previous


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before", type=Path)
    parser.add_argument("after", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--repeats", type=int, default=3)
    args = parser.parse_args()
    if args.repeats < 3:
        parser.error("use at least three alternating trials")
    before, after = args.before.resolve(strict=True), args.after.resolve(strict=True)
    modes = [("fixed4", before), ("old_default", before), ("adaptive", after)]
    image = fixture(1025, 769)
    rows = []
    with tempfile.TemporaryDirectory(prefix="pv-dynamic-http-") as temporary:
        root = Path(temporary)
        source, output = root / "input.ppm", root / "reference.png"
        source.write_bytes(image)
        subprocess.run([str(after / "src/worker/pv_worker_demo"), str(source), "blur", str(output), "--serial"], check=True)
        reference = output.read_bytes()
        for repeat in range(1, args.repeats + 1):
            offset = (repeat - 1) % len(modes)
            for delay in (0, 150):
                for mode, build in modes[offset:] + modes[:offset]:
                    case_root = root / f"{repeat}-{delay}-{mode}"
                    case_root.mkdir()
                    result = trial(build, mode, delay, case_root, image, reference)
                    rows.append({"repeat": repeat, "delay_ms": delay, "mode": mode, **result})
                    print(json.dumps(rows[-1]), flush=True)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    write_csv(args.output, rows)


if __name__ == "__main__":
    main()
