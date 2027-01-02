"""Differential, ranking, and API coverage for the scheduling engine."""

import asyncio
from collections import defaultdict
from random import Random
from unittest.mock import AsyncMock

import httpx
import pytest
from fastapi import HTTPException

from app import main, solver, solver_engine
from app.models import (
    AvailabilityBlock,
    CourseChoiceGroup,
    DayOfWeek,
    DeliveryMode,
    Meeting,
    Offering,
    ScheduleFilters,
    SolveRequest,
    Status,
)
from app.performance import AsyncTTLCache
from app.solver import ScheduleSolver, build_offering_masks
from app.solver_engine import _native_solver, build_native_catalog, solve_ranked_schedules

requires_native = pytest.mark.skipif(_native_solver is None, reason="Native extension is not built")


def section(crn, key, meetings=(), *, capacity=0, credits=3, **fields):
    return Offering(
        crn=str(crn),
        course_key=key,
        title=key,
        section="001",
        meetings=[
            Meeting(day=day, start_min=start, end_min=end, location="Newark")
            for day, start, end in meetings
        ],
        capacity=capacity,
        enrolled=0,
        credits=credits,
        **fields,
    )


def signature(schedules):
    return [
        (
            tuple(offering.crn for offering in schedule.offerings),
            schedule.total_credits,
            schedule.score,
        )
        for schedule in schedules
    ]


def test_scoped_python_matches_full_catalog_for_pins_and_groups():
    catalog = [
        section(1, "CS 100"),
        section(2, "CS 200"),
        section(3, "CS 300"),
        section(4, "CS 400"),
    ]
    by_course = {offering.course_key: [offering] for offering in catalog}
    request = SolveRequest(
        required_crns=["1"],
        course_choice_groups=[
            CourseChoiceGroup(
                id="elective", eligible_course_keys=["CS 100", "CS 200", "CS 300"], choose=2
            )
        ],
    )
    scoped = ScheduleSolver(catalog, request, by_course)
    full = ScheduleSolver(catalog, request, by_course, scope_catalog=False)
    assert set(scoped.offerings_by_course) == {"CS 100", "CS 200", "CS 300"}
    assert signature(scoped.solve()) == signature(full.solve())
    assert len(by_course) == 4


def test_missing_native_module_uses_python_in_auto_mode(monkeypatch):
    monkeypatch.setattr(solver_engine, "_native_solver", None)
    request = SolveRequest(required_course_keys=["CS 100"])
    result = solve_ranked_schedules([section(1, "CS 100")], request)
    assert result.engine == "python" and len(result.schedules) == 1
    with pytest.raises(RuntimeError, match="has not been built"):
        solve_ranked_schedules([], request, engine="native")


def test_reference_masks_are_cached_only_for_requested_sections(monkeypatch):
    offerings = [section(1, "CS 100"), section(2, "CS 200")]
    by_crn = {offering.crn: offering for offering in offerings}
    masks = solver.OfferingMasks(by_crn)
    computed = []

    def compute(offering):
        computed.append(offering.crn)
        return 0

    monkeypatch.setattr(solver, "_offering_mask", compute)
    request = SolveRequest(required_course_keys=["CS 100"])
    by_course = {offering.course_key: [offering] for offering in offerings}
    for _ in range(2):
        result = solve_ranked_schedules(
            offerings, request, by_course, by_crn, masks, engine="python"
        )
        assert [offering.crn for offering in result.schedules[0].offerings] == ["1"]
    assert computed == ["1"]


@requires_native
def test_native_matches_exhaustive_reference_on_small_catalogs():
    random = Random(137)
    keys = ["CS 100", "CS 200", "CS 300", "CS 400", "CS 500"]
    for _ in range(18):
        catalog = []
        for course, key in enumerate(keys):
            for option in range(3):
                day = random.choice([DayOfWeek.MONDAY, DayOfWeek.SUNDAY])
                start = random.choice([480, 540, 600, 660, 720, 780])
                meetings = [(day, start, start + 60)]
                if option == 0:
                    meetings.append((DayOfWeek.WEDNESDAY, start, start + 60))
                catalog.append(
                    section(
                        10000 + course * 10 + option,
                        key,
                        meetings if option < 2 else [],
                        capacity=option + 10,
                        credits=random.choice([1, 1.5, 3, 4]),
                        instructor=["Ada Lovelace", "Grace Hopper", None][option],
                        delivery=DeliveryMode.ASYNC if option == 2 else DeliveryMode.IN_PERSON,
                    )
                )

        request = SolveRequest(
            required_course_keys=keys[:2],
            required_crns=["10002"],
            course_choice_groups=[
                CourseChoiceGroup(id="first", eligible_course_keys=keys[1:4], choose=1),
                CourseChoiceGroup(id="second", eligible_course_keys=keys[2:], choose=1),
            ],
            unavailable=[AvailabilityBlock(day=DayOfWeek.SUNDAY, start_min=480, end_min=540)],
            min_credits=5,
            max_credits=12,
            filters=ScheduleFilters(
                max_gap_min=90,
                preferred_time="afternoon",
                prefer_instructors=["ADA"],
                preferred_delivery=[DeliveryMode.ASYNC],
            ),
            preferred_professors={"CS 300": ["HOPPER"]},
            max_results=10,
        )
        reference = ScheduleSolver(catalog, request)
        reference.max_candidates = 100_000
        expected = reference.solve()
        actual = solve_ranked_schedules(catalog, request, engine="native")
        assert actual.engine == "native"
        assert actual.search_complete and reference.search_complete
        assert signature(actual.schedules) == signature(expected)


