"""Compare scheduling policies through the complete HTTP and storage path."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import contextlib
import csv
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import time
import urllib.error
import urllib.request


def request(port, path, token=None, data=None, content_type="application/json", *, raw=False):
    headers = {"Content-Type": content_type}
    if token:
        headers["Authorization"] = f"Bearer {token}"
    call = urllib.request.Request(f"http://127.0.0.1:{port}{path}", data=data, headers=headers)
    with urllib.request.urlopen(call, timeout=8) as response:
        body = response.read()
        return body if raw else json.loads(body)


def wait_for(operation, timeout=25):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        result = operation()
        if result:
            return result
        time.sleep(0.025)
    raise TimeoutError("server did not reach the expected state")


@contextlib.contextmanager
def service(server, worker, disk, policy, delay_ms=0, aging_ms=300):
    with socket.socket() as endpoint:
        endpoint.bind(("127.0.0.1", 0))
        port = endpoint.getsockname()[1]
    environment = dict(os.environ, PV_USER1_PASSWORD="schedule-benchmark",
                       PV_USER2_PASSWORD="schedule-benchmark-2",
                       PV_ADMIN_PASSWORD="schedule-benchmark-admin",
                       PV_WORKER_DELAY_MS=str(delay_ms), PV_SCHEDULE_POLICY=policy,
                       PV_AGING_AFTER_MS=str(aging_ms))
    with subprocess.Popen([server, worker, str(disk), str(port)], env=environment,
                          stdout=subprocess.DEVNULL, stderr=subprocess.PIPE) as process:
        def listening():
            if process.poll() is not None:
                raise RuntimeError(f"server exited with {process.returncode}: {process.stderr.read().decode()}")
            try:
                with urllib.request.urlopen(f"http://127.0.0.1:{port}/", timeout=2) as response:
                    return response.status == 200
            except urllib.error.URLError:
                return False

        try:
            wait_for(listening, 8)
            yield port
        finally:
            if process.poll() is None:
                process.terminate()
            try:
                assert process.wait(timeout=8) == 0
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
                raise


def upload(port, token, image, operation, priority):
    boundary = "pv-schedule-benchmark"
    parts = (("image", image, '; filename="fixture.ppm"'),
             ("operation", operation.encode(), ""), ("priority", priority.encode(), ""))
    body = b"".join(
        f'--{boundary}\r\nContent-Disposition: form-data; name="{name}"{suffix}\r\n\r\n'.encode()
        + value + b"\r\n" for name, value, suffix in parts
    ) + f"--{boundary}--\r\n".encode()
    return request(port, "/api/jobs", token, body,
                   f"multipart/form-data; boundary={boundary}")["job_id"]


def fixture(width, height):
    return f"P6\n{width} {height}\n255\n".encode() + bytes([37, 91, 163]) * (width * height)


def trial(server, worker, mkfs, policy, repeat, root, delay_ms, aging_ms):
    disk = root / f"{policy}-{repeat}.img"
    subprocess.run([mkfs, str(disk), "32", "512"], check=True, stdout=subprocess.DEVNULL)
    workload = (
        ("high", "gray", 513, 257),
        ("normal", "blur", 513, 257),
        ("high", "gray", 1537, 1025),
        ("high", "invert", 1025, 513),
    )
    inputs = [(priority, operation, fixture(width, height))
              for priority, operation, width, height in workload]
    with service(server, worker, disk, policy, delay_ms, aging_ms) as port:
        token = request(port, "/api/login",
                        data=b'{"username":"user1","password":"schedule-benchmark"}')["token"]
        upload_started = []

        def submit(index, priority, operation, image):
            planned_ms = index * 35
            time.sleep(max(0, start + planned_ms / 1000 - time.monotonic()))
            sent_ms = round((time.monotonic() - start) * 1000, 2)
            upload_started.append(time.monotonic())
            identifier = upload(port, token, image, operation, priority)
            return identifier, planned_ms, sent_ms

        with ThreadPoolExecutor(max_workers=len(inputs)) as clients:
            start = time.monotonic() + 0.5
            pending = [clients.submit(submit, index, *entry) for index, entry in enumerate(inputs)]
            submitted = [item.result() for item in pending]
        assert max(upload_started) - min(upload_started) < 0.5, upload_started
        assert len({identifier for identifier, _, _ in submitted}) == len(submitted)
        for identifier, planned_ms, sent_ms in submitted:
            detail = wait_for(lambda: ready_detail(port, token, identifier))
            records = []
            for tile in detail["tiles"]:
                attempts = request(port, f"/api/jobs/{identifier}/tiles/{tile['tile_id']}/history",
                                   token)["attempts"]
                assert len(attempts) == 1 and attempts[0]["outcome"] == "committed", attempts
                records.append(attempts[0])
            arrival = min(item["enqueued_ms"] for item in records)
            first = min(item["dispatched_ms"] for item in records)
            last = max(item["ended_ms"] for item in records)
            yield {
                "policy": policy, "repeat": repeat, "job_id": identifier,
                "priority": detail["priority"], "operation": detail["operation"],
                "tile_count": len(records), "arrival_ms": arrival,
                "planned_send_ms": planned_ms, "client_send_ms": sent_ms,
                "first_wait_ms": first - arrival, "turnaround_ms": last - arrival,
                "max_tile_wait_ms": max(item["dispatched_ms"] - item["enqueued_ms"]
                                        for item in records),
            }


def ready_detail(port, token, identifier):
    detail = request(port, f"/api/jobs/{identifier}", token)
    if detail["error"]:
        raise RuntimeError(f"job {identifier} failed: {detail['error']}")
    return detail if detail["result_ready"] else None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("server", "worker", "mkfs", "output"):
        parser.add_argument(name)
    parser.add_argument("--delay-ms", type=int, choices=(0, 150), default=0)
    parser.add_argument("--aging-ms", type=int, default=300)
    args = parser.parse_args()
    policies = ("priority", "aging") if args.delay_ms else ("priority", "fcfs", "sjf", "aging")
    fields = ("policy", "repeat", "job_id", "priority", "operation", "tile_count",
              "arrival_ms", "planned_send_ms", "client_send_ms",
              "first_wait_ms", "turnaround_ms", "max_tile_wait_ms",
              "delay_ms", "aging_ms")
    with tempfile.TemporaryDirectory(prefix="pv-aging-benchmark-") as directory:
        with open(args.output, "w", newline="", encoding="utf-8") as evidence:
            writer = csv.DictWriter(evidence, fieldnames=fields)
            writer.writeheader()
            for repeat in range(1, 4):
                for policy in policies:
                    rows = list(trial(args.server, args.worker, args.mkfs, policy, repeat,
                                      Path(directory), args.delay_ms, args.aging_ms))
                    writer.writerows(dict(row, delay_ms=args.delay_ms, aging_ms=args.aging_ms)
                                     for row in rows)
                    evidence.flush()
                    normal = next(row for row in rows if row["priority"] == "normal")
                    print(f"{policy} repeat={repeat} normal_first_wait_ms="
                          f"{normal['first_wait_ms']} turnaround_ms={normal['turnaround_ms']}",
                          flush=True)


if __name__ == "__main__":
    main()
