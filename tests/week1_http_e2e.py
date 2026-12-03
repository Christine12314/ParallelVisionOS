"""Verify the deployed HTTP server, on-disk job storage and worker recovery."""
import contextlib
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

server, worker, demo, mkfs = sys.argv[1:]
env = dict(os.environ, PV_USER1_PASSWORD="test-one", PV_USER2_PASSWORD="test-two",
           PV_ADMIN_PASSWORD="test-admin", PV_WORKER_DELAY_MS="450")


def eventually(operation, timeout=15):
    until = time.monotonic() + timeout
    while time.monotonic() < until:
        value = operation()
        if value:
            return value
        time.sleep(0.03)
    raise AssertionError("timed out waiting for server state")


@contextlib.contextmanager
def service(disk):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    with subprocess.Popen([server, worker, str(disk), str(port)], env=env) as process:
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
            yield request
        finally:
            if process.poll() is None:
                process.terminate()
            try:
                assert process.wait(timeout=8) == 0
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

    with service(disk) as request:
        one = login(request, "user1", "test-one")
        two = login(request, "user2", "test-two")
        admin = login(request, "admin", "test-admin")
        first = upload(request, one, image, "blur", "normal")["job_id"]
        first_path = f"/api/jobs/{first}"
        request(first_path + "/download", 409, one)
        second = upload(request, two, image, "gray", "high")["job_id"]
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
        assignment = target["assignment"]
        history_path = f'/api/jobs/{assignment["job_id"]}/tiles/{assignment["tile_id"]}/history'

        for token, job_path, operation in ((one, first_path, "blur"), (two, second_path, "gray")):
            eventually(lambda: request(job_path, token=token)["result_ready"])
            assert request(job_path + "/download", token=token, raw=True) == references[operation]
            assert request(job_path + "/tiles/1/pixels", token=token, raw=True).startswith(b"\x89PNG\r\n\x1a\n")
        request(first_path + "/tiles/1/pixels", 404, two)
        attempts = request(history_path, token=admin)["attempts"]
        assert [a["outcome"] for a in attempts] == ["terminated", "committed"], attempts
        assert [int(a["attempt_id"]) for a in attempts] == [1, 2]
        state = request("/api/admin/state", token=admin)
        assert len(state["workers"]) == 4
        assert target["pid"] not in [w["pid"] for w in state["workers"]]
        assert any(e["type"] == "worker_exit_requeued" for e in state["events"])

    with service(disk) as request:
        one = login(request, "user1", "test-one")
        assert request(first_path, token=one)["result_ready"]
        assert request(first_path + "/download", token=one, raw=True) == references["blur"]

    small = path / "small.img"
    subprocess.run([mkfs, str(small), "1", "64"], check=True)
    with service(small) as request:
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
