#!/usr/bin/env python3
"""Inject server crashes and verify durable tile recovery through the real HTTP service."""

import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import random
import signal
import socket
import subprocess
import tempfile
import time
import urllib.error
import urllib.request


PASSWORDS = {
    "PV_USER1_PASSWORD": "d-test-user",
    "PV_USER2_PASSWORD": "d-test-user2",
    "PV_ADMIN_PASSWORD": "d-test-admin",
}
CSV_FIELDS = (
    "scenario", "repeat", "seed", "committed_before_crash",
    "late_committed_tiles", "redispatched_tiles", "attempt_ids_incremented",
    "recovery_seconds", "result_matches_serial", "result_sha256",
)


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", required=True, type=Path)
    parser.add_argument("--worker", required=True, type=Path)
    parser.add_argument("--demo", required=True, type=Path)
    parser.add_argument("--mkfs", required=True, type=Path)
    parser.add_argument(
        "--scenarios", nargs="+",
        choices=("worker_executing", "partial_commit"),
        default=("worker_executing", "partial_commit"),
    )
    parser.add_argument("--repeats", type=int, default=1)
    parser.add_argument("--seed", type=int, default=20261210)
    parser.add_argument("--worker-delay-ms", type=int, default=1100)
    parser.add_argument("--stage-timeout-sec", type=float, default=45)
    parser.add_argument(
        "--output-csv",
        type=Path,
        default=Path("docs/evidence/d-week2/recovery.csv"),
    )
    args = parser.parse_args()
    if args.repeats < 1:
        parser.error("--repeats must be at least one")
    if args.worker_delay_ms < 500 or args.worker_delay_ms > 30000:
        parser.error("--worker-delay-ms must be between 500 and 30000")
    if args.stage_timeout_sec <= 0:
        parser.error("--stage-timeout-sec must be positive")
    for executable in (args.server, args.worker, args.demo, args.mkfs):
        if not executable.is_file():
            parser.error(f"executable does not exist: {executable}")
    args.server = args.server.resolve()
    args.worker = args.worker.resolve()
    args.demo = args.demo.resolve()
    args.mkfs = args.mkfs.resolve()
    return args


def eventually(operation, timeout, description):
    deadline = time.monotonic() + timeout
    last_error = None
    while time.monotonic() < deadline:
        try:
            value = operation()
            if value:
                return value
        except (urllib.error.URLError, TimeoutError) as error:
            last_error = error
        time.sleep(0.03)
    raise TimeoutError(f"timed out waiting for {description}: {last_error}")


class Service:
    def __init__(self, executable, worker, disk, delay_ms, log_path):
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            self.port = sock.getsockname()[1]
        self.log = log_path.open("wb")
        env = dict(os.environ, **PASSWORDS, PV_WORKER_DELAY_MS=str(delay_ms))
        env.pop("PV_SCHEDULE_POLICY", None)
        self.process = subprocess.Popen(
            [str(executable), str(worker), str(disk), str(self.port)],
            cwd=Path(__file__).resolve().parents[1],
            env=env, stdout=self.log, stderr=subprocess.STDOUT,
        )
        self.base = f"http://127.0.0.1:{self.port}"
        try:
            eventually(
                lambda: self.request("/", raw=True),
                15,
                "server readiness",
            )
        except Exception:
            self.abort()
            raise

    def request(self, path, status=200, token=None, data=None,
                content_type="application/json", raw=False):
        if self.process.poll() is not None:
            raise RuntimeError(
                f"server exited unexpectedly with {self.process.returncode}"
            )
        headers = {"Content-Type": content_type}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        request = urllib.request.Request(
            self.base + path, data=data, headers=headers
        )
        try:
            response = urllib.request.urlopen(request, timeout=8)
        except urllib.error.HTTPError as error:
            response = error
        with response:
            body = response.read()
            if response.code != status:
                raise AssertionError(
                    f"{path}: expected HTTP {status}, got {response.code}: "
                    f"{body[:300]!r}"
                )
            return body if raw else json.loads(body)

    def kill_for_crash(self):
        started = time.monotonic()
        self.process.send_signal(signal.SIGKILL)
        status = self.process.wait(timeout=10)
        self.log.close()
        if status != -signal.SIGKILL:
            raise AssertionError(f"server crash returned unexpected status {status}")
        return started

    def stop(self):
        if self.process.poll() is None:
            self.process.terminate()
            try:
                status = self.process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.abort()
                raise
            if status != 0:
                self.log.close()
                raise AssertionError(f"server exited unexpectedly with {status}")
        if not self.log.closed:
            self.log.close()

    def abort(self):
        if self.process.poll() is None:
            self.process.kill()
            self.process.wait(timeout=10)
        if not self.log.closed:
            self.log.close()


