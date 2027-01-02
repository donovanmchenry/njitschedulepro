#include "catalog_data.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <regex>
#include <sstream>
#include <unicode/ucasemap.h>

namespace njit {
namespace {
using namespace scheduler;
constexpr std::array days{"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};

template<typename T>
json nullable(const std::optional<T>& value) {
    return value ? json(*value) : json(nullptr);
}

unsigned status_bit(std::string_view value) {
    if (value == "Open") return 1;
    if (value == "Closed") return 2;
    if (value == "Waitlist") return 4;
    throw ApiError(422, "Unknown section status");
}

unsigned delivery_bit(std::string_view value) {
    if (value == "In-Person") return 1;
    if (value == "Online") return 2;
    if (value == "Hybrid") return 4;
    if (value == "Async") return 8;
    throw ApiError(422, "Unknown delivery mode");
}

int crn_remainder(std::string_view crn) {
    if (crn.find_first_not_of("0123456789") == crn.npos && !crn.empty()) {
        return std::stoi(std::string(crn.substr(crn.size() > 3 ? crn.size() - 3 : 0)));
    }
    return static_cast<int>(std::hash<std::string_view>{}(crn) % 1000);
}

std::vector<CatalogRow> native_rows(const std::vector<CatalogOffering>& rows) {
    std::vector<CatalogRow> native;
    native.reserve(rows.size());
    for (const auto& row : rows) {
        std::vector<Meeting> meetings;
        std::vector<std::string> locations;
        bool valid_times = true;
        for (const auto& meeting : row.meetings) {
            if (meeting.start < 0 || meeting.start >= minutes_per_day || meeting.end < meeting.start ||
                meeting.end > minutes_per_day) {
                valid_times = false;
                meetings.clear();
                break;
            }
            const int offset = meeting.day * minutes_per_day;
            meetings.push_back({offset + meeting.start, offset + meeting.end});
            if (meeting.location && !meeting.location->empty()) {
                locations.push_back(lower(*meeting.location));
            }
        }
        const auto seats = row.capacity && row.enrolled
            ? std::max(0.0, static_cast<double>(*row.capacity) - static_cast<double>(*row.enrolled))
            : 0.0;
        native.push_back({row.crn, row.course, std::move(meetings), std::move(locations),
            lower(row.instructor.value_or("")), row.credits.value_or(0), seats, crn_remainder(row.crn),
            status_bit(row.status), delivery_bit(row.delivery), ascii_upper(row.section).starts_with("H"),
            valid_times, true});
    }
    return native;
}

std::vector<std::string> strings(const json& object, const std::string& key) {
    const auto it = object.find(key);
    if (it == object.end() || it->is_null()) {
        return {};
    }
    if (!it->is_array()) {
        throw ApiError(422, key + " must be an array");
    }
    return it->get<std::vector<std::string>>();
}

std::vector<std::string> patterns(const json& object, const std::string& key) {
    auto values = strings(object, key);
    for (auto& value : values) {
        value = lower(value);
    }
    return values;
}

std::optional<double> credit_limit(const json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end() || it->is_null()) return std::nullopt;
    const double value = it->get<double>();
    if (!std::isfinite(value)) throw ApiError(422, "Invalid credits");
    return value == 0 ? std::nullopt : std::optional(value);
}

std::optional<int> optional_limit(const json& object, const char* key, int maximum, bool clamp = false) {
    const auto it = object.find(key);
    if (it == object.end() || it->is_null()) return std::nullopt;
    if (!it->is_number_integer()) throw ApiError(422, std::string("Invalid value for ") + key);
    const auto value = it->get<std::int64_t>();
    if (value < 0 || (!clamp && value > maximum)) throw ApiError(422, std::string("Invalid value for ") + key);
    return static_cast<int>(std::min<std::int64_t>(value, maximum));
}

std::string list(const std::vector<std::string>& values) {
    std::string result;
    for (const auto& value : values) {
        if (!result.empty()) result += ", ";
        result += value;
    }
    return result;
}
}  // namespace

std::string lower(std::string_view value) {
    if (value.find_first_not_of(
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 \t-_,.:;/()+'") == value.npos) {
        return ascii_lower(value);
    }
    UErrorCode error = U_ZERO_ERROR;
    auto context = std::unique_ptr<UCaseMap, decltype(&ucasemap_close)>(
        ucasemap_open("", 0, &error), ucasemap_close);
    if (U_FAILURE(error)) return ascii_lower(value);
    std::string output(value.size() + 8, '\0');
    auto written = ucasemap_utf8ToLower(context.get(), output.data(), output.size(), value.data(), value.size(), &error);
    if (error == U_BUFFER_OVERFLOW_ERROR) {
        output.resize(written + 1);
        error = U_ZERO_ERROR;
        written = ucasemap_utf8ToLower(context.get(), output.data(), output.size(), value.data(), value.size(), &error);
    }
    if (U_FAILURE(error)) return ascii_lower(value);
    output.resize(written);
    return output;
}

json public_offering(const scheduler::CatalogOffering& row) {
    json meetings = json::array();
    for (const auto& meeting : row.meetings) {
        meetings.push_back({{"day", days.at(meeting.day)}, {"start_min", meeting.start},
            {"end_min", meeting.end}, {"location", nullable(meeting.location)}});
    }
    return {{"crn", row.crn}, {"course_key", row.course}, {"section", row.section}, {"title", row.title},
        {"term", nullable(row.term)}, {"meetings", std::move(meetings)}, {"status", row.status},
        {"capacity", nullable(row.capacity)}, {"enrolled", nullable(row.enrolled)},
        {"instructor", nullable(row.instructor)}, {"delivery", row.delivery},
        {"credits", nullable(row.credits)}, {"info", nullable(row.info)}, {"comments", nullable(row.comments)}};
}

json public_section(const scheduler::CatalogOffering& row) {
    return {{"crn", row.crn}, {"section", row.section}, {"status", row.status}, {"delivery", row.delivery},
            {"instructor", nullable(row.instructor)}, {"credits", nullable(row.credits)}};
}

CatalogData::CatalogData(std::vector<scheduler::CatalogOffering> source, json metadata)
    : rows(std::move(source)), metadata(std::move(metadata)) {
    offerings.reserve(rows.size());
    offering_json.reserve(rows.size());
    for (std::size_t id = 0; id < rows.size(); ++id) {
        const auto& row = rows[id];
        by_course[row.course].push_back(id);
        by_crn[row.crn] = id;
        if (row.term) terms.insert(*row.term);
        offerings.push_back(public_offering(row));
        offering_json.push_back(offerings.back().dump());
    }
    json subjects = json::object();
    for (const auto& [key, ids] : by_course) {
        const auto subject = key.substr(0, key.find(' '));
        const auto open = std::count_if(ids.begin(), ids.end(), [&](auto id) {
            return rows[id].status == "Open";
        });
        json summary{{"course_key", key}, {"title", rows[ids.front()].title}, {"subject", subject},
                     {"section_count", ids.size()}, {"open_section_count", open}};
        summaries.push_back(summary);
        summary["sections"] = json::array();
        for (const auto id : ids) {
            summary["sections"].push_back(public_section(rows[id]));
        }
        if (!subjects.contains(subject)) subjects[subject] = json::array();
        subjects[subject].push_back(std::move(summary));
    }
    version = sha256(json{{"terms", terms}, {"subjects", subjects}}.dump(-1, ' ', true)).substr(0, 16);
    this->metadata["version"] = version;
    this->metadata["terms"] = terms;
    for (const auto& [subject, courses] : subjects.items()) {
        subject_json[subject] = json{{"version", version}, {"subject", subject}, {"courses", courses}}.dump();
    }
    index_json = json{{"version", version}, {"term", terms.size() == 1 ? json(*terms.begin()) : json(nullptr)},
                      {"courses", summaries}, {"total", summaries.size()}}.dump();
    index = std::make_unique<const CatalogIndex>(native_rows(rows));
}

std::string CatalogData::schedule_response(const scheduler::Result& result) const {
    std::string response = R"({"schedules":[)";
    for (std::size_t i = 0; i < result.schedules.size(); ++i) {
        if (i) response.push_back(',');
        const auto& schedule = result.schedules[i];
        response += R"({"offerings":[)";
        for (std::size_t j = 0; j < schedule.sections.size(); ++j) {
            if (j) response.push_back(',');
            response += offering_json.at(schedule.sections[j]);
        }
        response += "],\"score\":" + json(schedule.score).dump();
        response += ",\"total_credits\":" + json(schedule.credits).dump() + '}';
    }
    response += "],\"count\":" + std::to_string(result.schedules.size());
    response += ",\"catalog_course_count\":" + std::to_string(by_course.size());
    response += ",\"catalog_section_count\":" + std::to_string(rows.size());
    response += ",\"engine\":\"native\",\"search_complete\":";
    response += result.complete ? "true}" : "false}";
    return response;
}

scheduler::CatalogRequest solve_request(const json& payload, const CatalogData& data) {
    if (data.rows.empty()) throw ApiError(400, "Catalog is empty. Please ingest CSV files first.");
    if (payload.contains("term") && !payload["term"].is_null() &&
        (data.terms.size() != 1 || !data.terms.contains(payload["term"].get<std::string>()))) {
        throw ApiError(409, "The schedule catalog is updating for this semester. Please try again shortly.");
    }

    scheduler::CatalogRequest query{};
    query.required = strings(payload, "required_course_keys");
    query.pinned = strings(payload, "required_crns");
    auto groups = payload.value("course_choice_groups", json::array());
    if (!groups.is_array()) throw ApiError(422, "course_choice_groups must be an array");
    if (query.required.empty() && query.pinned.empty() && groups.empty()) {
        throw ApiError(422, "Select at least one course, requirement, or CRN");
    }
    std::vector<std::string> missing;
    for (const auto& key : query.required) if (!data.by_course.contains(key)) missing.push_back(key);
    if (!missing.empty()) throw ApiError(400, "Required courses not found in catalog: " + list(missing));
    std::set<std::string> missing_groups;
    for (const auto& group : groups) {
        auto eligible = strings(group, "eligible_course_keys");
        int choose = group.at("choose").get<int>();
        if (choose < 1 || choose > 8 || std::set<std::string>(eligible.begin(), eligible.end()).size() < static_cast<std::size_t>(choose)) {
            throw ApiError(422, "A course choice group needs enough distinct courses");
        }
        for (const auto& key : eligible) if (!data.by_course.contains(key)) missing_groups.insert(key);
        query.groups.emplace_back(choose, std::move(eligible));
    }
    if (!missing_groups.empty()) throw ApiError(400, "Requirement courses not found in catalog: " + list({missing_groups.begin(), missing_groups.end()}));
    for (const auto& crn : query.pinned) if (!data.by_crn.contains(crn)) missing.push_back(crn);
    if (!missing.empty()) throw ApiError(400, "Required CRNs not found in catalog: " + list(missing));

    for (const auto& block : payload.value("unavailable", json::array())) {
        const auto day = block.at("day").get<std::string>();
        const auto match = std::find(days.begin(), days.end(), day);
        const int start = block.at("start_min"), end = block.at("end_min");
        if (match == days.end() || start < 0 || start >= 1440 || end < 0 || end > 1440) {
            throw ApiError(422, "Invalid unavailable time block");
        }
        if (end > start) {
            const int offset = static_cast<int>(match - days.begin()) * 1440;
            query.unavailable.push_back({offset + start, offset + end});
        }
    }
    const auto professors = payload.value("preferred_professors", json::object());
    for (const auto& [course, instructors] : professors.items()) {
        auto names = instructors.get<std::vector<std::string>>();
        for (auto& name : names) name = lower(name);
        query.preferred_professors.emplace(course, std::move(names));
    }
    const auto filters = payload.value("filters", json::object());
    auto& out = query.filters;
    out.statuses = filters.contains("status") ? 0 : 1;
    for (const auto& status : strings(filters, "status")) out.statuses |= status_bit(status);
    for (const auto& mode : strings(filters, "delivery")) out.delivery |= delivery_bit(mode);
    for (const auto& mode : strings(filters, "preferred_delivery")) out.preferred_delivery |= delivery_bit(mode);
    out.include_honors = filters.value("include_honors", true);
    out.include_non_honors = filters.value("include_non_honors", true);
    out.earliest_start = optional_limit(filters, "earliest_start", 1439);
    out.latest_end = optional_limit(filters, "latest_end", 1440);
    constexpr std::array periods{"morning", "afternoon", "evening"};
    if (filters.contains("preferred_time") && !filters["preferred_time"].is_null()) {
        const auto period = filters["preferred_time"].get<std::string>();
        const auto it = std::find(periods.begin(), periods.end(), period);
        if (it == periods.end()) throw ApiError(422, "Invalid preferred time");
        out.preferred_time = it - periods.begin();
    }
    out.campus_include = patterns(filters, "campus_include");
    out.campus_exclude = patterns(filters, "campus_exclude");
    out.avoid_instructors = patterns(filters, "avoid_instructors");
    out.prefer_instructors = patterns(filters, "prefer_instructors");
    query.min_credits = credit_limit(payload, "min_credits");
    query.max_credits = credit_limit(payload, "max_credits");
    query.max_gap = optional_limit(filters, "max_gap_min", 1440, true);
    const int max_results = payload.value("max_results", 500);
    if (max_results < 1 || max_results > 2000) throw ApiError(422, "max_results must be between 1 and 2000");
    query.max_results = max_results;
    query.node_budget = 100000;
    return query;
}

std::shared_ptr<const CatalogData> local_catalog(const std::filesystem::path& directory) {
    std::vector<std::filesystem::path> paths;
    if (std::filesystem::is_directory(directory)) {
        for (const auto& file : std::filesystem::directory_iterator(directory)) {
            if (file.is_regular_file() && file.path().extension() == ".csv") paths.push_back(file.path());
        }
    }
    std::sort(paths.begin(), paths.end());
    std::vector<std::string> files;
    for (const auto& path : paths) files.push_back(read_file(path));
    auto imported = scheduler::import_catalog(files, true);
    if (!imported) throw std::runtime_error("Local catalog could not be read");
    const auto count = imported->offerings.size();
    return std::make_shared<const CatalogData>(std::move(imported->offerings),
        json{{"loaded_at", utc_now()}, {"file_count", files.size()}, {"offering_count", count}});
}

std::shared_ptr<const CatalogData> remote_catalog(const std::string& revision) {
    static const std::regex valid("^[a-f0-9]{40}$");
    if (revision != "main" && !std::regex_match(revision, valid)) {
        throw ApiError(400, "Catalog revision must be a full Git commit SHA");
    }
    const auto result = HttpSession().request(
        "https://raw.githubusercontent.com/donovanmchenry/njitschedulepro/" + revision +
        "/web/public/catalog/catalog.csv.gz", {}, {}, 45);
    if (result.status != 200) throw std::runtime_error("Catalog download failed");
    auto imported = scheduler::import_catalog({gunzip(result.body)}, true);
    if (!imported || imported->offerings.empty() ||
        std::any_of(imported->offerings.begin(), imported->offerings.end(), [](const auto& row) {
            return row.term != "202710";
        })) {
        throw std::runtime_error("Downloaded catalog is empty or contains an unexpected semester");
    }
    const auto count = imported->offerings.size();
    return std::make_shared<const CatalogData>(std::move(imported->offerings),
        json{{"loaded_at", utc_now()}, {"offering_count", count}, {"source_revision", revision}});
}

}  // namespace njit
