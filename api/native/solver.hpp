#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <vector>

namespace scheduler {

using SectionId = std::size_t;
using CourseId = std::size_t;

constexpr int minutes_per_day = 1440;
constexpr int minutes_per_week = 7 * minutes_per_day;

// Both endpoints are minute offsets into the week. The end is exclusive.
using Meeting = std::array<int, 2>;

struct Section {
    std::vector<Meeting> meetings;
    double credits;
    double instructor_bonus;
    double seats;
    double delivery_bonus;
    double outside_minutes;
    int crn_remainder;
};

struct ChoiceGroup {
    std::size_t choose;
    std::vector<CourseId> eligible;
};

struct Request {
    std::vector<Section> sections;
    std::vector<std::vector<SectionId>> courses;
    std::vector<CourseId> required;
    std::vector<SectionId> pinned;
    std::vector<ChoiceGroup> groups;
    std::optional<double> min_credits;
    std::optional<double> max_credits;
    std::optional<double> max_gap;
    std::size_t max_results;
    std::size_t node_budget;
    std::size_t candidate_limit = 0;
};

struct Schedule {
    std::vector<SectionId> sections;
    double credits;
    double score;
    std::size_t order;
};

struct Result {
    std::vector<Schedule> schedules;
    std::size_t nodes_visited = 0;
    bool complete = true;
};

Result solve(const Request& request);

}  // namespace scheduler