def login(service, username, password):
    payload = json.dumps(
        {"username": username, "password": password}
    ).encode()
    return service.request("/api/login", data=payload)["token"]


def upload(service, token, image, operation):
    boundary = "pv-d-fault-injection"
    parts = (
        ("image", image, '; filename="seeded.ppm"'),
        ("operation", operation.encode(), ""),
        ("priority", b"normal", ""),
    )
    body = b"".join(
        f'--{boundary}\r\nContent-Disposition: form-data; name="{name}"'
        f'{suffix}\r\n\r\n'.encode() + value + b"\r\n"
        for name, value, suffix in parts
    )
    body += f"--{boundary}--\r\n".encode()
    return service.request(
        "/api/jobs", status=201, token=token, data=body,
        content_type=f"multipart/form-data; boundary={boundary}",
    )["job_id"]


def make_source(path, seed):
    width, height = 1025, 769
    generator = random.Random(seed)
    pixels = bytes(generator.randrange(256) for _ in range(width * height * 3))
    encoded = f"P6\n{width} {height}\n255\n".encode() + pixels
    path.write_bytes(encoded)
    return encoded


def wait_for_crash_stage(service, admin, job_id, scenario, timeout):
    def stage():
        state = service.request("/api/admin/state", token=admin)
        job = next(
            (item for item in state["jobs"] if item["job_id"] == job_id),
            None,
        )
        if job is None:
            return None
        tiles = job["tiles"]
        committed = {
            int(tile["tile_id"]) for tile in tiles
            if tile["state"] == "committed"
        }
        running_attempts = {
            int(worker["assignment"]["tile_id"]):
                int(worker["assignment"]["attempt_id"])
            for worker in state["workers"]
            if worker["assignment"] and
            worker["assignment"]["job_id"] == job_id and
            any(
                int(tile["tile_id"]) ==
                    int(worker["assignment"]["tile_id"]) and
                tile["state"] == "running"
                for tile in tiles
            )
        }
        running = set(running_attempts)
        if not running:
            return None
        if scenario == "worker_executing" and not committed:
            return committed, running_attempts
        if scenario == "partial_commit" and committed:
            return committed, running_attempts
        return None

    return eventually(stage, timeout, f"{scenario} crash stage")


