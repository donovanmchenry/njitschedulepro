#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace scheduler {

using SectionId = std::size_t;
using CourseId = std::size_t;

constexpr int minutes_per_day = 1440;
constexpr int minutes_per_week = 7 * minutes_per_day;
constexpr int word_bits = 64;

// Both endpoints are minute offsets into the week. The end is exclusive.
using Meeting = std::array<int, 2>;
using WeekMask = std::array<std::uint64_t, (minutes_per_week + word_bits - 1) / word_bits>;

struct Word {
    std::size_t index;
    std::uint64_t mask;
};

WeekMask meeting_mask(const std::vector<Meeting>& meetings);

struct Section {
    std::vector<Meeting> meetings;
    std::vector<Word> words;
    double credits;
    double seats;
    int crn_remainder;

    Section(std::vector<Meeting> meetings, double credits, double seats, int crn_remainder);
    bool overlaps(const WeekMask& occupied) const;
};

struct Candidate {
    SectionId id;
    int instructor_bonus = 0;
    int delivery_bonus = 0;
    int outside_minutes = 0;
};

struct ChoiceGroup {
    std::size_t choose;
    std::vector<CourseId> eligible;
};

struct Request {
    std::vector<std::vector<Candidate>> courses;
    std::vector<CourseId> required;
    std::vector<Candidate> pinned;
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

Result solve(const std::vector<Section>& sections, const Request& request);

}  // namespace scheduler
