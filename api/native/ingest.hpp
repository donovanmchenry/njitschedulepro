#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace scheduler {

struct CatalogMeeting {
    int day;
    int start;
    int end;
    std::optional<std::string> location;
};

struct CatalogOffering {
    std::string crn;
    std::string course;
    std::string title;
    std::string section;
    std::optional<std::string> term;
    std::vector<CatalogMeeting> meetings;
    std::string status;
    std::optional<std::int64_t> capacity;
    std::optional<std::int64_t> enrolled;
    std::optional<std::string> instructor;
    std::string delivery;
    std::optional<double> credits;
    std::optional<std::string> info;
    std::optional<std::string> comments;
};

struct ImportedCatalog {
    std::vector<CatalogOffering> offerings;
    std::size_t rows = 0;
};

std::string_view trim(std::string_view value);
std::string ascii_lower(std::string_view value);
std::string ascii_upper(std::string_view value);
std::string course_key(std::string_view value);
std::string csv_field(std::string_view value);
std::optional<ImportedCatalog> import_catalog(const std::vector<std::string>& inputs, bool merge,
                                              bool infer_identifiers = true);

}  // namespace scheduler
