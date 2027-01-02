#pragma once

#include "solver.hpp"

#include <string>
#include <unordered_map>
#include <utility>

namespace scheduler {

struct CatalogRow {
    std::string crn;
    std::string course_key;
    std::vector<Meeting> meetings;
    std::vector<std::string> locations;
    std::string instructor;
    double credits;
    double seats;
    int crn_remainder;
    unsigned status;
    unsigned delivery;
    bool honors;
    bool valid_times;
    bool valid_numbers;
};

struct Filters {
    unsigned statuses;
    unsigned delivery;
    unsigned preferred_delivery;
    bool include_honors;
    bool include_non_honors;
    std::optional<int> earliest_start;
    std::optional<int> latest_end;
    std::optional<std::size_t> preferred_time;
    std::vector<std::string> campus_include;
    std::vector<std::string> campus_exclude;
    std::vector<std::string> avoid_instructors;
    std::vector<std::string> prefer_instructors;
};

struct CatalogRequest {
    std::vector<std::string> required;
    std::vector<std::string> pinned;
    std::vector<std::pair<std::size_t, std::vector<std::string>>> groups;
    std::vector<Meeting> unavailable;
    std::unordered_map<std::string, std::vector<std::string>> preferred_professors;
    Filters filters;
    std::optional<double> min_credits;
    std::optional<double> max_credits;
    std::optional<double> max_gap;
    std::size_t max_results;
    std::size_t node_budget;
    std::size_t candidate_limit;
};

class CatalogIndex {
public:
    explicit CatalogIndex(std::vector<CatalogRow> rows);
    std::optional<Result> solve(const CatalogRequest& query) const;

private:
    struct Metadata {
        CourseId course;
        std::vector<std::string> locations;
        std::string instructor;
        unsigned status;
        unsigned delivery;
        bool honors;
        bool valid_times;
        bool valid_numbers;
        bool duplicate_crn = false;
        int earliest_start = minutes_per_day;
        int latest_end = 0;
        std::array<int, 3> outside_minutes{};
    };

    bool matches(SectionId id, const Filters& filters, const WeekMask& unavailable) const;
    Candidate candidate(SectionId id, const Filters& filters,
                        const std::vector<std::string>& course_preferences) const;

    std::vector<Section> sections;
    std::vector<Metadata> metadata;
    std::vector<std::vector<SectionId>> courses;
    std::vector<std::string> course_keys;
    std::unordered_map<std::string, SectionId> by_crn;
    std::unordered_map<std::string, CourseId> by_course;
};

}  // namespace scheduler
