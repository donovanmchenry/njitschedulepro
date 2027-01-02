#include "ingest.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <regex>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace scheduler {
namespace {

constexpr std::string_view spaces = " \t\r\n\f\v";
constexpr std::string_view day_codes = "MTWRFSU";
using Row = std::vector<std::string>;

bool contains(std::string_view value, std::string_view target) {
    return value.find(target) != std::string_view::npos;
}

bool missing(std::string_view value) {
    constexpr std::array<std::string_view, 19> values{
        "", "#N/A", "#N/A N/A", "#NA", "-1.#IND", "-1.#QNAN", "-NaN", "-nan", "1.#IND",
        "1.#QNAN", "<NA>", "N/A", "NA", "NULL", "NaN", "None", "n/a", "nan", "null",
    };
    return std::find(values.begin(), values.end(), value) != values.end();
}

class CsvReader {
public:
    explicit CsvReader(std::string_view bytes) : bytes(bytes) {
        if (bytes.starts_with("\xef\xbb\xbf")) {
            position = 3;
        }
    }

    bool next(Row& row) {
        row.clear();
        while (position < bytes.size()) {
            for (;;) {
                row.emplace_back(field());
                if (position == bytes.size()) {
                    break;
                }
                const char delimiter = bytes[position++];
                if (delimiter == ',') {
                    continue;
                }
                if (delimiter == '\r' && position < bytes.size() && bytes[position] == '\n') {
                    ++position;
                }
                if (delimiter != '\n' && delimiter != '\r') {
                    throw std::invalid_argument("Expected a CSV delimiter");
                }
                break;
            }
            if (row.size() != 1 || !trim(row.front()).empty()) {
                return true;
            }
            row.clear();
        }
        return false;
    }

private:
    std::string_view bytes;
    std::size_t position = 0;

