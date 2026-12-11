"""Verify the deployed HTTP server, on-disk job storage and worker recovery."""
import contextlib
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
from threading import Barrier
import time
import urllib.error
import urllib.request

server, worker, demo, mkfs, fsctl = sys.argv[1:]
env = dict(os.environ, PV_USER1_PASSWORD="test-one", PV_USER2_PASSWORD="test-two",
           PV_ADMIN_PASSWORD="test-admin")
env.pop("PV_SCHEDULE_POLICY", None)


def eventually(operation, timeout=15):
    until = time.monotonic() + timeout
    while time.monotonic() < until:
        value = operation()
        if value:
            return value
        time.sleep(0.03)
    raise AssertionError("timed out waiting for server state")


@contextlib.contextmanager
def service(disk, crash=False, **settings):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    with subprocess.Popen([server, worker, str(disk), str(port)],
                          env=dict(env, PV_WORKER_DELAY_MS="750") | settings) as process:
        def request(path, status=200, token=None, data=None, content_type="application/json", raw=False):
            headers = {"Content-Type": content_type}
            if token:
                headers["Authorization"] = f"Bearer {token}"
            req = urllib.request.Request(f"http://127.0.0.1:{port}{path}", data=data, headers=headers)
            try:
                response = urllib.request.urlopen(req, timeout=4)
            except urllib.error.HTTPError as error:
                response = error
            with response:
                body = response.read()
                assert response.code == status, (path, response.code, body[:500])
                return body if raw else json.loads(body)

        def listening():
            if process.poll() is not None:
                raise AssertionError(f"server exited with {process.returncode}")
            try:
                return bool(request("/", raw=True))
            except urllib.error.URLError:
                return False

        try:
            eventually(listening)
            yield request, process.pid
        finally:
            if process.poll() is None:
                process.terminate()
            try:
                result = process.wait(timeout=8)
                assert result == (-9 if crash else 0), result
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
                raise


def login(request, username, password):
    return request("/api/login", data=json.dumps({"username": username, "password": password}).encode())["token"]


def upload(request, token, image, operation, priority, status=201):
    boundary = "pv-test-boundary"
    parts = [("image", image, '; filename="fixture.ppm"'), ("operation", operation.encode(), ""),
             ("priority", priority.encode(), "")]
    body = b"".join(f'--{boundary}\r\nContent-Disposition: form-data; name="{name}"{suffix}\r\n\r\n'.encode()
                    + data + b"\r\n" for name, data, suffix in parts)
    body += f"--{boundary}--\r\n".encode()
    return request("/api/jobs", status, token, body, f"multipart/form-data; boundary={boundary}")


def check_recovery(request, admin, target, reason):
    assignment = target["assignment"]
    job, tile = assignment["job_id"], assignment["tile_id"]
    attempts = request(f"/api/jobs/{job}/tiles/{tile}/history", token=admin)["attempts"]
    assert [a["outcome"] for a in attempts] == [reason, "committed"], attempts
    assert [int(a["attempt_id"]) for a in attempts] == [1, 2]
    assert attempts[0]["pid"] == target["pid"] != attempts[1]["pid"]
    state = request("/api/admin/state", token=admin)
    assert len({w["pid"] for w in state["workers"]}) == 4
    assert target["pid"] not in [w["pid"] for w in state["workers"]]
    event = next(e for e in state["events"] if e["type"] == "worker_exit_requeued"
                 and e["pid"] == target["pid"])
    return {"event": event, "attempts": attempts, "pool_pids": [w["pid"] for w in state["workers"]]}