@requires_native
def test_native_legacy_cap_and_complete_search_rankings():
    catalog = [
        section(f"{course}{option:02d}", f"CS {course}", capacity=50 if option == 9 else 0)
        for course in range(101, 105)
        for option in range(10)
    ]
    request = SolveRequest(
        required_course_keys=[f"CS {course}" for course in range(101, 105)],
        max_results=1,
    )
    legacy = solve_ranked_schedules(catalog, request, engine="native", candidate_limit=200)
    assert not legacy.search_complete
    assert signature(legacy.schedules) == signature(ScheduleSolver(catalog, request).solve())

    completed = solve_ranked_schedules(catalog, request, engine="native")
    assert completed.search_complete
    assert completed.schedules[0].score < legacy.schedules[0].score
    assert [offering.crn for offering in completed.schedules[0].offerings] == [
        "10109",
        "10209",
        "10309",
        "10409",
    ]

    impossible = request.model_copy(update={"max_credits": 11})
    pruned = solve_ranked_schedules(catalog, impossible, engine="native")
    assert pruned.search_complete and not pruned.schedules
    assert pruned.nodes_visited == 0


@requires_native
def test_native_preserves_legacy_fractional_credit_behavior():
    catalog = [section(1, "CS 100", credits=3.01)]
    request = SolveRequest(required_course_keys=["CS 100"], max_credits=3.01)
    result = solve_ranked_schedules(
        catalog, request, engine="native", native_catalog=build_native_catalog(catalog)
    )
    assert result.engine == "python"
    assert result.schedules[0].total_credits == 3.01


@requires_native
def test_native_catalog_matches_filters_without_python_preparation(monkeypatch):
    day = DayOfWeek.MONDAY
    catalog = [
        section(1, "CS 100", [(day, 540, 600)], instructor="Élodie"),
        section(2, "CS 100", [(day, 540, 600)], instructor="Ðora"),
        section(3, "CS 100", [(day, 550, 600)], status=Status.CLOSED),
        section(4, "CS 100", [(day, 539, 600)]),
        section(5, "CS 100", [(day, 540, 601)]),
        section(6, "CS 100", [(DayOfWeek.SUNDAY, 540, 600)]),
        section(7, "CS 100", [(day, 540, 600)], delivery=DeliveryMode.ONLINE),
        section(8, "CS 100", []),
        section(9, "CS 100", [(day, 540, 600)]),
        section(10, "CS 100", [(day, 540, 600)]),
        section(11, "CS 200", [(day, 600, 660)], instructor="Élodie", status=Status.CLOSED),
    ]
    catalog[8].meetings[0].location = "Newark Extension"
    catalog[9].section = "H01"
    request = SolveRequest(
        required_course_keys=["CS 100", "CS 200"],
        required_crns=["11"],
        unavailable=[AvailabilityBlock(day=DayOfWeek.SUNDAY, start_min=500, end_min=620)],
        preferred_professors={"CS 200": ["ÉLODIE"]},
        filters=ScheduleFilters(
            status=[Status.OPEN, Status.OPEN],
            delivery=[DeliveryMode.IN_PERSON],
            campus_include=["NEWARK"],
            campus_exclude=["extension"],
            avoid_instructors=["ÐORA"],
            prefer_instructors=["ÉLODIE"],
            earliest_start=540,
            latest_end=600,
            include_honors=False,
        ),
        max_results=10,
    )
    expected = signature(ScheduleSolver(catalog, request).solve())
    snapshot = build_native_catalog(catalog)

    def unexpected_python(*_args, **_kwargs):
        pytest.fail("A supported indexed search should not prepare or filter its catalog in Python")

    monkeypatch.setattr(solver_engine, "ScheduleSolver", unexpected_python)
    monkeypatch.setattr(solver_engine, "build_native_catalog", unexpected_python)
    result = solve_ranked_schedules(catalog, request, engine="native", native_catalog=snapshot)
    assert result.engine == "native" and result.search_complete
    assert signature(result.schedules) == expected
    assert [sorted(crns) for crns, _, _ in expected] == [["1", "11"], ["11", "8"]]


@requires_native
def test_native_catalog_preserves_zero_length_pinned_overlap():
    day = DayOfWeek.MONDAY
    catalog = [section(1, "CS 100", [(day, 540, 600)]), section(2, "CS 200", [(day, 580, 580)])]
    request = SolveRequest(required_crns=["1", "2"])
    result = solve_ranked_schedules(catalog, request, engine="native")
    assert result.engine == "native" and result.search_complete and not result.schedules