    std::string field() {
        if (position == bytes.size() || bytes[position] != '"') {
            const auto start = position;
            position = bytes.find_first_of(",\r\n", position);
            if (position == std::string_view::npos) {
                position = bytes.size();
            }
            return std::string(bytes.substr(start, position - start));
        }

        ++position;
        std::string value;
        while (position < bytes.size()) {
            const auto quote = bytes.find('"', position);
            if (quote == std::string_view::npos) {
                break;
            }
            value.append(bytes.substr(position, quote - position));
            position = quote + 1;
            if (position == bytes.size() || bytes[position] != '"') {
                return value;
            }
            value.push_back('"');
            ++position;
        }
        throw std::invalid_argument("Unterminated quoted CSV field");
    }
};

std::optional<std::int64_t> integer(std::string_view text) {
    text = trim(text);
    if (text.starts_with('+')) {
        text.remove_prefix(1);
    }
    if (text.empty()) {
        return std::nullopt;
    }
    std::int64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

std::optional<double> number(std::string_view text) {
    if (missing(text) || trim(text).empty()) {
        return std::nullopt;
    }
    if (auto value = integer(text)) {
        return static_cast<double>(*value);
    }
    const std::string buffer(trim(text));
    if (buffer.find_first_not_of("0123456789+-.eE") != std::string::npos) {
        throw std::invalid_argument("Invalid catalog number");
    }
    char* end = nullptr;
    const double value = std::strtod(buffer.c_str(), &end);
    if (!std::isfinite(value) || end != buffer.c_str() + buffer.size()) {
        throw std::invalid_argument("Invalid catalog number");
    }
    return value;
}

struct Column {
    std::size_t index;
    bool integral = false;
    bool has_missing = false;

    std::string text(const Row& row, std::string_view absent = "nan") const {
        if (index >= row.size()) {
            return {};
        }
        const auto& raw = row[index];
        if (missing(raw)) {
            return std::string(absent);
        }
        if (integral) {
            auto value = std::to_string(*integer(raw));
            return has_missing ? value + ".0" : value;
        }
        return std::string(trim(raw));
    }

    std::string_view raw(const Row& row) const {
        return index < row.size() ? std::string_view(row[index]) : std::string_view{};
    }
};

using Columns = std::unordered_map<std::string, Column>;

Columns find_columns(const Row& header, const std::vector<Row>& rows, bool infer_identifiers) {
    Columns result;
    for (std::size_t index = 0; index < header.size(); ++index) {
        result.try_emplace(header[index], Column{index});
    }
    if (!infer_identifiers) {
        return result;
    }
    // The legacy CSV reader infers integral columns. This affects quoted identifiers
    // such as section "002" when the input contains only numeric section names.
    for (const auto* name : {"CRN", "Section", "Term", "Title", "Location", "Instructor", "Info", "Comments"}) {
        const auto found = result.find(name);
        if (found == result.end()) {
            continue;
        }
        auto& column = found->second;
        bool saw_number = false;
        bool all_integral = true;
        for (const auto& row : rows) {
            const auto text = column.raw(row);
            if (missing(text)) {
                column.has_missing = true;
            } else if (integer(text)) {
                saw_number = true;
            } else {
                all_integral = false;
                break;
            }
        }
        column.integral = saw_number && all_integral;
    }
    return result;
}

std::optional<int> clock_minutes(std::string_view text) {
    text = trim(text);
    const auto colon = text.find(':');
    if (colon == std::string_view::npos || colon < 1 || colon > 2 || text.size() < colon + 5) {
        return std::nullopt;
    }
    const auto hour = integer(text.substr(0, colon));
    const auto minute_text = text.substr(colon + 1, 2);
    const auto minute = integer(minute_text);
    const auto period = trim(text.substr(colon + 3));
    if (!hour || !minute || text.substr(0, colon).find_first_not_of("0123456789") != text.npos ||
        minute_text.find_first_not_of("0123456789") != text.npos) {
        return std::nullopt;
    }
    if (period.starts_with("AM") || period.starts_with("am")) {
        return static_cast<int>((*hour == 12 ? 0 : *hour) * 60 + *minute);
    }
    if (period.starts_with("PM") || period.starts_with("pm")) {
        return static_cast<int>((*hour == 12 ? 12 : *hour + 12) * 60 + *minute);
    }
    return std::nullopt;
}

std::vector<CatalogMeeting> meetings(std::string_view days, std::string_view times,
                                     const std::optional<std::string>& location) {
    auto pos = times.find('-');
    std::size_t length = 1;
    if (pos == std::string_view::npos) {
        pos = times.find(" to ");
        length = 4;
    }
    if (pos == std::string_view::npos || ascii_upper(days) == "TBA") {
        return {};
    }
    const auto start = clock_minutes(times.substr(0, pos));
    const auto end = clock_minutes(times.substr(pos + length));
    if (!start || !end) {
        return {};
    }
    std::vector<CatalogMeeting> result;
    for (char c : ascii_upper(days)) {
        const auto day = day_codes.find(c);
        if (day != std::string_view::npos) {
            result.push_back({static_cast<int>(day), *start, *end, location});
        }
    }
    return result;
}

std::optional<std::string> optional_text(std::string text) {
    if (text.empty() || ascii_lower(text) == "nan") {
        return std::nullopt;
    }
    return text;
}

std::optional<std::int64_t> capacity(std::string_view raw) {
    const auto value = number(raw);
    if (!value) {
        return std::nullopt;
    }
    constexpr double limit = 0x1p63;
    if (*value >= limit || *value < -limit) {
        throw std::invalid_argument("Invalid catalog capacity");
    }
    return static_cast<std::int64_t>(*value);
}

std::string status(std::string_view value) {
    const auto lower = ascii_lower(value);
    if (contains(lower, "closed")) {
        return "Closed";
    }
    return contains(lower, "wait") ? "Waitlist" : "Open";
}

std::string delivery(std::string_view value, std::string_view location) {
    const auto lower = ascii_lower(value);
    if (contains(lower, "async")) {
        return "Async";
    }
    if (contains(lower, "hybrid") || contains(lower, "blended")) {
        return "Hybrid";
    }
    const auto source = value.empty() ? ascii_lower(location) : lower;
    if (contains(source, "online") || contains(source, "web") || (!value.empty() && contains(source, "distance"))) {
        return "Online";
    }
    return "In-Person";
}

std::optional<CatalogOffering> normalize(const Row& row, const Columns& columns) {
    const auto get = [&](const char* name) {
        const auto found = columns.find(name);
        return found == columns.end() ? Column{row.size()} : found->second;
    };
    auto crn = get("CRN").text(row, "");
    auto course = course_key(get("Course").text(row, ""));
    if (crn.empty() || course.empty()) {
        return std::nullopt;
    }

    auto location = get("Location").text(row);
    auto schedule = meetings(get("Days").text(row, ""), get("Times").text(row, ""),
                             location.empty() ? std::nullopt : std::optional(location));
    try {
        return CatalogOffering{
            std::move(crn), std::move(course), get("Title").text(row), get("Section").text(row),
            optional_text(get("Term").text(row)), std::move(schedule), status(get("Status").text(row)),
            capacity(get("Max").raw(row)), capacity(get("Now").raw(row)),
            optional_text(get("Instructor").text(row)), delivery(get("Delivery Mode").text(row), location),
            number(get("Credits").raw(row)), optional_text(get("Info").text(row)),
            optional_text(get("Comments").text(row)),
        };
    } catch (const std::invalid_argument&) {
        return std::nullopt;
    }
}

void append(ImportedCatalog& result, std::unordered_map<std::string, std::size_t>& by_crn,
            CatalogOffering offering, bool merge) {
    ++result.rows;
    if (merge) {
        const auto [index, added] = by_crn.try_emplace(offering.crn, result.offerings.size());
        if (!added) {
            auto& existing = result.offerings[index->second].meetings;
            for (auto& meeting : offering.meetings) {
                const bool duplicate = std::any_of(existing.begin(), existing.end(), [&](const auto& old) {
                    return old.day == meeting.day && old.start == meeting.start && old.end == meeting.end;
                });
                if (!duplicate) {
                    existing.push_back(std::move(meeting));
                }
            }
            return;
        }
    }
    result.offerings.push_back(std::move(offering));
}

}  // namespace

std::string_view trim(std::string_view value) {
    const auto first = value.find_first_not_of(spaces);
    if (first == value.npos) {
        return {};
    }
    return value.substr(first, value.find_last_not_of(spaces) - first + 1);
}

std::string ascii_lower(std::string_view value) {
    std::string output(value);
    for (char& c : output) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c + ('a' - 'A'));
        }
    }
    return output;
}

