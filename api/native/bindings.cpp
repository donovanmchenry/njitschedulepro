#include "catalog.hpp"
#include "ingest.hpp"

#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <memory>
#include <tuple>
#include <utility>

namespace py = pybind11;
using namespace scheduler;

using CatalogInput = std::tuple<
    std::string, std::string, std::vector<Meeting>, std::vector<std::string>, std::string,
    double, double, int, unsigned, unsigned, bool, bool, bool>;
using TextPatterns = std::vector<std::string>;
using FilterInput = std::tuple<
    unsigned, unsigned, unsigned, bool, bool, std::optional<int>, std::optional<int>,
    std::optional<std::size_t>, TextPatterns, TextPatterns, TextPatterns, TextPatterns>;
using ScheduleOutput = std::tuple<std::vector<SectionId>, double, double>;

PYBIND11_MODULE(_native_solver, module) {
    module.def("normalize_catalog", [](const std::vector<std::string>& inputs, bool merge) -> py::object {
        std::optional<ImportedCatalog> imported;
        {
            py::gil_scoped_release release;
            imported = import_catalog(inputs, merge);
        }
        if (!imported) {
            return py::none();
        }
        using namespace py::literals;
        constexpr std::array days{"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
        py::list offerings(imported->offerings.size());
        for (std::size_t i = 0; i < imported->offerings.size(); ++i) {
            const auto& item = imported->offerings[i];
            py::list meetings(item.meetings.size());
            for (std::size_t j = 0; j < item.meetings.size(); ++j) {
                const auto& meeting = item.meetings[j];
                meetings[j] = py::dict("day"_a = days.at(meeting.day), "start_min"_a = meeting.start,
                                       "end_min"_a = meeting.end, "location"_a = meeting.location);
            }
            offerings[i] = py::dict(
                "crn"_a = item.crn, "course_key"_a = item.course, "title"_a = item.title,
                "section"_a = item.section, "term"_a = item.term, "meetings"_a = meetings,
                "status"_a = item.status, "capacity"_a = item.capacity, "enrolled"_a = item.enrolled,
                "instructor"_a = item.instructor, "delivery"_a = item.delivery, "credits"_a = item.credits,
                "info"_a = item.info, "comments"_a = item.comments);
        }
        return py::make_tuple(std::move(offerings), imported->rows);
    });

    py::class_<CatalogIndex>(module, "CatalogIndex")
        .def(py::init([](std::vector<CatalogInput> input) {
            py::gil_scoped_release release;
            std::vector<CatalogRow> rows;
            rows.reserve(input.size());
            for (auto& row : input) {
                auto& [crn, course, meetings, locations, instructor, credits, seats, remainder,
                       status, delivery, honors, valid_times, valid_numbers] = row;
                rows.push_back({
                    std::move(crn), std::move(course), std::move(meetings), std::move(locations),
                    std::move(instructor), credits, seats, remainder, status, delivery, honors,
                    valid_times, valid_numbers,
                });
            }
            return std::make_unique<CatalogIndex>(std::move(rows));
        }))
        .def(
            "solve",
            [](const CatalogIndex& catalog, std::vector<std::string> required,
               std::vector<std::string> pinned, decltype(CatalogRequest::groups) groups,
               std::vector<Meeting> unavailable, decltype(CatalogRequest::preferred_professors) professors,
               FilterInput input, std::optional<double> min_credits,
               std::optional<double> max_credits, std::optional<double> max_gap,
               std::size_t max_results, std::size_t node_budget, std::size_t candidate_limit) {
                auto& [statuses, delivery, preferred_delivery, honors, non_honors, earliest,
                       latest, preferred_time, include, exclude, avoid, prefer] = input;
                CatalogRequest request{
                    std::move(required), std::move(pinned), std::move(groups),
                    std::move(unavailable), std::move(professors),
                    {statuses, delivery, preferred_delivery, honors, non_honors, earliest, latest,
                     preferred_time, std::move(include), std::move(exclude), std::move(avoid), std::move(prefer)},
                    min_credits, max_credits, max_gap, max_results, node_budget, candidate_limit,
                };
                std::optional<Result> result;
                {
                    py::gil_scoped_release release;
                    result = catalog.solve(request);
                }
                if (!result) {
                    return py::object(py::none());
                }
                std::vector<ScheduleOutput> schedules;
                schedules.reserve(result->schedules.size());
                for (auto& schedule : result->schedules) {
                    schedules.emplace_back(std::move(schedule.sections), schedule.credits, schedule.score);
                }
                return py::object(py::make_tuple(std::move(schedules), result->nodes_visited, result->complete));
            },
            py::arg("required"), py::arg("pinned"), py::arg("groups"), py::arg("unavailable"),
            py::arg("preferred_professors"), py::arg("filters"), py::arg("min_credits"),
            py::arg("max_credits"), py::arg("max_gap"), py::arg("max_results"),
            py::arg("node_budget"), py::arg("candidate_limit") = 0);
}
