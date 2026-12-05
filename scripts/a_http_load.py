"""Exercise concurrent uploads, progress polling and verified downloads on localhost."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import csv
import hashlib
from pathlib import Path
import subprocess
import tempfile
from threading import Barrier
import time
import urllib.error

from a_schedule_http_benchmark import fixture, ready_detail, request, service, upload, wait_for


def run_trial(args, directory, clients, repeat, image, reference):
    disk = directory / f"load-{clients}-{repeat}.img"
    subprocess.run([args.mkfs, str(disk), "32", "512"], check=True, stdout=subprocess.DEVNULL)
    with service(args.server, args.worker, disk, "priority") as port:
        credentials = (b'{"username":"user1","password":"schedule-benchmark"}',
                       b'{"username":"user2","password":"schedule-benchmark-2"}')
        tokens = [request(port, "/api/login", data=credentials[i % 2])["token"]
                  for i in range(clients)]
        if len(set(tokens)) != clients:
            raise AssertionError("each client must have an independent session")
        start = Barrier(clients, timeout=10)

        def run_client(index):
            token = tokens[index]
            start.wait()
            rows = []
            for sequence in range(3):
                began = time.monotonic()
                job_id = upload(port, token, image, "blur", "normal")
                uploaded = time.monotonic()
                path = f"/api/jobs/{job_id}"
                wait_for(lambda: ready_detail(port, token, job_id))
                png = request(port, path + "/download", token, raw=True)
                ended = time.monotonic()
                if png != reference:
                    raise AssertionError(f"job {job_id} differs from serial reference")
                try:
                    request(port, path + "/download", tokens[(index + 1) % len(tokens)], raw=True)
                except urllib.error.HTTPError as error:
                    if error.code != 404:
                        raise
                else:
                    raise AssertionError(f"job {job_id} was downloadable across accounts")
                rows.append({
                    "clients": clients, "repeat": repeat, "client": index + 1,
                    "sequence": sequence + 1, "job_id": job_id,
                    "upload_ms": round((uploaded - began) * 1000, 2),
                    "download_complete_ms": round((ended - began) * 1000, 2),
                    "sha256": hashlib.sha256(png).hexdigest(),
                })
            return rows

        with ThreadPoolExecutor(max_workers=clients) as pool:
            rows = [row for result in pool.map(run_client, range(clients)) for row in result]
        if len({row["job_id"] for row in rows}) != clients * 3:
            raise AssertionError("job IDs must be unique across accounts and clients")
        for index, token in enumerate(tokens):
            visible = {job["job_id"] for job in request(port, "/api/jobs", token)["jobs"]}
            expected = {row["job_id"] for row in rows if (row["client"] - 1) % 2 == index % 2}
            if visible != expected:
                raise AssertionError(f"unexpected visible jobs for account {index + 1}")
        return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("server", "worker", "mkfs", "worker_demo", "output"):
        parser.add_argument(name)
    args = parser.parse_args()
    image = fixture(513, 257)
    fields = ("clients", "repeat", "client", "sequence", "job_id",
              "upload_ms", "download_complete_ms", "sha256")
    with tempfile.TemporaryDirectory(prefix="pv-http-load-") as temporary:
        directory = Path(temporary)
        source, serial = directory / "fixture.ppm", directory / "serial.png"
        source.write_bytes(image)
        subprocess.run([args.worker_demo, str(source), "blur", str(serial), "--serial"],
                       check=True, stdout=subprocess.DEVNULL)
        reference = serial.read_bytes()
        with open(args.output, "w", encoding="utf-8", newline="") as evidence:
            writer = csv.DictWriter(evidence, fieldnames=fields)
            writer.writeheader()
            for clients in (2, 4, 8):
                for repeat in range(1, 4):
                    rows = run_trial(args, directory, clients, repeat, image, reference)
                    writer.writerows(rows)
                    print(f"clients={clients} repeat={repeat} verified={len(rows)}", flush=True)


if __name__ == "__main__":
    main()
