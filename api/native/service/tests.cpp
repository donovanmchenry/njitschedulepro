#include "catalog_data.hpp"
#include "exports.hpp"
#include "integrations.hpp"
#include "limits.hpp"

#include <cstdlib>
#include <iostream>

namespace {
using namespace njit;

void require(bool condition, const char* message) {
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

void test_intent_and_exports() {
    const std::string csv =
        "Term,CRN,Course,Title,Section,Days,Times,Status,Credits\r\n"
        "202710,10001,CS 350,\"Systems, Advanced\",002,MR,10:00 AM - 11:20 AM,Open,3\r\n"
        "202710,10002,CS 435,Computing,H02,R,1:00 PM - 2:20 PM,Closed,3\r\n";
    const auto parsed = scheduler::import_catalog({csv}, true, false);
    require(parsed && parsed->offerings.size() == 2, "The native catalog should load both sections");
    const CatalogData data(parsed->offerings);
    const json extracted{
        {"courses", json::array({"CS350", "CS 999"})},
        {"course_groups", json::array({{{"departments", json::array({"cs"})}, {"minimum_level", 300},
             {"course_count", 1}, {"source_text", "another 300-level CS elective"}}})},
        {"confidence", "high"},
    };
    const auto intent = resolve_intent(extracted, data, {{"requirements", json::array()}});
    require(intent.confidence == "low", "Missing courses should lower confidence");
    require(intent.constraints.at("course_groups")[0].at("eligible_course_keys") == json::array({"CS 435"}),
            "Elective resolution should exclude the exact course");
    require(intent.constraints.at("course_groups")[0].at("open_course_count") == 0,
            "Closed electives should remain selectable but should not count as open");

    const auto schedule = json{{"offerings", json::array({data.offerings[0]})}};
    require(export_csv(schedule).find("\"Systems, Advanced\",10001,002,R,10:00 AM") != std::string::npos,
            "CSV export should preserve identifiers and separate meeting days");
    const auto ical = export_ics(schedule, {}, {});
    require(ical.find("BEGIN:VEVENT") != std::string::npos &&
            ical.find("UNTIL=20270503T235959") != std::string::npos,
            "Calendar export should use the configured term dates");
    require(unbase64url(base64url("10001,10002")) == "10001,10002", "Share tokens should round-trip");
}
}  // namespace

int main() {
    test_intent_and_exports();
}
