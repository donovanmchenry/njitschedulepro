"""Adapt the catalog and request to the native scheduling engine."""

from dataclasses import dataclass
from typing import Literal

from app.models import Offering, Schedule, SolveRequest
from app.solver import DAY_OFFSETS, PREFERRED_TIME_WINDOWS, ScheduleSolver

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


@dataclass
class SearchResult:
    schedules: list[Schedule]
    nodes_visited: int
    search_complete: bool
    engine: Literal["native", "python"]


def solve_ranked_schedules(
    catalog: list[Offering],
    request: SolveRequest,
    offerings_by_course: dict[str, list[Offering]] | None = None,
    offerings_by_crn: dict[str, Offering] | None = None,
    offering_masks: dict[str, int] | None = None,
    *,
    engine: Engine = "auto",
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

    if offerings_by_crn is None:
        offerings_by_crn = {offering.crn: offering for offering in catalog}
    solver = ScheduleSolver(
        catalog,
        request,
        offerings_by_course,
        offerings_by_crn,
        offering_masks,
        scope_catalog=scope_catalog,
        node_budget=node_budget,
    )
    if selected_engine == "native":
        native_result = _solve_native(solver, offerings_by_crn, node_budget, candidate_limit)
        if native_result is not None:
            return native_result

    if candidate_limit:
        solver.max_candidates = candidate_limit
    schedules = solver.solve()
    return SearchResult(schedules, solver.nodes_visited, solver.search_complete, "python")


def _solve_native(
    solver: ScheduleSolver,
    offerings_by_crn: dict[str, Offering],
    node_budget: int,
    candidate_limit: int,
) -> SearchResult | None:
    request = solver.request
    required_courses = solver.prepare_required_courses()
    if required_courses is None:
        return SearchResult([], 0, True, "native")
    if len(set(required_courses)) != len(required_courses):
        return None

    pinned = solver.required_crn_offerings
    pinned_keys = {offering.course_key for offering in pinned}
    required_keys = set(required_courses)
    groups = sorted(request.course_choice_groups, key=lambda group: len(group.eligible_course_keys))
    relevant_keys = required_keys.union(*(group.eligible_course_keys for group in groups))
    course_keys = sorted(relevant_keys - pinned_keys)
    course_ids = {key: index for index, key in enumerate(course_keys)}
    offerings = list(pinned)
    courses: list[range] = []
    for key in course_keys:
        start = len(offerings)
        offerings.extend(solver.offerings_by_course.get(key, ()))
        courses.append(range(start, len(offerings)))

    # Preserve the Python solver's semantics for duplicate CRNs and out-of-range
    # data that older catalog imports may have accepted.
    if len({offering.crn for offering in offerings}) != len(offerings):
        return None
    if any(offerings_by_crn.get(offering.crn) is not offering for offering in offerings):
        return None

    filters = request.filters
    preferred_instructors = tuple(name.lower() for name in filters.prefer_instructors or ())
    preferred_professors = {
        key: tuple(name.lower() for name in names)
        for key, names in request.preferred_professors.items()
    }
    preferred_deliveries = set(filters.preferred_delivery or ())
    time_window = PREFERRED_TIME_WINDOWS.get(filters.preferred_time)
    sections = []
    for offering in offerings:
        # Binary fractions at this precision add exactly at the supported depth.
        # Leave other values to Python to preserve its credit-boundary behavior.
        credits = offering.credits or 0.0
        seats = offering.seats_available or 0
        if not abs(credits) <= 2**30 or not (credits * 1024).is_integer() or seats > 2**40:
            return None

        meetings = []
        outside_minutes = 0
        for meeting in offering.meetings:
            start, end = meeting.start_min, meeting.end_min
            if not 0 <= start <= end <= 1440 or start == 1440:
                return None
            offset = DAY_OFFSETS[meeting.day]
            meetings.append((offset + start, offset + end))
            if time_window:
                outside_minutes += max(0, time_window[0] - start) + max(0, end - time_window[1])

        instructor = (offering.instructor or "").lower()
        instructor_bonus = 0
        if instructor:
            if any(name in instructor for name in preferred_instructors):
                instructor_bonus += 100
            if any(
                name in instructor for name in preferred_professors.get(offering.course_key, ())
            ):
                instructor_bonus += 150

        crn = offering.crn
        crn_remainder = (int(crn) if crn.isdigit() else hash(crn)) % 1000
        sections.append(
            (
                meetings,
                credits,
                instructor_bonus,
                seats,
                50 if offering.delivery in preferred_deliveries else 0,
                outside_minutes,
                crn_remainder,
            )
        )

    max_gap = filters.max_gap_min
    rows, nodes, complete = _native_solver.solve(
        sections,
        courses,
        [course_ids[key] for key in required_courses],
        range(len(pinned)),
        [
            (
                group.choose,
                sorted(
                    {course_ids[key] for key in group.eligible_course_keys if key in course_ids}
                ),
            )
            for group in groups
        ],
        request.min_credits or None,
        request.max_credits or None,
        min(max_gap, 1440) if max_gap is not None else None,
        request.max_results,
        node_budget,
        candidate_limit,
    )
    schedules = [
        Schedule(offerings=[offerings[index] for index in ids], total_credits=credits, score=score)
        for ids, credits, score in rows
    ]
    return SearchResult(schedules, nodes, complete, "native")
