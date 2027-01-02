#include "catalog.hpp"

#include <cstdlib>
#include <iostream>

using namespace scheduler;

namespace {

void require(bool condition, const char* message) {
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

std::vector<Section> sample_sections(bool first_untimed = false) {
    // Across a word boundary, with an overlapping and an exactly adjacent meeting.
    return {
        {first_untimed ? std::vector<Meeting>{} : std::vector<Meeting>{{60, 128}, {2140, 2190}}, 3, 0, 1},
        {{{127, 172}}, 3, 0, 2},
        {{{128, 173}}, 3, 5, 3},
    };
}

Request request_with_two_courses() {
    return {{{{0}}, {{1}, {2}}}, {0, 1}, {}, {}, {}, {}, {}, 2, 100};
}

void test_conflicts_and_credit_pruning() {
    const auto sections = sample_sections();
    auto request = request_with_two_courses();
    const auto result = solve(sections, request);
    require(result.complete, "The small search should finish");
    require(result.schedules.size() == 1, "Only adjacent meetings should be accepted");
    require(result.schedules.front().sections == std::vector<SectionId>{0, 2},
            "The overlapping section should be filtered");
    require(result.schedules.front().credits == 6, "Credits should include all sections");

    request.max_credits = 5;
    const auto impossible = solve(sections, request);
    require(impossible.complete && impossible.schedules.empty() && impossible.nodes_visited == 0,
            "Impossible credits should be pruned before trying any sections");
}

void test_choice_groups_and_budget() {
    const auto sections = sample_sections();
    auto request = request_with_two_courses();
    request.courses.push_back({{2}});
    request.required = {0};
    request.groups = {{1, {0, 1}}, {1, {0, 1, 2}}};
    require(solve(sections, request).schedules.empty(), "Choice groups must use distinct compatible courses");

    request.groups.pop_back();
    request.node_budget = 1;
    const auto limited = solve(sections, request);
    require(!limited.complete && limited.nodes_visited == 1 && limited.schedules.empty(),
            "Even an unsuccessful search must observe the node budget");
}

void test_ranked_results_are_deduplicated() {
    const auto sections = sample_sections(true);
    auto request = request_with_two_courses();
    request.courses = {{{1}}, {{2}}, {{0}}};
    request.required.clear();
    request.groups = {{1, {0, 1, 2}}, {1, {0, 1, 2}}};
    request.max_results = 1;
    const auto result = solve(sections, request);
    require(result.complete && result.schedules.size() == 1, "The result heap should remain bounded");
    require(result.schedules.front().sections == std::vector<SectionId>{2, 0},
            "The highest-ranked schedule should retain its first encounter order");
}

void test_catalog_filters_and_reuse() {
    const CatalogIndex catalog({
        {"10", "CS 100", {{60, 128}}, {"newark"}, "ada", 3, 0, 10, 1, 1, false, true, true},
        {"11", "CS 100", {{128, 173}}, {"jersey city"}, "grace", 3, 0, 11, 1, 1, false, true, true},
    });
    CatalogRequest request{
        {"CS 100"}, {}, {}, {{64, 72}}, {},
        {1, 0, 0, true, true, {}, {}, {}, {"newark"}, {}, {}, {}},
        {}, {}, {}, 2, 100, 0,
    };
    const auto blocked = catalog.solve(request);
    require(blocked && blocked->schedules.empty(), "Time and campus filters should apply together");

    request.filters.campus_include.clear();
    const auto available = catalog.solve(request);
    require(available && available->schedules.size() == 1 &&
                available->schedules.front().sections == std::vector<SectionId>{1},
            "A second request should use its own filters against the same catalog");
}

}  // namespace

int main() {
    test_conflicts_and_credit_pruning();
    test_choice_groups_and_budget();
    test_ranked_results_are_deduplicated();
    test_catalog_filters_and_reuse();
}
