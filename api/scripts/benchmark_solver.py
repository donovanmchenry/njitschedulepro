"""Benchmark local solver calls and cache-miss requests through FastAPI."""

import argparse
import asyncio
import json
import platform
import resource
import subprocess
import sys
from functools import partial
from math import ceil
from pathlib import Path
from statistics import median
from time import perf_counter_ns

import httpx

from app import main
from app.models import CourseChoiceGroup, Offering, SolveRequest
from app.normalizer import normalize_multiple_csvs
from app.solver_engine import solve_ranked_schedules

MODES = {
    "python-full": ("python", False, 200),
    "python-scoped": ("python", True, 200),
    "native-200": ("native", True, 200),
    "native-ranked": ("native", True, 0),
}


def workloads(catalog_dir):
    catalog = normalize_multiple_csvs([str(path) for path in sorted(catalog_dir.glob("*.csv"))])
    if not catalog:
        raise ValueError(f"No course sections found in {catalog_dir}")
    yield "four required courses", catalog, SolveRequest(
        required_course_keys=["CS 113", "MATH 111", "ENGL 101", "PHYS 111"], max_results=50
    )
    yield "two required plus two electives", catalog, SolveRequest(
        required_course_keys=["MATH 111", "ENGL 101"],
        course_choice_groups=[
            CourseChoiceGroup(
                id="electives",
                eligible_course_keys=[
                    "CS 114",
                    "CS 280",
                    "CS 288",
                    "CS 331",
                    "CS 350",
                    "CS 356",
                    "CS 435",
                    "CS 490",
                ],
                choose=2,
            )
        ],
        max_results=50,
    )
    keys = [f"CS {course}" for course in range(101, 105)]
    impossible = [
        Offering(
            crn=f"{course}{option:02d}", course_key=key, section=str(option), title=key, credits=3
        )
        for course, key in enumerate(keys, start=101)
        for option in range(10)
    ]
    yield "impossible credit limit", impossible, SolveRequest(
        required_course_keys=keys, max_credits=11, max_results=50
    )


def latencies(durations):
    return {"p50": median(durations), "p95": sorted(durations)[ceil(len(durations) * 0.95) - 1]}


async def measure(mode, catalog_dir, repeats):
    engine, scope_catalog, candidate_limit = MODES[mode]
    solve = partial(
        solve_ranked_schedules, scope_catalog=scope_catalog, candidate_limit=candidate_limit
    )
    main._solve_engine = engine
    main.solve_ranked_schedules = solve

    async def skip_rate_limit(_):
        pass

    main.acquire_solve_request = skip_rate_limit
    rows = []
    async with httpx.AsyncClient(
        transport=httpx.ASGITransport(app=main.app), base_url="http://benchmark"
    ) as client:
        for label, catalog, request in workloads(catalog_dir):
            rebuild_started = perf_counter_ns()
            main._rebuild_catalog_indexes(catalog, {})
            rebuild_ms = (perf_counter_ns() - rebuild_started) / 1_000_000
            args = (
                catalog,
                request,
                main.catalog_by_course,
                main.catalog_by_crn,
                main.catalog_offering_masks,
            )
            payload = request.model_dump(mode="json")
            solver_times, api_times = [], []
            for run in range(repeats + 5):
                started = perf_counter_ns()
                result = solve(*args, engine=engine, native_catalog=main.catalog_native_index)
                solver_ms = (perf_counter_ns() - started) / 1_000_000

                await main._solve_cache.clear()
                started = perf_counter_ns()
                response = await client.post("/solve", json=payload)
                api_ms = (perf_counter_ns() - started) / 1_000_000
                response.raise_for_status()
                if response.headers["X-Schedule-Cache"] != "MISS":
                    raise RuntimeError("Expected a cache miss")
                if result.engine != engine:
                    raise RuntimeError(f"Expected {engine} but ran {result.engine}")
                if run >= 5:
                    solver_times.append(solver_ms)
                    api_times.append(api_ms)

            rows.append(
                {
                    "workload": label,
                    "solver": latencies(solver_times),
                    "api": latencies(api_times),
                    "rebuild_ms": rebuild_ms,
                    "nodes": result.nodes_visited,
                    "complete": result.search_complete,
                    "results": len(result.schedules),
                    "best_score": result.schedules[0].score if result.schedules else None,
                }
            )
    rss = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    peak_mib = rss / (1024**2 if sys.platform == "darwin" else 1024)
    return {"rows": rows, "peak_mib": peak_mib}


def main_cli():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runs", type=int, default=35)
    parser.add_argument(
        "--catalog-dir", type=Path, default=Path(__file__).resolve().parents[2] / "courseschedules"
    )
    parser.add_argument("--mode", choices=MODES, help=argparse.SUPPRESS)
    options = parser.parse_args()
    if options.runs < 1:
        parser.error("--runs must be positive")
    if options.mode:
        print(json.dumps(asyncio.run(measure(options.mode, options.catalog_dir, options.runs))))
        return

    print(f"{platform.system()} {platform.machine()}, Python {platform.python_version()}")
    print(f"{options.runs} timed calls per workload and mode after 5 warmups. Latencies are in ms.")
    print(
        "| Workload | Engine | Solver p50 / p95 | API p50 / p95 | Catalog rebuild | Nodes | Complete | Best score |"
    )
    print("|---|---|---:|---:|---:|---:|---|---:|")
    peaks = {}
    for mode in MODES:
        raw = subprocess.check_output(
            [
                sys.executable,
                "-m",
                "scripts.benchmark_solver",
                "--mode",
                mode,
                "--runs",
                str(options.runs),
                "--catalog-dir",
                str(options.catalog_dir),
            ],
            text=True,
        )
        report = json.loads(raw)
        peaks[mode] = report["peak_mib"]
        for row in report["rows"]:
            solver, api = row["solver"], row["api"]
            best = f"{row['best_score']:.3f}" if row["best_score"] is not None else "—"
            print(
                f"| {row['workload']} | {mode} | {solver['p50']:.3f} / {solver['p95']:.3f} | "
                f"{api['p50']:.3f} / {api['p95']:.3f} | {row['rebuild_ms']:.1f} | {row['nodes']:,} | "
                f"{'yes' if row['complete'] else 'no'} | {best} |"
            )
    print("Peak worker RSS (MiB), including catalog loading and HTTP stack:")
    for mode, peak in peaks.items():
        print(f"  {mode}: {peak:.1f}")


if __name__ == "__main__":
    main_cli()