with tempfile.TemporaryDirectory(prefix="pv-week1-") as directory:
    path = Path(directory)
    disk = path / "disk.img"
    source = path / "fixture.ppm"
    width, height = 769, 513
    pixels = bytes(range(256)) * ((width * height * 3 + 255) // 256)
    image = f"P6\n{width} {height}\n255\n".encode() + pixels[:width * height * 3]
    source.write_bytes(image)
    subprocess.run([mkfs, str(disk), "16", "256"], check=True)
    references = {}
    for operation in ("blur", "gray"):
        output = path / f"{operation}.png"
        subprocess.run([demo, str(source), operation, str(output), "--serial"], check=True)
        references[operation] = output.read_bytes()

    with service(disk) as (request, _):
        one = login(request, "user1", "test-one")
        two = login(request, "user2", "test-two")
        admin = login(request, "admin", "test-admin")
        start = Barrier(2, timeout=5)

        def client(token, operation, priority):
            start.wait()
            submitted = upload(request, token, image, operation, priority)["job_id"]
            assert request(f"/api/jobs/{submitted}", token=token)["job_id"] == submitted
            return submitted

        with ThreadPoolExecutor(max_workers=2) as clients:
            normal = clients.submit(client, one, "blur", "normal")
            high = clients.submit(client, two, "gray", "high")
            first, second = normal.result(), high.result()
        assert first != second
        first_path = f"/api/jobs/{first}"
        request(first_path + "/download", 409, one)
        second_path = f"/api/jobs/{second}"
        request(first_path, 404, two)
        request(second_path + "/download", 404, one)
        assert [job["job_id"] for job in request("/api/jobs", token=one)["jobs"]] == [first]
        assert [job["job_id"] for job in request("/api/jobs", token=two)["jobs"]] == [second]

        def busy():
            active = [w for w in request("/api/admin/state", token=admin)["workers"]
                      if w["assignment"] and not w["stopping"]]
            return active if len(active) == 4 else None

        target = eventually(busy)[0]
        terminated = f'/api/admin/workers/{target["pid"]}/terminate'
        request(terminated, 403, one, b"")
        request(terminated, 202, admin, b"")
        for token, job_path, operation in ((one, first_path, "blur"), (two, second_path, "gray")):
            eventually(lambda: request(job_path, token=token)["result_ready"])
            assert request(job_path + "/download", token=token, raw=True) == references[operation]
            assert request(job_path + "/tiles/1/pixels", token=token, raw=True).startswith(b"\x89PNG\r\n\x1a\n")
        request(first_path + "/tiles/1/pixels", 404, two)
        check_recovery(request, admin, target, "terminated")
        print("concurrent_uploads:", json.dumps({"job_ids": [first, second],
              "distinct_accounts": True, "isolated_results_match_serial": True}))

    # Leave all original tiles and the PNG intact, but remove the publication marker.
    # The result comes from saved tiles, and D's durable history survives restart.
    subprocess.run([fsctl, str(disk), "rm", f"/jobs/{first}/result.json"], check=True)
    with service(disk, PV_WORKER_DELAY_MS="1800") as (request, server_pid):
        one = login(request, "user1", "test-one")
        admin = login(request, "admin", "test-admin")
        assert request(first_path, token=one)["result_ready"]
        assert request(first_path + "/download", token=one, raw=True) == references["blur"]
        restored = request(first_path + "/tiles/1/history", token=one)["attempts"]
        assert restored and restored[-1]["outcome"] in ("committed", "committed_recovered"), restored
        assert "reserved_epoch_ms" in restored[-1], restored

        job = upload(request, one, image, "blur", "normal")["job_id"]
        job_path = f"/api/jobs/{job}"

        def active_worker():
            state = request("/api/admin/state", token=admin)
            active = [w for w in state["workers"] if w["assignment"]
                      and w["assignment"]["job_id"] == job and not w["stopping"]]
            return active[0] if active else None

        target = eventually(active_worker)
        committed = []
        victim = target["pid"]
        status = Path(f"/proc/{victim}/status").read_text()
        assert f"PPid:\t{server_pid}\n" in status, status
        subprocess.run(["kill", "-KILL", str(victim)], check=True)
        detail = eventually(lambda: item if (item := request(job_path, token=one))["result_ready"] else None)
        assert detail["committed_tiles"] == detail["tile_count"]
        for tile in committed:
            history = request(f"{job_path}/tiles/{tile}/history", token=one)["attempts"]
            assert [a["outcome"] for a in history] == ["committed"], history
        result = request(job_path + "/download", token=one, raw=True)
        assert result == references["blur"]
        evidence = check_recovery(request, admin, target, "process_exit")
        print("terminal_recovery:", json.dumps(dict(evidence, retained_tiles=committed,
              final_sha256=hashlib.sha256(result).hexdigest())))

    # A killed server must retain D's reserved attempt IDs and resume only C's missing tiles.
    restart_disk = path / "restart.img"
    subprocess.run([mkfs, str(restart_disk), "16", "256"], check=True)
    with service(restart_disk, crash=True, PV_WORKER_DELAY_MS="3000") as (request, server_pid):
        one = login(request, "user1", "test-one")
        admin = login(request, "admin", "test-admin")
        saved = upload(request, one, image, "gray", "normal")["job_id"]
        eventually(lambda: request(f"/api/jobs/{saved}", token=one)["result_ready"])
        pending = upload(request, one, image, "blur", "normal")["job_id"]
        def partially_committed():
            state = request("/api/admin/state", token=admin)
            detail = next(item for item in state["jobs"] if item["job_id"] == pending)
            committed = {int(t["tile_id"]) for t in detail["tiles"] if t["state"] == "committed"}
            running = {int(t["tile_id"]) for t in detail["tiles"] if t["state"] == "running"}
            return (committed, running) if committed and running else None

        committed_before, running_before = eventually(partially_committed)
        os.kill(server_pid, 9)
    with service(restart_disk) as (request, _):
        one = login(request, "user1", "test-one")
        assert request(f"/api/jobs/{saved}", token=one)["result_ready"]
        assert request(f"/api/jobs/{saved}/download", token=one, raw=True) == references["gray"]
        eventually(lambda: request(f"/api/jobs/{pending}", token=one)["result_ready"])
        assert request(f"/api/jobs/{pending}/download", token=one, raw=True) == references["blur"]
        retried = 0
        for tile in range(1, 13):
            attempts = request(f"/api/jobs/{pending}/tiles/{tile}/history", token=one)["attempts"]
            ids = [int(a["attempt_id"]) for a in attempts]
            if tile in committed_before:
                assert ids == [1] and attempts[0]["outcome"] in (
                    "committed", "committed_recovered"), attempts
            elif ids == [1, 2]:
                assert attempts[0]["outcome"] == "interrupted_by_restart", attempts
                assert attempts[1]["outcome"] == "committed", attempts
                retried += 1
            else:
                assert ids == [1] and attempts[0]["outcome"] in (
                    "committed", "committed_recovered"), attempts
        assert retried >= 1 and running_before, (committed_before, running_before, retried)
        print("server_restart:", json.dumps({"saved_job": saved, "resumed_job": pending,
              "committed_before_crash": len(committed_before), "retried_tiles": retried,
              "old_attempt_ids_not_reused": True, "result_matches_serial": True}))

    dynamic_disk = path / "dynamic.img"
    subprocess.run([mkfs, str(dynamic_disk), "16", "256"], check=True)
    with service(dynamic_disk, PV_DYNAMIC_WORKERS="1", PV_WORKER_DELAY_MS="1800") as (request, _):
        one = login(request, "user1", "test-one")
        admin = login(request, "admin", "test-admin")
        dynamic_job = upload(request, one, image, "gray", "normal")["job_id"]
        def expanded():
            state = request("/api/admin/state", token=admin)
            return state if state["pool"]["current"] > 4 else None

        state = eventually(expanded)
        peak = state["pool"]["current"]
        assert state["pool"]["dynamic"] and peak == len(state["workers"])
        assert request(f"/api/jobs/{dynamic_job}", token=one)["worker_count"] >= peak
        growth = next(item for item in state["pool"]["changes"]
                      if item["reason"] == "sustained_backlog")
        assert growth["target"] == peak and growth["queued_tiles"] >= 4
        eventually(lambda: request(f"/api/jobs/{dynamic_job}", token=one)["result_ready"])
        assert request(f"/api/jobs/{dynamic_job}/download", token=one, raw=True) == references["gray"]
        eventually(lambda: len(request("/api/admin/state", token=admin)["workers"]) == 4)
        pool = request("/api/admin/state", token=admin)["pool"]
        shrink = next(item for item in pool["changes"] if item["reason"] == "idle_timeout")
        assert pool["target"] == pool["current"] == 4
        assert shrink["epoch_ms"] > growth["epoch_ms"] and shrink["queued_tiles"] == 0
        assert any(item["reason"] == "scaled_down_reaped" for item in pool["changes"])
        assert request(f"/api/jobs/{dynamic_job}", token=one)["worker_count"] == 4
        print("dynamic_server:", json.dumps({"peak_workers": peak, "idle_workers": 4}))

    for policy, take_short in (("fcfs", False), ("sjf", True)):
        mode_disk = path / f"{policy}.img"
        subprocess.run([mkfs, str(mode_disk), "16", "256"], check=True)
        with service(mode_disk, PV_SCHEDULE_POLICY=policy, PV_WORKER_DELAY_MS="1800") as (request, _):
            one = login(request, "user1", "test-one")
            admin = login(request, "admin", "test-admin")
            long = upload(request, one, image, "blur", "normal")["job_id"]
            eventually(lambda: len([w for w in request("/api/admin/state", token=admin)["workers"]
                                    if w["assignment"]]) == 4)
            short = upload(request, one, b"P6\n1 1\n255\n\x01\x02\x03", "gray", "high")["job_id"]
            queue = request("/api/admin/state", token=admin)["queue"]
            assert {entry["job_id"] for entry in queue} == {long, short}, queue
            assert queue[0]["job_id"] == (short if take_short else long), queue
            for job in (long, short):
                eventually(lambda: request(f"/api/jobs/{job}", token=one)["result_ready"])
            print(f"server_policy: {policy} queue_head={queue[0]['job_id']} long={long} short={short}")

    aging_disk = path / "aging.img"
    subprocess.run([mkfs, str(aging_disk), "16", "256"], check=True)
    with service(aging_disk, PV_SCHEDULE_POLICY="aging", PV_AGING_AFTER_MS="100",
                 PV_WORKER_DELAY_MS="900") as (request, _):
        one = login(request, "user1", "test-one")
        admin = login(request, "admin", "test-admin")
        normal = upload(request, one, image, "blur", "normal")["job_id"]

        def occupied():
            state = request("/api/admin/state", token=admin)
            running = [w for w in state["workers"] if w["assignment"]]
            return state if len(running) == 4 and len(state["queue"]) >= 2 else None

        eventually(occupied)
        time.sleep(0.15)
        high = upload(request, one, b"P6\n1 1\n255\n\x01\x02\x03", "gray", "high")["job_id"]
        def high_is_queued():
            queue = request("/api/admin/state", token=admin)["queue"]
            return queue if any(item["job_id"] == high for item in queue) else None

        queue = eventually(high_is_queued)
        assert queue[0]["job_id"] == normal, queue
        assert request("/api/admin/state", token=admin)["scheduling"] == {
            "policy": "aging", "aging_after_ms": 100}
        assert queue[0]["original_priority"] == "normal" and queue[0]["wait_ms"] >= 100
        assert queue[0]["effective_priority"] == "high" and queue[0]["promoted"]
        high_entry = next(item for item in queue if item["job_id"] == high)
        assert high_entry["original_priority"] == high_entry["effective_priority"] == "high"
        assert not high_entry["promoted"]
        for job in (normal, high):
            eventually(lambda: request(f"/api/jobs/{job}", token=one)["result_ready"])
        print(f"server_policy: aging old_normal={normal} later_high={high} "
              f"aged_queue_head={queue[0]['job_id']}")

    auto_disk = path / "auto-fault.img"
    subprocess.run([mkfs, str(auto_disk), "16", "256"], check=True)
    with service(auto_disk, PV_WORKER_DELAY_MS="300") as (request, _):
        one = login(request, "user1", "test-one")
        admin = login(request, "admin", "test-admin")
        route = "/api/admin/fault-injection"

        def admin_state():
            return request("/api/admin/state", token=admin)

        assert admin_state()["fault_injection"] == {"enabled": False, "count": 0, "injections": []}
        request(route, 401, data=b'{"enabled":true}')
        request(route, 403, one, b'{"enabled":true}')
        request(route, 400, admin, b'{"enabled":"true"}')
        assert not admin_state()["fault_injection"]["enabled"]

        assert request(route, 200, admin, b'{"enabled":true}')["enabled"]
        affected = upload(request, one, image, "gray", "normal")["job_id"]
        affected_path = f"/api/jobs/{affected}"
        eventually(lambda: request(affected_path, token=one)["result_ready"])
        state = admin_state()
        faults = state["fault_injection"]
        assert faults["count"] == 1 and faults["enabled"]
        fault, = faults["injections"]
        assert fault["job_id"] == affected and fault["detection"] == "worker_exit_requeued"
        assert fault["failed_attempt"] == "1"
        assert fault["redispatched_attempt"] == fault["recovered_attempt"] == "2"
        assert fault["verification"] == "matched"
        assert fault["injected_epoch_ms"] <= fault["detected_epoch_ms"] <= (
            fault["redispatched_epoch_ms"]) <= fault["recovered_epoch_ms"]
        assert fault["recovery_ms"] > 0
        assert fault["pid"] not in {worker["pid"] for worker in state["workers"]}
        history = request(affected_path + "/tiles/history", token=one)["history"]
        failed, recovered = history[int(fault["tile_id"]) - 1]
        assert failed["outcome"] == "terminated" and failed["pid"] == fault["pid"]
        assert recovered["outcome"] == "committed" and recovered["pid"] == fault["redispatched_pid"]
        assert request(affected_path + "/download", token=one, raw=True) == references["gray"]
        assert not request(route, 200, admin, b'{"enabled":false}')["enabled"]
        unaffected = upload(request, one, image, "blur", "normal")["job_id"]
        eventually(lambda: request(f"/api/jobs/{unaffected}", token=one)["result_ready"])
        assert admin_state()["fault_injection"]["count"] == 1
        print("auto_fault:", json.dumps(fault))

    small = path / "small.img"
    subprocess.run([mkfs, str(small), "1", "64"], check=True)
    with service(small) as (request, _):
        one = login(request, "user1", "test-one")
        upload(request, one, image, "blur", "normal", 507)
        assert request("/api/jobs", token=one)["jobs"] == []
        small_width, small_height = 620, 330
        smaller = f"P6\n{small_width} {small_height}\n255\n".encode() + pixels[:small_width * small_height * 3]
        failed = upload(request, one, smaller, "invert", "normal")["job_id"]
        failed_path = f"/api/jobs/{failed}"
        state = eventually(lambda: (item if (item := request(failed_path, token=one))["error"]
                                   or item["result_ready"] else None))
        assert state["error"] == "no_space" and not state["result_ready"], state
        assert all(tile["state"] in ("committed", "failed") for tile in state["tiles"])
        request(failed_path + "/download", 409, one)
