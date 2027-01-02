#include "catalog.hpp"

#include <algorithm>
#include <numeric>
#include <unordered_set>
#include <utility>

namespace scheduler {
namespace {

// Python supplies Unicode-lowercased UTF-8 strings at the language boundary.
bool matches_text(const std::string& text, const std::vector<std::string>& patterns) {
    return !text.empty() && std::any_of(patterns.begin(), patterns.end(), [&](const auto& pattern) {
        return text.find(pattern) != std::string::npos;
    });
}

bool matches_location(const std::vector<std::string>& locations,
                      const std::vector<std::string>& patterns) {
    return !patterns.empty() && std::any_of(
        locations.begin(), locations.end(), [&](const auto& location) {
            return matches_text(location, patterns);
        });
}

bool pinned_overlap(const Section& first, const Section& second) {
    // Preserve the registration rule for zero-duration meetings inside a pinned interval.
    for (const auto& [start, end] : first.meetings) {
        for (const auto& [other_start, other_end] : second.meetings) {
            if (start / minutes_per_day == other_start / minutes_per_day &&
                end > other_start && start < other_end) {
                return true;
            }
        }
    }
    return false;
}

}  // namespace

CatalogIndex::CatalogIndex(std::vector<CatalogRow> rows) {
    constexpr std::array<Meeting, 3> windows{{{0, 720}, {720, 1020}, {1020, minutes_per_day}}};
    sections.reserve(rows.size());
    metadata.reserve(rows.size());
    by_crn.reserve(rows.size());

    for (auto& row : rows) {
        const SectionId id = sections.size();
        const auto [course, inserted] = by_course.try_emplace(std::move(row.course_key), courses.size());
        if (inserted) {
            courses.emplace_back();
            course_keys.push_back(course->first);
        }
        courses[course->second].push_back(id);
        Metadata attributes{
            course->second, std::move(row.locations), std::move(row.instructor), row.status,
            row.delivery, row.honors, row.valid_times, row.valid_numbers,
        };
        const auto [crn, unique] = by_crn.try_emplace(std::move(row.crn), id);
        if (!unique) {
            metadata[crn->second].duplicate_crn = true;
            attributes.duplicate_crn = true;
            crn->second = id;
        }
        for (const auto& [start, end] : row.meetings) {
            const int offset = (start / minutes_per_day) * minutes_per_day;
            const int start_min = start - offset;
            const int end_min = end - offset;
            attributes.earliest_start = std::min(attributes.earliest_start, start_min);
            attributes.latest_end = std::max(attributes.latest_end, end_min);
            for (std::size_t i = 0; i < windows.size(); ++i) {
                const auto& [first, last] = windows[i];
                attributes.outside_minutes[i] += std::max(0, first - start_min) +
                                                 std::max(0, end_min - last);
            }
        }
        sections.emplace_back(std::move(row.meetings), row.credits, row.seats, row.crn_remainder);
        metadata.push_back(std::move(attributes));
    }
}

bool CatalogIndex::matches(SectionId id, const Filters& filters, const WeekMask& unavailable) const {
    const auto& row = metadata[id];
    const auto& section = sections[id];
    if (!(row.status & filters.statuses) ||
        (filters.delivery != 0 && !(row.delivery & filters.delivery)) ||
        !(row.honors ? filters.include_honors : filters.include_non_honors) ||
        matches_text(row.instructor, filters.avoid_instructors)) {
        return false;
    }
    if (!section.meetings.empty() &&
        ((filters.earliest_start && row.earliest_start < *filters.earliest_start) ||
         (filters.latest_end && row.latest_end > *filters.latest_end) ||
         matches_location(row.locations, filters.campus_exclude) ||
         (!filters.campus_include.empty() && !matches_location(row.locations, filters.campus_include)))) {
        return false;
    }
    return !section.overlaps(unavailable);
}

Candidate CatalogIndex::candidate(SectionId id, const Filters& filters,
                                  const std::vector<std::string>& course_preferences) const {
    const auto& row = metadata[id];
    return {
        id,
        (matches_text(row.instructor, filters.prefer_instructors) ? 100 : 0) +
            (matches_text(row.instructor, course_preferences) ? 150 : 0),
        row.delivery & filters.preferred_delivery ? 50 : 0,
        filters.preferred_time ? row.outside_minutes.at(*filters.preferred_time) : 0,
    };
}

std::optional<Result> CatalogIndex::solve(const CatalogRequest& query) const {
    const auto& filters = query.filters;
    const auto unavailable = meeting_mask(query.unavailable);
    Request request{
        {}, {}, {}, {}, query.min_credits, query.max_credits, query.max_gap,
        query.max_results, query.node_budget, query.candidate_limit,
    };

    std::unordered_set<CourseId> pinned_courses;
    const std::vector<std::string> no_preferences;
    const auto preferences = [&](const std::string& key) -> const std::vector<std::string>& {
        const auto found = query.preferred_professors.find(key);
        return found == query.preferred_professors.end() ? no_preferences : found->second;
    };
    // Keep direct section selections distinct from ordinary course filters.
    // As in the Python engine, pins must respect unavailable blocks and each other.
    for (const auto& crn : query.pinned) {
        const auto found = by_crn.find(crn);
        if (found == by_crn.end()) {
            continue;
        }
        const auto id = found->second;
        const auto& row = metadata[id];
        if (!row.valid_times || !row.valid_numbers || row.duplicate_crn) {
            return std::nullopt;
        }
        if (sections[id].overlaps(unavailable)) {
            return Result{};
        }
        for (const auto& pinned : request.pinned) {
            if (pinned_overlap(sections[id], sections[pinned.id])) {
                return Result{};
            }
            if (id == pinned.id) {
                return std::nullopt;
            }
        }
        pinned_courses.insert(row.course);
        request.pinned.push_back(candidate(id, filters, preferences(course_keys[row.course])));
    }

    // Course IDs are dense within the search while section IDs refer to the shared catalog.
    bool needs_reference = false;
    std::unordered_map<CourseId, CourseId> slots;
    const auto prepare_course = [&](CourseId course, const std::string& key) {
        const auto [slot, inserted] = slots.try_emplace(course, request.courses.size());
        if (!inserted) {
            return slot->second;
        }
        auto& candidates = request.courses.emplace_back();
        candidates.reserve(courses[course].size());
        const auto& course_preferences = preferences(key);
        for (const auto id : courses[course]) {
            const auto& row = metadata[id];
            if (!row.valid_times || row.duplicate_crn) {
                needs_reference = true;
            } else if (matches(id, filters, unavailable)) {
                if (!row.valid_numbers) {
                    needs_reference = true;
                } else {
                    candidates.push_back(candidate(id, filters, course_preferences));
                }
            }
        }
        return slot->second;
    };

    std::unordered_set<CourseId> required_courses;
    for (const auto& key : query.required) {
        const auto course = by_course.find(key);
        if (course == by_course.end()) {
            return Result{};
        }
        if (pinned_courses.contains(course->second)) {
            continue;
        }
        const auto slot = prepare_course(course->second, key);
        if (needs_reference || !required_courses.insert(slot).second) {
            return std::nullopt;
        }
        if (request.courses[slot].empty()) {
            return Result{};
        }
        request.required.push_back(slot);
    }

    std::vector<std::size_t> groups(query.groups.size());
    std::iota(groups.begin(), groups.end(), 0);
    std::stable_sort(groups.begin(), groups.end(), [&](auto a, auto b) {
        return query.groups[a].second.size() < query.groups[b].second.size();
    });
    for (auto index : groups) {
        const auto& [choose, keys] = query.groups[index];
        auto eligible = keys;
        std::sort(eligible.begin(), eligible.end());
        eligible.erase(std::unique(eligible.begin(), eligible.end()), eligible.end());
        auto& group = request.groups.emplace_back(ChoiceGroup{choose, {}});
        for (const auto& key : eligible) {
            const auto course = by_course.find(key);
            if (course != by_course.end() && !pinned_courses.contains(course->second)) {
                group.eligible.push_back(prepare_course(course->second, key));
            }
        }
    }
    if (needs_reference) {
        return std::nullopt;
    }

    return scheduler::solve(sections, request);
}

}  // namespace scheduler
