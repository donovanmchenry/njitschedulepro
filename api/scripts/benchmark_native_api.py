"""Compare FastAPI and the standalone C++ server over loopback HTTP."""

import argparse
import csv
import os
import re
import socket
import subprocess
import sys
import tempfile
import time
from contextlib import contextmanager
from math import ceil
from pathlib import Path
from statistics import median

import httpx

from scripts.benchmark_solver import workloads


@contextmanager
def start_server(command, catalog_dir, extra_env=None):
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        port = reservation.getsockname()[1]
    env = {
        **os.environ,
        "PORT": str(port),
        "BIND_ADDRESS": "127.0.0.1",
        "NJIT_CATALOG_DIR": str(catalog_dir),
        "NJIT_REMOTE_CATALOG": "0",
        "REDIS_URL": "",
        "SOLVE_RATE_LIMIT_PER_MINUTE": "10000",
        **(extra_env or {}),
    }
    started = time.perf_counter()
    with (
        tempfile.TemporaryFile(mode="w+t") as log,
        httpx.Client(base_url=f"http://127.0.0.1:{port}", timeout=10, trust_env=False) as client,
    ):
        process = subprocess.Popen(command, env=env, stdout=log, stderr=log)
        try:
            for _ in range(200):
                if process.poll() is not None:
                    log.seek(0)
                    raise RuntimeError(log.read())
                try:
                    reply = client.get("/")
                    if reply.status_code == 200 and reply.json()["catalog_loaded"]:
                        break
                except httpx.TransportError:
                    pass
                time.sleep(0.05)
            else:
                raise RuntimeError("Server readiness check timed out")
            yield client, (time.perf_counter() - started) * 1000
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


REFERENCE = [
    sys.executable,
    "-c",
    """
import os
import uvicorn
from app import main
async def bundled(_):
    return main._load_catalog_from_disk()[0]
main.download_catalog = bundled
main._get_courseschedules_dir = lambda: os.environ['NJIT_CATALOG_DIR']
uvicorn.run(main.app, host='127.0.0.1', port=int(os.environ['PORT']), access_log=False)
""",
]


def measure(client, request, runs):
    values = []
    internal = []
    results = []
    for index in range(runs + 5):
        payload = request.model_dump(mode="json")
        payload["preferred_professors"]["BENCHMARK ONLY"] = [str(index)]
        started = time.perf_counter_ns()
        response = client.post("/solve", json=payload)
        elapsed = (time.perf_counter_ns() - started) / 1_000_000
        response.raise_for_status()
        assert response.headers["X-Schedule-Cache"] == "MISS"
        data = response.json()
        assert data["engine"] == "native"
        if index >= 5:
            values.append(elapsed)
            timing = re.search(r"(?:^|,\s*)app;dur=([\d.]+)", response.headers["Server-Timing"])
            internal.append(float(timing.group(1)))
            results.append(data)
    for result in results:
        assert result == results[0]

    def summary(items):
        return (median(items), sorted(items)[ceil(0.95 * len(items)) - 1])

    return summary(values), summary(internal), results[0]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--binary", type=Path, default=Path("build/service/service/njit_schedule_api")
    )
    parser.add_argument("--catalog-dir", type=Path, default=Path("../courseschedules"))
    parser.add_argument("--runs", type=int, default=35)
    options = parser.parse_args()
    if options.runs < 1:
        parser.error("--runs must be positive")
    binary = options.binary.resolve()
    catalog_dir = options.catalog_dir.resolve()

    tasks = list(workloads(catalog_dir))
    with tempfile.TemporaryDirectory() as synthetic:
        with (Path(synthetic) / "synthetic.csv").open("w", newline="") as output:
            writer = csv.writer(output)
            writer.writerow(["CRN", "Course", "Section", "Title", "Credits"])
            for row in tasks[-1][1]:
                writer.writerow([row.crn, row.course_key, row.section, row.title, row.credits])
        reports = {}
        for label, command in (("FastAPI", REFERENCE), ("C++ HTTP", [str(binary)])):
            with start_server(command, catalog_dir) as (client, startup):
                reports[label] = [measure(client, req, options.runs) for _, _, req in tasks[:2]]
                print(f"{label} startup to ready: {startup:.1f} ms")
            with start_server(command, synthetic) as (client, _):
                reports[label].append(measure(client, tasks[2][2], options.runs))
        for (name, _, _), ref, native in zip(
            tasks, reports["FastAPI"], reports["C++ HTTP"], strict=True
        ):
            assert ref[2] == native[2], f"Ranked API response differs for {name}"
            print(f"{name}: {ref[2]['count']} identical results")
            print(
                f"  client p50/p95 ms: {ref[0][0]:.3f}/{ref[0][1]:.3f} → {native[0][0]:.3f}/{native[0][1]:.3f}"
            )
            print(
                f"  server p50/p95 ms: {ref[1][0]:.3f}/{ref[1][1]:.3f} → {native[1][0]:.3f}/{native[1][1]:.3f}"
            )


if __name__ == "__main__":
    main()
