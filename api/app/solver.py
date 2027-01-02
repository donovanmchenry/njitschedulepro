"""Constraint-based schedule solver using backtracking."""

from collections import defaultdict
from collections.abc import Iterator, Mapping
from functools import cache
from itertools import combinations
from typing import Dict, List, Set, Tuple

from app.models import (
    DayOfWeek,
    Offering,
    Schedule,
    SolveRequest,
)

DAY_OFFSETS = {
    DayOfWeek.MONDAY: 0,
    DayOfWeek.TUESDAY: 1440,
    DayOfWeek.WEDNESDAY: 2880,
    DayOfWeek.THURSDAY: 4320,
    DayOfWeek.FRIDAY: 5760,
    DayOfWeek.SATURDAY: 7200,
    DayOfWeek.SUNDAY: 8640,
}

PREFERRED_TIME_WINDOWS = {
    "morning": (0, 720),
    "afternoon": (720, 1020),
    "evening": (1020, 1440),
}


def _time_range_mask(day: DayOfWeek, start_min: int, end_min: int) -> int:
    duration = max(0, end_min - start_min)
    if duration == 0:
        return 0
    return ((1 << duration) - 1) << (DAY_OFFSETS[day] + start_min)


def _offering_mask(offering: Offering) -> int:
    mask = 0
    for meeting in offering.meetings:
        mask |= _time_range_mask(meeting.day, meeting.start_min, meeting.end_min)
    return mask


def build_offering_masks(catalog: List[Offering]) -> Dict[str, int]:
    """Precompute weekly occupancy once per catalog version."""
    return {offering.crn: _offering_mask(offering) for offering in catalog}


class OfferingMasks(Mapping[str, int]):
    """Cache Python conflict masks on first use within a catalog version."""

    def __init__(self, offerings_by_crn: Mapping[str, Offering]):
        self._offerings = offerings_by_crn
        self._lookup = cache(lambda crn: _offering_mask(offerings_by_crn[crn]))

    def __getitem__(self, crn: str) -> int:
        return self._lookup(crn)

    def __iter__(self) -> Iterator[str]:
        return iter(self._offerings)

    def __len__(self) -> int:
        return len(self._offerings)


