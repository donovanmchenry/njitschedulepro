"""Build native catalog snapshots and adapt solve requests and responses."""

from collections.abc import Mapping
from dataclasses import dataclass
from typing import Literal

from app.models import DeliveryMode, Offering, Schedule, SolveRequest, Status
from app.solver import DAY_OFFSETS, ScheduleSolver

try:
    from njit_schedule_native import _native_solver
except ImportError:
    try:
        from app import _native_solver
    except ImportError:
        _native_solver = None

DEFAULT_NODE_BUDGET = 100_000
MAX_SEARCH_DEPTH = 512
Engine = Literal["auto", "native", "python"]
STATUS_BITS = {status: 1 << index for index, status in enumerate(Status)}
DELIVERY_BITS = {mode: 1 << index for index, mode in enumerate(DeliveryMode)}
TIME_WINDOWS = {"morning": 0, "afternoon": 1, "evening": 2}


@dataclass
class SearchResult:
    schedules: list[Schedule]
    nodes_visited: int
    search_complete: bool
    engine: Literal["native", "python"]


@dataclass(frozen=True)
class NativeCatalog:
    offerings: tuple[Offering, ...]
    index: "_native_solver.CatalogIndex"


def _utf8(value: str) -> bytes:
    return value.encode("utf-8", errors="surrogatepass")


def _patterns(values: list[str] | None) -> list[bytes]:
    return [_utf8(value.lower()) for value in values or ()]


def build_native_catalog(catalog: list[Offering]) -> NativeCatalog | None:
    """Translate a catalog version once, retaining its original offering objects."""
    if _native_solver is None:
        return None

    offerings = tuple(catalog)
    rows = []
    for offering in offerings:
        credits = offering.credits or 0.0
        seats = offering.seats_available or 0
        # Binary fractions at this precision sum exactly at the engine's supported depth.
        valid_numbers = abs(credits) <= 2**30 and (credits * 1024).is_integer() and seats <= 2**40
        meetings = []
        locations = []
        valid_times = True
        for meeting in offering.meetings:
            start, end = meeting.start_min, meeting.end_min
            if not 0 <= start < 1440 or not start <= end <= 1440:
                valid_times = False
                meetings.clear()
                break
            offset = DAY_OFFSETS[meeting.day]
            meetings.append((offset + start, offset + end))
            if meeting.location:
                locations.append(_utf8(meeting.location.lower()))

        crn = offering.crn
        rows.append(
            (
                _utf8(crn),
                _utf8(offering.course_key),
                meetings,
                locations,
                _utf8((offering.instructor or "").lower()),
                credits if valid_numbers else 0,
                seats if valid_numbers else 0,
                (int(crn[-3:]) if crn.isdecimal() else hash(crn)) % 1000,
                STATUS_BITS[offering.status],
                DELIVERY_BITS[offering.delivery],
                offering.is_honors,
                valid_times,
                valid_numbers,
            )
        )

    return NativeCatalog(offerings, _native_solver.CatalogIndex(rows))


def solve_ranked_schedules(
    catalog: list[Offering],
    request: SolveRequest,
    offerings_by_course: dict[str, list[Offering]] | None = None,
    offerings_by_crn: dict[str, Offering] | None = None,
    offering_masks: Mapping[str, int] | None = None,
    *,
    engine: Engine = "auto",
    native_catalog: NativeCatalog | None = None,
    node_budget: int = DEFAULT_NODE_BUDGET,
    candidate_limit: int = 0,
    scope_catalog: bool = True,
) -> SearchResult:
    """Run the native engine where available, with a bounded Python fallback."""
    if engine not in ("auto", "native", "python"):
        raise ValueError(f"Unknown schedule engine: {engine}")
    if engine == "native" and _native_solver is None:
        raise RuntimeError("The native schedule engine has not been built")
    selected_engine = "native" if engine != "python" and _native_solver is not None else "python"

    # Keep recursion bounded even for requests with hundreds of nested groups.
    max_depth = (
        len(request.required_course_keys)
        + len(request.required_crns)
        + sum(group.choose + 1 for group in request.course_choice_groups)
    )
    if max_depth > MAX_SEARCH_DEPTH:
        return SearchResult([], 0, False, selected_engine)

    if selected_engine == "native":
        snapshot = native_catalog if native_catalog is not None else build_native_catalog(catalog)
        if snapshot is not None:
            result = _solve_native(snapshot, request, node_budget, candidate_limit)
            if result is not None:
                return result

    solver = ScheduleSolver(
        catalog,
        request,
        offerings_by_course,
        offerings_by_crn,
        offering_masks,
        scope_catalog=scope_catalog,
        node_budget=node_budget,
    )
    if candidate_limit:
        solver.max_candidates = candidate_limit
    schedules = solver.solve()
    return SearchResult(schedules, solver.nodes_visited, solver.search_complete, "python")


def _solve_native(
    snapshot: NativeCatalog,
    request: SolveRequest,
    node_budget: int,
    candidate_limit: int,
) -> SearchResult | None:
    filters = request.filters
    unavailable = [
        (DAY_OFFSETS[block.day] + block.start_min, DAY_OFFSETS[block.day] + block.end_min)
        for block in request.unavailable
        if block.end_min > block.start_min
    ]
    max_gap = filters.max_gap_min
    result = snapshot.index.solve(
        [_utf8(key) for key in request.required_course_keys],
        [_utf8(crn) for crn in request.required_crns],
        [
            (group.choose, [_utf8(key) for key in group.eligible_course_keys])
            for group in request.course_choice_groups
        ],
        unavailable,
        {_utf8(key): _patterns(names) for key, names in request.preferred_professors.items()},
        (
            sum(STATUS_BITS[status] for status in set(filters.status)),
            sum(DELIVERY_BITS[mode] for mode in set(filters.delivery or ())),
            sum(DELIVERY_BITS[mode] for mode in set(filters.preferred_delivery or ())),
            filters.include_honors,
            filters.include_non_honors,
            filters.earliest_start,
            filters.latest_end,
            TIME_WINDOWS.get(filters.preferred_time),
            _patterns(filters.campus_include),
            _patterns(filters.campus_exclude),
            _patterns(filters.avoid_instructors),
            _patterns(filters.prefer_instructors),
        ),
        request.min_credits or None,
        request.max_credits or None,
        min(max_gap, 1440) if max_gap is not None else None,
        request.max_results,
        node_budget,
        candidate_limit,
    )
    if result is None:
        return None
    rows, nodes, complete = result
    schedules = [
        Schedule(
            offerings=[snapshot.offerings[index] for index in ids],
            total_credits=credits,
            score=score,
        )
        for ids, credits, score in rows
    ]
    return SearchResult(schedules, nodes, complete, "native")