std::string ascii_upper(std::string_view value) {
    std::string output(value);
    for (char& c : output) {
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - ('a' - 'A'));
        }
    }
    return output;
}

std::string course_key(std::string_view value) {
    static const std::regex spaced(R"(([A-Z][A-Z0-9]*)\s+(\d+[A-Z]*))");
    static const std::regex compact(R"(^([A-Z]+)\s*(\d+[A-Z]*))");
    auto code = ascii_upper(trim(value));
    std::smatch match;
    if (std::regex_match(code, match, spaced) || std::regex_search(code, match, compact)) {
        return match[1].str() + " " + match[2].str();
    }
    return code;
}

std::string csv_field(std::string_view value) {
    if (value.find_first_of(",\r\n\"") == value.npos) {
        return std::string(value);
    }
    std::string field = "\"";
    for (char c : value) {
        field.push_back(c);
        if (c == '"') {
            field.push_back('"');
        }
    }
    field.push_back('"');
    return field;
}

std::optional<ImportedCatalog> import_catalog(const std::vector<std::string>& inputs, bool merge,
                                              bool infer_identifiers) {
    ImportedCatalog result;
    std::unordered_map<std::string, std::size_t> by_crn;
    try {
        for (const auto& input : inputs) {
            if (input.find('\0') != input.npos) {
                return std::nullopt;
            }
            CsvReader reader(input);
            Row header;
            if (!reader.next(header)) {
                continue;
            }
            std::vector<Row> rows;
            Row row;
            while (reader.next(row)) {
                if (row.size() > header.size()) {
                    return std::nullopt;
                }
                row.resize(header.size());
                rows.push_back(std::move(row));
            }
            const auto columns = find_columns(header, rows, infer_identifiers);
            if (!columns.contains("CRN") || !columns.contains("Course")) {
                return std::nullopt;
            }
            for (const auto& record : rows) {
                if (auto offering = normalize(record, columns)) {
                    append(result, by_crn, std::move(*offering), merge);
                }
            }
        }
    } catch (const std::invalid_argument&) {
        return std::nullopt;
    }
    return result;
}

}  // namespace scheduler
