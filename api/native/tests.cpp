#include "solver.hpp"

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

Request request_with_two_courses() {
    // Across a word boundary, including a section that starts within the last
    // word of the first meeting and a section that starts at its exact end.
    return {
        {
            {{{60, 128}, {1440 + 700, 1440 + 750}}, 3, 0, 0, 0, 0, 1},
            {{{127, 172}}, 3, 0, 0, 0, 0, 2},
            {{{128, 173}}, 3, 0, 5, 0, 0, 3},
        },
        {{0}, {1, 2}}, {0, 1}, {}, {}, {}, {}, {}, 2, 100,
    };
}

void test_conflicts_and_credit_pruning() {
    auto request = request_with_two_courses();
    const auto result = solve(request);
    require(result.complete, "The small search should finish");
    require(result.schedules.size() == 1, "Only adjacent meetings should be accepted");
    require(result.schedules.front().sections == std::vector<SectionId>{0, 2},
            "The overlapping section should be filtered");
    require(result.schedules.front().credits == 6, "Credits should include all sections");

    request.max_credits = 5;
    const auto impossible = solve(request);
    require(impossible.complete && impossible.schedules.empty() && impossible.nodes_visited == 0,
            "Impossible credits should be pruned before trying any sections");
}

void test_choice_groups_and_budget() {
    auto request = request_with_two_courses();
    request.courses.push_back({2});
    request.required = {0};
    request.groups = {{1, {0, 1}}, {1, {0, 1, 2}}};
    require(solve(request).schedules.empty(), "Choice groups must use distinct compatible courses");

    request.groups.pop_back();
    request.node_budget = 1;
    const auto limited = solve(request);
    require(!limited.complete && limited.nodes_visited == 1 && limited.schedules.empty(),
            "Even an unsuccessful search must observe the node budget");
}

void test_ranked_results_are_deduplicated() {
    auto request = request_with_two_courses();
    request.sections[0].meetings.clear();
    request.courses.push_back({0});
    request.courses[0] = {1};
    request.courses[1] = {2};
    request.required.clear();
    request.groups = {{1, {0, 1, 2}}, {1, {0, 1, 2}}};
    request.max_results = 1;
    const auto result = solve(request);
    require(result.complete && result.schedules.size() == 1, "The result heap should remain bounded");
    require(result.schedules.front().sections == std::vector<SectionId>{2, 0},
            "The highest-ranked schedule should retain its first encounter order");
}

}  // namespace

int main() {
    test_conflicts_and_credit_pruning();
    test_choice_groups_and_budget();
    test_ranked_results_are_deduplicated();
}