class ScheduleSolver:
    """
    Backtracking solver for generating valid course schedules.

    The solver:
    1. Groups offerings by course key
    2. Pre-filters by status, delivery, instructor, etc.
    3. Orders courses by fewest sections (fail-fast)
    4. Backtracks to find all valid schedules
    5. Computes soft scores for ranking
    """

    def __init__(
        self,
        catalog: List[Offering],
        request: SolveRequest,
        offerings_by_course: Dict[str, List[Offering]] | None = None,
        offerings_by_crn: Dict[str, Offering] | None = None,
        offering_masks: Mapping[str, int] | None = None,
        *,
        scope_catalog: bool = True,
        node_budget: int | None = None,
    ):
        """
        Initialize solver with catalog and request.

        Args:
            catalog: Full list of offerings
            request: Solve request with constraints
        """
        self.catalog = catalog
        self.request = request
        self.results: List[Schedule] = []
        self.seen_signatures: Set[frozenset] = set()
        self.max_candidates = max(request.max_results * 4, 200)
        self.node_budget = node_budget
        self.nodes_visited = 0
        self.search_complete = True
        crn_map = offerings_by_crn if offerings_by_crn is not None else {o.crn: o for o in catalog}
        self.offering_masks = OfferingMasks(crn_map) if offering_masks is None else offering_masks
        relevant_courses = set(request.required_course_keys).union(
            *(group.eligible_course_keys for group in request.course_choice_groups)
        )

        # Copy precomputed catalog indexes so per-request filtering cannot mutate shared state.
        if offerings_by_course is None:
            grouped: Dict[str, List[Offering]] = defaultdict(list)
            for offering in catalog:
                if not scope_catalog or offering.course_key in relevant_courses:
                    grouped[offering.course_key].append(offering)
            self.offerings_by_course = dict(grouped)
        else:
            course_keys = relevant_courses if scope_catalog else offerings_by_course
            self.offerings_by_course = {
                course_key: offerings_by_course[course_key]
                if scope_catalog else list(offerings_by_course[course_key])
                for course_key in course_keys
                if course_key in offerings_by_course
            }

        self.unavailable_mask = 0
        for block in request.unavailable:
            self.unavailable_mask |= _time_range_mask(block.day, block.start_min, block.end_min)

        # Extract required CRN offerings
        self.required_crn_offerings: List[Offering] = []
        if request.required_crns:
            for crn in request.required_crns:
                if crn in crn_map:
                    self.required_crn_offerings.append(crn_map[crn])

        # Pre-filter offerings
        self._prefilter_offerings()

    def _prefilter_offerings(self):
        """Pre-filter offerings based on request filters."""
        filters = self.request.filters

        for course_key, offerings in self.offerings_by_course.items():
            filtered = []
            for offering in offerings:
                # Status filter
                if offering.status not in filters.status:
                    continue

                # Delivery filter
                if filters.delivery and offering.delivery not in filters.delivery:
                    continue

                # Instructor filters
                if filters.avoid_instructors and offering.instructor:
                    if any(
                        avoid.lower() in offering.instructor.lower()
                        for avoid in filters.avoid_instructors
                    ):
                        continue

                # Campus filters (check location of meetings)
                if filters.campus_exclude and offering.meetings:
                    exclude = False
                    for meeting in offering.meetings:
                        if meeting.location and any(
                            campus.lower() in meeting.location.lower()
                            for campus in filters.campus_exclude
                        ):
                            exclude = True
                            break
                    if exclude:
                        continue

                if filters.campus_include and offering.meetings:
                    include = False
                    for meeting in offering.meetings:
                        if meeting.location and any(
                            campus.lower() in meeting.location.lower()
                            for campus in filters.campus_include
                        ):
                            include = True
                            break
                    if not include:
                        continue

                # Time window filters
                if filters.earliest_start is not None or filters.latest_end is not None:
                    valid_time = True
                    for meeting in offering.meetings:
                        if (
                            filters.earliest_start is not None
                            and meeting.start_min < filters.earliest_start
                        ):
                            valid_time = False
                            break
                        if filters.latest_end is not None and meeting.end_min > filters.latest_end:
                            valid_time = False
                            break
                    if not valid_time:
                        continue

                # Honors filter
                if offering.is_honors and not filters.include_honors:
                    continue
                if not offering.is_honors and not filters.include_non_honors:
                    continue

                if self._conflicts_with_availability(offering):
                    continue

                filtered.append(offering)

            self.offerings_by_course[course_key] = filtered

    def prepare_required_courses(self) -> list[str] | None:
        """Validate pinned sections and return the remaining required course keys."""
        # Validate required CRNs don't conflict with each other or unavailable times
        for i, offering1 in enumerate(self.required_crn_offerings):
            # Check for conflicts with other required CRNs
            for offering2 in self.required_crn_offerings[i + 1 :]:
                if offering1.overlaps_with(offering2):
                    return None

            # Check for availability conflicts
            if self._conflicts_with_availability(offering1):
                return None

        # Remove courses from required_course_keys if their CRN is specified
        required_crn_course_keys = {o.course_key for o in self.required_crn_offerings}
        required_courses = [
            ck for ck in self.request.required_course_keys if ck not in required_crn_course_keys
        ]

        # Order courses by fewest valid sections (fail-fast heuristic)
        required_courses = sorted(
            required_courses,
            key=lambda ck: len(self.offerings_by_course.get(ck, [])),
        )

        # Check if any required course has no valid offerings
        for course_key in required_courses:
            if not self.offerings_by_course.get(course_key):
                # No valid offerings for this course
                return None
        return required_courses

    def solve(self) -> List[Schedule]:
        """Return schedules from the candidates evaluated by the Python search."""
        required_courses = self.prepare_required_courses()
        if required_courses is None:
            return []

        # Choose courses for requirement groups before selecting sections. Exact courses and
        # pinned CRNs cannot also satisfy a choice group unless that behavior is added explicitly.
        used_course_keys = {o.course_key for o in self.required_crn_offerings} | set(required_courses)
        groups = sorted(
            self.request.course_choice_groups,
            key=lambda group: len(group.eligible_course_keys),
        )
        self._choose_group_courses(
            groups,
            0,
            used_course_keys,
            [],
            required_courses,
        )

        # Sort by score (lower is better)
        self.results.sort(key=lambda s: s.score)

        return self.results[: self.request.max_results]

    def _visit_node(self) -> bool:
        if self.node_budget is not None and self.nodes_visited >= self.node_budget:
            self.search_complete = False
            return False
        self.nodes_visited += 1
        return True

    def _choose_group_courses(
        self,
        groups,
        group_idx: int,
        used_course_keys: Set[str],
        chosen_course_keys: List[str],
        required_courses: List[str],
    ):
        """Choose distinct current-term courses for each requirement group."""
        if not self.search_complete:
            return

        if group_idx >= len(groups):
            course_keys = required_courses + chosen_course_keys
            course_keys = sorted(
                course_keys,
                key=lambda course_key: len(self.offerings_by_course.get(course_key, [])),
            )
            required_mask = 0
            for offering in self.required_crn_offerings:
                required_mask |= self.offering_masks.get(offering.crn, 0)
            self._backtrack(
                course_keys,
                0,
                self.required_crn_offerings.copy(),
                required_mask,
            )
            return

        group = groups[group_idx]
        eligible = sorted(
            {
                course_key
                for course_key in group.eligible_course_keys
                if course_key not in used_course_keys
                and self.offerings_by_course.get(course_key)
            }
        )
        if len(eligible) < group.choose:
            return

        for selected in combinations(eligible, group.choose):
            if not self._visit_node():
                return
            selected_set = set(selected)
            self._choose_group_courses(
                groups,
                group_idx + 1,
                used_course_keys | selected_set,
                chosen_course_keys + list(selected),
                required_courses,
            )
            if not self.search_complete:
                return

    def _backtrack(
        self,
        course_keys: List[str],
        course_idx: int,
        current_schedule: List[Offering],
        occupied_mask: int,
    ):
        """
        Recursive backtracking to build schedules.

        Args:
            course_keys: Ordered list of required course keys
            course_idx: Current course index being processed
            current_schedule: Current partial schedule
        """
        if not self.search_complete:
            return

        # Base case: all courses scheduled
        if course_idx >= len(course_keys):
            if self._exceeds_max_gap(current_schedule):
                return

            # Check credits constraint
            total_credits = sum(o.credits for o in current_schedule if o.credits is not None)
            if self.request.min_credits and total_credits < self.request.min_credits:
                return
            if self.request.max_credits and total_credits > self.request.max_credits:
                return

            # Check for duplicate signature
            sig = frozenset(o.crn for o in current_schedule)
            if sig in self.seen_signatures:
                return
            self.seen_signatures.add(sig)

            # Compute score
            score = self._compute_score(current_schedule)

            schedule = Schedule(
                offerings=current_schedule.copy(),
                total_credits=total_credits,
                score=score,
            )
            self.results.append(schedule)
            if len(self.results) >= self.max_candidates:
                self.search_complete = False

            return

        # Recursive case: try each offering for current course
        course_key = course_keys[course_idx]
        offerings = self.offerings_by_course.get(course_key, [])

        for offering in offerings:
            if not self._visit_node():
                return
            offering_mask = self.offering_masks.get(offering.crn, 0)
            if occupied_mask & offering_mask:
                continue

            # Add to schedule and recurse
            current_schedule.append(offering)
            self._backtrack(
                course_keys,
                course_idx + 1,
                current_schedule,
                occupied_mask | offering_mask,
            )
            current_schedule.pop()
            if not self.search_complete:
                return

    def _has_conflict(self, offering: Offering, schedule: List[Offering]) -> bool:
        """Check if offering conflicts with any offering in the schedule."""
        for existing in schedule:
            if offering.overlaps_with(existing):
                return True
        return False

    def _conflicts_with_availability(self, offering: Offering) -> bool:
        """
        Check if offering conflicts with any unavailable time blocks (strict check).

        Args:
            offering: Offering to check

        Returns:
            True if there are any conflicts, False otherwise
        """
        return bool(self.offering_masks.get(offering.crn, 0) & self.unavailable_mask)

    def _compute_score(self, schedule: List[Offering]) -> float:
        """
        Compute a score for ranking schedules (lower is better).

        Scoring hierarchy:
        1. Minimize gaps between classes (primary)
        2. Prefer instructors (global and per-course)
        3. Maximize open seats
        4. Deterministic tie-break by CRN

        Returns:
            Float score where lower is better
        """
        # Primary: gaps between classes per day (weight 1000)
        total_gap_minutes = self._compute_total_gaps(schedule)
        score = total_gap_minutes * 1000.0

        # Secondary: instructor preference (weight 100)
        instructor_bonus = 0

        # Global instructor preferences
        prefer_instructors = self.request.filters.prefer_instructors or []
        for offering in schedule:
            if offering.instructor and prefer_instructors:
                if any(pref.lower() in offering.instructor.lower() for pref in prefer_instructors):
                    instructor_bonus += 1

        # Per-course professor preferences (higher weight: 150)
        preferred_professors = self.request.preferred_professors or {}
        for offering in schedule:
            if offering.course_key in preferred_professors and offering.instructor:
                preferred_profs = preferred_professors[offering.course_key]
                if any(pref.lower() in offering.instructor.lower() for pref in preferred_profs):
                    instructor_bonus += 1.5  # Higher weight for course-specific preferences

        score -= instructor_bonus * 100.0

        # Tertiary: open seats (weight 1)
        total_seats = sum(offering.seats_available or 0 for offering in schedule)
        score -= total_seats * 1.0

        # Soft delivery preference. Hard delivery limits are applied during pre-filtering.
        preferred_delivery = self.request.filters.preferred_delivery or []
        if preferred_delivery:
            delivery_matches = sum(
                1 for offering in schedule if offering.delivery in preferred_delivery
            )
            score -= delivery_matches * 50.0

        # Soft time preference. Penalize only the portion of a meeting outside the window.
        preferred_time = self.request.filters.preferred_time
        if preferred_time:
            window_start, window_end = PREFERRED_TIME_WINDOWS[preferred_time]
            outside_minutes = 0
            for offering in schedule:
                for meeting in offering.meetings:
                    outside_minutes += max(0, window_start - meeting.start_min)
                    outside_minutes += max(0, meeting.end_min - window_end)
            score += outside_minutes * 10.0

        # Tie-break: deterministic by sorted CRNs
        crn_sum = sum(int(o.crn) if o.crn.isdigit() else hash(o.crn) for o in schedule)
        score += (crn_sum % 1000) * 0.001

        return score

    def _compute_total_gaps(self, schedule: List[Offering]) -> int:
        """
        Compute total gap minutes across all days.

        A gap is time between classes on the same day.

        Returns:
            Total gap minutes
        """
        # Group meetings by day
        meetings_by_day: Dict[DayOfWeek, List[Tuple[int, int]]] = defaultdict(list)
        for offering in schedule:
            for meeting in offering.meetings:
                meetings_by_day[meeting.day].append((meeting.start_min, meeting.end_min))

        total_gap = 0
        for day, meetings in meetings_by_day.items():
            if len(meetings) <= 1:
                continue

            # Sort by start time
            meetings = sorted(meetings)

            # Compute gaps
            for i in range(len(meetings) - 1):
                gap = meetings[i + 1][0] - meetings[i][1]
                if gap > 0:
                    total_gap += gap

        return total_gap

    def _exceeds_max_gap(self, schedule: List[Offering]) -> bool:
        """Return True when any same-day break exceeds the requested hard limit."""
        max_gap = self.request.filters.max_gap_min
        if max_gap is None:
            return False

        meetings_by_day: Dict[DayOfWeek, List[Tuple[int, int]]] = defaultdict(list)
        for offering in schedule:
            for meeting in offering.meetings:
                meetings_by_day[meeting.day].append((meeting.start_min, meeting.end_min))

        for meetings in meetings_by_day.values():
            meetings = sorted(meetings)
            for index in range(len(meetings) - 1):
                if meetings[index + 1][0] - meetings[index][1] > max_gap:
                    return True
        return False


def solve_schedules(
    catalog: List[Offering],
    request: SolveRequest,
    offerings_by_course: Dict[str, List[Offering]] | None = None,
    offerings_by_crn: Dict[str, Offering] | None = None,
    offering_masks: Mapping[str, int] | None = None,
) -> List[Schedule]:
    """
    Main entry point for schedule solving.

    Args:
        catalog: List of all offerings
        request: Solve request with constraints

    Returns:
        List of valid schedules, sorted by score
    """
    solver = ScheduleSolver(
        catalog,
        request,
        offerings_by_course,
        offerings_by_crn,
        offering_masks,
    )
    return solver.solve()