def record_scenario(args, root, repeat, scenario):
    seed = args.seed + repeat - 1
    case_dir = root / f"repeat-{repeat}-{scenario}"
    case_dir.mkdir()
    disk = case_dir / "disk.img"
    source_path = case_dir / "input.ppm"
    reference_path = case_dir / "serial.png"
    make_source(source_path, seed)
    subprocess.run(
        [str(args.mkfs), str(disk), "16", "256"],
        check=True, stdout=subprocess.DEVNULL,
    )
    subprocess.run(
        [str(args.demo), str(source_path), "blur", str(reference_path), "--serial"],
        check=True, stdout=subprocess.DEVNULL,
    )
    reference = reference_path.read_bytes()

    service = Service(
        args.server, args.worker, disk, args.worker_delay_ms,
        case_dir / "server-before-crash.log",
    )
    try:
        user = login(service, "user1", PASSWORDS["PV_USER1_PASSWORD"])
        admin = login(service, "admin", PASSWORDS["PV_ADMIN_PASSWORD"])
        job_id = upload(service, user, source_path.read_bytes(), "blur")
        committed_before, running_attempts = wait_for_crash_stage(
            service, admin, job_id, scenario, args.stage_timeout_sec
        )
        if scenario == "worker_executing" and committed_before:
            raise AssertionError("worker_executing scenario committed before crash")
        if scenario == "partial_commit" and not committed_before:
            raise AssertionError("partial_commit scenario has no committed tiles")

        crashed_at = service.kill_for_crash()
        service = None
    finally:
        if service is not None:
            service.stop()

    restored = Service(
        args.server, args.worker, disk, args.worker_delay_ms,
        case_dir / "server-after-restart.log",
    )
    try:
        user = login(restored, "user1", PASSWORDS["PV_USER1_PASSWORD"])
        job_path = f"/api/jobs/{job_id}"

        def result_ready():
            detail = restored.request(job_path, token=user)
            return detail if detail["result_ready"] else None

        detail = eventually(
            result_ready, args.stage_timeout_sec + 60,
            "recovered result publication",
        )
        recovery_seconds = time.monotonic() - crashed_at
        actual = restored.request(
            job_path + "/download", token=user, raw=True
        )
        result_matches = actual == reference
        if not result_matches:
            raise AssertionError("recovered PNG differs from serial reference")

        histories = {}
        for tile_id in range(1, int(detail["tile_count"]) + 1):
            histories[tile_id] = restored.request(
                f"{job_path}/tiles/{tile_id}/history", token=user
            )["attempts"]

        redispatched = 0
        late_committed = 0
        for tile_id, attempts in histories.items():
            ids = [int(item["attempt_id"]) for item in attempts]
            outcomes = [item["outcome"] for item in attempts]
            if tile_id in committed_before:
                if ids != [1] or outcomes[-1] not in (
                    "committed", "committed_recovered"
                ):
                    raise AssertionError(
                        f"committed tile {tile_id} was re-executed: {attempts}"
                    )
            elif tile_id in running_attempts:
                old_attempt = running_attempts[tile_id]
                if ids == [old_attempt] and outcomes[-1] in (
                    "committed", "committed_recovered"
                ):
                    late_committed += 1
                elif ids[:2] == [old_attempt, old_attempt + 1] and outcomes[:2] == [
                        "interrupted_by_restart", "committed"]:
                    redispatched += 1
                else:
                    raise AssertionError(
                        f"running tile {tile_id} did not advance attempt: {attempts}"
                    )
            elif ids != list(range(1, len(ids) + 1)) or outcomes[-1] != "committed":
                raise AssertionError(
                    f"tile {tile_id} has invalid post-restart history: {attempts}"
                )

        if not redispatched:
            raise AssertionError("no previously running tile advanced its Attempt ID")
        for tile_id in range(1, int(detail["tile_count"]) + 1):
            if tile_id not in committed_before and tile_id not in running_attempts:
                attempts = histories[tile_id]
                if [int(item["attempt_id"]) for item in attempts] != [1]:
                    raise AssertionError(
                        f"unassigned tile {tile_id} did not start at attempt 1: "
                        f"{attempts}"
                    )
        return {
            "scenario": scenario,
            "repeat": repeat,
            "seed": seed,
            "committed_before_crash": len(committed_before),
            "late_committed_tiles": late_committed,
            "redispatched_tiles": redispatched,
            "attempt_ids_incremented": True,
            "recovery_seconds": f"{recovery_seconds:.3f}",
            "result_matches_serial": result_matches,
            "result_sha256": hashlib.sha256(actual).hexdigest(),
        }
    finally:
        restored.stop()


def main():
    args = parse_args()
    args.output_csv.parent.mkdir(parents=True, exist_ok=True)
    rows = []
    with tempfile.TemporaryDirectory(prefix="pv-d-server-crash-") as directory:
        root = Path(directory)
        for repeat in range(1, args.repeats + 1):
            for scenario in args.scenarios:
                row = record_scenario(args, root, repeat, scenario)
                rows.append(row)
                print(json.dumps(row, sort_keys=True))

    with args.output_csv.open("w", newline="", encoding="utf-8") as stream:
        writer = csv.DictWriter(
            stream, fieldnames=CSV_FIELDS, lineterminator="\n"
        )
        writer.writeheader()
        writer.writerows(rows)
    print(f"wrote {len(rows)} measured runs to {args.output_csv}")


if __name__ == "__main__":
    main()