@pytest.mark.asyncio
@pytest.mark.parametrize("engine", ["python", pytest.param("native", marks=requires_native)])
async def test_solve_endpoint_reports_budget_exhaustion_and_retains_cached_results(
    monkeypatch, engine
):
    catalog = [section(1, "CS 100"), section(2, "CS 100"), section(3, "CS 200")]
    by_course = defaultdict(list)
    for offering in catalog:
        by_course[offering.course_key].append(offering)
    monkeypatch.setattr(main, "catalog", catalog)
    monkeypatch.setattr(main, "catalog_by_course", dict(by_course))
    monkeypatch.setattr(main, "catalog_by_crn", {offering.crn: offering for offering in catalog})
    monkeypatch.setattr(main, "catalog_offering_masks", build_offering_masks(catalog))
    monkeypatch.setattr(main, "acquire_solve_request", AsyncMock())
    monkeypatch.setattr(main, "_solve_cache", AsyncTTLCache(max_entries=2, ttl_seconds=30))
    monkeypatch.setattr(main, "_solve_engine", engine)

    def solve_with_budget(*args, **kwargs):
        return solve_ranked_schedules(*args, **kwargs, node_budget=2)

    monkeypatch.setattr(main, "solve_ranked_schedules", solve_with_budget)
    request = {"required_course_keys": ["CS 100", "CS 200"], "max_results": 1}
    async with httpx.AsyncClient(
        transport=httpx.ASGITransport(app=main.app), base_url="http://test"
    ) as client:
        response = await client.post("/solve", json=request)
        cached = await client.post("/solve", json=request)

    assert response.status_code == 200
    assert response.json()["count"] == 1
    assert response.json()["search_complete"] is False
    assert response.json()["engine"] == engine
    assert response.headers["X-Schedule-Cache"] == "MISS"
    assert cached.headers["X-Schedule-Cache"] == "HIT"
    assert cached.json() == response.json()


@pytest.mark.asyncio
@pytest.mark.parametrize("engine", ["python", pytest.param("native", marks=requires_native)])
async def test_catalog_refresh_does_not_mix_validation_and_queued_solve(monkeypatch, engine):
    old = section(1, "CS 100")
    new = section(2, "CS 100")

    def publish(offering, generation):
        catalog = [offering]
        monkeypatch.setattr(main, "catalog", catalog)
        monkeypatch.setattr(main, "catalog_by_course", {offering.course_key: [offering]})
        monkeypatch.setattr(main, "catalog_by_crn", {offering.crn: offering})
        monkeypatch.setattr(main, "catalog_offering_masks", build_offering_masks(catalog))
        monkeypatch.setattr(main, "catalog_native_index", build_native_catalog(catalog))
        monkeypatch.setattr(main, "_solve_catalog_generation", generation)

    queued = asyncio.Event()
    semaphore = asyncio.Semaphore(0)
    cache = AsyncTTLCache(max_entries=2, ttl_seconds=30)
    cache_get = cache.get

    async def signal_cache_check(key):
        queued.set()
        return await cache_get(key)

    monkeypatch.setattr(cache, "get", signal_cache_check)
    monkeypatch.setattr(main, "_solve_cache", cache)
    monkeypatch.setattr(main, "_solve_semaphore", semaphore)
    monkeypatch.setattr(main, "_solve_engine", engine)
    monkeypatch.setattr(main, "acquire_solve_request", AsyncMock())
    publish(old, 1)
    request = {"required_course_keys": ["CS 100"], "max_results": 1}
    async with httpx.AsyncClient(
        transport=httpx.ASGITransport(app=main.app), base_url="http://test"
    ) as client:
        in_flight = asyncio.create_task(client.post("/solve", json=request))
        try:
            await asyncio.wait_for(queued.wait(), timeout=2)
            publish(new, 2)
        finally:
            semaphore.release()
        original = await in_flight
        current = await client.post("/solve", json=request)

    assert original.json()["schedules"][0]["offerings"][0]["crn"] == old.crn
    assert current.json()["schedules"][0]["offerings"][0]["crn"] == new.crn
    assert original.json()["engine"] == current.json()["engine"] == engine
    assert current.headers["X-Schedule-Cache"] == "MISS"


@pytest.mark.asyncio
async def test_failed_native_index_rebuild_preserves_published_catalog(monkeypatch):
    old_catalog = [section(1, "CS 100")]
    old_index = build_native_catalog(old_catalog)
    monkeypatch.setattr(main, "catalog", old_catalog)
    monkeypatch.setattr(main, "catalog_native_index", old_index)
    monkeypatch.setattr(main, "_solve_engine", "auto")
    monkeypatch.setattr(main, "download_catalog", AsyncMock(return_value=[section(2, "CS 200")]))
    monkeypatch.delenv("RELOAD_SECRET", raising=False)

    def fail_to_build(_):
        raise RuntimeError("index unavailable")

    monkeypatch.setattr(main, "build_native_catalog", fail_to_build)
    with pytest.raises(HTTPException) as failed:
        await main.reload_catalog(x_reload_secret=None, revision="main")

    assert failed.value.status_code == 503
    assert main.catalog is old_catalog
    assert main.catalog_native_index is old_index
