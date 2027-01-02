#include "exports.hpp"

#include <algorithm>
#include <chrono>
#include <iomanip>
#include <regex>
#include <set>
#include <sstream>

namespace njit {
namespace {

constexpr std::array days{"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
constexpr std::string_view codes = "MTWRFSU";

std::size_t weekday(const json& meeting) {
    const auto name = meeting.at("day").get<std::string>();
    const auto day = std::find(days.begin(), days.end(), name);
    if (day == days.end()) throw ApiError(422, "Invalid meeting day");
    return day - days.begin();
}

int minute(const json& meeting, const char* key) {
    const auto value = meeting.at(key).get<int>();
    if (value < 0 || value > 1440) throw ApiError(422, "Invalid meeting time");
    return value;
}

void csv_row(std::string& output, const std::vector<std::string>& fields) {
    for (std::size_t i = 0; i < fields.size(); ++i) {
        if (i) output += ',';
        output += scheduler::csv_field(fields[i]);
    }
    output += "\r\n";
}

std::string escaped(std::string_view value) {
    std::string result;
    for (char c : value) {
        if (c == '\n') result += "\\n";
        else if (c != '\r') {
            if (c == '\\' || c == ',' || c == ';') result.push_back('\\');
            result.push_back(c);
        }
    }
    return result;
}

void line(std::string& result, std::string_view value) {
    std::size_t limit = 75;
    while (value.size() > limit) {
        std::size_t length = limit;
        while (length > 0 && (static_cast<unsigned char>(value[length]) & 0xc0) == 0x80) --length;
        result.append(value.substr(0, length));
        result += "\r\n ";
        value.remove_prefix(length);
        limit = 74;
    }
    result.append(value);
    result += "\r\n";
}

std::chrono::sys_days date(const std::string& raw) {
    static const std::regex format(R"(^\d{4}-\d{2}-\d{2}$)");
    if (!std::regex_match(raw, format)) throw ApiError(400, "Invalid semester dates. Use YYYY-MM-DD");
    const std::chrono::year_month_day value{
        std::chrono::year(std::stoi(raw.substr(0, 4))), std::chrono::month(std::stoi(raw.substr(5, 2))),
        std::chrono::day(std::stoi(raw.substr(8, 2)))};
    if (!value.ok()) throw ApiError(400, "Invalid semester dates. Use YYYY-MM-DD");
    return std::chrono::sys_days(value);
}

std::string stamp(std::chrono::sys_days day, int minutes) {
    const auto time = day + std::chrono::minutes(minutes);
    const auto day_part = std::chrono::floor<std::chrono::days>(time);
    const std::chrono::year_month_day ymd(day_part);
    const std::chrono::hh_mm_ss clock(time - day_part);
    std::ostringstream formatter;
    formatter << std::setfill('0') << std::setw(4) << int(ymd.year()) << std::setw(2)
              << unsigned(ymd.month()) << std::setw(2) << unsigned(ymd.day()) << 'T'
              << std::setw(2) << clock.hours().count() << std::setw(2) << clock.minutes().count() << "00";
    return formatter.str();
}
}  // namespace

const json& schedule_offerings(const json& schedule) {
    if (!schedule.contains("offerings") || !schedule["offerings"].is_array()) {
        throw ApiError(422, "A schedule must include an offerings array");
    }
    return schedule["offerings"];
}

std::string export_csv(const json& schedule) {
    std::string output = "Course,Title,CRN,Section,Days,Times,Location,Instructor,Delivery,Credits,Status\r\n";
    for (const auto& offering : schedule_offerings(schedule)) {
        const auto emit = [&](std::string day, std::string times, std::string location) {
            const auto credits = offering.value("credits", json(nullptr));
            csv_row(output, {text(offering.at("course_key")), text(offering.at("title")), text(offering.at("crn")),
                text(offering.at("section")), std::move(day), std::move(times), std::move(location),
                text(offering.value("instructor", json(nullptr))), offering.value("delivery", "In-Person"),
                credits == 0 ? "" : text(credits), offering.value("status", "Open")});
        };
        const auto meetings = offering.value("meetings", json::array());
        if (meetings.empty()) emit("TBA", "TBA", "");
        for (const auto& meeting : meetings) {
            emit(std::string(1, codes[weekday(meeting)]),
                 ampm(minute(meeting, "start_min")) + " - " + ampm(minute(meeting, "end_min")),
                 text(meeting.value("location", json(nullptr))));
        }
    }
    return output;
}

std::string export_ics(const json& schedule, std::string start, std::string end) {
    const auto& offerings = schedule_offerings(schedule);
    if (start.empty() && end.empty()) {
        std::set<std::string> terms;
        for (const auto& offering : offerings) {
            const auto term = text(offering.value("term", json(nullptr)));
            if (!term.empty()) terms.insert(term);
        }
        if (terms == std::set<std::string>{"202710"}) {
            start = "2027-01-19";
            end = "2027-05-03";
        } else if (terms.empty() || terms == std::set<std::string>{"202690"}) {
            start = "2026-09-01";
            end = "2026-12-13";
        } else {
            throw ApiError(400, "Supply explicit semester dates for this schedule; do not mix semesters.");
        }
    }
    const auto first_day = date(start), last_day = date(end);
    if (last_day < first_day) throw ApiError(400, "Semester end must follow its start");
    std::string output = "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//NJIT Schedule Pro//njitschedulepro.app//\r\n"
        "CALSCALE:GREGORIAN\r\nMETHOD:PUBLISH\r\nX-WR-CALNAME:NJIT Schedule\r\nX-WR-TIMEZONE:America/New_York\r\n";
    auto timestamp = utc_now();
    std::erase_if(timestamp, [](char c) { return c == '-' || c == ':'; });
    for (const auto& offering : offerings) {
        const auto code = offering.at("course_key").get<std::string>();
        const auto section = offering.at("section").get<std::string>();
        const auto crn = offering.at("crn").get<std::string>();
        for (const auto& meeting : offering.value("meetings", json::array())) {
            const auto day = weekday(meeting);
            const auto monday_first = (std::chrono::weekday(first_day).iso_encoding() + 6) % 7;
            const auto first = first_day + std::chrono::days((day + 7 - monday_first) % 7);
            if (first > last_day) continue;
            const auto start_min = minute(meeting, "start_min");
            const auto location = text(meeting.value("location", json(nullptr)));
            const auto instructor = text(offering.value("instructor", json(nullptr)));
            const auto credits = offering.value("credits", json(nullptr));
            auto description = "Course: " + code + "\nSection: " + section + "\nCRN: " + crn;
            if (!instructor.empty()) description += "\nInstructor: " + instructor;
            if (!location.empty()) description += "\nLocation: " + location;
            if (!credits.is_null() && credits != 0) description += "\nCredits: " + text(credits);
            line(output, "BEGIN:VEVENT");
            line(output, "SUMMARY:" + escaped(code + " - " + text(offering.at("title"))));
            line(output, "DESCRIPTION:" + escaped(description));
            if (!location.empty()) line(output, "LOCATION:" + escaped(location));
            line(output, "DTSTART:" + stamp(first, start_min));
            line(output, "DTEND:" + stamp(first, minute(meeting, "end_min")));
            line(output, "DTSTAMP:" + timestamp);
            line(output, "UID:" + escaped(crn) + "-" + days[day] + "-" + std::to_string(start_min) + "@njitschedulepro.app");
            line(output, "RRULE:FREQ=WEEKLY;UNTIL=" + stamp(last_day, 1439).substr(0, 13) + "59");
            line(output, "END:VEVENT");
        }
    }
    output += "END:VCALENDAR\r\n";
    return output;
}

}  // namespace njit
