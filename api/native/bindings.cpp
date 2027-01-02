#include "solver.hpp"

#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <tuple>
#include <utility>

namespace py = pybind11;
using namespace scheduler;

using SectionInput = std::tuple<std::vector<Meeting>, double, double, double, double, double, int>;
using GroupInput = std::pair<std::size_t, std::vector<CourseId>>;
using ScheduleOutput = std::tuple<std::vector<SectionId>, double, double>;

PYBIND11_MODULE(_native_solver, module) {
    module.def(
        "solve",
        [](std::vector<SectionInput> sections, std::vector<std::vector<SectionId>> courses,
           std::vector<CourseId> required, std::vector<SectionId> pinned,
           std::vector<GroupInput> groups, std::optional<double> min_credits,
           std::optional<double> max_credits, std::optional<double> max_gap,
           std::size_t max_results, std::size_t node_budget, std::size_t candidate_limit) {
            Request request{
                {}, std::move(courses), std::move(required), std::move(pinned), {},
                min_credits, max_credits, max_gap, max_results, node_budget, candidate_limit,
            };
            request.sections.reserve(sections.size());
            for (auto& input : sections) {
                auto& [meetings, credits, instructor, seats, delivery, outside, remainder] = input;
                request.sections.push_back(
                    {std::move(meetings), credits, instructor, seats, delivery, outside, remainder});
            }
            request.groups.reserve(groups.size());
            for (auto& [choose, eligible] : groups) {
                request.groups.push_back({choose, std::move(eligible)});
            }
            Result result;
            {
                py::gil_scoped_release release;
                result = solve(request);
            }
            std::vector<ScheduleOutput> schedules;
            schedules.reserve(result.schedules.size());
            for (auto& schedule : result.schedules) {
                schedules.emplace_back(std::move(schedule.sections), schedule.credits, schedule.score);
            }
            return std::make_tuple(std::move(schedules), result.nodes_visited, result.complete);
        },
        py::arg("sections"), py::arg("courses"), py::arg("required"), py::arg("pinned"),
        py::arg("groups"), py::arg("min_credits"), py::arg("max_credits"), py::arg("max_gap"),
        py::arg("max_results"), py::arg("node_budget"), py::arg("candidate_limit") = 0);
}
